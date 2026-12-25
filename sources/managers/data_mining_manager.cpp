/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include "managers/data_mining_manager.h"

#include <atomic>
#include <fstream>
#include <mutex>

#include "consensus/consensus_service.h"
#include "consensus/storage_index.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "managers/account_controller.h"
#include "utils/file_io.h"
#include "utils/msgpack_limits.h"

using namespace ExtraChain::Consensus;

namespace {
    constexpr std::size_t       MaximumLocalJobs              = MaximumMiningDatasets;
    constexpr std::size_t       MaximumLocalJobBytes          = 4 * 1024 * 1024;
    constexpr std::size_t       MaximumSubmissionsPerProgress = 8;
    constexpr auto              ProgressRetryInterval         = std::chrono::milliseconds(250);
    const std::filesystem::path LocalJobPath                  = "consensus/mining-local.msgpack";

    struct LocalJob {
        ActorId                       owner;
        std::string                   file_id;
        std::string                   hash;
        std::uint64_t                 bytes = 0;
        std::optional<StorageDataset> dataset;
        std::string                   pending;
        ActorId                       provider;
        IntentOperation               operation = IntentOperation::StorageRegister;
        std::uint64_t                 epoch     = 0;
        bool                          available = true;
        bool                          indexed   = false;
        MSGPACK_DEFINE(owner,
                       file_id,
                       hash,
                       bytes,
                       dataset,
                       pending,
                       provider,
                       operation,
                       epoch,
                       available,
                       indexed)
    };

    std::string job_key(const LocalJob& job) {
        return job.owner.to_string() + ":" + job.file_id + ":" + job.hash;
    }
    std::filesystem::path index_path(const LocalJob& job) {
        return std::filesystem::path("consensus/mining-index")
               / (Utils::calculate_hash(job_key(job) + ":" + job.hash) + ".idx");
    }

    MerkleValueReader file_reader(const std::filesystem::path& path, std::uint64_t bytes) {
        auto input = std::make_shared<std::ifstream>(path, std::ios::binary);
        return [input, bytes](std::uint64_t index) -> std::expected<std::string, ConsensusError> {
            if (index > UINT64_MAX / StorageChunkBytes)
                return std::unexpected(ConsensusError::InvalidProof);
            const auto offset = index * StorageChunkBytes;
            if (offset >= bytes || offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()))
                return std::unexpected(ConsensusError::InvalidProof);
            const auto count =
                static_cast<std::size_t>(std::min<std::uint64_t>(StorageChunkBytes, bytes - offset));
            input->clear();
            input->seekg(static_cast<std::streamoff>(offset));
            std::string chunk(count, '\0');
            if (!input->read(chunk.data(), static_cast<std::streamsize>(count)))
                return std::unexpected(ConsensusError::StorageFailure);
            return chunk;
        };
    }
} // namespace

struct DataMiningManager::Work : std::enable_shared_from_this<Work> {
    ExtraChain::Core::ExtraChainNode*                            node;
    std::mutex                                                   mutex;
    std::mutex                                                   progress_mutex;
    // Consensus progress arrives with every consensus message, relayed duplicates and
    // timeout certificates included. The mining work state changes only with a new
    // certificate or finalized checkpoint, while every pass copies the whole
    // MiningState once and again for each submission. Guarded by progress_mutex.
    std::uint64_t                                                progress_certificates = UINT64_MAX;
    std::uint64_t                                                progress_finalized    = UINT64_MAX;
    std::chrono::steady_clock::time_point                        progress_attempt { };
    // One pass waits at a time
    std::atomic_bool                                   progress_posted = false;
    std::atomic_bool                                   pass_wanted     = false;
    std::atomic_bool                                   unsaved         = false;
    std::atomic<std::chrono::steady_clock::time_point> saved_at { std::chrono::steady_clock::time_point {} };
    // Whether the file of a job is there, looked at once a minute, and the name of its dataset. Guarded by
    // progress_mutex
    struct Seen {
        std::chrono::steady_clock::time_point at;
        bool                                  present = false;
        std::string                           identity;
    };
    std::map<std::string, Seen>                                  seen;
    std::map<std::string, LocalJob>                              jobs;
    std::string                                                  last_submitted_job;
    // The proof request sent for each open epoch; only advance() touches it.
    std::map<std::uint64_t, std::string>                         proofs_pending;
    // The last reason why the proof of an open window was not sent.
    std::map<std::uint64_t, std::string>                         proof_notes;
    // The rules of the epoch when this build does not know them, otherwise zero; the application shows why
    std::atomic<std::uint32_t> outdated_rules = 0;
    // When an epoch of this provider was last proven without a request of this device (steady ms, 0 — not since
    // it proved itself): a window lasts seconds, and the application asks every 30 s
    std::atomic<std::int64_t>                                    elsewhere_at = 0;
    std::map<std::string, std::chrono::steady_clock::time_point> retry_after;
    std::vector<boost::signals2::scoped_connection>              connections;
    bool                                                         enabled   = false;
    bool                                                         stopped   = false;
    bool                                                         preparing = false;

    explicit Work(ExtraChain::Core::ExtraChainNode* value)
        : node(value) {
    }

    Seen& look(const std::string& key, const LocalJob& job, const ActorId& network) {
        auto&      entry = seen[key];
        const auto now   = std::chrono::steady_clock::now();
        if (entry.at.time_since_epoch().count() == 0 || now - entry.at > std::chrono::seconds(60)) {
            std::error_code error;
            const auto      size = std::filesystem::file_size(Dfs::Path::filePath(job.owner, job.file_id), error);
            entry.present        = !error && size == job.bytes;
            entry.at             = now;
        }
        if (entry.identity.empty() && job.dataset.has_value())
            entry.identity = storage_dataset_id(network, job.dataset.value()).value_or(std::string {});
        return entry;
    }

    void save() {
        std::vector<LocalJob> values;
        {
            std::lock_guard lock(mutex);
            if (stopped)
                return;
            for (const auto& [_, job] : jobs)
                if (job.dataset.has_value())
                    values.push_back(job);
        }
        const auto bytes = MessagePack::serialize(values);
        if (bytes.size() > MaximumLocalJobBytes || !FileIo::write_private_atomic(LocalJobPath, bytes).has_value())
            eWarning("[Mining] Local storage jobs could not be saved");
    }

    void restore() {
        std::ifstream input(LocalJobPath, std::ios::binary);
        if (!input)
            return;
        std::string bytes(MaximumLocalJobBytes + 1, '\0');
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(input.gcount()));
        if (input.bad() || bytes.size() > MaximumLocalJobBytes
            || !MessagePack::has_bounded_structure(bytes, 65536, MaximumLocalJobs, 16))
            return;
        const auto loaded = MessagePack::deserialize<std::vector<LocalJob>>(bytes);
        if (!loaded.has_value() || loaded.value().size() > MaximumLocalJobs)
            return;
        for (const auto& job : loaded.value()) {
            if (job.hash.size() != 64 || job.bytes == 0 || !job.dataset.has_value()
                || job.dataset.value().bytes != job.bytes
                || !storage_dataset_id(job.owner, job.dataset.value()).has_value()
                || !Dfs::Path::file_path(job.owner, job.file_id).has_value()
                || (!job.pending.empty() && job.pending.size() != 64))
                continue;
            auto            restored = job;
            std::error_code error;
            if (!std::filesystem::is_regular_file(index_path(job), error) || error)
                restored.indexed = false;
            jobs.insert_or_assign(job_key(job), std::move(restored));
        }
    }

    void offer(const ActorId& owner, const Dfs::DirRow& row) {
        if (node->consensus() == nullptr || !node->consensus()->native_mining_enabled()
            || row.type != Dfs::FileType::File || row.state != Dfs::FileState::Ready || row.size == 0
            || row.hash.size() != 64 || !Dfs::Path::file_path(owner, row.file_id).has_value())
            return;
        LocalJob job { .owner = owner, .file_id = row.file_id, .hash = row.hash, .bytes = row.size };
        {
            std::lock_guard lock(mutex);
            if (stopped || !enabled)
                return;
            const auto key      = job_key(job);
            const auto existing = jobs.find(key);
            if (existing != jobs.end() && existing->second.bytes == job.bytes) {
                existing->second.available = true;
                return;
            }
            for (auto& [_, prior] : jobs)
                if (prior.owner == owner && prior.file_id == row.file_id && prior.hash != row.hash)
                    prior.available = false;
            if (existing == jobs.end() && jobs.size() >= MaximumLocalJobs)
                return;
            jobs.insert_or_assign(key, std::move(job));
        }
        prepare_next();
    }

    // Every stored and every removed file wanted a pass and the whole list written: a burst of them gets one
    void post_pass(bool consensus_progress) {
        if (!consensus_progress)
            pass_wanted = true;
        if (progress_posted.exchange(true))
            return;
        node->post_storage([self = shared_from_this()] {
            self->progress_posted = false;
            self->discover();
            self->prepare_next();
            self->advance(!self->pass_wanted.exchange(false));
            const auto now = std::chrono::steady_clock::now();
            if (self->unsaved && now - self->saved_at.load() > std::chrono::seconds(2)) {
                self->saved_at = now;
                self->unsaved  = false;
                self->save();
            }
        });
    }

    void missing(const ActorId& owner, const std::string& file_id) {
        {
            std::lock_guard lock(mutex);
            if (stopped)
                return;
            for (auto& [_, job] : jobs)
                if (job.owner == owner && job.file_id == file_id)
                    job.available = false;
        }
        unsaved = true;
        post_pass(false);
    }

    void prepare_next() {
        if (node->consensus() == nullptr || !node->consensus()->native_mining_enabled())
            return;
        LocalJob selected;
        {
            std::lock_guard lock(mutex);
            if (stopped || !enabled || preparing)
                return;
            const auto now = std::chrono::steady_clock::now();
            for (const auto& [key, job] : jobs) {
                const auto retry = retry_after.find(key);
                if (job.available && !job.indexed && (retry == retry_after.end() || retry->second <= now)) {
                    selected = job;
                    break;
                }
            }
            if (selected.file_id.empty())
                return;
            preparing = true;
        }
        const auto self = shared_from_this();
        node->post_compute([self, selected] {
            const auto prepared = [&]() -> std::expected<StorageDataset, ConsensusError> {
                const auto path = Dfs::Path::file_path(selected.owner, selected.file_id);
                if (!path.has_value())
                    return std::unexpected(ConsensusError::StorageUnavailable);
                if (path.value().file_size().value_or(0) != selected.bytes)
                    return std::unexpected(ConsensusError::InvalidRoot);
                std::error_code error;
                std::filesystem::create_directories(index_path(selected).parent_path(), error);
                if (error)
                    return std::unexpected(ConsensusError::StorageFailure);
                auto          read       = file_reader(path.value().native(), selected.bytes);
                std::uint64_t next_chunk = 0;
                const auto    dataset    = write_storage_index(
                    index_path(selected),
                    selected.bytes,
                    [&](std::uint64_t index) -> std::expected<std::string, ConsensusError> {
                        {
                            std::lock_guard lock(self->mutex);
                            if (self->stopped || !self->enabled)
                                return std::unexpected(ConsensusError::NotReady);
                        }
                        if (index != next_chunk++)
                            return std::unexpected(ConsensusError::InvalidProof);
                        return read(index);
                    });
                // The dataset root is the file's BLAKE3 hash, so it must equal the hash the row signs.
                if (dataset.has_value()
                    && (dataset.value().root != selected.hash
                        || path.value().file_size().value_or(0) != selected.bytes))
                    return std::unexpected(ConsensusError::InvalidRoot);
                return dataset;
            }();
            {
                std::lock_guard lock(self->mutex);
                if (self->stopped)
                    return;
            }
            self->node->post_storage([self, selected, prepared] {
                {
                    std::lock_guard lock(self->mutex);
                    self->preparing = false;
                    if (self->stopped)
                        return;
                    const auto key   = job_key(selected);
                    const auto found = self->jobs.find(key);
                    if (found != self->jobs.end() && found->second.hash == selected.hash) {
                        if (prepared.has_value()) {
                            found->second.dataset = prepared.value();
                            found->second.indexed = true;
                            self->retry_after.erase(key);
                        } else {
                            found->second.indexed = false;
                            if (prepared.error() == ConsensusError::InvalidRoot)
                                found->second.available = false;
                            self->retry_after[key] = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                        }
                    }
                }
                self->unsaved = true;
                self->post_pass(false);
                self->prepare_next();
            });
        });
    }

    std::chrono::steady_clock::time_point last_discovery { };
    void                                  discover() {
        if (node->consensus() == nullptr || !node->consensus()->native_mining_enabled())
            return;
        {
            std::lock_guard lock(mutex);
            if (stopped || !enabled
                || std::chrono::steady_clock::now() - last_discovery < std::chrono::seconds(60))
                return;
            last_discovery = std::chrono::steady_clock::now();
        }
        if (node->consensus() == nullptr || !node->consensus()->native_mining_enabled())
            return;
        const auto database = node->dfs()->dirs_manager().get_db_instance();
        if (!database)
            return;
        const auto rows = database->select(
            "SELECT * FROM ActorsFiles WHERE type = 10 AND state = 2 ORDER BY owner_id,file_id LIMIT 1024",
            "ActorsFiles");
        for (const auto& row : rows) {
            const auto file = Utils::from_dbrow<Dfs::DirRow>(row);
            if (file.has_value())
                offer(file.value().owner_id, file.value());
        }
        prepare_next();
    }

    // Job changes and explicit requests always run a pass. Consensus progress runs one
    // at once after a new certificate or finalized checkpoint; otherwise at most once
    // per ProgressRetryInterval, which still lets queued submissions follow admission
    // that expiry frees without a certificate.
    void advance(bool consensus_progress = false) {
        std::unique_lock progress_lock(progress_mutex, std::try_to_lock);
        if (!progress_lock.owns_lock())
            return;
        if (!node->account_controller()->has_current_profile() || node->consensus() == nullptr)
            return;
        // Requests of a node that catches up are dated by heights long gone: every validator refused them, some
        // two a second for as long as it took
        if (node->consensus()->behind_network())
            return;
        const auto metrics = node->consensus()->metrics();
        const auto now     = std::chrono::steady_clock::now();
        if (consensus_progress && metrics.certificates == progress_certificates
            && metrics.finalized == progress_finalized && now - progress_attempt < ProgressRetryInterval)
            return;
        progress_certificates = metrics.certificates;
        progress_finalized    = metrics.finalized;
        progress_attempt      = now;
        std::map<std::string, LocalJob> local;
        {
            std::lock_guard lock(mutex);
            if (stopped || !enabled)
                return;
            local = jobs;
        }
        const auto provider = node->account_controller()->system_actor();
        for (std::size_t attempt = 0; attempt < 8; ++attempt) {
            const auto repaired = node->consensus()->repair_local_nonce_gap(provider);
            if (!repaired.has_value() || !repaired.value())
                break;
        }
        const auto work     = node->consensus()->mining_work_state();
        if (!work.has_value())
            return;
        // Requests made under rules this build does not know would be refused: mining waits and says why
        if (const auto rules = node->consensus()->epoch_rules_version(); rules > ExtraChain::Consensus::RulesVersion) {
            if (outdated_rules.exchange(rules) != rules)
                eWarning("[Mining] The network runs consensus rules {} and this application knows {}: mining waits "
                         "for an update of the application",
                         rules,
                         ExtraChain::Consensus::RulesVersion);
            return;
        }
        outdated_rules = 0;
        std::map<std::string, std::pair<std::string, LocalJob>> datasets;
        for (auto& [key, job] : local) {
            if (!job.dataset.has_value())
                continue;
            const auto& state = look(key, job, work.value().network);
            if (state.identity.empty())
                continue;
            job.available    = job.available && state.present;
            const auto found = datasets.find(state.identity);
            if (found == datasets.end() || (!found->second.second.available && job.available)
                || (job.available && job.indexed && !found->second.second.indexed))
                datasets.insert_or_assign(state.identity, std::pair { key, job });
        }
        std::erase_if(seen, [&local](const auto& entry) {
            return !local.contains(entry.first);
        });
        std::vector<std::string> retired;
        for (const auto& [key, job] : local) {
            if (job.available)
                continue;
            if (!job.pending.empty()) {
                const auto receipt = node->consensus()->intent_receipt(job.pending);
                if (!receipt.has_value()
                    || (receipt.value().has_value()
                        && (receipt.value().value().status == IntentStatus::Accepted
                            || receipt.value().value().status == IntentStatus::Certified)))
                    continue;
            }
            bool needed = false;
            if (job.dataset.has_value()) {
                const auto id           = storage_dataset_id(work.value().network, job.dataset.value()).value();
                const auto registration = work.value().registrations.find(id);
                const auto source       = datasets.find(id);
                needed                  = registration != work.value().registrations.end()
                                          && registration->second.providers.contains(provider.id().to_string())
                                          && (source == datasets.end() || !source->second.second.available);
            }
            if (!needed)
                retired.push_back(key);
        }
        std::vector<std::filesystem::path> obsolete_indexes;
        {
            std::lock_guard lock(mutex);
            if (!preparing)
                for (const auto& key : retired) {
                    const auto found = jobs.find(key);
                    if (found != jobs.end() && !found->second.available) {
                        obsolete_indexes.push_back(index_path(found->second));
                        jobs.erase(found);
                        retry_after.erase(key);
                    }
                }
        }
        for (const auto& path : obsolete_indexes) {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
        if (!obsolete_indexes.empty())
            save();
        local.clear();
        for (const auto& [_, entry] : datasets)
            local.insert(entry);
        std::size_t                   submissions = 0;
        std::optional<ConsensusError> admission_blocked;
        const auto  submit            = [&](const std::string& key,
                                            LocalJob&          job,
                                            IntentOperation    operation,
                                            const auto&        value,
                                            std::uint64_t      epoch = 0) {
            if (admission_blocked || submissions >= MaximumSubmissionsPerProgress)
                return;
            const auto accepted =
                node->consensus()->submit_mining_request(operation,
                                                         Utils::to_base64(MessagePack::serialize(value)),
                                                         provider,
                                                         work.value());
            if (!accepted.has_value()) {
                if (accepted.error() == ConsensusError::PoolFull
                    || accepted.error() == ConsensusError::DataUnavailable
                    || accepted.error() == ConsensusError::NotReady)
                    admission_blocked = accepted.error();
                return;
            }
            job.pending        = accepted.value();
            job.provider       = provider.id();
            job.operation      = operation;
            job.epoch          = epoch;
            last_submitted_job = key;
            {
                std::lock_guard lock(mutex);
                const auto      found = jobs.find(key);
                if (found != jobs.end() && found->second.hash == job.hash) {
                    // A removal or index rebuild can complete while consensus accepts the request.
                    found->second.pending   = job.pending;
                    found->second.provider  = job.provider;
                    found->second.operation = job.operation;
                    found->second.epoch     = job.epoch;
                }
            }
            ++submissions;
        };
        auto cursor = local.upper_bound(last_submitted_job);
        for (std::size_t visited = 0; visited < local.size(); ++visited) {
            if (admission_blocked)
                break;
            if (cursor == local.end())
                cursor = local.begin();
            auto& [key, job] = *cursor++;
            if (!job.dataset.has_value())
                continue;
            const std::string identity = look(key, job, work.value().network).identity;
            if (identity.empty())
                continue;
            const auto registration = work.value().registrations.find(identity);
            const bool registered   = registration != work.value().registrations.end()
                                      && registration->second.providers.contains(provider.id().to_string());
            if (!job.pending.empty()) {
                const auto receipt   = node->consensus()->intent_receipt(job.pending);
                bool       reflected = job.operation == IntentOperation::StorageRegister && registered;
                if (job.operation == IntentOperation::StorageUnregister)
                    reflected = !registered;
                if (job.operation == IntentOperation::StorageProof) {
                    const auto epoch = work.value().epochs.find(job.epoch);
                    if (epoch == work.value().epochs.end())
                        reflected = true;
                    else {
                        const auto dataset = epoch->second.datasets.find(identity);
                        reflected          = dataset != epoch->second.datasets.end()
                                             && dataset->second.accepted.contains(job.provider.to_string());
                    }
                }
                const bool stands = receipt.has_value() && receipt.value().has_value()
                                    && mining_request_stands(receipt.value().value().status);
                const bool settled = stands && receipt.value().value().status == IntentStatus::Finalized;
                if (!reflected && stands && !settled)
                    continue;
                {
                    // Kept, the request was looked up again on each pass for good
                    std::lock_guard lock(mutex);
                    const auto      found = jobs.find(key);
                    if (found != jobs.end() && found->second.pending == job.pending)
                        found->second.pending.clear();
                }
                job.pending.clear();
                // Final after this pass read the state: the next one sees what came of it
                if (!reflected && settled)
                    continue;
            }
            if (!job.available) {
                if (registered)
                    submit(key, job, IntentOperation::StorageUnregister, identity);
                continue;
            }
            if (job.indexed && !registered)
                submit(key, job, IntentOperation::StorageRegister, job.dataset.value());
            if (submissions >= MaximumSubmissionsPerProgress)
                break;
        }
        prove(work.value(), provider, datasets, admission_blocked);
        if (submissions != 0)
            unsaved = true;
    }

    // One proof per open epoch covers every dataset this provider holds in it, read from their indexes.
    // Writes why the proof of an open window is not sent, one time for each reason.
    void note_unproven(std::uint64_t epoch, const std::string& reason) {
        auto& last = proof_notes[epoch];
        if (last == reason)
            return;
        last = reason;
        eInfo("[Mining] Epoch {} proof is not sent: {}", epoch, reason);
    }

    // An epoch with a held dataset this node no longer has goes unproven.
    void prove(const MiningState&                                             work,
               const Actor<KeyPrivate>&                                       provider,
               const std::map<std::string, std::pair<std::string, LocalJob>>& datasets,
               std::optional<ConsensusError>                                  admission_blocked) {
        std::erase_if(proofs_pending, [&](const auto& item) {
            return !work.epochs.contains(item.first);
        });
        std::erase_if(proof_notes, [&](const auto& item) {
            return !work.epochs.contains(item.first);
        });
        const auto actor = provider.id().to_string();
        for (const auto& [epoch_id, epoch] : work.epochs) {
            if (!epoch.challenge.has_value() || !mining_window_accepts(epoch, work.section))
                continue;
            if (admission_blocked.has_value()) {
                note_unproven(epoch_id,
                              fmt::format("a request was not admitted ({})",
                                          std::to_underlying(admission_blocked.value())));
                continue;
            }
            const auto held = mining_provider_datasets(epoch, provider.id());
            if (held.empty()) {
                continue;
            }
            if (std::ranges::any_of(epoch.datasets, [&](const auto& item) {
                    return item.second.accepted.contains(actor);
                })) {
                // A phone with a third of the datasets of its account showed mining while a console of it proved
                elsewhere_at = proofs_pending.contains(epoch_id)
                                   ? 0
                                   : std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count();
                continue;
            }
            const auto pending = proofs_pending.find(epoch_id);
            if (pending != proofs_pending.end()) {
                const auto receipt = node->consensus()->intent_receipt(pending->second);
                if (receipt.has_value() && receipt.value().has_value()
                    && mining_request_stands(receipt.value().value().status))
                    continue;
            }
            std::vector<std::filesystem::path> indexes;
            std::vector<MerkleValueReader>     readers;
            std::vector<std::string>           keys;
            for (const auto& dataset : held) {
                const auto identity = storage_dataset_id(work.network, dataset);
                const auto local    = identity.has_value() ? datasets.find(identity.value()) : datasets.end();
                if (local == datasets.end() || !local->second.second.available || !local->second.second.indexed) {
                    note_unproven(epoch_id,
                                  fmt::format("dataset {} is {}",
                                              identity.value_or("?").substr(0, 12),
                                              local == datasets.end()           ? "not local"
                                              : !local->second.second.available ? "not available"
                                                                                : "not indexed"));
                    break;
                }
                const auto& job  = local->second.second;
                const auto  path = Dfs::Path::file_path(job.owner, job.file_id);
                if (!path.has_value())
                    break;
                indexes.push_back(index_path(job));
                readers.push_back(file_reader(path.value().native(), job.bytes));
                keys.push_back(local->second.first);
            }
            if (indexes.size() != held.size())
                continue;
            const auto proof = make_provider_proof_from_indexes(
                indexes,
                work.network,
                provider.id(),
                held,
                epoch.challenge.value(),
                [&](std::size_t dataset, std::uint64_t chunk) {
                    return readers[dataset](chunk);
                });
            if (!proof.has_value()) {
                note_unproven(epoch_id, fmt::format("the proof failed ({})", std::to_underlying(proof.error())));
                // A file or an index changed under us: rebuild those indexes before the next epoch.
                {
                    std::lock_guard lock(mutex);
                    for (const auto& key : keys) {
                        const auto found = jobs.find(key);
                        if (found != jobs.end()) {
                            found->second.indexed = false;
                            retry_after.erase(key);
                        }
                    }
                }
                prepare_next();
                continue;
            }
            const auto accepted = node->consensus()->submit_mining_request(
                IntentOperation::StorageProof,
                Utils::to_base64(MessagePack::serialize(MiningProofSubmission { epoch_id, proof.value() })),
                provider,
                work);
            if (accepted.has_value())
                proofs_pending.insert_or_assign(epoch_id, accepted.value());
            else
                note_unproven(epoch_id,
                              fmt::format("the request was refused ({})", std::to_underlying(accepted.error())));
        }
    }
};

DataMiningManager::DataMiningManager(ExtraChain::Core::ExtraChainNode* node)
    : work_(std::make_shared<Work>(node)) {
    work_->enabled = node->runtime_profile() == RuntimeProfile::FullNode || node->dag()->mode() == DagMode::Full;
    work_->restore();
    const std::weak_ptr<Work> weak    = work_;
    const auto                offered = [weak](const ActorId& owner, const Dfs::DirRow& row) {
        if (const auto work = weak.lock())
            work->offer(owner, row);
    };
    work_->connections.emplace_back(node->dfs()->stored_event().subscribe(offered));
    work_->connections.emplace_back(node->dfs()->downloaded_event().subscribe(offered));
    work_->connections.emplace_back(node->dfs()->updated_event().subscribe(offered));
    const auto removed = [weak](const ActorId& owner, const std::string& file_id) {
        if (const auto work = weak.lock())
            work->missing(owner, file_id);
    };
    work_->connections.emplace_back(node->dfs()->removed_event().subscribe(removed));
    work_->connections.emplace_back(node->dfs()->local_removed_event().subscribe(removed));
}

DataMiningManager::~DataMiningManager() {
    prepare_shutdown();
}
void DataMiningManager::request_reward() {
    const auto work = work_;
    work->node->post_storage([work] {
        work->discover();
        work->advance();
    });
}
void DataMiningManager::consensus_progress() {
    // Consensus calls this with its lock held, on the way to a vote. A pass looks at every stored file: with 900
    // of them it took a third of the time of the node, and its votes came after the others had closed the view
    work_->post_pass(true);
}
void DataMiningManager::set_enabled(bool enabled) {
    {
        std::lock_guard lock(work_->mutex);
        work_->enabled = enabled;
        if (!enabled) {
            work_->elsewhere_at = 0;
        }
        if (enabled) {
            work_->retry_after.clear();
            work_->last_discovery = { };
        }
    }
    if (enabled)
        request_reward();
}
std::uint32_t DataMiningManager::outdated_rules() const {
    return work_->outdated_rules.load();
}

bool DataMiningManager::proven_elsewhere() const {
    const auto at = work_->elsewhere_at.load();
    const auto now =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    return at != 0 && now - at < 120'000;
}

void DataMiningManager::prepare_shutdown() {
    if (work_->unsaved.exchange(false))
        work_->save();
    std::lock_guard lock(work_->mutex);
    work_->stopped = true;
    work_->connections.clear();
}
bool DataMiningManager::network_request_coin_reward(const Dfs::Reward::RequestReward&, const Responder&) {
    return false;
}
