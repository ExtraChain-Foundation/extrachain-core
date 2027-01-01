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

#include "chain/dag.h"
#include "chain/dag_recovery.h"
#include "consensus/base_state.h"
#include "consensus/consensus_service.h"
#include "consensus/consensus_protocol.h"
#include "consensus/mining_transaction.h"
#include "contracts/contract_manager.h"
#include "contracts/contract_order.h"
#include "contracts/contract_transaction.h"

#include <boost/asio/post.hpp>
#include <charconv>
#include <chrono>
#include <cctype>
#include <future>
#include <limits>

#include "dfs/dfs_service.h"
#include "core/extrachain_node.h"
#include "managers/luminance_manager.h"
#include "network/message_body.h"
#include "network/network_service.h"
#include "managers/token_manager.h"
#include "utils/file_io.h"
#include "utils/legacy_compression.h"

static constexpr int  SYNC_SECTIONS_BATCH             = 2100;
static constexpr int  SYNC_SECTIONS_MAX_REQ           = 2500;
static constexpr auto SYNC_LAST_INFO_COLLECTION_DELAY = std::chrono::milliseconds(250);

// Pack files are shipped in fixed-size chunks so neither side holds a whole pack
// in memory and large packs stay well under the socket buffer limit.
static constexpr std::size_t   PACK_SYNC_CHUNK                  = 256 * 1024;
static constexpr std::size_t   FILE_SYNC_MAX_COMPRESSED_BYTES   = 64 * 1024 * 1024;
static constexpr std::uint32_t FILE_SYNC_MAX_UNCOMPRESSED_BYTES = 256 * 1024 * 1024;
// A file section response is sized for FILE_SYNC_TARGET_BYTES, and one that would pass the
// requester's limit is never built (the margin covers the message envelope).
static constexpr std::size_t FILE_SYNC_TARGET_BYTES      = 32 * 1024 * 1024;
static constexpr std::size_t FILE_SYNC_RESPONSE_MARGIN   = 1024 * 1024;
static constexpr int         FILE_SYNC_MINIMUM_BATCH     = 20;
static constexpr std::size_t OVERSIZED_FILE_RANGES_LIMIT = 64;
static constexpr auto        OVERSIZED_FILE_RANGE_TTL    = std::chrono::minutes(10);
static constexpr std::uint64_t PACK_SYNC_MAX_ID =
    (std::numeric_limits<std::uint64_t>::max() - (Pack::SECTIONS_PER_PACK - 1)) / Pack::SECTIONS_PER_PACK;
// The hot section database and pack registry recover exact bounds after a
// crash. The range file is a compact startup hint, so do not replace it for
// every accepted section.
// Finality usually follows the highest certificate by a few heights, and forks need some more. A
// removed state is built again from its ancestors.
static constexpr std::size_t CONTRACT_OVERLAYS_LIMIT = 8;
// The leader stops to run new contract requests after this time and proposes the batch.
// The first view timeout of the activation documents is 2 s for the leader and the validators.
static constexpr auto CONTRACT_BUILD_TIME = std::chrono::milliseconds(500);

// The old network sealed this control off its interval, and all later history, on the main network and the test
// one, goes on from the sealed value. Whoever computes the interval from the same sections gets `computed`
struct LegacyControl {
    std::uint64_t    section;
    std::string_view computed;
    std::string_view sealed;
};
static constexpr LegacyControl LEGACY_CONTROLS[] = {
    { 95280,
      "77003a2d1dd652458f51afb0a6292db190aa685a9805b7ba419fcd7f5b9eaea7",
      "2e5edd43fbf4d07cfeee8ca80b49d441801aaaffcfc211c3d1c7b39fc828c559" },
};

// The control the network holds for an interval computed as `computed`
static std::string network_control(const SectionId &section, const std::string &computed) {
    for (const auto &legacy : LEGACY_CONTROLS) {
        if (computed == legacy.computed && section == SectionId(legacy.section)) {
            return std::string(legacy.sealed);
        }
    }
    return computed;
}

static bool is_contract_intent(const Transaction &transaction) {
    return transaction.consensus_intent().has_value()
           && (is_contract_transaction(transaction.type())
               || transaction.type() == TransactionType::ContractRejected);
}

// The leader ran the calls of a batch before the batch had a header. The parent and the
// manifest bind the same calls on the same state.
static std::string built_batch_key(const std::string                                 &parent_hash,
                                   const ExtraChain::Consensus::SectionBatchManifest &manifest) {
    return "built:" + parent_hash + ":" + ExtraChain::Consensus::hash_batch_manifest(manifest);
}

static bool changes_contracts(const Transaction &transaction) {
    return transaction.consensus_intent().has_value() && is_contract_transaction(transaction.type());
}

// The last revision and state hash that the contract intents give to each contract.
static std::map<std::string, std::pair<std::uint64_t, std::string>> contract_results(
    const std::vector<const Transaction *> &transactions) {
    std::map<std::string, std::pair<std::uint64_t, std::string>> result;
    for (const auto *transaction : transactions) {
        if (!changes_contracts(*transaction))
            continue;
        const auto metadata = Json::deserialize<ContractTransactionData>(transaction->meta().value_or(""));
        if (!metadata.has_value())
            continue;
        result[transaction->receiver().to_string()] = { metadata->revision, metadata->state_hash };
        for (const auto &transition : metadata->transitions)
            result[transition.contract_id] = { transition.revision, transition.state_hash };
    }
    return result;
}

std::optional<ExtraChain::Contracts::ContractOverlay> Dag::contract_overlay_of(const std::string &header_hash) {
    std::lock_guard lock(contract_overlays_mutex_);
    const auto      found = std::ranges::find(contract_overlays_, header_hash, [](const auto &entry) {
        return entry.first;
    });
    return found == contract_overlays_.end() ? std::nullopt : std::optional(found->second);
}

void Dag::drop_contract_overlay(const std::string &header_hash) {
    std::lock_guard lock(contract_overlays_mutex_);
    std::erase_if(contract_overlays_, [&](const auto &entry) {
        return entry.first == header_hash;
    });
}

void Dag::keep_contract_overlay(const std::string &header_hash, ExtraChain::Contracts::ContractOverlay overlay) {
    drop_contract_overlay(header_hash);
    std::lock_guard lock(contract_overlays_mutex_);
    if (contract_overlays_.size() >= CONTRACT_OVERLAYS_LIMIT)
        contract_overlays_.pop_front();
    contract_overlays_.emplace_back(header_hash, std::move(overlay));
}

std::expected<ExtraChain::Contracts::ContractOverlay, ExtraChain::Consensus::ConsensusError> Dag::
    contract_overlay_after(const std::string &parent_hash, const std::vector<const Transaction *> &ancestors) {
    using ExtraChain::Consensus::ConsensusError;
    const auto results = contract_results(ancestors);
    if (results.empty())
        return ExtraChain::Contracts::ContractOverlay {};
    // The header hash of the parent binds its batch and all its ancestors. The applied
    // contracts leave the overlay, so it does not grow.
    if (auto kept = contract_overlay_of(parent_hash); kept.has_value()) {
        std::set<std::string> unapplied;
        for (const auto &[contract_id, _] : results)
            unapplied.insert(contract_id);
        kept->retain(unapplied);
        if (kept->records().size() == unapplied.size())
            return std::move(kept.value());
    }
    ExtraChain::Contracts::ContractOverlay   overlay;
    ExtraChain::Contracts::ContractExecution execution { .overlay = &overlay };
    for (const auto *transaction : ancestors) {
        if (!changes_contracts(*transaction))
            continue;
        const auto result = node->validate_contract_transaction(*transaction, false, &execution);
        if (result != TransactionProveError::NoError) {
            eWarning("[Dag] Contract call {} of a certified ancestor cannot run: {}", transaction->hash(), result);
            return std::unexpected(result == TransactionProveError::ContractDependencyMissing
                                       ? ConsensusError::DataUnavailable
                                       : ConsensusError::InvalidParent);
        }
    }
    return overlay;
}

namespace {
    // The sections of the pack that holds the base are not all here: they stay loose
    Pack::PackId first_pack_after(std::uint64_t section) {
        return section / Pack::SECTIONS_PER_PACK + 1;
    }
} // namespace

Dag::Dag(ExtraChain::Core::ExtraChainNode *node)
    : node(node)
    , transaction_cache_(node)
    , cache_(node, this)
    , recovery_journal_(std::make_unique<DagRecoveryJournal>(ChainConst::DAG_RECOVERY_DATABASE))
    , pack_registry_(std::make_unique<Pack::Registry>(ChainConst::DAG_PACKS_FOLDER)) {
    bool storage_reset = false;
    std::filesystem::create_directories(ChainConst::DAG_HOT_FOLDER);
    std::filesystem::create_directories(ChainConst::DAG_PACKS_FOLDER);
    pack_registry_->rescan();
    {
        auto packs = pack_registry_->known_packs();
        std::ranges::sort(packs);
        Pack::PackId first_missing = 0;
        if (const auto bytes = FileIo::read_all(ChainConst::DAG_BASE_PATH); bytes.has_value()) {
            if (auto stored = MessagePack::deserialize<Base>(bytes.value()); stored.has_value())
                base_ = std::make_shared<const Base>(std::move(stored.value()));
            else
                eCritical("[Dag] The file with the state where this chain begins cannot be read");
        }
        if (base_ != nullptr)
            first_missing = first_pack_after(base_->section);
        for (const auto pack : packs) {
            if (pack < first_missing)
                continue;
            if (pack != first_missing)
                break;
            ++first_missing;
        }
        next_pack_index_ = first_missing;
    }

#ifdef IS_APP_CLIENT
    clear_dag_folder();
#endif

    std::filesystem::create_directories(ChainConst::DAG_HOT_FOLDER);
    std::filesystem::create_directories(ChainConst::DAG_PACKS_FOLDER);
    hot_section_store_ =
        std::make_unique<HotSectionStore>(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "HotSections.db");
    if (base_ != nullptr && base_->prune_from != 0) {
        std::lock_guard pack_lock(pack_mutex_);
        const auto      pruned = prune_committed_history_locked(*base_);
        if (!pruned.has_value())
            eWarning("[Dag] Pruning could not resume: {}", pruned.error());
    }
    // A node that stopped with such copies over its packs comes back without them
    for (const auto pack : pack_registry_->known_packs()) {
        drop_hot_copies_under_pack(pack);
    }

    auto settings = Utils::read_settings();
    if (settings.dag_audit_cursor.has_value()) {
        const auto cursor = BigNumber::create(settings.dag_audit_cursor.value());
        if (cursor.has_value() && cursor.value() >= SectionId(0)) {
            historical_control_cursor_    = cursor.value();
            historical_recent_audit_done_ = true;
        }
    }
    if (node->runtime_profile() != RuntimeProfile::FullNode) {
        // A client that was mining when it closed comes back with the chain it has, not as a light one
        mode_ = settings.mining.value_or(false) ? DagMode::Full : DagMode::Light;
        if (settings.dag_mode != mode_) {
            settings.dag_mode = mode_;
            Utils::write_settings(settings);
        }
    } else if (settings.dag_mode.has_value()) {
        mode_ = *settings.dag_mode;
    } else {
        set_mode(DagMode::Full);
    }

    // Light nodes only index local actors. This replaces the larger legacy
    // transaction-history database without indexing the complete chain.
    if (mode_ == DagMode::Light) {
        chain_index_enabled_ = true;
    } else if (settings.chain_index_mode.has_value()) {
        chain_index_enabled_ = (*settings.chain_index_mode == ChainIndexMode::Enabled);
    } else {
        chain_index_enabled_ = true;
    }
    if (chain_index_enabled_) {
        chain_index_ = std::make_unique<ChainIndex>(node);
        eLog("[Dag] ChainIndex enabled");
    } else {
        eLog("[Dag] ChainIndex disabled");
    }

    // Control index is always available — control lookups are on the sync hot
    // path regardless of ChainIndex mode.
    control_index_ = std::make_unique<ControlIndex>(node);

    const auto range_data = FileIo::read_all(ChainConst::DAG_RANGE_PATH);
    if (range_data.has_value()) {
        auto section_range = Json::deserialize<SectionRange>(range_data.value());
        if (section_range.has_value()) {
            persisted_range_       = *section_range;
            auto first_id_result   = SectionId::create(section_range->first);
            auto current_id_result = SectionId::create(section_range->last);

            if (!first_id_result.has_value() || !current_id_result.has_value()) {
                return;
            }

            if (mode_ == DagMode::Full && first_id_result != SectionId("0")) {
                set_current_section(current_id_result.value());

                first_saved_section_ = first_id_result.value();
                clear_dag();
                cache_.reset_db();
                cache_.init_db();
            } else {
                set_current_section(current_id_result.value());
                first_saved_section_ = first_id_result.value();
            }
        }
    } else if (pack_registry_->known_packs().empty() && !hot_section_store_->bounds().has_value()) {
        clear_dag();
        storage_reset = true;
    }
    // A first sync writes the range file only once the packs are in: one stopped halfway has packs and no file,
    // and clearing them sent a phone killed at pack 22 back to pack 0. The stores rebuild the range below

    // The section stores are authoritative. Repair a stale or missing range
    // file after a stop between the section commit and the range-file update.
    if (const auto committed = hot_section_store_->committed_range(); committed.has_value()) {
        if (first_saved_section_ == SectionId(-1) || committed->first < first_saved_section_)
            first_saved_section_ = committed->first;
        if (committed->second > current_section_.load())
            current_section_ = committed->second;
    }
    if (const auto bounds = hot_section_store_->bounds(); bounds.has_value()) {
        if (first_saved_section_ == SectionId(-1) || bounds->first < first_saved_section_)
            first_saved_section_ = bounds->first;
        if (bounds->second > current_section_.load())
            current_section_ = bounds->second;
    }
    if (const auto coverage = pack_registry_->coverage(); coverage.has_value()) {
        if (first_saved_section_ == SectionId(-1) || coverage->first < first_saved_section_)
            first_saved_section_ = coverage->first;
        if (coverage->last > current_section_.load())
            current_section_ = coverage->last;
    }
    if (!persisted_range_.has_value()) {
        std::error_code error;
        for (const auto &entry : std::filesystem::directory_iterator(ChainConst::DAG_HOT_FOLDER, error)) {
            if (error || !entry.is_regular_file())
                continue;
            const auto section = SectionId::create(entry.path().filename().string());
            if (!section.has_value() || *section < SectionId(0))
                continue;
            if (first_saved_section_ == SectionId(-1) || *section < first_saved_section_)
                first_saved_section_ = *section;
            if (*section > current_section_.load())
                current_section_ = *section;
        }
    }
    transaction_cache_.make_files();
    if (!cache_.init_db()) {
        eCritical("[Dag] Failed to initialize derived cache state");
    }
    std::error_code replay_error;
    pack_history_dirty_ = std::filesystem::exists(ChainConst::PACK_REPLAY_REQUIRED, replay_error);
    if (pack_history_dirty_) {
        // "<extends|rewrites> <lowest changed section>": packs that only added sections past the local tip left
        // every summed balance as it was. An older binary left the marker empty
        const auto marker     = FileIo::read_all(ChainConst::PACK_REPLAY_REQUIRED).value_or(std::string { });
        const auto space      = marker.find(' ');
        pack_history_extends_ = marker.substr(0, space) == PackHistoryExtends;
        pack_history_from_    = SectionId(0);
        if (space != std::string::npos) {
            if (const auto from = SectionId::create(marker.substr(space + 1), NumeralBase::Dec);
                from.has_value() && *from > SectionId(0))
                pack_history_from_ = *from;
        }
        // The stop came before the sync removed the rows of the old history: only rows from its first change
        control_index_->clear_from(pack_history_from_);
        if (!history_sync_needs_replay()) {
            clear_pack_history_dirty();
        } else if (cache_.reset_db()) {
            clear_pack_history_dirty();
        }
    }
    update_range(true);
    eLog("[Dag] Loaded: {}, first: {}, last cached: {}",
         current_section_.load(),
         first_saved_section_,
         cache_.section());

    bool startup_incident_recorded = true;
    if (mode_ == DagMode::Full && recovery_journal_->available()) {
        if (const auto invalid = invalid_recent_storage(); invalid.has_value()) {
            eCritical("[Dag] Local section storage failed startup verification at section {}", invalid.value());
            startup_incident_recorded = recovery_journal_
                                            ->record(invalid.value(),
                                                     invalid.value(),
                                                     "local-section-integrity",
                                                     "dag-startup")
                                            .has_value();
        }
    }

    const auto incidents = recovery_journal_->pending();
    if (!recovery_journal_->available() || !startup_incident_recorded) {
        set_state_projection(StateProjectionStatus::Failed, SectionId(-1), "recovery-journal-unavailable");
    } else if (!incidents.empty()) {
        auto verified_section = cache_.section();
        for (const auto &incident : incidents) {
            if (verified_section >= incident.first_section) {
                verified_section =
                    incident.first_section == SectionId(0) ? SectionId(-1) : incident.first_section - 1;
            }
        }
        const auto failed = std::ranges::find_if(incidents, [](const auto &incident) {
            return incident.stage == DagRecoveryStage::Failed;
        });
        set_state_projection(failed == incidents.end() ? StateProjectionStatus::RepairPending
                                                       : StateProjectionStatus::Failed,
                             verified_section,
                             failed == incidents.end() ? incidents.front().reason : failed->reason);
    } else {
        set_state_projection(mode_ == DagMode::Light ? StateProjectionStatus::RepairPending
                                                     : StateProjectionStatus::Ready,
                             cache_.section(),
                             mode_ == DagMode::Light ? "light-finality-proof-required" : "");
    }

    timestamp_bigger_sync_start_ = 0;

    auto section = this->read_section(SectionId(0));
    if (section.has_value() && section->transactions.size() == 1) {
        const auto &genesis = *section->transactions.begin();
        const auto  root    = node->network_id();
        const auto  signer  = node->actor_index()->read_actor_old(genesis.sender());
        if ((!root.is_zero() && root != genesis.sender()) || genesis.type() != TransactionType::Genesis
            || genesis.section() != SectionId(0) || genesis.amount() != 0 || genesis.receiver() != genesis.sender()
            || (genesis.hash() != genesis.calculate_hash() && genesis.hash() != genesis.calculate_hash_hex())
            || signer.empty() || !genesis.verify(signer)) {
            set_state_projection(StateProjectionStatus::Failed, SectionId(-1), "invalid-local-genesis");
            eCritical("[Dag] Local genesis does not match the configured network or its signature");
        } else {
            node->actor_index()->set_network_id(genesis.sender());
        }
    }

    if (mode_ == DagMode::Light && cache_.section() == SectionId(-1) && !storage_reset) {
        clear_dag();
        cache_.reset_db();
        cache_.init_db();
    }

    eLog("[Dag] Started. Mode: {}", mode_);

    // Full pack ranges left unpacked by an earlier run (sync killed mid-flight, or
    // earlier versions that did not pack out-of-order completions) are swept by
    // start(), on the storage pool: packing here ran on the starting thread.

    if (node->runtime_profile() == RuntimeProfile::FullNode) {
        admission_state_ = create_admission_state(this);
    }

    // Automatically start so existing callers get the previous default lifecycle.
    // Callers that want explicit control can stop()/start() around migration etc.
    start();
}

Dag::~Dag() {
    stop();
    admission_state_.reset();
    cache_.dag = nullptr;
}

Dag::StatusEvent &Dag::status_event() noexcept {
    return status_event_;
}
Dag::SyncStartEvent &Dag::sync_start_event() noexcept {
    return sync_start_event_;
}
Dag::SectionEvent &Dag::sync_progress_event() noexcept {
    return sync_progress_event_;
}
ExtraChain::Core::Event<> &Dag::sync_finish_event() noexcept {
    return sync_finish_event_;
}
Dag::TimerEvent &Dag::timer_start_event() noexcept {
    return timer_start_event_;
}
ExtraChain::Core::Event<> &Dag::timer_stop_event() noexcept {
    return timer_stop_event_;
}
Dag::TransactionEvent &Dag::transaction_sent_event() noexcept {
    return transaction_sent_event_;
}
Dag::TransactionEvent &Dag::transaction_approved_event() noexcept {
    return transaction_approved_event_;
}
Dag::TransactionEvent &Dag::transaction_rejected_event() noexcept {
    return transaction_rejected_event_;
}
ExtraChain::Core::Event<> &Dag::control_started_event() noexcept {
    return control_started_event_;
}
ExtraChain::Core::Event<> &Dag::control_ended_event() noexcept {
    return control_ended_event_;
}
Dag::SectionEvent &Dag::control_progress_event() noexcept {
    return control_progress_event_;
}

Dag::SectionEvent &Dag::control_committed_event() noexcept {
    return control_committed_event_;
}
ExtraChain::Core::Event<> &Dag::control_search_started_event() noexcept {
    return control_search_started_event_;
}
ExtraChain::Core::Event<> &Dag::control_search_ended_event() noexcept {
    return control_search_ended_event_;
}

void Dag::start() {
    // Idempotent: once started, later calls are no-ops so callers don't need
    // to track state themselves.
    if (started_.exchange(true)) {
        return;
    }
    if (index_rebuild_stop_.stop_requested())
        index_rebuild_stop_ = std::stop_source { };
    bool replay_pack_history;
    {
        std::lock_guard lock(pack_sync_mutex_);
        replay_pack_history = pack_history_dirty_;
    }
    if (mode_ == DagMode::Full && node->dag() == this && chain_index_
        && (replay_pack_history || !chain_index_->derived_index_ready()))
        schedule_index_rebuild();
    accepting_messages_.store(true);
    set_admission_accepting(true);

#ifndef IS_APP_CLIENT
    this->set_status(DagStatus::Ready);
#endif
    // A node restarted after a pack range filled up used to seal 10,000 sections here,
    // synchronously, before it could log or connect (half a minute with mining proofs on
    // the Ubuntu stand, and growing with section size). Once started, this goes to the
    // storage pool like every later pack.
    try_pack_hot();

#ifndef IS_APP_CLIENT
    // Heartbeat that does not depend on the Qt event loop.
    //
    // start_check() otherwise runs only when a peer connects or when the actor
    // first-sync ends. Both are startup events, so a node that falls behind after the
    // mesh has formed never asks again — and asking is the only way it learns, because
    // `last_info_` is filled by answers to a request this node sends.
    //
    // The obvious home for this is the node's 10s status timer, and it is hooked there
    // too. It is not enough: measured on a six-node stand, that timer stopped firing
    // after ~30 seconds on four of six nodes while every other part of the process kept
    // running — network, console and DAG threads all alive and logging. Those four then
    // sat at section 1 while the other two reached 177, and four minutes later their
    // socket queues filled with transactions stamped for a section the network had long
    // passed. An independent thread cannot be silenced the same way.
    {
        std::lock_guard lock(watchdog_wait_mutex_);
        watchdog_stop_requested_ = false;
    }
    watchdog_ = std::thread([this]() {
        std::unique_lock lock(watchdog_wait_mutex_);
        while (!watchdog_wake_.wait_for(lock, std::chrono::seconds(15), [this] {
            return watchdog_stop_requested_;
        })) {
            if (!started_.load()) {
                return;
            }
            schedule_watchdog_tick();
        }
    });
#endif

    eLog("[Dag] start: mode {}, current {}", mode_, current_section_.load());
}

void Dag::stop() {
    index_rebuild_stop_.request_stop();
    // First close the door on incoming work, then tear down the pieces that
    // would otherwise race against a late callback.
    bool was_started = started_.exchange(false);
    accepting_messages_.store(false);
    set_admission_accepting(false);
    file_sync_budget_.stop();
    section_serving_budget_.stop();

    // Before anything else it might touch: the watchdog calls start_check().
    if (watchdog_.joinable()) {
        {
            std::lock_guard lock(watchdog_wait_mutex_);
            watchdog_stop_requested_ = true;
        }
        watchdog_wake_.notify_one();
        watchdog_.join();
    }
    watchdog_tick_pending_.store(false);
    sync_check_pending_.store(false);

    if (!was_started) {
        return;
    }

    flush_admission();

    pack_hot_generation_.fetch_add(1);
    {
        std::unique_lock completion_lock(pack_hot_completion_->mutex);
        pack_hot_completion_->finished.wait(completion_lock, [state = pack_hot_completion_]() {
            return !state->running.load();
        });
    }

    if (chain_index_enabled_ && chain_index_)
        chain_index_->flush();

    update_range(true);

    timer_stop_event_.publish();

    eLog("[Dag] stop");
}

void Dag::schedule_watchdog_tick() {
    if (watchdog_tick_pending_.exchange(true)) {
        return;
    }
    boost::asio::post(node->serial_executor(), [node = node] {
        node->dagWatchdogTick();
    });
}

void Dag::watchdog_tick() {
    watchdog_tick_pending_.store(false);
    if (waiting_for_start()) {
        return;
    }
    if (!started_.load()) {
        return;
    }

    eLog("[Dag] Watchdog: info timer active={}", node->info_timer_active());

    if (mode_ == DagMode::Light) {
        // A snapshot carries every balance of the network: after the first one only when the next is due, not
        // every tick (three of them each 15 s, some 70 MB an hour)
        const auto consensus = node->consensus();
        if (consensus == nullptr || !consensus->verified_light_section().has_value()
            || consensus->light_refresh_due()) {
            start_check();
        }
        return;
    }
    resume_state_recovery();
    if (status_ == DagStatus::Ready) {
        stalled_sync_rounds_ = 0;
        if (current_section_.load() != last_watchdog_section_) {
            last_watchdog_section_ = current_section_.load();
            return;
        }
        schedule_progressive_audit();
        start_check();
        return;
    }
    if (status_ != DagStatus::Sync && status_ != DagStatus::Maybe && status_ != DagStatus::Timered) {
        stalled_sync_rounds_ = 0;
        return;
    }
    if (current_section_.load() != last_watchdog_section_) {
        last_watchdog_section_ = current_section_.load();
        stalled_sync_rounds_   = 0;
        return;
    }
    // Packs move the tip only when all of them are in: a first sync that was doing well began again every half
    // minute, and threw away what it had of the pack
    if (Utils::current_date_ms() < sync_alive_until_) {
        stalled_sync_rounds_ = 0;
        return;
    }
    if (++stalled_sync_rounds_ < 2) {
        return;
    }

    eWarning("[Dag] Sync stalled at section {} for {} rounds — restarting the sync attempt",
             current_section_.load().to_string(),
             stalled_sync_rounds_);
    stalled_sync_rounds_ = 0;
    timer_tick();
}

void Dag::schedule_sync_check() {
    if (sync_check_pending_.exchange(true)) {
        return;
    }
    boost::asio::post(node->serial_executor(), [node = node] {
        node->dagSyncCheck();
    });
}

void Dag::sync_check() {
    sync_check_pending_.store(false);
    if (started_.load() && (mode_ == DagMode::Light || status_ == DagStatus::Ready)) {
        start_check();
    }
}

void Dag::clear_pending_sync_responses() {
    std::lock_guard lock(sync_response_request_mutex_);
    pending_sync_responses_.clear();
}

bool Dag::track_pending_sync_response(const Responder    &responder,
                                      const SectionId    &from,
                                      const SectionId    &to,
                                      bool                file_response,
                                      bool                repair_response,
                                      SyncRequestPriority priority) {
    static constexpr std::size_t   MAX_PENDING_SYNC_RESPONSES = 8;
    static constexpr std::size_t   MAX_PENDING_FILE_RESPONSES = 3;
    static constexpr std::uint64_t PENDING_RESPONSE_TTL_MS    = 30'000;

    const auto      now = Utils::current_date_ms();
    std::lock_guard lock(sync_response_request_mutex_);
    std::erase_if(pending_sync_responses_, [&](const auto &entry) {
        return now - entry.second.created_at_ms >= PENDING_RESPONSE_TTL_MS;
    });

    const auto pending_files   = std::ranges::count_if(pending_sync_responses_, [](const auto &entry) {
        return entry.second.file_response;
    });
    const bool table_full      = pending_sync_responses_.size() >= MAX_PENDING_SYNC_RESPONSES;
    const bool file_slots_full = file_response && pending_files >= MAX_PENDING_FILE_RESPONSES;
    if (table_full || file_slots_full) {
        auto candidate = pending_sync_responses_.end();
        for (auto iterator = pending_sync_responses_.begin(); iterator != pending_sync_responses_.end();
             ++iterator) {
            if (file_slots_full && !iterator->second.file_response) {
                continue;
            }
            if (candidate == pending_sync_responses_.end()
                || iterator->second.priority < candidate->second.priority
                || (iterator->second.priority == candidate->second.priority
                    && iterator->second.created_at_ms < candidate->second.created_at_ms)) {
                candidate = iterator;
            }
        }
        if (candidate == pending_sync_responses_.end() || priority <= candidate->second.priority) {
            return false;
        }
        pending_sync_responses_.erase(candidate);
    }

    pending_sync_responses_.insert_or_assign(responder.message_id(),
                                             PendingSyncResponse { .message_id      = responder.message_id(),
                                                                   .from            = from,
                                                                   .to              = to,
                                                                   .identifiers     = responder.identifiers(),
                                                                   .created_at_ms   = now,
                                                                   .file_response   = file_response,
                                                                   .repair_response = repair_response,
                                                                   .priority        = priority });
    return true;
}

std::optional<std::pair<SectionId, SectionId>> Dag::pending_sync_range(const Responder                &responder,
                                                                       const std::optional<SectionId> &to,
                                                                       bool file_response) const {
    if (responder.identifiers().size() != 1) {
        return std::nullopt;
    }
    std::lock_guard lock(sync_response_request_mutex_);
    const auto      pending = pending_sync_responses_.find(responder.message_id());
    const auto      now     = Utils::current_date_ms();
    if (pending == pending_sync_responses_.end() || pending->second.file_response != file_response
        || (to.has_value() && to.value() != pending->second.to) || now < pending->second.created_at_ms
        || now - pending->second.created_at_ms >= 30'000
        || (!pending->second.identifiers.empty()
            && !pending->second.identifiers.contains(*responder.identifiers().begin()))) {
        return std::nullopt;
    }
    return std::pair { pending->second.from, pending->second.to };
}

void Dag::consume_pending_sync_response(const Responder &responder, bool file_response) {
    std::lock_guard lock(sync_response_request_mutex_);
    const auto      pending = pending_sync_responses_.find(responder.message_id());
    if (pending != pending_sync_responses_.end() && pending->second.file_response == file_response) {
        pending_sync_responses_.erase(pending);
    }
}

bool Dag::pending_sync_is_repair(const Responder &responder) const {
    std::lock_guard lock(sync_response_request_mutex_);
    const auto      pending = pending_sync_responses_.find(responder.message_id());
    return pending != pending_sync_responses_.end() && pending->second.file_response
           && pending->second.repair_response;
}

bool Dag::is_accepting_messages() const {
    return accepting_messages_.load();
}

SectionId Dag::current_section() const {
    return current_section_.load();
}

void Dag::set_current_section(const SectionId &new_current_section) {
    if (current_section_.load() < new_current_section) {
        current_section_ = new_current_section;
    }
}

DagMode Dag::mode() const {
    return mode_;
}

DagStatus Dag::status() const {
    return status_;
}

void Dag::set_mode(DagMode mode) {
    // if (this->mode_ == mode) {
    //     return;
    // }

    this->mode_ = mode;
    if (mode == DagMode::Light) {
        set_state_projection(StateProjectionStatus::RepairPending,
                             cache_.section(),
                             "light-finality-proof-required");
    }

    auto settings     = Utils::read_settings();
    settings.dag_mode = this->mode_;
    Utils::write_settings(settings);
    if (node->network() != nullptr) {
        node->network()->announce_chain_mode();
    }
}

void Dag::force_full_mode() {
    if (mode_ == DagMode::Full) {
        return;
    }

    set_mode(DagMode::Full);
    clear_dag();
    start_sync();
}

void Dag::force_light_mode() {
    if (mode_ == DagMode::Light) {
        return;
    }

    set_mode(DagMode::Light);
    clear_dag();
    start_sync();
}

void Dag::set_status(DagStatus status) {
    this->status_ = status;
    status_event_.publish(status_);

    if (status == DagStatus::Ready) {
        clear_pending_sync_responses();
        timer_stop_event_.publish();
        min_req_count_ = 5;
    }
}

TransactionCache &Dag::transaction_cache() {
    return transaction_cache_;
}

void Dag::close_legacy_admission() noexcept {
    legacy_admission_closed_.store(true, std::memory_order_release);
}

bool Dag::waiting_for_start() const noexcept {
    const auto *consensus = node->consensus();
    return consensus != nullptr && consensus->waiting_for_start();
}

bool Dag::legacy_admission_closed() const noexcept {
    return waiting_for_start() || legacy_admission_closed_.load(std::memory_order_acquire)
           || shadow_transition_sealed_.load(std::memory_order_acquire);
}

bool Dag::should_queue_network_transaction() {
    return !waiting_for_start() && mode_ == DagMode::Full
           && (status_ == DagStatus::Ready || cached_txs_size() < node->runtime_limits().sync_transactions);
}

DagCache &Dag::cache() {
    return cache_;
}

ChainIndex *Dag::chain_index() {
    return chain_index_.get();
}

const ChainIndex *Dag::chain_index() const {
    return chain_index_.get();
}

bool Dag::chain_index_enabled() const {
    return chain_index_enabled_;
}

void Dag::schedule_index_rebuild() {
    node->post_storage([this, index = chain_index_.get(), stop = index_rebuild_stop_.get_token()] {
        // A complete index stays: rebuilding it would start over from genesis
        if (!index->derived_index_ready())
            index->rebuild_from_disk(stop);
        if (index->derived_index_ready())
            transaction_cache_.index_ready();
    });
}

StateProjectionSnapshot Dag::state_projection() const {
    std::lock_guard lock(state_projection_mutex_);
    return state_projection_;
}

bool Dag::state_projection_ready() const {
    return !waiting_for_start()
           && state_projection_status_.load(std::memory_order_acquire) == StateProjectionStatus::Ready;
}

SectionId Dag::first_saved_section() {
    return first_saved_section_;
}

std::shared_ptr<const Dag::Base> Dag::base() const {
    std::lock_guard lock(base_mutex_);
    return base_;
}

SectionId Dag::history_floor() const {
    const auto begins = base();
    return begins != nullptr ? SectionId(begins->section) : SectionId(0);
}

std::expected<void, std::string> Dag::adopt_base_state(const ExtraChain::Consensus::CheckedBaseState &state) {
    WireFormat::Scope canonical(WireFormat::Mode::Canonical);
    const auto       &header  = state.end.finalized_proposal.header;
    auto              genesis = Json::deserialize<Section>(state.genesis);
    if (!genesis.has_value() || genesis.value().transactions.size() != 1)
        return std::unexpected("the first section cannot be read");
    const auto network = genesis.value().transactions.begin()->sender();

    std::map<SectionId, std::string> sections;
    sections.emplace(SectionId(0), state.genesis);
    for (const auto &[section, bytes] : state.last_batch.sections)
        sections.insert_or_assign(SectionId(section), bytes);
    const SectionId last(header.dag_section);
    auto            closing = Json::deserialize<Section>(sections.at(last));
    if (!closing.has_value())
        return std::unexpected("the last section cannot be read");
    closing.value().control = header.section_root;
    sections.insert_or_assign(last, Json::serialize(closing.value()));

    const auto accounts = ExtraChain::Consensus::pack_balances(state.balances, state.nonces);
    if (!accounts.has_value())
        return std::unexpected("the balances have no packed form");
    std::unique_lock<std::recursive_mutex> save_lock(save_mutex_);
    // The marker first: a stop after it leaves a node that knows it has no older sections, and begins again
    Base base { .section = header.dag_section, .control = header.section_root, .accounts = accounts.value() };
    if (!FileIo::write_atomic(ChainConst::DAG_BASE_PATH, MessagePack::serialize(base)).has_value())
        return std::unexpected("the state could not be stored");
    {
        std::lock_guard base_lock(base_mutex_);
        base_ = std::make_shared<const Base>(std::move(base));
    }
    {
        std::unique_lock<std::shared_mutex> section_lock(section_mutex_);
        if (!hot_section_store_ || !hot_section_store_->is_open()
            || !hot_section_store_->commit_batch(sections, std::pair { SectionId(0), last })
            || !hot_section_store_->make_durable())
            return std::unexpected("the sections could not be stored");
    }
    first_saved_section_ = SectionId(0);
    current_section_     = last;
    next_pack_index_     = first_pack_after(header.dag_section);
    history_revision_.fetch_add(1, std::memory_order_release);
    if (control_index_) {
        control_index_->clear();
        control_index_->put(last, header.section_root);
        control_index_ready_.store(true);
    }
    // Nobody sends the control of the first section: it follows from that section alone
    if (const auto first = interval_control(SectionId(0), {}); first.has_value())
        static_cast<void>(write_control(SectionId(0), first.value()));
    save_lock.unlock();
    if (!cache_.reset_db())
        return std::unexpected("the balances could not be stored");
    update_range(true);
    node->actor_index()->set_network_id(network);
    set_state_projection(StateProjectionStatus::Ready, last, "");
    return {};
}

std::expected<std::size_t, std::string> Dag::drop_history_before(Base base, const SectionId &recorded_from) {
    // A final block waits for the save lock, and a validator does not vote meanwhile. std::lock does not hold it
    // while a pack is being sealed, and the removal goes on without it
    std::unique_lock save_lock(save_mutex_, std::defer_lock);
    std::unique_lock pack_lock(pack_mutex_, std::defer_lock);
    std::lock(save_lock, pack_lock);
    const auto kept = this->base();
    if (kept != nullptr && kept->section > base.section)
        return std::size_t { 0 };
    if (kept != nullptr && kept->section == base.section && kept->prune_from != 0) {
        save_lock.unlock();
        return prune_committed_history_locked(*kept);
    }

    const SectionId section(base.section);
    const auto      first   = std::max(SectionId(1), recorded_from).to_int();
    const auto      genesis = read_section(SectionId(0));
    auto            closing = read_section(section);
    const auto      control = read_control(section);
    if (!first.has_value() || recorded_from < SectionId(0) || SectionId(first.value()) >= section
        || mode_ != DagMode::Full || !genesis.has_value() || !closing.has_value() || !control.has_value()
        || control.value().control != base.control
        || (closing.value().control.has_value() && closing.value().control.value() != base.control))
        return std::unexpected("the chain here does not have that state");
    closing.value().control = base.control;
    base.prune_from         = static_cast<std::uint64_t>(first.value());

    WireFormat::Scope canonical(WireFormat::Mode::Canonical);
    {
        std::unique_lock<std::shared_mutex> section_lock(section_mutex_);
        if (!hot_section_store_ || !hot_section_store_->is_open()
            || !hot_section_store_->commit_batch({ { SectionId(0), Json::serialize(genesis.value()) },
                                                    { section, Json::serialize(closing.value()) } },
                                                 std::nullopt)
            || !hot_section_store_->make_durable())
            return std::unexpected("the retained sections could not be stored");
    }
    // A restart can repeat the deletion only after this state and its anchors are durable.
    if (!FileIo::write_atomic(ChainConst::DAG_BASE_PATH, MessagePack::serialize(base)).has_value())
        return std::unexpected("the state could not be stored");
    {
        std::lock_guard base_lock(base_mutex_);
        base_ = std::make_shared<const Base>(base);
    }
    history_revision_.fetch_add(1, std::memory_order_release);
    save_lock.unlock();
    return prune_committed_history_locked(base);
}

std::expected<std::size_t, std::string> Dag::prune_committed_history_locked(const Base &base) {
    const SectionId section(base.section);
    const SectionId prune_from(base.prune_from);
    if (prune_from <= SectionId(0) || prune_from >= section)
        return std::unexpected("the pruning range is invalid");

    next_pack_index_ = std::max(next_pack_index_.load(), first_pack_after(base.section));
    {
        std::unique_lock<std::shared_mutex> section_lock(section_mutex_);
        if (!hot_section_store_ || !hot_section_store_->is_open()
            || !hot_section_store_->contains(SectionId(0)) || !hot_section_store_->contains(section))
            return std::unexpected("the retained sections could not be read");
        // The range can already be empty after a clean stop. Do not checkpoint the current tail in that case.
        const auto remaining = hot_section_store_->has_sections(prune_from, section - 1);
        if (!remaining.has_value()
            || (remaining.value()
                && (!hot_section_store_->erase_range(prune_from, section - 1)
                    || !hot_section_store_->make_durable())))
            return std::unexpected("the old hot sections could not be removed");
    }
    std::size_t dropped = 0;
    for (const auto &span : pack_registry_->spans()) {
        // The next pack begins with a control over the last sections of this one: it is sealed first.
        if (span.first >= prune_from && span.last < section
            && pack_registry_->find_pack_for_section(span.last + SectionId(1)).has_value()
            && pack_registry_->remove(span.id))
            ++dropped;
    }
    history_revision_.fetch_add(1, std::memory_order_release);
    return dropped;
}

SectionId Dag::file_section(const SectionId &section) const {
    return section / Config::DataStorage::SECTION_SIZE;
}

std::string Dag::file_folder(const SectionId &) const {
    // Hot sections live in a flat directory until they're packed.
    return ChainConst::DAG_HOT_FOLDER;
}

std::string Dag::file_path(const SectionId &section) const {
    return fmt::format("{}/{}", ChainConst::DAG_HOT_FOLDER, section.to_string());
}

std::expected<Transaction, TransactionError> Dag::prepare_transaction(const Transaction       &transaction,
                                                                      const Actor<KeyPrivate> &signer,
                                                                      bool                     ignore_zero) {
    if (!state_projection_ready()) {
        return std::unexpected(TransactionError::NotReady);
    }
    auto tx = transaction;
    tx.set_section(current_section_.load() + 1);

    if (tx.section() == 0 && !ignore_zero) {
        return std::unexpected(TransactionError::NoLastSection);
    }

    auto section = this->read_section(tx.section() - 1);
    if (!section.has_value() && transaction.type() != TransactionType::Genesis) {
        return std::unexpected(TransactionError::NoLastSection);
    }

    if (section.has_value()) {
        tx.set_prev_hashs(section->hashs());
    }

    tx.set_timestamp(Utils::current_date_ms());

    auto sign_res = tx.sign(signer);
    if (!sign_res) {
        return std::unexpected(TransactionError::Unknown);
    }

    return tx;
}

std::expected<Transaction, TransactionError> Dag::send_transaction(const Transaction       &transaction,
                                                                   const Actor<KeyPrivate> &signer) {
    // A node that is still syncing does not know the current section, and
    // prepare_transaction stamps `current_section_ + 1` — a number the network passed
    // long ago. Every such transaction is rejected by every peer as TooSectionDiff and
    // is then lost outright: a locally created transaction is not written to our chain
    // when sent, it waits in `sended_transactions_` for an approval that will never
    // come. Measured on a six-node stand: a node stuck at section 1942 while the
    // network reached 5157 emitted 3189 doomed transactions, and its own user saw them
    // simply vanish.
    //
    // Refusing here is not a lost transaction — it is an error the caller can act on,
    // and the only honest answer while our view of the chain is stale.
    if (status_ != DagStatus::Ready) {
        eWarning("[Dag] Refusing to send a transaction while {}: our section {} is stale",
                 status_,
                 current_section_.load().to_string());
        return std::unexpected(TransactionError::NotReady);
    }
    if (mode_ == DagMode::Light || legacy_admission_closed()
        || (node->consensus() != nullptr
            && (node->consensus()->requires_intent_v2() || node->consensus()->activation_pending()))) {
        return std::unexpected(TransactionError::IntentRequired);
    }

    auto tx = this->prepare_transaction(transaction, signer);
    if (!tx.has_value()) {
        return std::unexpected(tx.error());
    }

    //

    eLog("[Dag] Send {}", tx.value());
    const auto request = Responder(nullptr).with_new_message_id();
    this->add_transaction_sended(tx.value(), request);
    node->network()->send_message(tx.value(),
                                  MessageType::DagTransaction,
                                  SendMode::Broadcast,
                                  MessageStatus::NoStatus,
                                  request);

    return tx;
}

std::expected<void, TransactionProveError> Dag::network_transaction_immediate(const Transaction &transaction,
                                                                              const Responder   &responder,
                                                                              bool              *committed) {
    if (committed != nullptr) {
        *committed = false;
    }
    if (!state_projection_ready()) {
        return std::unexpected(TransactionProveError::StateUnavailable);
    }
    if (mode_ == DagMode::Light || legacy_admission_closed()
        || (node->consensus() != nullptr
            && (node->consensus()->requires_intent_v2() || node->consensus()->activation_pending()))) {
        return std::unexpected(TransactionProveError::IntentRequired);
    }
    // Tokens are contracts now. The old record names no unused token, so it minted any existing one
    if (transaction.type() == TransactionType::InitContract) {
        return std::unexpected(TransactionProveError::InvalidTokenCount);
    }
    if (status_ != DagStatus::Final) {
        /*
        bool sync_timeout = false;
        if (timestamp_bigger_sync_start_ != 0) {
            sync_timeout = (Utils::current_date_ms() - timestamp_bigger_sync_start_) > 10000;
        }
        */

        if (status_ != DagStatus::Ready) {
            // A live transaction arriving mid-sync would otherwise be lost — the
            // peer we sync from may not have it in a sealed section yet. Park it
            // in the pending set (a cheap, deduplicated insert — no prove/save on
            // the sync path) and replay it via process_cached_transactions() once
            // sync finishes. Capped so a flood during a long sync can't grow
            // memory without bound (the per-sender rate limit above also helps).
            const auto cache_limit = node->runtime_limits().sync_transactions;
            if (cached_txs_size() < cache_limit) {
                this->add_to_cached_tx(transaction, responder);
            } else {
                eWarning("[Dag] Pending tx cache full ({}), dropping {} during sync",
                         cache_limit,
                         transaction.hash());
            }

            // Update sync target if transaction section is ahead but within reasonable range
            if (transaction.section() > sync_last_index_
                && transaction.section() <= sync_last_index_ + SectionId(CACHE_LAG_SECTIONS)) {
                sync_last_index_ = transaction.section();
                sync_start_event_.publish(current_section_.load(), sync_last_index_);
            }
            return {};
        }
    }

    std::unique_lock<std::recursive_mutex> save_lock(save_mutex_);
    if (transaction.type() == TransactionType::Regular) {
        const auto      sender       = NodeId { .actor_id = transaction.sender(), .node_identifier = "" };
        const auto      current_time = Utils::current_date_ms();
        std::lock_guard lock(last_txs_mutex_);
        const auto      last = last_txs_.find(sender);
        if (last != last_txs_.end() && current_time - last->second < 4500) {
            return std::unexpected(TransactionProveError::TooOften);
        }
    }

    auto                  section = read_section(transaction.section());
    TransactionProveError res =
        this->prove_transaction(transaction,
                                section.has_value() ? section->transactions : std::set<Transaction> {});
    if (res == TransactionProveError::NoError && transaction.type() == TransactionType::Regular) {
        const auto      sender       = NodeId { .actor_id = transaction.sender(), .node_identifier = "" };
        const auto      current_time = Utils::current_date_ms();
        std::lock_guard lock(last_txs_mutex_);
        auto            last = last_txs_.find(sender);
        if (last != last_txs_.end() && current_time - last->second < 4500) {
            eLog("[Dag] Ignore verified transaction from {}, diff: {} ms", sender, current_time - last->second);
            res = TransactionProveError::TooOften;
        } else {
            last_txs_.insert_or_assign(sender, current_time);
        }
    }
    TransactionResult transaction_result { .section_id = transaction.section(),
                                           .hash       = transaction.hash(),
                                           .result     = res };

    if (res == TransactionProveError::ContractDependencyMissing) {
        std::scoped_lock lock(deferred_contracts_mutex_);
        if (deferred_contracts_.size() >= MaxDeferredContractTransactions
            && !deferred_contracts_.contains(transaction.hash())) {
            deferred_contracts_.erase(deferred_contracts_.begin());
        }
        deferred_contracts_.insert_or_assign(transaction.hash(),
                                             DeferredContractTransaction {
                                                 transaction,
                                                 std::make_shared<Responder>(responder) });
        return {};
    }

    if (res != TransactionProveError::NoError) {
        auto tx = transaction;
        tx.set_prev_hashs({ "hashs" });
        eLog("[Dag] Transaction not approved: {} {}", tx, res);

        if (res == TransactionProveError::TooSectionDiff) {
            eLog("[Dag] Current: {} section (status: {}), but TooSectionDiff!: {}",
                 this->current_section().to_string(),
                 this->status(),
                 transaction.section().to_string());

            if (tx.section() > this->current_section()) {
                if (cached_txs_size() < node->runtime_limits().sync_transactions) {
                    add_to_cached_tx(transaction, responder);
                }
                schedule_sync_check();
            }
        }
    } else {
        eLog("[Dag] Transaction from network approved: {}", transaction);
    }

    if (res == TransactionProveError::NoError) {
        auto save_result = this->save_transaction(transaction);
        if (!save_result) {
            transaction_result.result = TransactionProveError::NoSectionAdded;
            if (is_contract_transaction(transaction.type())) {
                node->finalize_contract_change(transaction.hash(), false);
            }
            // send response
            return std::unexpected(transaction_result.result);
        }

        this->set_current_section(transaction.section());
        if (committed != nullptr) {
            *committed = true;
        }
        if (is_contract_transaction(transaction.type())) {
            node->finalize_contract_change(transaction.hash(), true);
        }
    }

    save_lock.unlock();
    if (!responder.empty()) {
        responder.send_response(transaction_result,
                                MessageType::DagTransactionResult,
                                SendMode::Focused,
                                MessageStatus::Response);
    }

    if (res != TransactionProveError::NoError) {
        return std::unexpected(res);
    }

    this->check_self(transaction);
    return {};
}

void Dag::network_transaction_result(const TransactionResult &tx_result, const Responder &responder) {
    // A peer's rejection is advisory. It cannot cancel a local operation or its
    // staged contract state. Approval only requests the normal local admission path.
    if (tx_result.result != TransactionProveError::NoError || responder.identifiers().size() != 1)
        return;
    Transaction transaction;
    {
        std::lock_guard lock(sent_transactions_mutex_);
        const auto      sent    = sended_transactions_.find(tx_result.hash);
        const auto      pending = pending_transaction_responses_.find(tx_result.hash);
        if (sent == sended_transactions_.end() || pending == pending_transaction_responses_.end()
            || pending->second.processing || pending->second.message_id != responder.message_id()
            || !pending->second.peers.contains(*responder.identifiers().begin())
            || sent->second.section() != tx_result.section_id)
            return;
        transaction                = sent->second;
        pending->second.processing = true;
    }

    const auto result   = network_transaction(transaction, Responder(nullptr));
    const auto section  = read_section(transaction.section());
    const bool stored   = (result.has_value() || result.error() == TransactionProveError::Duplicate)
                          && section.has_value() && section.value().transactions.contains(transaction);
    const bool rejected = !result.has_value() && result.error() != TransactionProveError::Duplicate
                          && result.error() != TransactionProveError::TooOften
                          && result.error() != TransactionProveError::TooSectionDiff
                          && result.error() != TransactionProveError::StateUnavailable
                          && result.error() != TransactionProveError::AdmissionBusy
                          && result.error() != TransactionProveError::ContractDependencyMissing
                          && result.error() != TransactionProveError::NoSectionAdded;
    {
        std::lock_guard lock(sent_transactions_mutex_);
        const auto      pending = pending_transaction_responses_.find(tx_result.hash);
        if (pending == pending_transaction_responses_.end())
            return;
        pending->second.processing = false;
        if (!stored && !rejected)
            return;
        pending_transaction_responses_.erase(pending);
        sended_transactions_.erase(tx_result.hash);
        if (rejected)
            failed_transactions_.insert_or_assign(tx_result.hash, transaction);
    }
    if (rejected) {
        if (is_contract_transaction(transaction.type()))
            node->finalize_contract_change(transaction.hash(), false);
        transaction_rejected_event_.publish(transaction.section(), transaction.hash());
        return;
    }
    transaction_approved_event_.publish(transaction.section(), transaction.hash());
    node->network()->send_message(transaction, MessageType::DagTransaction, SendMode::Broadcast);
}

void Dag::check_self(const Transaction &transaction) {
    const auto my_actors = node->account_controller()->accounts_ids();
    const auto is_local  = std::ranges::any_of(my_actors, [&](const ActorId &actor) {
        return transaction.sender() == actor || transaction.receiver() == actor;
    });
    if (!is_local) {
        return;
    }

    transaction_cache_.add(transaction);

    if (transaction.type() == TransactionType::InitContract
        || transaction.type() == TransactionType::ContractDeploy) {
        node->selfTxInitContractAdded(transaction);
    }

    if (transaction.type() == TransactionType::ContractCall && transaction.meta().has_value()) {
        const auto metadata = Json::deserialize<ContractTransactionData>(*transaction.meta());
        if (metadata.has_value() && metadata->legacy_migration.has_value()) {
            node->selfTxInitContractAdded(transaction);
        }
    }

    if (transaction.type() == TransactionType::Repeatable) {
        node->selfTxRepeatableAdded(transaction);
    }
}

void Dag::network_section(const Section &section) {
    //
}

Balances Dag::calculate_actors_balance(const std::vector<ActorId> &actor_ids,
                                       std::optional<SectionId>    to_section) {
    if (!state_projection_ready()) {
        eWarning("[Dag] Balance request rejected: state projection is not ready");
        return {};
    }
    return cache_.calculate_balances(actor_ids, current_section_.load(), first_saved_section_, to_section);
}

Balances Dag::calculate_every_balance(const SectionId &to_section) {
    if (!state_projection_ready()) {
        eWarning("[Dag] Balance request rejected: state projection is not ready");
        return {};
    }
    return cache_.calculate_every_balance(current_section_.load(), first_saved_section_, to_section);
}

void Dag::process_cached_transactions(bool not_ready) {
    // TODO: check controls

    {
        try {
            auto guard = cached_txs_.lock();
            eLog("[Dag] Processing {} cached transactions after sync", guard->size());
        } catch (const std::system_error &e) {
            std::cerr << "[Dag] Caught system_error in process cached: " << e.what() << std::endl;
        }
    }

    const auto current_status = status_.load();
    status_             = DagStatus::Final;

    timestamp_bigger_sync_start_ = 0;

    const auto batch_limit = std::min<std::size_t>(64, node->runtime_limits().derived_sections);
    while (true) {
        using CachedTransaction = std::pair<Transaction, std::shared_ptr<Responder>>;
        std::vector<CachedTransaction> txs_to_process;
        txs_to_process.reserve(batch_limit);
        {
            try {
                auto guard_mut = cached_txs_.lock_mut();
                if (guard_mut->empty()) {
                    break;
                }
                while (!guard_mut->empty() && txs_to_process.size() < batch_limit) {
                    auto                       transaction = guard_mut->extract(guard_mut->begin());
                    auto                       value       = std::move(transaction.value());
                    std::shared_ptr<Responder> cached_responder;
                    {
                        std::lock_guard responder_lock(cached_tx_responders_mutex_);
                        auto            entry = cached_tx_responders_.find(value.hash());
                        if (entry != cached_tx_responders_.end()) {
                            cached_responder = std::move(entry->second);
                            cached_tx_responders_.erase(entry);
                        }
                    }
                    txs_to_process.emplace_back(std::move(value), std::move(cached_responder));
                }
            } catch (const std::system_error &e) {
                std::cerr << "[Dag] Caught system_error in process cached 2: " << e.what() << std::endl;
            }
        }

        std::map<SectionId, std::optional<Section>> sections;
        for (const auto &[tx, cached_responder] : txs_to_process) {
            auto section = sections.find(tx.section());
            if (section == sections.end())
                section = sections.emplace(tx.section(), read_section(tx.section())).first;
            if (section->second.has_value()) {
                const auto exists =
                    std::ranges::any_of(section->second.value().transactions, [&](const auto &stored) {
                        return stored.hash() == tx.hash();
                    });
                if (exists) {
                    if (cached_responder && !cached_responder->empty()) {
                        cached_responder->send_response(TransactionResult { .section_id = tx.section(),
                                                                            .hash       = tx.hash(),
                                                                            .result =
                                                                                TransactionProveError::NoError },
                                                        MessageType::DagTransactionResult,
                                                        SendMode::Focused,
                                                        MessageStatus::Response);
                    }
                    node->network()->send_message(tx, MessageType::DagTransaction, SendMode::Broadcast);
                    continue;
                }
            }
            Responder responder      = cached_responder ? *cached_responder : Responder(node->network());
            bool      should_forward = false;
            if (is_admission_worker() || !admission_state_) {
                bool       committed = false;
                const auto result    = network_transaction_immediate(tx, responder, &committed);
                should_forward       = result.has_value() && committed;
            } else {
                auto promise = std::make_shared<std::promise<bool>>();
                auto future  = promise->get_future();
                submit_network_transaction(tx,
                                           responder,
                                           [promise](std::expected<void, TransactionProveError> result,
                                                     bool                                       forward) {
                                               promise->set_value(result.has_value() && forward);
                                           });
                should_forward = future.get();
            }
            if (should_forward) {
                node->network()->send_message(tx, MessageType::DagTransaction, SendMode::Broadcast);
            }
        }
    }

    timestamp_bigger_sync_start_ = 0;

    if (not_ready) {
        status_ = current_status;
    }

    if (!not_ready) {
        set_status(DagStatus::Ready);
        set_sync_status(DagSyncStatus::None);
    }
}

void Dag::add_to_cached_tx(const Transaction &transaction, const Responder &responder) {
    try {
        auto guard_mut = cached_txs_.lock_mut();
        guard_mut->insert(transaction);
        if (!responder.empty()) {
            std::lock_guard responder_lock(cached_tx_responders_mutex_);
            cached_tx_responders_.try_emplace(transaction.hash(), std::make_shared<Responder>(responder));
        }
    } catch (const std::system_error &error) {
        eWarning("[Dag] Cannot cache transaction {}: {}", transaction.hash(), error.what());
    }
}

void Dag::retry_contract_transactions() {
    DeferredContractMap transactions;
    {
        std::scoped_lock lock(deferred_contracts_mutex_);
        transactions.swap(deferred_contracts_);
    }
    for (const auto &[hash, deferred] : transactions) {
        static_cast<void>(hash);
        const auto &[transaction, responder] = deferred;
        static_cast<void>(network_transaction(transaction, responder ? *responder : Responder(node->network())));
    }
}

void Dag::request_contract_section(const SectionId &section_id) {
    schedule_section_repair(section_id);
}

void Dag::set_history_reader(HistoryReader reader) {
    std::lock_guard lock(history_reader_mutex_);
    history_reader_ = std::move(reader);
}

std::optional<std::set<Transaction>> Dag::history_transactions(const SectionId &section_id) const {
    if (auto section = read_section(section_id); section.has_value()) {
        return std::move(section.value().transactions);
    }
    HistoryReader reader;
    {
        std::lock_guard lock(history_reader_mutex_);
        reader = history_reader_;
    }
    return reader && section_id < history_floor() ? reader(section_id) : std::nullopt;
}

void Dag::set_history_complete(bool complete) {
    history_complete_.store(complete, std::memory_order_release);
}

bool Dag::history_complete() const {
    return history_complete_.load(std::memory_order_acquire);
}

void Dag::forget_controls_before(const SectionId &section_id) {
    if (control_index_) {
        control_index_->clear_before(section_id);
    }
}

std::optional<Section> Dag::read_section(const SectionId &section_id) const {
    try {
        std::shared_lock lock(section_mutex_);
        return read_section_unlocked(section_id, true);
    } catch (const std::system_error &) {
        return std::nullopt;
    }
}

std::optional<Section> Dag::read_section_unlocked(const SectionId &section_id, bool include_packs) const {
    // On-disk sections are always canonical (decimal), regardless of any
    // wire-format scope a network handler may have left active on this thread.
    WireFormat::Scope disk_scope(WireFormat::Mode::Canonical);

    // Current storage: one WAL database for the mutable tail. This avoids
    // one filesystem create operation for every accepted transaction.
    if (hot_section_store_) {
        auto content = hot_section_store_->get(section_id);
        if (content.has_value()) {
            auto section = Json::deserialize<Section>(content.value());
            if (section.has_value()) {
                section.value().id = section_id;
                return section.value();
            }
            // Bytes that will not parse are corruption, not absence, and the
            // callers below cannot tell the two apart: save_transaction would
            // build a fresh section over this row and lose whatever was in it.
            // Say so, so the audit has something to find.
            eWarning("[Dag] Section {} is stored but does not parse ({} bytes)",
                     section_id,
                     content.value().size());
        }
    }

    // Migration fallback: section files written by earlier storage code. A history that came in packs has
    // none, so the file is looked for before its path is resolved
    auto            p = this->file_path(section_id);
    std::error_code absent;
    if (std::filesystem::exists(p, absent)) {
        auto path = FsPath::create(p);
        if (path.has_value()) {
            auto content = Utils::read_file_content(path.value());
            if (content.has_value()) {
                auto section = Json::deserialize<Section>(content.value());
                if (section.has_value()) {
                    section.value().id = section_id;
                    return section.value();
                }
            }
        }
    }

    // Cold path: look up in packs
    if (include_packs && pack_registry_) {
        auto packed = pack_registry_->read_section(section_id);
        if (packed.has_value()) {
            auto section = Json::deserialize<Section>(packed.value());
            if (section.has_value()) {
                section.value().id = section_id;
                return section.value();
            }
        }
    }

    return std::nullopt;
}

std::expected<void, ExtraChain::Consensus::ConsensusError> Dag::verify_shadow_boundary(
    const SectionId &boundary,
    std::string_view expected_root) const {
    using ExtraChain::Consensus::ConsensusError;

    if (boundary < SectionId(0) || !is_aligned20(boundary) || expected_root.empty()) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }
    const auto revision = history_revision();
    if (current_section_.load() < boundary) {
        return std::unexpected(ConsensusError::BootstrapIncomplete);
    }

    std::string                  control;
    std::map<SectionId, Section> sections;
    SectionId                    read_through(-1);
    for (SectionId start(0); start <= boundary;) {
        const auto  end = control_interval_end(start);
        std::string hashes;
        for (auto id = start; id <= end; ++id) {
            if (id > read_through) {
                read_through = std::min(boundary, id + Pack::SECTIONS_PER_FRAME - 1);
                sections     = read_section_batch(id, read_through);
            }
            const auto section = sections.find(id);
            if (section == sections.end() && exists_section_file(id)) {
                return std::unexpected(ConsensusError::DataUnavailable);
            }
            const bool empty = section == sections.end() || section->second.transactions.empty();
            if (id == SectionId(0) && empty) {
                return std::unexpected(ConsensusError::BootstrapIncomplete);
            }
            if (!empty && std::ranges::any_of(section->second.transactions, [&](const Transaction &transaction) {
                    const auto hash = transaction.hash();
                    return transaction.section() != id
                           || (hash != transaction.calculate_hash() && hash != transaction.calculate_hash_hex());
                })) {
                return std::unexpected(ConsensusError::InvalidRoot);
            }

            // Legacy stores may omit empty sections. The pinned control still commits to each position.
            const auto input = empty ? id.to_string() : id.to_string() + section->second.calculate_hash();
            hashes += Utils::calculate_hash(input);
        }
        auto interval = Utils::calculate_hash(hashes);
        control =
            network_control(end, start == SectionId(0) ? interval : Utils::calculate_hash(control + interval));
        start = end + SectionId(1);
    }
    if (revision != history_revision()) {
        return std::unexpected(ConsensusError::NotReady);
    }
    if (control != expected_root) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }
    return {};
}

std::expected<SectionId, ExtraChain::Consensus::ConsensusError> Dag::prepare_shadow_activation(
    std::optional<SectionId> requested_boundary) {
    using ExtraChain::Consensus::ConsensusError;

    if (!requested_boundary.has_value() && !state_projection_ready()) {
        static_cast<void>(reverify_replay_incidents());
    }
    if (mode_ != DagMode::Full || status_ != DagStatus::Ready
        || (!requested_boundary.has_value() && !state_projection_ready())
        || shadow_transition_sealed_.exchange(true, std::memory_order_acq_rel)) {
        return std::unexpected(ConsensusError::NotReady);
    }

    const auto fail = [this](ConsensusError error) -> std::expected<SectionId, ConsensusError> {
        shadow_transition_sealed_.store(false, std::memory_order_release);
        return std::unexpected(error);
    };

    flush_admission();
    const auto boundary = requested_boundary.value_or(current_section_.load());
    if (first_saved_section_ < SectionId(0) || boundary <= SectionId(0) || boundary > current_section_.load()
        || !is_aligned20(boundary)) {
        return fail(ConsensusError::InvalidHeight);
    }
    for (auto section = first_saved_section_; section <= boundary; section += SectionId(1)) {
        if (!read_section(section).has_value()) {
            return fail(ConsensusError::DataUnavailable);
        }
    }

    // A fresh observer can receive later sections before loading its finality proofs, and the cache of an older
    // binary lacks the rules of this one (the frozen part of ROCC): three of four validators kept such a cache and
    // committed other balances than every node that built its own. The prefix is replayed by these rules.
    cache_.reset_db();
    if (!cache_.init_db() || cache_.section() != SectionId(-1)) {
        return fail(ConsensusError::StorageFailure);
    }
    const auto violation = cache_.validate_state_to(boundary);
    if (violation.has_value()) {
        return fail(ConsensusError::InvalidRoot);
    }
    const auto updated = cache_.update_to_genesis_section(boundary,
                                                          boundary,
                                                          first_saved_section_,
                                                          [this](const SectionId &section) {
                                                              return read_section(section);
                                                          });
    if (!updated.first || cache_.section() != boundary) {
        return fail(ConsensusError::StorageFailure);
    }
    update_range();

    const auto previous_control =
        boundary == SectionId(0) ? std::optional<DagControl> {} : find_last_control(boundary - SectionId(1), true);
    const auto control_start =
        previous_control.has_value() ? previous_control.value().section_id + SectionId(1) : SectionId(0);
    const auto control = generate_hash_from_section(control_start, Force::Active, Force::None);
    if (!control.has_value() || !read_control(boundary).has_value()) {
        return fail(ConsensusError::StorageFailure);
    }

    set_state_projection(StateProjectionStatus::Ready, boundary);
    eInfo("[Shadow] Sealed legacy DAG transition at section {}", boundary);
    // A node synced from nothing stops file sync at the activation: the sync never completes to rebuild the index
    if (chain_index_enabled_ && chain_index_ && !chain_index_->derived_index_ready())
        schedule_index_rebuild();
    return boundary;
}

std::map<SectionId, Section> Dag::read_section_batch(const SectionId &from, const SectionId &to) const {
    std::map<SectionId, Section> result;
    if (from < SectionId(0) || from > to || to - from >= SectionId(Pack::SECTIONS_PER_FRAME))
        return result;

    try {
        std::shared_lock  lock(section_mutex_);
        WireFormat::Scope disk_scope(WireFormat::Mode::Canonical);
        if (hot_section_store_) {
            for (auto &[section_id, payload] : hot_section_store_->read_range(from, to)) {
                auto section = Json::deserialize<Section>(payload);
                if (!section.has_value())
                    continue;
                section.value().id = section_id;
                result.emplace(section_id, std::move(section.value()));
            }
        }
        for (auto section_id = from; section_id <= to; ++section_id) {
            if (result.contains(section_id))
                continue;
            auto section = read_section_unlocked(section_id, false);
            if (section.has_value())
                result.emplace(section_id, std::move(section.value()));
        }
        if (pack_registry_ && SectionId(result.size()) != to - from + 1) {
            for (auto &[section_id, payload] : pack_registry_->read_sections(from, to)) {
                if (result.contains(section_id))
                    continue;
                auto section = Json::deserialize<Section>(payload);
                if (!section.has_value())
                    continue;
                section.value().id = section_id;
                result.emplace(section_id, std::move(section.value()));
            }
        }
    } catch (const std::system_error &) {
        return {};
    }
    return result;
}

std::optional<std::set<SectionId>> Dag::hot_section_ids(const SectionId &from, const SectionId &to) const {
    if (!hot_section_store_)
        return std::nullopt;
    return hot_section_store_->section_ids(from, to);
}

SectionId Dag::last_packed_section() const {
    if (!hot_section_store_ || !hot_section_store_->is_open())
        return SectionId(-1);
    return SectionId(next_pack_index_.load()) * Config::DataStorage::SECTION_SIZE - 1;
}

bool Dag::is_unreadable(const SectionId &section) const {
    return pack_registry_ && pack_registry_->has_file_for_section(section) && !read_section(section).has_value();
}

bool Dag::has_pack(const SectionId &section) const {
    return pack_registry_ && pack_registry_->find_pack_for_section(section).has_value();
}

SectionId Dag::packed_through() const {
    // The packs begin after the gap that a thinned history leaves
    SectionId through = base() != nullptr ? history_floor() : SectionId(-1);
    if (!pack_registry_)
        return through;
    for (const auto &span : pack_registry_->spans()) {
        if (span.first > through + 1)
            break;
        through = std::max(through, span.last);
    }
    return through;
}

std::optional<std::string> Dag::sealed_control(const SectionId &section_id) const {
    if (!pack_registry_)
        return std::nullopt;
    const auto payload = pack_registry_->read_section(section_id);
    if (!payload.has_value())
        return std::nullopt;
    WireFormat::Scope disk_scope(WireFormat::Mode::Canonical);
    auto              packed = Json::deserialize<Section>(payload.value());
    if (!packed.has_value() || !packed.value().control.has_value())
        return std::nullopt;
    if (exists_section_file(section_id)) {
        const auto current = read_section(section_id);
        if (!current.has_value() || current.value().control != packed.value().control)
            return std::nullopt;
    }
    return std::move(packed.value().control);
}

bool Dag::exists_section_file(const SectionId &section_id) const {
    if (hot_section_store_ && hot_section_store_->contains(section_id)) {
        return true;
    }
    auto p    = this->file_path(section_id);
    auto path = FsPath::create(p);
    if (path.has_value()) {
        return path->exists();
    }

    return false;
}

std::optional<bool> Dag::write_section(const Section &section) {
    if (waiting_for_start()) {
        return std::nullopt;
    }
    // Deliberately no flush_admission() here: this is called with save_mutex_ already
    // held (save_transaction takes it around the whole read-insert-write cycle), and
    // waiting for the admission queue to drain while holding it is a deadlock.
    //
    // Both halves were caught in one sample: the node thread sat in
    // network_transaction_result -> save_transaction -> write_section ->
    // flush_admission, waiting for the queue; the admission worker sat in
    // network_transaction_immediate -> save_transaction, waiting for save_mutex_. Each
    // held what the other needed. Because the node thread owned ordered node work,
    // the whole node froze with it: timers stopped (3 ticks instead of 49),
    // inbound messages stopped being read, and every peer writing to it filled its send
    // queue until locally created transactions were dropped — 200+ per node.
    //
    // Callers that need the pipeline quiet before writing must flush before taking the
    // lock; see save_transaction.
    try {
        // Index recovery finds a changed sealed section only in the hot database. An index
        // rebuild reads sections with the index lock held, so do not call these with section_mutex_.
        if (!hot_section_store_ || !hot_section_store_->is_open()) {
            if (chain_index_)
                static_cast<void>(chain_index_->invalidate_derived_index());
            if (control_index_)
                control_index_->unseal(section.id);
        }
        {
            std::unique_lock<std::shared_mutex> lock(section_mutex_);

            // Persist sections in canonical (decimal) form regardless of any
            // wire-format scope left active by a network handler on this thread.
            WireFormat::Scope disk_scope(WireFormat::Mode::Canonical);

            auto serialized = Json::serialize(section);
            if (hot_section_store_ && hot_section_store_->is_open()) {
                std::optional<std::pair<SectionId, SectionId>> committed_range;
                if (first_saved_section_ >= SectionId(0) && section.id >= SectionId(0)) {
                    committed_range = std::pair { std::min(first_saved_section_, section.id),
                                                  std::max(current_section_.load(), section.id) };
                }
                if (!hot_section_store_->commit_batch({ { section.id, serialized } }, committed_range)) {
                    return std::nullopt;
                }
            } else {
                // Keep a safe fallback for an unavailable SQLite database.
                auto path = FsPath::create(this->file_path(section.id));
                if (!path.has_value() || !Utils::write_file_content(path.value(), serialized).has_value()) {
                    return std::nullopt;
                }
            }
        }

        history_revision_.fetch_add(1, std::memory_order_release);
        update_range();
        // Full nodes rebuild the complete index after sync. Light nodes index
        // their small local subset here and avoid a full DAG scan on a phone.
        if (chain_index_enabled_ && chain_index_) {
            if (status_ != DagStatus::Sync || mode_ == DagMode::Light) {
                chain_index_->on_section_written(section);
            } else {
                static_cast<void>(chain_index_->invalidate_derived_index_from(section.id));
            }
        }
        // Keep the control index in step with the section's control field. Only
        // control-bearing sections touch it, so this is cheap even during sync,
        // where control hashes are read back for verification.
        if (control_index_) {
            if (section.control.has_value()) {
                control_index_->put(section.id, section.control.value());
            } else if (is_aligned20(section.id)) {
                // Only aligned sections can contain a control hash. Limit the
                // stale-row cleanup to those slots instead of writing an empty
                // DELETE transaction for every ordinary section.
                control_index_->erase(section.id);
            }
        }
        // try_pack_hot() is a no-op during sync (it checks status_ itself).
        try_pack_hot();
        return true;
    } catch (const std::system_error &e) {
        return std::nullopt;
    }
}

std::optional<std::pair<WriteResult, std::optional<SectionDiff>>> Dag::write_section_diff(const Section &section) {
    // Same-section RMW race: a sync write must not clobber a concurrent tx insert.
    std::lock_guard<std::recursive_mutex> save_lock(save_mutex_);
    std::optional<SectionDiff>            section_diff;
    auto                                  existing_section = this->read_section(section.id);

    if (existing_section.has_value()) {
        if (existing_section->transactions.size() == section.transactions.size()
            && existing_section->calculate_hash() == section.calculate_hash()) {
            return std::pair { WriteResult::NoChanges, section_diff };
        }
        section_diff = this->calculate_section_diff(*existing_section, section);
    } else {
        SectionDiff diff;
        diff.added_transactions.reserve(section.transactions.size());
        for (const auto &transaction : section.transactions) {
            diff.added_transactions.push_back(transaction);
        }
        section_diff = std::move(diff);
    }

    const bool changes_existing_history = existing_section.has_value() || section.id <= current_section_.load();
    auto       write_result             = write_section(section);
    if (!write_result.has_value()) {
        return std::nullopt;
    }

    if (changes_existing_history) {
        invalidate_control_chain_from(section.id);
    }

    return std::pair { WriteResult::Write, section_diff };
}

std::optional<WriteResult> Dag::write_control(const SectionId &section_id, const std::string &hash) {
    if (section_id % CONTROL_INTERVAL_MOD != 0) {
        return std::nullopt;
    }

    // Serialize against save_transaction: a concurrent tx insert into this section
    // must not race with writing its control hash.
    std::lock_guard<std::recursive_mutex> save_lock(save_mutex_);
    auto                                  section = this->read_section(section_id);
    if (!section.has_value()) {
        section = Section { .id = section_id };
    }

    if (section->control.has_value()) {
        if (section->control == hash) {
            // eTemp("[Dag] No need writing control to {}", section_id);
            return WriteResult::NoChanges;
        }
    }

    // eTemp("[Dag] Write control to {}", section_id);
    section->control = hash;
    auto res         = this->write_section(section.value());
    if (!res.has_value()) {
        return std::nullopt;
    }

    if (control_index_)
        control_index_->put(section_id, hash);

    // A peer may have claimed this boundary before we sealed it. Now that we have our
    // own control, that claim is finally comparable — this is the point of having
    // remembered it in network_hash_interval.
    {
        std::string peer_hash;
        {
            std::lock_guard lock(pending_intervals_mutex_);
            if (auto it = pending_intervals_.find(section_id); it != pending_intervals_.end()) {
                peer_hash = it->second;
                pending_intervals_.erase(it);
            }
        }

        if (!peer_hash.empty()) {
            if (peer_hash != hash) {
                // No responder here — this runs from write_control, not a network
                // handler, so we cannot ask that peer directly. The next interval
                // exchange for this boundary hits the live path and refetches.
                eCritical("[Dag] Control mismatch at section {} (deferred): ours {}, peer {}",
                          section_id,
                          hash,
                          peer_hash);
            } else {
                eLog("[Dag] Deferred interval check at {}: match", section_id);
            }
        }
    }

    return WriteResult::Write;
}

std::optional<WriteResult> Dag::remove_control(const SectionId &section_id) {
    std::lock_guard<std::recursive_mutex> save_lock(save_mutex_);
    auto                                  section = this->read_section(section_id);
    if (!section.has_value()) {
        return std::nullopt;
    }

    if (!section->control.has_value()) {
        return WriteResult::Write;
    }

    if (section_id == SectionId(0)) {
        return WriteResult::NoChanges;
    }

    section->control = std::nullopt;
    auto res         = this->write_section(section.value());
    if (!res.has_value()) {
        return std::nullopt;
    }

    if (control_index_)
        control_index_->erase(section_id);
    return WriteResult::Write;
}

void Dag::invalidate_control_chain_from(const SectionId &section_id) {
    if (section_id < SectionId(0) || section_id > current_section_.load()) {
        return;
    }
    clear_controls(section_id);
}

void Dag::keep_sync_alive(int milliseconds) {
    sync_alive_until_.store(Utils::current_date_ms() + static_cast<std::uint64_t>(milliseconds));
    timer_start_event_.publish(milliseconds);
}

void Dag::timer_tick() {
    std::lock_guard sync_lock(sync_last_info_mutex_);
    eLog("[Dag] Timer tick");
    timer_stop_event_.publish();
    clear_pending_sync_responses();
    if (status_ == DagStatus::Sync && sync_status_ == DagSyncStatus::Sections
        && !sync_source_identifier_.empty()) {
        timed_out_sync_sources_.insert(sync_source_identifier_);
        // The usual reason is a response too large to build or to accept: ask the next peer
        // for a quarter of the range.
        file_sync_batch_.store(std::max(FILE_SYNC_MINIMUM_BATCH, file_sync_batch() / 4));
        eWarning("[Dag] Sync source {} timed out; trying another peer", sync_source_identifier_.substr(0, 8));
        sync_source_identifier_.clear();
    }
    this->set_status(DagStatus::Timered);
    this->sync_status_ = DagSyncStatus::None;

    if (min_req_count_ > 1) {
        min_req_count_ -= 1;
    }

    this->start_sync();
}

SectionDiff Dag::calculate_section_diff(const Section &old_section, const Section &new_section) {
    SectionDiff diff;

    auto old_it  = old_section.transactions.begin();
    auto new_it  = new_section.transactions.begin();
    auto old_end = old_section.transactions.end();
    auto new_end = new_section.transactions.end();

    // O(n + m)
    while (old_it != old_end && new_it != new_end) {
        if (*old_it < *new_it) {
            diff.removed_transactions.push_back(*old_it);
            ++old_it;
        } else if (*new_it < *old_it) {
            diff.added_transactions.push_back(*new_it);
            ++new_it;
        } else {
            ++old_it;
            ++new_it;
        }
    }

    while (old_it != old_end) {
        diff.removed_transactions.push_back(*old_it);
        ++old_it;
    }

    while (new_it != new_end) {
        diff.added_transactions.push_back(*new_it);
        ++new_it;
    }

    return diff;
}

bool Dag::save_transaction(const Transaction &transaction) {
    if (waiting_for_start()) {
        return false;
    }
    // Quiet the admission pipeline BEFORE taking save_mutex_, never while holding it:
    // the admission worker itself calls save_transaction and so waits for this very
    // mutex, and waiting for it to drain from inside the lock deadlocks both. This used
    // to live in write_section, which runs with the lock already held.
    if (!is_admission_worker())
        flush_admission();

    // Hold save_mutex_ across the whole read-insert-write cycle: without it two
    // concurrent transactions for the same section both read the old set and one
    // insert is lost, so sections diverge between nodes and ControlIndex fails.
    std::unique_lock<std::recursive_mutex> save_lock(save_mutex_);

    auto section = this->read_section(transaction.section());

    if (!section.has_value()) {
        if (exists_section_file(transaction.section())) {
            eWarning("[Dag] Refuse to overwrite unreadable section {}", transaction.section());
            return false;
        }
        const bool changes_existing_history = transaction.section() <= current_section_.load();
        // Create new section
        Section section { .id = transaction.section(), .transactions = { transaction } };

        set_current_section(section.id);

        if (mode_ == DagMode::Light && transaction.section() == SectionId(0)) {
            auto network_id = transaction.sender();
            node->actor_index()->set_network_id(network_id);
        }

        // Update first_saved_section_ if this is the first section or has a lower ID
        if (first_saved_section_ == SectionId(-1) && transaction.section() >= SectionId(0)) {
            if (mode_ == DagMode::Light && transaction.section() == SectionId(0)) {
                const bool written       = write_section(section).has_value();
                const auto cache_section = current_section_.load();
                save_lock.unlock();
                if (written)
                    cache_.check_and_update_cache_thread(cache_section);
                return written;
            }

            first_saved_section_ = transaction.section();
            eLog("[Dag] Updated first_saved_section to {}", first_saved_section_);
        }

        const bool written = write_section(section).has_value();
        if (written && changes_existing_history) {
            invalidate_control_chain_from(section.id);
        }
        const auto cache_section = current_section_.load();
        save_lock.unlock();
        if (written) {
            cache_.apply_live_transaction(transaction);
            cache_.index_contract_transaction(transaction);
            cache_.check_and_update_cache_thread(cache_section);
        }
        return written;
    }

    // if (section->id > current_section_) {
    //     current_section_ = section->id;
    // }

    // Add transaction to existing section
    const auto [_, inserted] = section->transactions.insert(transaction);
    if (!inserted) {
        return true;
    }

    // Invalidate control if section had one - transactions changed
    if (section->control.has_value()) {
        section->control = std::nullopt;
        if (control_index_)
            control_index_->erase(section->id);
    }
    invalidate_control_chain_from(section->id);

    // Update first_saved_section_ if this is the first section or has a lower ID
    if (first_saved_section_ == SectionId(-1) && transaction.section() >= SectionId(0)) {
        if (mode_ == DagMode::Full || (mode_ == DagMode::Light && transaction.section() != SectionId(0))) {
            first_saved_section_ = transaction.section();
        }

        eLog("[Dag] Updated first_saved_section to {}", first_saved_section_);
    }

    const bool written       = write_section(section.value()).has_value();
    const auto cache_section = current_section_.load();
    save_lock.unlock();
    if (written) {
        cache_.apply_live_transaction(transaction);
        cache_.index_contract_transaction(transaction);
        cache_.check_and_update_cache_thread(cache_section);
    }
    return written;
}

bool Dag::local_remove_transaction(const SectionId &section_id, const std::string &hash) {
    if (waiting_for_start()) {
        return false;
    }
    cache_.invalidate_live_balances();
    std::lock_guard<std::recursive_mutex> save_lock(save_mutex_);
    auto                                  section = this->read_section(section_id);
    if (!section.has_value()) {
        return false;
    }

    auto it =
        std::find_if(section->transactions.begin(), section->transactions.end(), [&hash](const Transaction &tx) {
            return tx.hash() == hash;
        });

    if (it == section->transactions.end()) {
        // eFatal("WTF?!");
        return true;
    }

    section->transactions.erase(it);
    if (section->control.has_value()) {
        section->control = std::nullopt;
        if (control_index_)
            control_index_->erase(section_id);
    }
    invalidate_control_chain_from(section_id);
    this->write_section(section.value());

    return true;
}

void Dag::set_state_projection(StateProjectionStatus status,
                               const SectionId      &verified_section,
                               std::string           reason) {
    std::lock_guard lock(state_projection_mutex_);
    state_projection_ = StateProjectionSnapshot {
        .status           = status,
        .verified_section = verified_section,
        .reason           = std::move(reason),
    };
    state_projection_status_.store(status, std::memory_order_release);
}

void Dag::report_state_inconsistency(const SectionId   &section,
                                     const std::string &reason,
                                     const std::string &source,
                                     const std::string &observed_root) {
    if (!recovery_journal_) {
        set_state_projection(StateProjectionStatus::Failed, cache_.section(), reason);
        return;
    }
    const auto incident = recovery_journal_->record(section, section, reason, source, observed_root);
    if (!incident.has_value()) {
        eCritical("[Dag] Cannot persist state incident at section {}", section);
        set_state_projection(StateProjectionStatus::Failed, cache_.section(), reason);
        return;
    }
    const auto snapshot = state_projection();
    const auto verified_section =
        cache_.section() >= section ? (section == SectionId(0) ? SectionId(-1) : section - 1) : cache_.section();
    if ((snapshot.status == StateProjectionStatus::Replaying && !reverifying_replay_.load())
        || snapshot.status == StateProjectionStatus::Failed) {
        static_cast<void>(recovery_journal_->advance(incident.value(), DagRecoveryStage::Failed));
        set_state_projection(StateProjectionStatus::Failed, verified_section, reason);
        eCritical("[Dag] Finalized state replay failed at section {}", section);
        return;
    }
    set_state_projection(StateProjectionStatus::RepairPending, verified_section, reason);
    schedule_section_repair(section);
}

bool Dag::replay_repaired_state(const SectionId   &first,
                                const SectionId   &last,
                                const std::string &expected_root,
                                const std::string &proof_hash) {
    if (!recovery_journal_) {
        return true;
    }
    auto incidents = recovery_journal_->pending_in_range(first, last);
    std::erase_if(incidents, [](const auto &incident) {
        return incident.stage == DagRecoveryStage::Failed;
    });
    if (incidents.empty()) {
        return true;
    }
    for (const auto &incident : incidents) {
        static_cast<void>(
            recovery_journal_->advance(incident.id, DagRecoveryStage::Replaying, expected_root, proof_hash));
    }
    set_state_projection(StateProjectionStatus::Replaying, cache_.section(), incidents.front().reason);
    cache_.reset_db();
    if (!cache_.init_db()) {
        for (const auto &incident : incidents) {
            static_cast<void>(recovery_journal_->advance(incident.id, DagRecoveryStage::Failed));
        }
        set_state_projection(StateProjectionStatus::Failed, SectionId(-1), "balance-cache-open-failed");
        return false;
    }
    cache_.check_and_update_cache_thread(current_section_.load());
    if (state_projection().status == StateProjectionStatus::Failed) {
        for (const auto &incident : incidents) {
            static_cast<void>(recovery_journal_->advance(incident.id, DagRecoveryStage::Failed));
        }
        return false;
    }
    const auto violation = cache_.validate_state_to(current_section_.load());
    if (violation.has_value()) {
        for (const auto &incident : incidents) {
            static_cast<void>(recovery_journal_->advance(incident.id, DagRecoveryStage::Failed));
        }
        set_state_projection(StateProjectionStatus::Failed,
                             cache_.section(),
                             "deterministic-state-violation:" + violation.value().transaction_hash);
        eCritical("[Dag] Repaired state violates balances at section {}, transaction {}",
                  violation.value().section,
                  violation.value().transaction_hash);
        return false;
    }
    for (const auto &incident : incidents) {
        static_cast<void>(
            recovery_journal_->advance(incident.id, DagRecoveryStage::Resolved, expected_root, proof_hash));
    }
    set_state_projection(StateProjectionStatus::Ready, current_section_.load());
    eInfo("[Dag] State projection recovered through section {}", current_section_.load());
    return true;
}

// A balance replay of an earlier build may have recorded an incident on history it misjudged.
// The local data is replayed again first; only a violation that stands asks peers for a repair
bool Dag::reverify_replay_incidents() {
    std::lock_guard lock(replay_reverify_mutex_);
    if (replay_reverified_) {
        return state_projection_ready();
    }
    replay_reverified_ = true;
    if (!recovery_journal_ || mode_ != DagMode::Full) {
        return false;
    }
    auto incidents = recovery_journal_->pending();
    std::erase_if(incidents, [](const auto &incident) {
        return incident.stage == DagRecoveryStage::Failed || incident.source != "balance-cache-replay";
    });
    if (incidents.empty()) {
        return false;
    }
    eInfo("[Dag] Replaying balances again for {} incident(s) of an earlier replay", incidents.size());
    set_state_projection(StateProjectionStatus::Replaying, cache_.section(), incidents.front().reason);
    cache_.reset_db();
    if (!cache_.init_db()) {
        set_state_projection(StateProjectionStatus::RepairPending, SectionId(-1), incidents.front().reason);
        return false;
    }
    // A violation found again asks for a repair: counted as a failed repair, it closed the ledger for good
    reverifying_replay_.store(true);
    cache_.check_and_update_cache_thread(current_section_.load());
    reverifying_replay_.store(false);
    if (state_projection().status != StateProjectionStatus::Replaying) {
        // The replay found the violation again and reported it: the repair goes on
        return false;
    }
    if (const auto violation = cache_.validate_state_to(current_section_.load()); violation.has_value()) {
        set_state_projection(StateProjectionStatus::RepairPending, cache_.section(), incidents.front().reason);
        return false;
    }
    for (const auto &incident : incidents) {
        static_cast<void>(recovery_journal_->advance(incident.id, DagRecoveryStage::Resolved));
    }
    const auto remaining = recovery_journal_->pending();
    if (std::ranges::any_of(remaining, [](const auto &incident) {
            return incident.stage != DagRecoveryStage::Failed;
        })) {
        set_state_projection(StateProjectionStatus::RepairPending, cache_.section(), remaining.front().reason);
        return false;
    }
    set_state_projection(StateProjectionStatus::Ready, current_section_.load());
    eInfo("[Dag] Balance replay incidents resolved locally through section {}", current_section_.load());
    return true;
}

void Dag::resume_state_recovery() {
    if (!recovery_journal_ || state_projection().status == StateProjectionStatus::Failed) {
        return;
    }
    if (reverify_replay_incidents()) {
        return;
    }
    const auto incidents = recovery_journal_->pending();
    const auto incident  = std::ranges::find_if(incidents, [](const auto &item) {
        return item.stage != DagRecoveryStage::Failed;
    });
    if (incident != incidents.end()) {
        schedule_section_repair(incident->first_section);
    }
}

void Dag::schedule_section_repair(const SectionId &section_id) {
    static constexpr std::uint64_t REPAIR_COOLDOWN_MS = 30'000;
    const auto                     now                = Utils::current_date_ms();
    {
        std::lock_guard lock(refetched_intervals_mutex_);
        const auto      recent = refetched_intervals_.find(section_id);
        if (recent != refetched_intervals_.end() && now - recent->second < REPAIR_COOLDOWN_MS) {
            return;
        }
        refetched_intervals_.insert_or_assign(section_id, now);
    }

    if (recovery_journal_) {
        for (const auto &incident : recovery_journal_->pending_in_range(section_id, section_id)) {
            if (incident.stage != DagRecoveryStage::Failed) {
                static_cast<void>(recovery_journal_->advance(incident.id, DagRecoveryStage::ProofRequested));
            }
        }
    }

    const auto    section_text  = section_id.to_string();
    std::uint64_t section_value = 0;
    const auto    parsed =
        std::from_chars(section_text.data(), section_text.data() + section_text.size(), section_value);
    const bool section_parsed =
        parsed.ec == std::errc {} && parsed.ptr == section_text.data() + section_text.size();

    // post, not dispatch: this runs from the cache rebuild, which holds the cache
    // locks, and dispatch executes the handler inline when the caller is already on
    // the strand. Asking consensus anything from there — even whether it owns the
    // section — takes its mutex in the opposite order from repair_section, which
    // walks back into the DAG. Both the question and the answer belong to a later
    // turn, with the peer request as the fallback when consensus cannot help.
    boost::asio::post(node->serial_executor(), [this, section_id, section_value, section_parsed] {
        if (section_parsed && node->consensus() != nullptr && node->consensus()->controls_section(section_value)) {
            static_cast<void>(node->consensus()->repair_section(section_value));
            return;
        }
        const auto  from        = section_id > CONTROL_INTERVAL ? section_id - CONTROL_INTERVAL : SectionId(0);
        const auto  to          = std::min(current_section_.load(), section_id + CONTROL_INTERVAL);
        std::size_t requested   = 0;
        const auto  identifiers = node->network()->active_connection_identifiers();
        for (const auto &identifier : identifiers) {
            const auto peer_meta = node->network()->peer_meta_for(identifier);
            if (!peer_meta.has_value() || !peer_meta->supports_dag_repair()) {
                continue;
            }
            Responder responder(node->network());
            responder.add_identifier(identifier);
            request_file_sections(from, to, responder, true);
            if (++requested == 3) {
                break;
            }
        }
        if (requested != 0) {
            eWarning("[Dag] Requested repair range {}..{} from {} peers", from, to, requested);
        }
        if (requested == 0) {
            eWarning("[Dag] Section {} needs recovery, but no repair-capable peer is connected", section_id);
        }
    });
}

void Dag::schedule_progressive_audit() {
    static constexpr std::uint64_t AUDIT_INTERVAL_MS = 60'000;
    static constexpr std::uint64_t SEARCH_TIMEOUT_MS = 30'000;
    const auto                     now               = Utils::current_date_ms();
    if (mode_ != DagMode::Full || current_section_.load() < SectionId(0)) {
        return;
    }
    if (search_control_) {
        if (search_control_started_ms_ == 0 || now - search_control_started_ms_ < SEARCH_TIMEOUT_MS) {
            return;
        }
        search_control_            = false;
        search_control_started_ms_ = 0;
        search_control_message_id_.clear();
        control_search_ended_event_.publish();
        clear_pending_progressive_audit();
        historical_audit_started_ms_ = 0;
    }
    if (historical_audit_started_ms_ != 0 && now - historical_audit_started_ms_ < AUDIT_INTERVAL_MS) {
        return;
    }

    const auto closed_tip = std::min(current_section_.load(), cache_.section());
    if (closed_tip < SectionId(0)) {
        return;
    }
    const auto current_control = align_down20(closed_tip);
    const bool audit_recent    = !historical_recent_audit_done_ || current_control > latest_audited_control_;
    auto       cursor          = audit_recent ? current_control : historical_control_cursor_;
    const auto floor = history_floor();
    if (cursor < floor || cursor > current_control) {
        cursor = current_control;
    }
    const auto window     = CONTROL_INTERVAL * 15;
    const auto audit_from = cursor > floor + window ? cursor - window : floor;
    if (const auto invalid = invalid_control_in_window(audit_from, cursor); invalid.has_value()) {
        eCritical("[Dag] Local control verification failed from section {}", invalid.value());
        reset_progressive_audit();
        schedule_section_repair(invalid.value());
        return;
    }

    Responder responder(node->network());
    for (const auto &identifier : node->network()->active_connection_identifiers()) {
        const auto peer_meta = node->network()->peer_meta_for(identifier);
        if (peer_meta.has_value() && peer_meta->supports_dag_repair()) {
            responder.add_identifier(identifier);
            break;
        }
    }
    if (responder.identifiers().empty()) {
        return;
    }

    pending_audit_recent_        = audit_recent;
    pending_audit_control_       = current_control;
    pending_audit_next_cursor_   = audit_from > floor ? audit_from - CONTROL_INTERVAL : current_control;
    historical_audit_started_ms_ = now;
    request_control_section(cursor, responder);
}

void Dag::commit_progressive_audit() {
    if (pending_audit_next_cursor_ < SectionId(0)) {
        return;
    }
    historical_recent_audit_done_ = true;
    if (pending_audit_recent_) {
        latest_audited_control_ = pending_audit_control_;
    }
    historical_control_cursor_ = pending_audit_next_cursor_;
    auto settings              = Utils::read_settings();
    settings.dag_audit_cursor  = historical_control_cursor_.to_string();
    static_cast<void>(Utils::write_settings(settings));
    clear_pending_progressive_audit();
}

void Dag::clear_pending_progressive_audit() {
    pending_audit_next_cursor_ = SectionId(-1);
    pending_audit_control_     = SectionId(-1);
    pending_audit_recent_      = false;
}

void Dag::reset_progressive_audit() {
    historical_control_cursor_    = align_down20(current_section_.load());
    latest_audited_control_       = SectionId(-1);
    historical_audit_started_ms_  = 0;
    historical_recent_audit_done_ = false;
    clear_pending_progressive_audit();
    auto settings             = Utils::read_settings();
    settings.dag_audit_cursor = historical_control_cursor_.to_string();
    static_cast<void>(Utils::write_settings(settings));
}

std::optional<SectionId> Dag::invalid_recent_storage() const {
    if (first_saved_section_ < SectionId(0)) {
        return std::nullopt;
    }

    const auto tip        = current_section_.load();
    const auto floor      = std::max({ first_saved_section_, history_floor(), tip - SectionId(HOT_PACK_LAG - 1) });
    const auto boundary   = align_down20(floor);
    const auto start      = std::max(first_saved_section_, boundary);
    auto       interval   = start;
    std::string hashes;
    std::optional<std::string> previous_control;
    for (auto id = start; id <= tip; ++id) {
        const auto section = read_section(id);
        if (!section.has_value() && exists_section_file(id)) {
            return id;
        }
        if (section.has_value()
            && std::ranges::any_of(section.value().transactions, [&](const Transaction &transaction) {
                   const auto hash = transaction.hash();
                   return transaction.section() != id
                          || (hash != transaction.calculate_hash() && hash != transaction.calculate_hash_hex());
               })) {
            return id;
        }

        // Older stores omit empty sections. Closed controls still identify a missing nonempty section.
        const auto input = section.has_value() && !section.value().transactions.empty()
                               ? id.to_string() + section.value().calculate_hash()
                               : id.to_string();
        hashes += Utils::calculate_hash(input);

        if (!is_aligned20(id)) {
            continue;
        }
        const auto stored = section.has_value() ? section.value().control : std::nullopt;
        if (stored.has_value() && (id == SectionId(0) || previous_control.has_value())) {
            auto expected = Utils::calculate_hash(hashes);
            if (previous_control.has_value()) {
                expected = Utils::calculate_hash(previous_control.value() + expected);
            }
            if (stored.value() != network_control(id, expected)) {
                return interval;
            }
        }
        previous_control = stored;
        hashes.clear();
        interval = id + SectionId(1);
    }
    return std::nullopt;
}

std::optional<SectionId> Dag::invalid_control_in_window(const SectionId &from, const SectionId &to) {
    for (SectionId control_id = align_down20(from); control_id <= to; control_id += CONTROL_INTERVAL) {
        const auto stored = read_section(control_id);
        if (!stored.has_value() || !stored.value().control.has_value()) {
            return control_id;
        }
        // The control that the chain here begins with came with the signatures of a block, and the one before it is
        // not here
        if (const auto begins = base(); begins != nullptr && control_id == SectionId(begins->section)) {
            if (stored.value().control.value() != begins->control) {
                return control_id;
            }
            continue;
        }

        const auto  interval_from = control_id == SectionId(0) ? SectionId(0) : control_id - CONTROL_INTERVAL_DIFF;
        std::string section_hashes;
        for (SectionId section_id = interval_from; section_id <= control_id; ++section_id) {
            const auto section = read_section(section_id);
            if (!section.has_value()) {
                return interval_from;
            }
            const auto input = section->transactions.empty() ? section_id.to_string()
                                                             : section_id.to_string() + section->calculate_hash();
            section_hashes += Utils::calculate_hash(input);
        }

        auto expected = Utils::calculate_hash(section_hashes);
        if (control_id != SectionId(0)) {
            const auto previous = read_section(control_id - CONTROL_INTERVAL);
            if (!previous.has_value() || !previous.value().control.has_value()) {
                return interval_from;
            }
            expected = Utils::calculate_hash(previous.value().control.value() + expected);
        }
        if (stored.value().control.value() != network_control(control_id, expected)) {
            return interval_from;
        }
    }
    return std::nullopt;
}

std::optional<std::map<SectionId, std::string>> Dag::collect_repair_vote(
    const std::pair<SectionId, SectionId>  &range,
    const std::map<SectionId, std::string> &sections,
    const Responder                        &responder) {
    static constexpr std::uint64_t REPAIR_VOTE_TTL_MS = 30'000;
    static constexpr std::size_t   REPAIR_QUORUM      = 2;

    if (responder.identifiers().empty()) {
        return std::nullopt;
    }

    auto expected_section = range.first;
    for (const auto &[section_id, _] : sections) {
        if (section_id != expected_section) {
            return std::nullopt;
        }
        expected_section += SectionId(1);
    }
    if (sections.empty() || expected_section != range.second + SectionId(1)) {
        return std::nullopt;
    }

    std::map<SectionId, std::string> normalized_sections;
    std::string                      fingerprint_input;
    WireFormat::Scope                canonical_scope(WireFormat::Mode::Canonical);
    for (const auto &[section_id, bytes] : sections) {
        auto section = Json::deserialize<Section>(bytes);
        if (!section.has_value()) {
            return std::nullopt;
        }
        section.value().id = section_id;
        section.value().control.reset();
        auto normalized = Json::serialize(section.value());
        fingerprint_input += section_id.to_string();
        fingerprint_input += ':';
        fingerprint_input += std::to_string(normalized.size());
        fingerprint_input += ':';
        fingerprint_input += normalized;
        normalized_sections.insert_or_assign(section_id, std::move(normalized));
    }
    const auto fingerprint = Utils::calculate_hash(fingerprint_input);
    const auto range_key   = range.first.to_string() + ':' + range.second.to_string();
    const auto now         = Utils::current_date_ms();

    std::lock_guard lock(repair_votes_mutex_);
    for (auto range = repair_votes_.begin(); range != repair_votes_.end();) {
        std::erase_if(range->second, [&](const auto &vote) {
            return now - vote.second.created_at_ms >= REPAIR_VOTE_TTL_MS;
        });
        range = range->second.empty() ? repair_votes_.erase(range) : std::next(range);
    }

    auto &vote = repair_votes_[range_key][fingerprint];
    if (vote.sections.empty()) {
        vote.sections      = std::move(normalized_sections);
        vote.created_at_ms = now;
    }
    const auto &node_id = responder.node_id();
    const auto  voter   = !node_id.node_identifier.empty()
                              ? node_id.actor_id.to_string() + ':' + node_id.node_identifier
                              : *responder.identifiers().begin();
    vote.identifiers.insert(voter);

    // The quorum must degrade to the peers that exist. A client in a star topology
    // has exactly one connection; with a hard quorum of 2 its repair votes sat at
    // "1/2 matching peers" forever and the node stayed in Sync for the rest of its
    // life. A node with a single peer already trusts that peer for every ordinary
    // sync path — refusing its repair vote protects nothing.
    std::size_t capable = 0;
    for (const auto &identifier : node->network()->active_connection_identifiers()) {
        const auto meta = node->network()->peer_meta_for(identifier);
        if (meta.has_value() && meta->supports_dag_repair()) {
            ++capable;
        }
    }
    const auto effective_quorum = std::max<std::size_t>(1, std::min(REPAIR_QUORUM, capable));
    eWarning("[Dag] Repair vote for range {} has {}/{} matching peers",
             range_key,
             vote.identifiers.size(),
             effective_quorum);
    if (vote.identifiers.size() < effective_quorum) {
        return std::nullopt;
    }

    auto result = std::move(vote.sections);
    repair_votes_.erase(range_key);
    return result;
}

bool Dag::validate_repair_transaction(const Transaction                        &transaction,
                                      const std::set<Transaction>              &pending,
                                      bool                                      report_failure,
                                      const Balances                           *balances_before,
                                      bool                                      historical,
                                      bool                                     *dependency_missing,
                                      ExtraChain::Contracts::ContractExecution *contract_execution,
                                      bool                                      contract_executed) {
    if (dependency_missing != nullptr)
        *dependency_missing = false;
    const auto hash = transaction.hash();
    if (hash != transaction.calculate_hash() && hash != transaction.calculate_hash_hex()) {
        if (report_failure) {
            eWarning("[Dag] Repair transaction has an invalid hash: {}", transaction.hash());
        }
        return false;
    }
    if (transaction.type() == TransactionType::Genesis || transaction.type() == TransactionType::Balance) {
        const std::set<Transaction> empty;
        const auto                  frontier = transaction.section();
        const auto                  prove    = prove_transaction(transaction, empty, &pending, &frontier);
        if (report_failure && prove != TransactionProveError::NoError) {
            eWarning("[Dag] Repair transaction proof failed: prove={} tx={} sender={} section={} pending={}",
                     std::to_underlying(prove),
                     transaction.hash(),
                     transaction.sender().to_string(),
                     transaction.section().to_string(),
                     pending.size());
        }
        return prove == TransactionProveError::NoError;
    }
    if (is_system_record(transaction.type())) {
        const std::set<Transaction> empty;
        const auto                  frontier = transaction.section();
        const auto                  prove    = prove_transaction(transaction, empty, &pending, &frontier);
        return prove == TransactionProveError::NoError
               || (historical && prove == TransactionProveError::MiningProofRequired
                   && legacy_settlement(transaction, shadow_activation()));
    }
    if (Utils::is_container_empty(transaction.signature())) {
        if (report_failure) {
            eWarning("[Dag] Repair transaction has no signature: {}", transaction.hash());
        }
        return false;
    }
    const auto sender = node->actor_index()->read_actor_old(transaction.sender());
    if (sender.empty()) {
        if (report_failure) {
            eWarning("[Dag] Repair transaction has an unknown sender: tx={} sender={}",
                     transaction.hash(),
                     transaction.sender().to_string());
        }
        return false;
    }
    const auto signature_valid = [&] {
        if (transaction.consensus_intent().has_value()) {
            // History below the activation was finalized under earlier protocols too
            const auto activation = historical ? shadow_activation() : std::nullopt;
            if (activation.has_value() && transaction.section() < activation.value()) {
                return ExtraChain::Consensus::verify_materialized_intent(
                    transaction, Utils::to_base64(sender.key().public_key()), true);
            }
            return transaction.verify(sender);
        }
        const auto verified = sender.key().verify(hash, transaction.signature());
        return verified.has_value() && verified.value();
    }();
    if (!signature_valid) {
        if (report_failure) {
            eWarning("[Dag] Repair transaction has an invalid signature: tx={} sender={}",
                     transaction.hash(),
                     transaction.sender().to_string());
        }
        return false;
    }

    if (transaction.type() == TransactionType::Reward) {
        const auto section = transaction.section().to_int();
        // Legacy rewards belong only to requested history, before Shadow took control.
        return historical && section.has_value() && section.value() >= 0 && transaction.amount() > 0
               && transaction.sender() == transaction.receiver() && !transaction.consensus_intent().has_value()
               && (node->consensus() == nullptr
                   || !node->consensus()->controls_section(static_cast<std::uint64_t>(section.value())));
    }

    const std::set<Transaction> empty;
    const auto                  frontier = transaction.section();
    TransactionValidationFacts  facts {
         .hash               = hash,
         .hash_valid         = true,
         .sender_exists      = true,
         .signature_valid    = true,
         .contract_execution = contract_execution,
         .contract_executed  = contract_executed,
    };
    if (balances_before != nullptr) {
        auto token = transaction.token();
        if (transaction.type() == TransactionType::Conversion && transaction.meta().has_value()) {
            const auto source = TokenId::create(transaction.meta().value());
            if (!source.has_value())
                return false;
            token = source.value();
        }
        const auto balance   = balances_before->find({ transaction.sender(), token });
        facts.sender_balance = balance == balances_before->end() ? BigNumberFloat(0) : balance->second;
        const auto frozen    = balances_before->find({ transaction.sender(), frozen_mint_token() });
        facts.sender_frozen  = frozen == balances_before->end() ? BigNumberFloat(0) : frozen->second;
    }
    const auto prove =
        prove_transaction_with_facts(transaction, empty, &pending, nullptr, &frontier, &facts, false);
    if (dependency_missing != nullptr)
        *dependency_missing = prove == TransactionProveError::ContractDependencyMissing;
    if (report_failure && prove != TransactionProveError::NoError) {
        eWarning("[Dag] Repair transaction proof failed: prove={} tx={} sender={} section={} pending={}",
                 std::to_underlying(prove),
                 transaction.hash(),
                 transaction.sender().to_string(),
                 transaction.section().to_string(),
                 pending.size());
    }
    return prove == TransactionProveError::NoError;
}

std::optional<std::map<SectionId, std::string>> Dag::validated_repair_candidate(
    const std::map<SectionId, std::string> &peer_sections,
    const std::set<Transaction>            &prior) {
    std::map<SectionId, Section> candidate_sections;
    // Seed with the ancestors' transactions so a balance proof sees the funds they
    // already moved. For plain repair traffic `prior` is empty and nothing changes.
    std::set<Transaction> accepted_transactions = prior;

    for (const auto &[section_id, bytes] : peer_sections) {
        WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
        auto              candidate = Json::deserialize<Section>(bytes);
        if (!candidate.has_value()) {
            return std::nullopt;
        }
        candidate.value().id = section_id;

        candidate.value().control.reset();
        // Each transaction is proven with the rest of its moment already accepted
        const auto ordered = ExtraChain::Contracts::execution_order(candidate->transactions);
        for (std::size_t begin = 0; begin < ordered.size();) {
            const auto end = ExtraChain::Contracts::legacy_moment_end(ordered, begin);
            for (auto index = begin; index < end; ++index) {
                if (ordered[index]->section() != section_id) {
                    return std::nullopt;
                }
                accepted_transactions.insert(*ordered[index]);
            }
            for (auto index = begin; index < end; ++index) {
                const auto &transaction = *ordered[index];
                accepted_transactions.erase(transaction);
                const bool valid =
                    validate_repair_transaction(transaction, accepted_transactions, true, nullptr, true);
                accepted_transactions.insert(transaction);
                if (!valid) {
                    eWarning("[Dag] Reject repair candidate transaction {}", transaction.hash());
                    return std::nullopt;
                }
            }
            begin = end;
        }
        candidate_sections.insert_or_assign(section_id, std::move(candidate.value()));
    }

    std::map<SectionId, std::string> result;
    WireFormat::Scope                canonical_scope(WireFormat::Mode::Canonical);
    for (const auto &[section_id, section] : candidate_sections) {
        result.insert_or_assign(section_id, Json::serialize(section));
    }
    return result;
}

TransactionProveError Dag::validate_initial_transaction(const Transaction &transaction) const {
    const bool genesis = transaction.type() == TransactionType::Genesis;
    if (transaction.section() != SectionId(genesis ? 0 : 1)
        || (genesis && (transaction.amount() != 0 || transaction.receiver() != transaction.sender()))) {
        return genesis ? TransactionProveError::GenesisOnlyZeroSection
                       : TransactionProveError::BalanceOnlyFirstSection;
    }
    if (transaction.amount() < 0) {
        return TransactionProveError::AmountLessZero;
    }
    if (node->network_id().is_zero() || transaction.sender() != node->network_id()) {
        return TransactionProveError::InvalidSignature;
    }
    // The first section of an existing network holds an empty balance of the zero actor: it credits nobody
    if (transaction.receiver().is_zero() && transaction.amount() != 0) {
        return TransactionProveError::ReceiverZero;
    }
    if (transaction.hash() != transaction.calculate_hash()
        && transaction.hash() != transaction.calculate_hash_hex()) {
        return TransactionProveError::WrongHash;
    }
    const auto signer = node->actor_index()->read_actor_old(transaction.sender());
    if (signer.empty() || !transaction.verify(signer)) {
        return TransactionProveError::InvalidSignature;
    }
    return TransactionProveError::NoError;
}

std::optional<std::map<SectionId, std::string>> Dag::validated_sync_candidate(
    const std::map<SectionId, std::string> &peer_sections) {
    std::set<Transaction>            pending;
    std::map<SectionId, std::string> result;
    WireFormat::Scope                scope(WireFormat::Mode::Canonical);
    if (peer_sections.empty())
        return result;
    std::vector<ActorId> actors;
    for (const auto &[section_id, bytes] : peer_sections) {
        const auto candidate = Json::deserialize<Section>(bytes);
        if (!candidate.has_value())
            return std::nullopt;
        for (const auto &transaction : candidate.value().transactions) {
            actors.push_back(transaction.sender());
            actors.push_back(transaction.receiver());
        }
    }
    std::ranges::sort(actors, { }, &ActorId::to_string);
    actors.erase(std::unique(actors.begin(), actors.end()), actors.end());
    // Replaying cold history for each transaction makes a large first sync quadratic.
    auto balances = calculate_actors_balance(actors, peer_sections.begin()->first - 1);
    for (const auto &[section_id, bytes] : peer_sections) {
        auto candidate = Json::deserialize<Section>(bytes);
        if (!candidate.has_value()) {
            return std::nullopt;
        }
        auto local = read_section(section_id);
        if (local.has_value() && local.value().transactions == candidate.value().transactions) {
            for (const auto *transaction : ExtraChain::Contracts::execution_order(candidate.value().transactions))
                cache_.process_transaction(*transaction, balances);
            continue;
        }
        if (local.has_value()
            && (!transaction_section_is_open(current_section_.load(), section_id)
                || !std::ranges::includes(candidate.value().transactions,
                                          local.value().transactions,
                                          std::less<Transaction> {}))) {
            return std::nullopt;
        }
        // Each transaction is proven with the rest of its moment applied
        const auto ordered = ExtraChain::Contracts::execution_order(candidate.value().transactions);
        for (std::size_t begin = 0; begin < ordered.size();) {
            const auto end = ExtraChain::Contracts::legacy_moment_end(ordered, begin);
            for (auto index = begin; index < end; ++index) {
                if (ordered[index]->section() != section_id) {
                    return std::nullopt;
                }
            }
            const auto is_local = [&](const Transaction &transaction) {
                return local.has_value() && local.value().transactions.contains(transaction);
            };
            if (end == begin + 1) {
                const auto &transaction = *ordered[begin];
                if (!is_local(transaction)) {
                    if (!validate_repair_transaction(transaction, pending, true, &balances, true)) {
                        return std::nullopt;
                    }
                    pending.insert(transaction);
                }
                cache_.process_transaction(transaction, balances);
                begin = end;
                continue;
            }
            auto moment = balances;
            for (auto index = begin; index < end; ++index) {
                cache_.process_transaction(*ordered[index], moment);
            }
            for (auto index = begin; index < end; ++index) {
                const auto &transaction = *ordered[index];
                if (is_local(transaction)) {
                    continue;
                }
                auto before = moment;
                cache_.apply_transaction(transaction, before, true);
                if (!validate_repair_transaction(transaction, pending, true, &before, true)) {
                    return std::nullopt;
                }
            }
            for (auto index = begin; index < end; ++index) {
                if (!is_local(*ordered[index])) {
                    pending.insert(*ordered[index]);
                }
            }
            balances = std::move(moment);
            begin    = end;
        }
        candidate.value().control.reset();
        result.emplace(section_id, Json::serialize(candidate.value()));
    }
    return result;
}

std::vector<Transaction> Dag::unprovable_batch_transactions(const ExtraChain::Consensus::SectionBatchData &batch,
                                                            const std::set<Transaction> &staged_ancestors,
                                                            std::vector<Transaction>    *refused) {
    std::set<Transaction>    accepted_transactions = staged_ancestors;
    std::vector<Transaction> unprovable;
    auto overlay = contract_overlay_after({}, ExtraChain::Contracts::execution_order(staged_ancestors));
    if (!overlay.has_value())
        return {};
    ExtraChain::Contracts::ContractBatchUsage usage;
    ExtraChain::Contracts::ContractExecution  execution { .overlay = &overlay.value(), .usage = &usage };
    // The calls after a failed one name a state that does not exist; they are not the cause.
    bool contract_failed = false;
    for (const auto &section_data : batch.sections) {
        WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
        auto              candidate = Json::deserialize<Section>(section_data.second);
        if (!candidate.has_value()) {
            // An undecodable section is a batch problem, not an intent problem.
            return {};
        }
        for (const auto *ordered : ExtraChain::Contracts::execution_order(candidate->transactions)) {
            const auto &transaction     = *ordered;
            const bool  contract_intent = is_contract_intent(transaction);
            if (contract_intent && contract_failed)
                continue;
            bool dependency_missing = false;
            if (validate_repair_transaction(transaction,
                                            accepted_transactions,
                                            false,
                                            nullptr,
                                            false,
                                            &dependency_missing,
                                            contract_intent ? &execution : nullptr)) {
                accepted_transactions.insert(transaction);
            } else {
                if (dependency_missing)
                    return {};
                contract_failed = contract_failed || contract_intent;
                if (refused != nullptr && transaction.type() == TransactionType::Regular
                    && transaction.consensus_intent().has_value()) {
                    auto rejection = transaction;
                    rejection.set_type(TransactionType::TransferRejected);
                    rejection.update_hash();
                    if (validate_repair_transaction(rejection, accepted_transactions, false)) {
                        refused->push_back(transaction);
                        continue;
                    }
                }
                unprovable.push_back(transaction);
            }
        }
    }
    return unprovable;
}

std::expected<ExtraChain::Consensus::SectionBatchData, ExtraChain::Consensus::ConsensusError> Dag::
    build_shadow_batch(const SectionId &first_section,
                       const SectionId &last_section,
                       std::string      header_hash,
                       std::uint64_t    parent_time) {
    using namespace ExtraChain::Consensus;
    if (first_section < SectionId(0) || last_section < first_section
        || last_section - first_section >= CONTROL_INTERVAL) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }

    SectionBatchData  batch { .header_hash = std::move(header_hash) };
    std::uint64_t     payload_bytes = 0;
    WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
    for (auto section_id = first_section; section_id <= last_section; section_id += SectionId(1)) {
        auto section = read_section(section_id);
        if (!section.has_value()) {
            section = Section { .id = section_id, .transactions = {}, .control = std::nullopt };
        }
        section.value().id = section_id;
        section.value().control.reset();
        const auto bytes = Json::serialize(section.value());
        if (bytes.size() > std::numeric_limits<std::uint64_t>::max() - payload_bytes) {
            return std::unexpected(ConsensusError::DataTooLarge);
        }
        payload_bytes += bytes.size();
        for (const auto &transaction : section.value().transactions) {
            batch.manifest.transaction_hashes.push_back(consensus_transaction_hash(transaction));
        }
        const auto    section_text  = section_id.to_string();
        std::uint64_t section_value = 0;
        const auto    parsed =
            std::from_chars(section_text.data(), section_text.data() + section_text.size(), section_value);
        if (parsed.ec != std::errc {} || parsed.ptr != section_text.data() + section_text.size()) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        batch.sections.emplace_back(section_value, bytes);
    }

    const auto first_text = first_section.to_string();
    const auto last_text  = last_section.to_string();
    const auto first_parsed =
        std::from_chars(first_text.data(), first_text.data() + first_text.size(), batch.manifest.first_section);
    const auto last_parsed =
        std::from_chars(last_text.data(), last_text.data() + last_text.size(), batch.manifest.last_section);
    if (first_parsed.ec != std::errc {} || first_parsed.ptr != first_text.data() + first_text.size()
        || last_parsed.ec != std::errc {} || last_parsed.ptr != last_text.data() + last_text.size()) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }
    batch.manifest.transaction_root = calculate_transaction_root(batch.manifest.transaction_hashes);
    batch.manifest.data_root        = calculate_data_root(batch.sections);
    if (first_section != SectionId(0)) {
        const auto previous = read_control(first_section - SectionId(1));
        if (!previous.has_value()) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
        batch.manifest.previous_section_root = previous.value().control;
    }
    batch.manifest.payload_bytes = payload_bytes;
    batch.manifest.parent_time   = parent_time;
    return batch;
}

std::expected<ExtraChain::Consensus::SectionBatchData, ExtraChain::Consensus::ConsensusError> Dag::
    build_shadow_intent_batch(const SectionId                                          &first_section,
                              const SectionId                                          &last_section,
                              std::uint64_t                                             logical_time,
                              const std::vector<ExtraChain::Consensus::IntentEnvelope> &intents,
                              std::uint64_t                                             maximum_payload_bytes,
                              std::string                                               header_hash,
                              std::optional<std::string>                                previous_section_bytes,
                              std::string                                               previous_section_root,
                              std::vector<Transaction>                                  system_records,
                              std::vector<std::string>                                 *rejected_contracts,
                              std::vector<std::string>                                 *deferred_contracts,
                              const std::vector<Transaction>                           &staged_ancestors,
                              const std::string                                        &parent_hash,
                              const std::set<std::string>                              *refused_requests) {
    using namespace ExtraChain::Consensus;
    constexpr std::size_t MaximumTransactionsPerSection = 256;
    if (first_section < SectionId(0) || last_section < first_section
        || last_section - first_section >= CONTROL_INTERVAL
        || system_records.size() > 2
        || intents.size() + system_records.size() > MaximumTransactionsPerSection
                     * static_cast<std::size_t>(
                         (last_section - first_section + SectionId(1)).to_int().value_or(0))) {
        return std::unexpected(ConsensusError::DataTooLarge);
    }

    WireFormat::Scope     canonical_scope(WireFormat::Mode::Canonical);
    std::set<std::string> previous_hashes;
    if (first_section != SectionId(0)) {
        std::optional<Section> previous;
        if (previous_section_bytes.has_value()) {
            auto decoded = Json::deserialize<Section>(previous_section_bytes.value());
            if (decoded.has_value()) {
                previous = std::move(decoded.value());
            }
        } else {
            previous = read_section(first_section - SectionId(1));
        }
        if (!previous.has_value()) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
        previous.value().id = first_section - SectionId(1);
        previous_hashes     = previous.value().hashs();
    }

    std::vector<Section> sections;
    const auto           section_count =
        static_cast<std::size_t>((last_section - first_section + SectionId(1)).to_int().value_or(0));
    sections.reserve(section_count);
    for (std::size_t index = 0; index < section_count; ++index) {
        const auto section_id = first_section + SectionId(index);
        if (read_section(section_id).has_value()) {
            return std::unexpected(ConsensusError::UnsafeProposal);
        }
        sections.push_back(Section { .id = section_id, .transactions = {}, .control = std::nullopt });
    }

    for (const auto &record : system_records) {
        const bool valid = record.type() == TransactionType::MiningSettlement
                               ? decode_mining_settlement_transaction(record).has_value()
                               : decode_stake_release_transaction(record).has_value();
        if (record.section() != first_section || !valid || !sections.front().transactions.insert(record).second)
            return std::unexpected(ConsensusError::InvalidProof);
    }
    std::uint64_t encoded_payload_bytes = 0;
    for (const auto &section : sections) {
        const auto bytes = Json::serialize(section).size();
        if (bytes > maximum_payload_bytes - encoded_payload_bytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        encoded_payload_bytes += bytes;
    }
    std::size_t       included = 0;
    std::set<ActorId> blocked_senders;
    std::set<ActorId> refused_senders;
    auto overlay = contract_overlay_after(parent_hash, ExtraChain::Contracts::execution_order(staged_ancestors));
    if (!overlay.has_value())
        return std::unexpected(overlay.error());
    ExtraChain::Contracts::ContractBatchUsage usage;
    ExtraChain::Contracts::ContractExecution  execution { .overlay = &overlay.value(), .usage = &usage };
    std::optional<std::chrono::steady_clock::time_point> contracts_deadline;
    for (std::size_t index = 0; index < intents.size(); ++index) {
        if (blocked_senders.contains(intents[index].intent.sender))
            continue;
        const auto position      = included + system_records.size();
        const auto section_index = position / MaximumTransactionsPerSection;
        auto       materialized =
            materialize_intent(intents[index],
                               static_cast<std::uint64_t>(sections[section_index].id.to_int().value_or(0)),
                               logical_time,
                               previous_hashes);
        if (!materialized.has_value()) {
            return std::unexpected(materialized.error());
        }
        // The balance or the mining state refused this request when the batch was checked: it goes in as refused
        const auto operation = intents[index].intent.operation;
        if (refused_requests != nullptr
            && (operation == IntentOperation::Transfer || is_mining_state_operation(operation))
            && refused_requests->contains(hash_intent(intents[index].intent))) {
            // One refusal of a sender in a block: its next requests wait for the next block
            if (!refused_senders.insert(intents[index].intent.sender).second) {
                blocked_senders.insert(intents[index].intent.sender);
                continue;
            }
            materialized.value().set_type(operation == IntentOperation::Transfer ? TransactionType::TransferRejected
                                                                                 : TransactionType::MiningRejected);
            materialized.value().update_hash();
        }
        if (is_contract_operation(intents[index].intent.operation)) {
            // The next batch takes the requests that do not fit in the contract budget.
            const auto now = std::chrono::steady_clock::now();
            if (usage.full() || (contracts_deadline.has_value() && now >= contracts_deadline.value())) {
                blocked_senders.insert(intents[index].intent.sender);
                continue;
            }
            if (!contracts_deadline.has_value())
                contracts_deadline = now + CONTRACT_BUILD_TIME;
            const auto result = node->complete_contract_intent(materialized.value(), &execution);
            if (result != TransactionProveError::NoError) {
                auto *requests = result == TransactionProveError::ContractDependencyMissing ? deferred_contracts
                                                                                            : rejected_contracts;
                if (requests == nullptr)
                    return std::unexpected(result == TransactionProveError::ContractDependencyMissing
                                               ? ConsensusError::DataUnavailable
                                               : ConsensusError::InvalidIntent);
                requests->push_back(hash_intent(intents[index].intent));
                blocked_senders.insert(intents[index].intent.sender);
                continue;
            }
        }
        auto &transactions = sections[section_index].transactions;
        // Section JSON adds only the transaction and, for a nonempty array, a comma.
        const auto added_bytes =
            Json::serialize(materialized.value()).size() + static_cast<std::size_t>(!transactions.empty());
        if (added_bytes > maximum_payload_bytes - encoded_payload_bytes) {
            if (included == 0 && system_records.empty())
                return std::unexpected(ConsensusError::DataTooLarge);
            break;
        }
        if (!transactions.insert(materialized.value()).second)
            return std::unexpected(ConsensusError::InvalidIntent);
        encoded_payload_bytes += added_bytes;
        ++included;
        if ((position + 1) % MaximumTransactionsPerSection == 0 && section_index + 1 < sections.size()) {
            previous_hashes = sections[section_index].hashs();
        }
    }

    SectionBatchData  batch { .header_hash = std::move(header_hash) };
    std::uint64_t     payload_bytes = 0;
    for (const auto &section : sections) {
        const auto bytes = Json::serialize(section);
        if (bytes.size() > maximum_payload_bytes - payload_bytes) {
            return std::unexpected(ConsensusError::DataTooLarge);
        }
        payload_bytes += bytes.size();
        for (const auto &transaction : section.transactions) {
            batch.manifest.transaction_hashes.push_back(consensus_transaction_hash(transaction));
        }
        const auto section_value = section.id.to_int();
        if (!section_value.has_value() || section_value.value() < 0) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        batch.sections.emplace_back(static_cast<std::uint64_t>(section_value.value()), bytes);
    }

    if (payload_bytes != encoded_payload_bytes)
        return std::unexpected(ConsensusError::InvalidRoot);

    const auto first_value = first_section.to_int();
    const auto last_value  = last_section.to_int();
    if (!first_value.has_value() || !last_value.has_value() || first_value.value() < 0 || last_value.value() < 0) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }
    batch.manifest.first_section    = static_cast<std::uint64_t>(first_value.value());
    batch.manifest.last_section     = static_cast<std::uint64_t>(last_value.value());
    batch.manifest.transaction_root = calculate_transaction_root(batch.manifest.transaction_hashes);
    batch.manifest.data_root        = calculate_data_root(batch.sections);
    if (first_section != SectionId(0)) {
        if (previous_section_root.empty()) {
            const auto previous = read_control(first_section - SectionId(1));
            if (!previous.has_value()) {
                return std::unexpected(ConsensusError::DataUnavailable);
            }
            previous_section_root = previous.value().control;
        }
        batch.manifest.previous_section_root = std::move(previous_section_root);
    }
    batch.manifest.payload_bytes = payload_bytes;
    batch.manifest.parent_time   = logical_time;
    if (usage.transactions != 0)
        keep_contract_overlay(built_batch_key(parent_hash, batch.manifest), std::move(overlay.value()));
    return batch;
}

std::expected<std::string, ExtraChain::Consensus::ConsensusError> Dag::shadow_batch_section_root(
    const ExtraChain::Consensus::SectionBatchData &batch) const {
    using ExtraChain::Consensus::ConsensusError;
    std::string       section_hashes;
    WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
    for (const auto &[section_value, bytes] : batch.sections) {
        auto section = Json::deserialize<Section>(bytes);
        if (!section.has_value()) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        section.value().id = SectionId(section_value);
        const auto input   = section.value().transactions.empty()
                                 ? section.value().id.to_string()
                                 : section.value().id.to_string() + section.value().calculate_hash();
        section_hashes += Utils::calculate_hash(input);
    }
    auto root = Utils::calculate_hash(section_hashes);
    if (batch.manifest.first_section != 0) {
        if (batch.manifest.previous_section_root.empty()) {
            return std::unexpected(ConsensusError::InvalidParent);
        }
        root = Utils::calculate_hash(batch.manifest.previous_section_root + root);
    }
    return root;
}

std::expected<void, ExtraChain::Consensus::ConsensusError> Dag::validate_shadow_batch(
    const ExtraChain::Consensus::Proposal         &proposal,
    const ExtraChain::Consensus::SectionBatchData &batch,
    std::uint64_t                                  maximum_batch_bytes,
    std::set<Transaction>                          staged_ancestors) {
    using namespace ExtraChain::Consensus;
    if (batch.header_hash != hash_header(proposal.header)
        || hash_batch_manifest(batch.manifest) != proposal.header.batch_root
        || hash_batch_manifest(batch.manifest) != hash_batch_manifest(proposal.batch)
        || batch.manifest.payload_bytes > maximum_batch_bytes
        || batch.manifest.transaction_hashes.size() > ShadowSectionInterval * 256
        || batch.manifest.first_section > batch.manifest.last_section
        || batch.manifest.last_section - batch.manifest.first_section >= CONTROL_INTERVAL_MOD
        || batch.sections.size() != batch.manifest.last_section - batch.manifest.first_section + 1
        || calculate_data_root(batch.sections) != batch.manifest.data_root) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }

    std::vector<Section> sections;
    std::string          section_hashes;
    sections.reserve(batch.sections.size());
    std::vector<std::string> transaction_hashes;
    std::uint64_t            payload_bytes    = 0;
    std::uint64_t            expected_section = batch.manifest.first_section;
    WireFormat::Scope        canonical_scope(WireFormat::Mode::Canonical);
    for (const auto &[section_value, bytes] : batch.sections) {
        if (section_value != expected_section || bytes.size() > maximum_batch_bytes - payload_bytes) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        payload_bytes += bytes.size();
        auto section = Json::deserialize<Section>(bytes);
        if (!section.has_value() || section.value().transactions.size() > 256) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        const auto section_id = SectionId(section_value);
        section.value().id    = section_id;
        section.value().control.reset();
        if (Json::serialize(section.value()) != bytes
            || std::ranges::any_of(section.value().transactions, [&](const auto &transaction) {
                   return transaction.section() != section_id;
               })) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        for (const auto &transaction : section.value().transactions) {
            transaction_hashes.push_back(consensus_transaction_hash(transaction));
        }
        const auto root_input = section.value().transactions.empty()
                                    ? section_id.to_string()
                                    : section_id.to_string() + section.value().calculate_hash();
        section_hashes += Utils::calculate_hash(root_input);
        sections.push_back(std::move(section.value()));
        ++expected_section;
    }
    if (payload_bytes != batch.manifest.payload_bytes || transaction_hashes != batch.manifest.transaction_hashes
        || calculate_transaction_root(transaction_hashes) != batch.manifest.transaction_root) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }
    auto expected_root = Utils::calculate_hash(section_hashes);
    if (batch.manifest.first_section != 0) {
        if (batch.manifest.previous_section_root.empty()) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        expected_root = Utils::calculate_hash(batch.manifest.previous_section_root + expected_root);
    }
    if (expected_root != proposal.header.section_root) {
        return std::unexpected(ConsensusError::InvalidRoot);
    }
    std::vector<ActorId> actors;
    bool                 needs_balances = false;
    for (const auto &section : sections) {
        for (const auto &transaction : section.transactions) {
            actors.push_back(transaction.sender());
            needs_balances |= transaction.type() == TransactionType::Regular
                              || transaction.type() == TransactionType::TransferRejected
                              || transaction.type() == TransactionType::Burn
                              || transaction.type() == TransactionType::Repeatable
                              || transaction.type() == TransactionType::Conversion
                              || transaction.type() == TransactionType::Unknown;
        }
    }
    auto balance_frontier = SectionId(batch.manifest.first_section);
    for (const auto &transaction : staged_ancestors) {
        if (transaction.section() < 0 || transaction.section() >= SectionId(batch.manifest.first_section))
            return std::unexpected(ConsensusError::InvalidParent);
        balance_frontier = std::min(balance_frontier, transaction.section());
    }
    Balances balances;
    if (needs_balances) {
        std::ranges::sort(actors, { }, &ActorId::to_string);
        actors.erase(std::unique(actors.begin(), actors.end()), actors.end());
        // Exclude stored batch effects, then apply each accepted transaction once.
        balances = calculate_actors_balance(actors, balance_frontier - 1);
        for (const auto *transaction : ExtraChain::Contracts::execution_order(staged_ancestors))
            cache_.process_transaction(*transaction, balances);
    }
    // The header hash binds the batch and its ancestors, so one check of the calls is enough.
    bool contracts_executed = contract_overlay_of(batch.header_hash).has_value();
    if (!contracts_executed) {
        const auto key = built_batch_key(proposal.parent_certificate.header_hash, batch.manifest);
        if (auto built = contract_overlay_of(key); built.has_value()) {
            drop_contract_overlay(key);
            keep_contract_overlay(batch.header_hash, std::move(built.value()));
            contracts_executed = true;
        }
    }
    ExtraChain::Contracts::ContractOverlay    overlay;
    ExtraChain::Contracts::ContractBatchUsage usage;
    ExtraChain::Contracts::ContractExecution  execution { .overlay = &overlay, .usage = &usage };
    if (!contracts_executed) {
        auto after_parent = contract_overlay_after(proposal.parent_certificate.header_hash,
                                                   ExtraChain::Contracts::execution_order(staged_ancestors));
        if (!after_parent.has_value())
            return std::unexpected(after_parent.error());
        overlay = std::move(after_parent.value());
    }
    std::set<Transaction> accepted_transactions = std::move(staged_ancestors);
    for (const auto &section : sections) {
        for (const auto *transaction : ExtraChain::Contracts::execution_order(section.transactions)) {
            const bool contract_intent    = is_contract_intent(*transaction);
            bool       dependency_missing = false;
            if (!validate_repair_transaction(*transaction,
                                             accepted_transactions,
                                             true,
                                             needs_balances ? &balances : nullptr,
                                             false,
                                             &dependency_missing,
                                             contract_intent && !contracts_executed ? &execution : nullptr,
                                             contract_intent && contracts_executed)) {
                return std::unexpected(dependency_missing ? ConsensusError::DataUnavailable
                                                          : ConsensusError::InvalidRoot);
            }
            if (needs_balances)
                cache_.process_transaction(*transaction, balances);
            accepted_transactions.insert(*transaction);
        }
    }
    if (!contracts_executed && !overlay.records().empty())
        keep_contract_overlay(batch.header_hash, std::move(overlay));
    return {};
}

std::expected<void, ExtraChain::Consensus::ConsensusError> Dag::install_shadow_batch(
    const ExtraChain::Consensus::Proposal         &proposal,
    const ExtraChain::Consensus::SectionBatchData &batch,
    std::uint64_t                                  maximum_batch_bytes,
    const std::string                             &proof_hash) {
    WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
    using ExtraChain::Consensus::ConsensusError;
    // Writes the last state of each contract that the batch changed. After a stop between the
    // section write and these writes some contracts are behind: they replay the stored calls.
    const auto commit_contract_intents =
        [&](const std::map<SectionId, std::string> &sections) -> std::expected<void, ConsensusError> {
        std::vector<Transaction> transactions;
        for (const auto &[_, bytes] : sections) {
            const auto section = Json::deserialize<Section>(bytes);
            if (!section.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            transactions.insert(transactions.end(),
                                section.value().transactions.begin(),
                                section.value().transactions.end());
        }
        const auto results = contract_results(ExtraChain::Contracts::execution_order(transactions));
        if (results.empty())
            return {};
        auto &contracts = *node->contract_manager();
        if (auto overlay = contract_overlay_of(batch.header_hash); overlay.has_value()) {
            std::set<std::string> changed;
            for (const auto &[contract_id, _] : results)
                changed.insert(contract_id);
            overlay->retain(changed);
            const auto committed = contracts.commit(overlay.value());
            if (!committed.has_value())
                eWarning("[Dag] Contract states of a batch were not written: {}", committed.error().detail);
        }
        for (const auto &[contract_id, expected] : results) {
            const auto stored = [&]() -> std::optional<ExtraChain::Contracts::StateRevision> {
                const auto record = contracts.inspect(contract_id);
                if (!record.has_value())
                    return std::nullopt;
                return record->versions.at(record->active_version - 1).revisions.back();
            };
            auto current = stored();
            if (!current.has_value() || current->revision < expected.first) {
                const auto refreshed = contracts.refresh(contract_id);
                if (!refreshed.has_value())
                    eWarning("[Dag] Contract {} cannot be replayed: {}", contract_id, refreshed.error().detail);
                current = stored();
            }
            if (!current.has_value() || current->revision < expected.first
                || (current->revision == expected.first && current->state_hash != expected.second)) {
                eWarning("[Dag] Contract {} of a final batch is at revision {}, the batch needs {}",
                         contract_id,
                         current.has_value() ? current->revision : 0,
                         expected.first);
                return std::unexpected(ConsensusError::StorageFailure);
            }
        }
        drop_contract_overlay(batch.header_hash);
        return {};
    };

    std::map<SectionId, std::string> canonical_sections;
    for (const auto &[section, bytes] : batch.sections) {
        canonical_sections.insert_or_assign(SectionId(section), bytes);
    }
    const auto last_control = read_control(SectionId(batch.manifest.last_section));
    bool       already_installed =
        last_control.has_value() && last_control.value().control == proposal.header.section_root;
    if (already_installed) {
        for (const auto &[section_id, expected] : canonical_sections) {
            auto stored = read_section(section_id);
            if (!stored.has_value()) {
                already_installed = false;
                break;
            }
            stored.value().control.reset();
            if (Json::serialize(stored.value()) != expected) {
                already_installed = false;
                break;
            }
        }
    }
    if (already_installed) {
        const auto contracts_committed = commit_contract_intents(canonical_sections);
        if (!contracts_committed.has_value()) {
            return std::unexpected(contracts_committed.error());
        }
        if (cache_.section() < SectionId(batch.manifest.last_section)) {
            cache_.check_and_update_cache_thread(current_section_.load());
        }
        return {};
    }

    const auto validated = validate_shadow_batch(proposal, batch, maximum_batch_bytes);
    if (!validated.has_value()) {
        eWarning("[Dag] Final batch {} (sections {}..{}) failed validation: {}",
                 batch.header_hash.substr(0, 12),
                 batch.manifest.first_section,
                 batch.manifest.last_section,
                 std::to_underlying(validated.error()));
        return std::unexpected(validated.error());
    }
    if (!is_admission_worker()) {
        flush_admission();
    }
    std::unique_lock<std::recursive_mutex> save_lock(save_mutex_);

    auto       sections           = std::move(canonical_sections);
    const auto first              = sections.begin()->first;
    const auto last               = sections.rbegin()->first;
    auto       recovery_incidents = recovery_journal_ == nullptr ? std::vector<DagRecoveryIncident> {}
                                                                 : recovery_journal_->pending_in_range(first, last);
    std::erase_if(recovery_incidents, [](const auto &incident) {
        return incident.stage == DagRecoveryStage::Failed;
    });
    if (recovery_journal_) {
        for (const auto &incident : recovery_incidents) {
            if (incident.stage != DagRecoveryStage::Failed) {
                static_cast<void>(recovery_journal_->advance(incident.id,
                                                             DagRecoveryStage::Repairing,
                                                             proposal.header.section_root,
                                                             proof_hash));
            }
        }
    }
    // A repair writes history the balance cache covers again, mostly with the same transactions: the cache stays
    // right then, and its rebuild from the first section held this thread for the whole chain
    bool cached_history_changed = false;
    if (recovery_incidents.empty()) {
        const auto cached = cache_.section();
        for (const auto &[section_id, bytes] : sections) {
            if (section_id > cached) {
                break;
            }
            const auto stored  = read_section(section_id);
            const auto written = Json::deserialize<Section>(bytes);
            if (!stored.has_value() || !written.has_value() || stored.value().hashs() != written.value().hashs()) {
                cached_history_changed = true;
                break;
            }
        }
    }
    const auto previous_control  = read_control(last);
    auto       finalized_section = Json::deserialize<Section>(sections.at(last));
    if (!finalized_section.has_value()) {
        return std::unexpected(ConsensusError::StorageFailure);
    }
    finalized_section.value().control = proposal.header.section_root;
    sections.insert_or_assign(last, Json::serialize(finalized_section.value()));
    const auto committed_first =
        first_saved_section_ < SectionId(0) ? first : std::min(first_saved_section_, first);
    // Local sections above a final one are another branch when the history under the cache differs from it: a
    // validator back from light mode rebuilt its balance cache over 3000 of them for 2.5 min on each final block
    const bool other_branch   = cached_history_changed && current_section_.load() > last;
    const auto committed_last = other_branch ? last : std::max(current_section_.load(), last);
    if (other_branch) {
        eInfo("[Dag] Sections {}..{} are of another branch than the final section {}: the current section is {}",
              (last + SectionId(1)).to_string(),
              current_section_.load().to_string(),
              last.to_string(),
              last.to_string());
    }
    {
        std::unique_lock<std::shared_mutex> section_lock(section_mutex_);
        if (!hot_section_store_ || !hot_section_store_->is_open()
            || !hot_section_store_->commit_batch(sections, std::pair { committed_first, committed_last })) {
            eWarning("[Dag] Final sections {}..{} were not written to the hot store", first.to_string(), last.to_string());
            return std::unexpected(ConsensusError::StorageFailure);
        }
    }

    first_saved_section_ = committed_first;
    current_section_     = committed_last;
    history_revision_.fetch_add(1, std::memory_order_release);
    if (!previous_control.has_value() || previous_control.value().control != proposal.header.section_root) {
        clear_controls(last + SectionId(1));
    }
    if (control_index_) {
        control_index_->put(last, proposal.header.section_root);
    }
    if (recovery_incidents.empty() && first <= cache_.section() && cached_history_changed) {
        // Rebuilding the cache walks the controls, which takes
        // controls_generation_mutex_ and then save_mutex_. Holding save_mutex_
        // across that call inverts the order against every control generation
        // running concurrently, and the two sides deadlock. The sections are
        // already written at this point, so the lock has done its job.
        save_lock.unlock();
        cache_.reset_db();
        cache_.init_db();
        cache_.check_and_update_cache_thread(current_section_.load());
        save_lock.lock();
    }
    if (chain_index_enabled_ && chain_index_) {
        for (const auto &[section_id, bytes] : sections) {
            auto section = Json::deserialize<Section>(bytes);
            if (!section.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            // The section JSON has no number.
            section.value().id = section_id;
            chain_index_->on_section_written(section.value());
        }
        chain_index_->flush();
    }
    const auto contracts_committed = commit_contract_intents(sections);
    if (!contracts_committed.has_value()) {
        return std::unexpected(contracts_committed.error());
    }
    if (!recovery_incidents.empty()) {
        // Replaying repaired state ends up rebuilding the cache too, so it needs the
        // same lock order as the branches below: controls first, save second.
        save_lock.unlock();
        if (!replay_repaired_state(first, last, proposal.header.section_root, proof_hash)) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
    }
    if (recovery_incidents.empty() && first > cache_.section()) {
        // Same lock-order inversion as above.
        save_lock.unlock();
        cache_.check_and_update_cache_thread(current_section_.load());
    }
    if (save_lock.owns_lock()) {
        save_lock.unlock();
    }
    // Validation of the next batch reads the token imports of this one; the cache pass
    // reaches these sections only CACHE_LAG_SECTIONS later.
    std::vector<Transaction> installed;
    for (const auto &[_, bytes] : sections) {
        const auto section = Json::deserialize<Section>(bytes);
        if (!section.has_value()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        installed.insert(installed.end(),
                         section.value().transactions.begin(),
                         section.value().transactions.end());
    }
    const auto ordered = ExtraChain::Contracts::execution_order(installed);
    cache_.index_contract_transactions(ordered);
    for (const auto *entry : ordered) {
        const auto &transaction = *entry;
        // Legacy admission reaches the token registry through check_self; a finalized
        // batch does not pass it, so a token created under Shadow never got its row.
        if (transaction.type() == TransactionType::ContractDeploy
            || (transaction.type() == TransactionType::ContractCall && transaction.meta().has_value()
                && transaction.meta()->find("\"legacy_migration\"") != std::string::npos)) {
            boost::asio::post(node->serial_executor(), [node = node, transaction] {
                node->selfTxInitContractAdded(transaction);
            });
        }
    }
    // Legacy admission told the wallet of its transactions through check_self; a finalized batch tells it here.
    // Only a block of the last minutes counts: a node that catches up passes thousands of old heights, and the
    // wallet reads those from the index
    constexpr std::uint64_t recent_block_ms = 2 * 60 * 1000;
    if (proposal.header.logical_time + recent_block_ms >= Utils::current_date_ms()) {
        const auto accounts = node->account_controller()->accounts_ids();
        for (const auto &transaction : installed) {
            const bool own = std::ranges::any_of(accounts, [&](const ActorId &actor) {
                return transaction.sender() == actor || transaction.receiver() == actor;
            });
            if (own) {
                transaction_cache_.add(transaction);
            }
        }
    }
    update_range(true);
    // Finality writes every live section here: without this a validator and a phone packed only when a sync check
    // ran, hours of sections at once
    try_pack_hot();
    return {};
}

std::optional<std::pair<SectionId, SectionId>> Dag::save_transactions(const std::set<Transaction> &transactions) {
    cache_.invalidate_live_balances();
    if (transactions.empty()) {
        return std::nullopt;
    }
    // Same section RMW race as save_transaction — serialize the batch too.
    std::unique_lock<std::recursive_mutex> save_lock(save_mutex_);

    bool                     all_saved   = true;
    bool                     has_changes = false;
    SectionId                min_section = SectionId(-1);
    SectionId                max_section;
    std::optional<SectionId> invalid_controls_from;

    auto it = transactions.begin();
    while (it != transactions.end()) {
        const SectionId section_id = it->section();

        if (min_section == SectionId(-1)) {
            min_section = section_id;
            max_section = section_id;
        } else {
            if (section_id < min_section)
                min_section = section_id;
            if (section_id > max_section)
                max_section = section_id;
        }

        // from first to last
        const auto first = it;
        auto       last  = it;
        while (last != transactions.end() && last->section() == section_id)
            ++last;

        // create or load
        auto    section_local = this->read_section(section_id);
        bool    created       = !section_local.has_value();
        Section section       = created ? Section { .id = section_id, .transactions = {} } : *section_local;

        const size_t old_size = section.transactions.size();
        section.transactions.insert(first, last);
        const size_t new_size = section.transactions.size();

        const bool changed = (new_size != old_size);
        if (changed) {
            has_changes = true;
            if (section_id <= current_section_.load()
                && (!invalid_controls_from.has_value() || section_id < invalid_controls_from.value())) {
                invalid_controls_from = section_id;
            }
        }

        // Invalidate control if section changed (new transactions added)
        if (changed && section.control.has_value()) {
            section.control = std::nullopt;
            if (control_index_)
                control_index_->erase(section.id);
        }

        set_current_section(section_id);
        if (created) {
            if (mode_ == DagMode::Light && section_id == SectionId(0)) {
                node->actor_index()->set_network_id(first->sender());
                all_saved &= write_section(section).has_value();
                it = last;
                continue;
            }
        } else {
            if (first_saved_section_ == SectionId(-1) && section_id >= SectionId(0)) {
                if (mode_ == DagMode::Full || (mode_ == DagMode::Light && section_id != SectionId(0))) {
                    first_saved_section_ = section_id;
                    eLog("[Dag] Updated first_saved_section to {}", first_saved_section_);
                }
            }
        }

        //
        if (created && first_saved_section_ == SectionId(-1) && section_id >= SectionId(0)) {
            if (mode_ == DagMode::Full || (mode_ == DagMode::Light && section_id != SectionId(0))) {
                first_saved_section_ = section_id;
                eLog("[Dag] Updated first_saved_section to {}", first_saved_section_);
            }
        }

        const bool section_saved = write_section(section).has_value();
        all_saved &= section_saved;
        if (section_saved && changed) {
            for (auto transaction = first; transaction != last; ++transaction) {
                cache_.index_contract_transaction(*transaction);
            }
        }
        it = last;
    }

    if (invalid_controls_from.has_value()) {
        invalidate_control_chain_from(invalid_controls_from.value());
    }

    const auto cache_section = current_section_.load();
    save_lock.unlock();

    if (!all_saved)
        return std::nullopt;

    if (has_changes)
        cache_.check_and_update_cache_thread(cache_section);

    // if (has_changes)
    //     eTemp("[Dag] Saved sections from {} to {} with changes", min_section, max_section);
    // else
    //     eTemp("[Dag] Saved sections from {} to {} - no changes", min_section, max_section);

    return std::make_pair(min_section, max_section);
}

TransactionProveError Dag::prove_transaction(const Transaction           &tx,
                                             const std::set<Transaction> &transactions,
                                             const std::set<Transaction> *pending_transactions,
                                             const SectionId             *validation_frontier,
                                             bool                         stage_contract_change) {
    return prove_transaction_with_facts(tx,
                                        transactions,
                                        pending_transactions,
                                        nullptr,
                                        validation_frontier,
                                        nullptr,
                                        stage_contract_change);
}

TransactionProveError Dag::prove_transaction_with_facts(const Transaction           &tx,
                                                        const std::set<Transaction> &transactions,
                                                        const std::set<Transaction> *pending_transactions,
                                                        const std::unordered_set<std::string> *pending_hashes,
                                                        const SectionId                       *validation_frontier,
                                                        const TransactionValidationFacts      *facts,
                                                        bool stage_contract_change) {
    if (tx.type() == TransactionType::Reward)
        return TransactionProveError::MiningProofRequired;

    if (tx.type() == TransactionType::Genesis || tx.type() == TransactionType::Balance) {
        return validate_initial_transaction(tx);
    }

    // Keep the same bounded admission window for the stored or staged frontier.
    const auto current = validation_frontier != nullptr ? *validation_frontier : current_section_.load();
    if (!transaction_section_is_open(current, tx.section())) {
        return TransactionProveError::TooSectionDiff;
    }

    // Validate transaction amount
    if (tx.amount() == BigNumberFloat(0) && !is_contract_transaction(tx.type())
        && !is_token_migration_transaction(tx.type()) && !is_epoch_change_transaction(tx.type())
        && !is_mining_request(tx.type()) && !is_system_record(tx.type())
        && tx.type() != TransactionType::IntentCancel && tx.type() != TransactionType::ContractRejected
        && tx.type() != TransactionType::MiningRejected) {
        return TransactionProveError::AmountZero;
    }

    if (tx.amount() < 0) {
        return TransactionProveError::AmountLessZero;
    }

    // Get sender and receiver IDs
    ActorId        targetSender   = tx.sender();
    ActorId        targetReceiver = tx.receiver();

    // Check if transaction involves the node's own accounts
    // if (tx.type() != TransactionType::Repeatable) {
    //     const auto accounts = node->accountController()->accountsIds();
    //     for (const auto &accountId : accounts) {
    //         if (targetSender == accountId || targetReceiver == accountId) {
    //             return TransactionProveError::SelfPleasure;
    //         }
    //     }
    // }

    // Verify transaction hash integrity.
    // A transaction from a legacy peer will carry a hash computed in the old hex
    // form — accept either the new canonical decimal hash or the legacy one.
    const auto  stored_hash      = facts == nullptr ? tx.hash() : std::string();
    const auto &transaction_hash = facts == nullptr ? stored_hash : facts->hash;
    const auto  hash_valid =
        facts != nullptr ? facts->hash_valid
                          : transaction_hash == tx.calculate_hash() || transaction_hash == tx.calculate_hash_hex();
    if (!hash_valid) {
        return TransactionProveError::WrongHash;
    }

    if (!legacy_time_valid(tx)) {
        return TransactionProveError::WrongHash;
    }

    const bool pending_duplicate =
        pending_hashes != nullptr ? pending_hashes->contains(transaction_hash)
                                  : pending_transactions != nullptr
                                        && std::ranges::any_of(*pending_transactions, [&](const auto &pending) {
                                               return pending.hash() == transaction_hash;
                                           });
    const bool stored_duplicate = std::ranges::any_of(transactions, [&](const auto &existing) {
        return existing.hash() == transaction_hash;
    });
    if (pending_duplicate || stored_duplicate) {
        return TransactionProveError::Duplicate;
    }

    if (is_system_record(tx.type()))
        return node->consensus() != nullptr && node->consensus()->verify_mining_transaction(tx)
                   ? TransactionProveError::NoError
                   : TransactionProveError::MiningProofRequired;

    // Validate sender
    if (targetSender.is_zero()) {
        return TransactionProveError::SenderZero;
    }

    Actor<KeyPublic> senderActor;
    const auto       sender_exists = [&]() {
        if (facts != nullptr && facts->sender_exists.has_value())
            return facts->sender_exists.value();
        senderActor = node->actor_index()->read_actor_old(targetSender);
        return !senderActor.empty();
    }();
    if (!sender_exists) {
        return TransactionProveError::SenderNotExists;
    }

    // Hash integrity was checked above against both supported encodings. Verify
    // the signature over the stored hash once. Transaction::verify() must
    // derive both hashes because it is also a standalone API; doing that here
    // repeated hashing and made every legacy-signed transaction pay for a
    // failed canonical Ed25519 verification before the successful legacy one.
    const auto verify_stored_hash = [&]() {
        if (facts != nullptr && facts->signature_valid.has_value())
            return facts->signature_valid.value();
        if (tx.consensus_intent().has_value()) {
            return tx.verify(senderActor);
        }
        const auto result = senderActor.key().verify(transaction_hash, tx.signature());
        return result.has_value() && *result;
    };

    // The mining state replay checks that a refused request fails there
    if (tx.type() == TransactionType::IntentCancel || tx.type() == TransactionType::MiningRejected) {
        return tx.consensus_intent().has_value() && verify_stored_hash() ? TransactionProveError::NoError
                                                                         : TransactionProveError::InvalidSignature;
    }

    if (tx.type() == TransactionType::ContractRejected) {
        if (!tx.consensus_intent().has_value() || !verify_stored_hash())
            return TransactionProveError::InvalidSignature;
        if (facts != nullptr && facts->contract_executed)
            return TransactionProveError::NoError;
        return node->verify_contract_rejection(tx, facts == nullptr ? nullptr : facts->contract_execution);
    }

    if (tx.type() == TransactionType::TransferRejected) {
        if (!tx.consensus_intent().has_value() || !verify_stored_hash())
            return TransactionProveError::InvalidSignature;
        // A leader refuses a transfer only when the balance does not cover it on this state too
        auto transfer = tx;
        transfer.set_type(TransactionType::Regular);
        transfer.update_hash();
        std::optional<TransactionValidationFacts> transfer_facts;
        if (facts != nullptr) {
            transfer_facts                  = *facts;
            transfer_facts->hash            = transfer.hash();
            transfer_facts->hash_valid      = true;
            transfer_facts->signature_valid = true;
        }
        const auto result = prove_transaction_with_facts(transfer,
                                                         transactions,
                                                         pending_transactions,
                                                         pending_hashes,
                                                         validation_frontier,
                                                         transfer_facts.has_value() ? &transfer_facts.value() : nullptr,
                                                         false);
        return result == TransactionProveError::SenderBalanceBelowZero ? TransactionProveError::NoError
                                                                        : TransactionProveError::TransferCovered;
    }

    if (is_mining_request(tx.type())) {
        if (node->consensus() == nullptr || !node->consensus()->verify_mining_transaction(tx))
            return TransactionProveError::MiningProofRequired;
        return verify_stored_hash() ? TransactionProveError::NoError : TransactionProveError::InvalidSignature;
    }

    if (tx.type() == TransactionType::EpochChange) {
        if (tx.amount() != 0 || !tx.token().is_zero() || !tx.meta().has_value() || tx.meta()->empty()
            || tx.meta()->size() > 256 * 1024 || Utils::is_container_empty(tx.signature())
            || !tx.consensus_intent().has_value()) {
            return TransactionProveError::InvalidContractPayload;
        }
        return verify_stored_hash() ? TransactionProveError::NoError : TransactionProveError::InvalidSignature;
    }

    if (tx.type() == TransactionType::TokenMigration) {
        if (targetReceiver.is_zero() || targetSender == targetReceiver || tx.token().is_zero()
            || !tx.meta().has_value() || tx.meta()->size() > 64 * 1024
            || Utils::is_container_empty(tx.signature())) {
            return TransactionProveError::TokenMigrationInvalid;
        }
        const auto receiver_actor = node->actor_index()->read_actor_old(targetReceiver);
        if (receiver_actor.empty()) {
            return TransactionProveError::ContractDependencyMissing;
        }
        if (!verify_stored_hash()) {
            return TransactionProveError::InvalidSignature;
        }
        return node->token_manager()->validate_migration_plan(tx);
    }

    if (is_contract_transaction(tx.type())) {
        if (tx.amount() != 0 || tx.meta().value_or("").empty()
            || tx.meta()->size() > (tx.consensus_intent().has_value()
                                        ? ExtraChain::Consensus::MaximumContractMetadataBytes
                                        : 1024 * 1024)
            || targetReceiver.is_zero() || targetSender == targetReceiver || !tx.token().is_zero()) {
            return TransactionProveError::InvalidContractPayload;
        }

        auto receiver_actor = node->actor_index()->read_actor_old(targetReceiver);
        if (receiver_actor.empty()) {
            return tx.type() == TransactionType::ContractDeploy ? TransactionProveError::ContractDependencyMissing
                                                                : TransactionProveError::ReceiverNotExists;
        }
        if (Utils::is_container_empty(tx.signature())) {
            return TransactionProveError::MissingSignature;
        }
        if (!verify_stored_hash()) {
            return TransactionProveError::InvalidSignature;
        }
        if (facts != nullptr && facts->contract_executed)
            return TransactionProveError::NoError;
        return node->validate_contract_transaction(tx,
                                                   stage_contract_change,
                                                   facts == nullptr ? nullptr : facts->contract_execution);
    }

    if (tx.type() == TransactionType::Regular && !tx.token().is_zero()) {
        if (node->token_manager()->is_contract_token(tx.token(), tx.section())) {
            return TransactionProveError::InvalidContractPayload;
        }
    }

    if (!node->token_manager()->legacy_transaction_allowed(tx)) {
        return TransactionProveError::TokenMigrationFrozen;
    }

    // Burns have no receiver, but still require the sender's available balance.
    if (tx.type() == TransactionType::Burn) {
        if (!tx.receiver().is_zero()) {
            return TransactionProveError::BurnIncorrectReceiver;
        }
    }

    // Validate receiver
    if (targetReceiver.is_zero() && tx.type() != TransactionType::Burn) {
        return TransactionProveError::ReceiverZero;
    }

    Actor<KeyPublic> receiverActor;
    const auto       receiver_exists = [&]() {
        if (tx.type() == TransactionType::Burn)
            return true;
        if (facts != nullptr && facts->receiver_exists.has_value())
            return facts->receiver_exists.value();
        receiverActor = node->actor_index()->read_actor_old(targetReceiver);
        return !receiverActor.empty();
    }();
    if (!receiver_exists) {
        return TransactionProveError::ReceiverNotExists;
    }

    // Validate Minting transactions (owner-only)
    if (tx.type() == TransactionType::Minting) {
        static const ActorId minting_owner(ChainConst::ROCC_OWNER_ID);
        static const TokenId minting_token(ChainConst::ROCC_TOKEN_ID);

        if (targetSender != minting_owner) {
            return TransactionProveError::InvalidSignature;
        }
        if (tx.token() != minting_token) {
            return TransactionProveError::RewardInvalidToken;
        }
        if (targetSender == targetReceiver) {
            return TransactionProveError::IdenticalSenderReceiver;
        }

        bool verify = verify_stored_hash();
        if (!verify) {
            return TransactionProveError::InvalidSignature;
        }

        return TransactionProveError::NoError;
    }

    // The frozen part of minted tokens is a balance key and not a token that moves.
    const auto frozen_source = tx.type() == TransactionType::Conversion && tx.meta().has_value()
                               && TokenId::create(tx.meta().value()) == frozen_mint_token();
    if (tx.token() == frozen_mint_token() || frozen_source) {
        return TransactionProveError::RewardInvalidToken;
    }

    // Check sender-receiver relationship based on transaction type
    if (tx.type() == TransactionType::Reward || tx.type() == TransactionType::Conversion) {
        // These transaction types require sender and receiver to be the same
        if (targetSender != targetReceiver) {
            return TransactionProveError::NotIdenticalSenderReceiver;
        }
    } else {
        // Regular transactions require different sender and receiver
        if (targetSender == targetReceiver) {
            return TransactionProveError::IdenticalSenderReceiver;
        }
    }

    // Verify signature
    if (Utils::is_container_empty(tx.signature())) {
        return TransactionProveError::MissingSignature;
    }

    bool verify = verify_stored_hash();
    if (!verify) {
        return TransactionProveError::InvalidSignature;
    }

    // special conditions: receiver is null - coins burning,
    // contract creation
    // TODO: InitContract: check duplicate
    // Validate InitContract transactions
    if (tx.type() == TransactionType::InitContract) {
        auto count = tx.amount();
        // The coin of the network has no creator: anybody could "create" it again and receive the amount
        if (count < 0 || count >= ChainConst::MAX_TOKEN_COUNT
            || tx.token() == TokenId(ChainConst::ROCC_TOKEN_ID)) {
            return TransactionProveError::InvalidTokenCount;
        }
        return TransactionProveError::NoError;
    }

    TokenId token = tx.token();
    if (tx.type() == TransactionType::Conversion) {
        // Check conversion token information
        if (!tx.meta().has_value()) {
            return TransactionProveError::ConversionIncorrectFromToken;
        }
        auto from_token = TokenId::create(tx.meta().value());
        if (!from_token.has_value()) {
            return TransactionProveError::ConversionIncorrectFromToken;
        }

        token = from_token.value();
        if (token == tx.token()) {
            return TransactionProveError::ConversionEqualToken;
        }
    }

    // Calculate sender's current balance from all previous sections
    const std::pair sender_key { targetSender, token };
    const std::pair frozen_key { targetSender, frozen_mint_token() };
    const bool      supplied_balance = facts != nullptr && facts->sender_balance.has_value();
    Balances        balances;
    if (supplied_balance) {
        balances[sender_key] = facts->sender_balance.value();
        balances[frozen_key] = facts->sender_frozen.value_or(BigNumberFloat(0));
    } else {
        balances = calculate_actors_balance({ targetSender }, tx.section());
        if (pending_transactions != nullptr) {
            for (const auto &pending : *pending_transactions) {
                if (pending.section() <= tx.section())
                    cache_.apply_transaction_delta(pending, balances);
            }
        }
    }
    const BigNumberFloat senderBalance     = balances[sender_key];
    const BigNumberFloat transactionAmount = tx.amount();

    // Check if the sender has sufficient balance
    if (senderBalance < transactionAmount) {
        return tx.type() == TransactionType::Conversion ? TransactionProveError::ConversionIncorrectBalance
                                                        : TransactionProveError::SenderBalanceBelowZero;
    }

    // Minted ROCC after FrozenMintSince stays on the account of its receiver.
    if ((tx.type() == TransactionType::Regular || tx.type() == TransactionType::Conversion
         || tx.type() == TransactionType::Burn)
        && token == TokenId(ChainConst::ROCC_TOKEN_ID)
        && senderBalance - balances[frozen_key] < transactionAmount) {
        return TransactionProveError::SenderBalanceBelowZero;
    }

    return TransactionProveError::NoError;
}

void Dag::add_transaction_sended(const Transaction &transaction, const Responder &request) {
    const auto peers = node->network()->active_connection_identifiers();
    {
        std::lock_guard lock(sent_transactions_mutex_);
        sended_transactions_.insert_or_assign(transaction.hash(), transaction);
        pending_transaction_responses_.insert_or_assign(transaction.hash(),
                                                        PendingTransactionResponse {
                                                            request.message_id(),
                                                            { peers.begin(), peers.end() } });
    }
    transaction_sent_event_.publish(transaction.section(), transaction.hash());
}

void Dag::update_range(bool allow_lower_first) {
    try {
        std::lock_guard<std::mutex> lock(range_mutex_);

        // Calls that permit a lower first section are explicit lifecycle or
        // recovery checkpoints. They also force an immediate range write.
        const bool force = allow_lower_first;

        auto new_first = first_saved_section_;
        auto new_last  = current_section_.load();

        if (persisted_range_.has_value()) {
            auto existing_first = SectionId::create(persisted_range_->first);
            if (!allow_lower_first && existing_first.has_value() && existing_first.value() != SectionId(-1)
                && new_first != SectionId(-1) && new_first < existing_first.value()) {
                eLog("[Dag] update_range blocked: new first {} < existing {}", new_first, existing_first.value());
                return;
            }

            const auto existing_last   = SectionId::create(persisted_range_->last);
            const auto first_unchanged = existing_first.has_value() && existing_first.value() == new_first;
            // The section store knows its range and the balance cache its section, and a start repairs this file from
            // them. Written with each height it waited for the disk twice, a tenth of the time of a catch-up
            constexpr auto RangePause = std::chrono::seconds(5);
            if (!force && first_unchanged && existing_last.has_value() && new_last >= existing_last.value()
                && std::chrono::steady_clock::now() - range_written_ < RangePause) {
                return;
            }
        }

        SectionRange next { .first       = new_first.to_string(),
                            .last        = new_last.to_string(),
                            .last_cached = cache_.section().to_string() };
        if (persisted_range_.has_value() && persisted_range_->first == next.first
            && persisted_range_->last == next.last && persisted_range_->last_cached == next.last_cached) {
            return;
        }

        const std::string json = Json::serialize(next);
        if (!FileIo::write_atomic(ChainConst::DAG_RANGE_PATH, json).has_value()) {
            eLog("[Dag] Failed to write range file");
            return;
        }
        persisted_range_ = std::move(next);
        range_written_   = std::chrono::steady_clock::now();
    } catch (const std::system_error &e) {
        // eCritical("[Dag] Caught system_error in update range: {}", e.what());
        return;
    }
}

std::optional<Transaction> Dag::find_transaction(const SectionId &section_id, const std::string &hash) const {
    // Direct read: section is part of the natural identity of a tx, so we
    // jump straight to its file/pack and scan its small (set-sized) tx list.
    auto section = this->read_section(section_id);
    if (!section.has_value())
        return std::nullopt;
    for (const auto &tx : section->transactions) {
        if (tx.hash() == hash)
            return tx;
    }
    return std::nullopt;
}

std::optional<std::pair<SectionId, std::string>> Dag::search_duplicate_by_sender(const ActorId &actor_id,
                                                                                 std::uint64_t  latest_timestamp,
                                                                                 std::uint64_t  time) const {

    std::uint64_t threshold = latest_timestamp - time;

    for (SectionId i = current_section_.load() + 1; i >= first_saved_section_; i--) {
        auto section = this->read_section(i);
        if (!section.has_value()) {
            continue;
        }
        if (section->transactions.empty() || section->id < 0) {
            continue;
        }

        for (auto &tx : section->transactions) {
            if (tx.timestamp() < threshold) {
                break; // continue
            }

            if (tx.sender() == actor_id) {
                return std::pair { tx.section(), tx.hash() };
            }
        }
    }

    return std::nullopt;
}

//
//
// Sync
//
//

void Dag::start_sync() {
    if (waiting_for_start()) {
        return;
    }
    if (node->consensus() != nullptr && node->consensus()->state_start_running()) {
        node->consensus()->drive_state_start();
        return;
    }
    std::lock_guard sync_lock(sync_last_info_mutex_);
    if (status_ == DagStatus::Sync) {
        return;
    }
    if (status_ == DagStatus::Ready) {
        sync_source_identifier_.clear();
        timed_out_sync_sources_.clear();
    }

    // Cancel a background pack sweep before waiting for its storage lock. The
    // worker checks this generation between packs, so the Qt event thread waits
    // for at most the pack currently being sealed instead of the whole history.
    pack_hot_generation_.fetch_add(1);

    // start timer, after end -> again request
    {
        std::lock_guard pack_lock(pack_mutex_);
        if (status_ == DagStatus::Sync) {
            return;
        }
        status_ = DagStatus::Sync;
    }
    sync_alive_until_ = 0;
    clear_pending_sync_responses();
    status_event_.publish(DagStatus::Sync);

    // if (mode_ == DagMode::Light) {
    timer_start_event_.publish(15001);
    // eLog("Timer start");
    // }

    last_info_.clear();
    set_sync_status(DagSyncStatus::LastInfo);
    requests_count_ = std::max(1, std::min(node->network()->active_connections_count(), min_req_count_));
    node->network()->send_message(true,
                                  MessageType::DagSyncLastInfo,
                                  SendMode::Neighbours,
                                  MessageStatus::Request);
}

void Dag::start_check() {
    // A long start comes here before the profile is loaded, and nothing can be sent without it
    if (waiting_for_start() || node->account_controller()->empty()) {
        return;
    }
    // The signed state of the network comes in place of the chain before it
    if (node->consensus() != nullptr && node->consensus()->state_start_running()) {
        node->consensus()->drive_state_start();
        return;
    }
    if (mode_ == DagMode::Light) {
        Responder  peers(node->network());
        const auto known = node->network()->active_full_peer_identifiers();
        // Each answer carries every balance of the network. While a transfer waits they come every 3 s, and one
        // peer at a time is enough: a silent one gives way to the next
        const bool        recent = node->consensus() != nullptr && node->consensus()->light_snapshot_recent();
        const std::size_t wanted = std::min<std::size_t>(recent ? 1 : 3, known.size());
        const auto        first  = recent ? light_peer_turn_.fetch_add(1) : 0;
        for (std::size_t index = 0; index < wanted; ++index) {
            peers.add_identifier(known[(first + index) % known.size()]);
        }
        request_light(peers);
        return;
    }
    std::lock_guard sync_lock(sync_last_info_mutex_);
#ifndef IS_APP_CLIENT
    if (status_ == DagStatus::Ready) {
        sync_source_identifier_.clear();
        timed_out_sync_sources_.clear();
        // Section 0 is the sync base and must exist on every FULL node (the
        // genesis tx also carries the network id). A fresh full node joins
        // already-Ready (set unconditionally at init), so without this check it
        // would never run the initial chain sync: it would miss the genesis
        // section, write_control would later materialize an empty stub and its
        // control chain would diverge from the network forever. Light nodes keep
        // the old behavior (they sync via the light package, not full sections).
        if (mode_ != DagMode::Full) {
            return;
        }
        auto zero = this->read_section(SectionId(0));
        if (zero.has_value() && !zero->transactions.empty()) {
            // Holding genesis is not the same as being level with the network. This
            // used to return unconditionally, so a Ready node that owned section 0 —
            // which includes the node that created it — never reached
            // handle_sync_request at all: `last_info_` stayed empty, no peer height was
            // ever compared, and the node sat at its own current_section_ forever.
            // Measured on a six-node stand: the seed node stopped at section 0 while
            // the network reached 141, still reporting DagStatus::Ready.
            //
            // The height cannot be checked here: `last_info_` is only ever filled by
            // network_status_sync_response, which answers a request that start_sync
            // sends — so returning early is what keeps it empty. Reading it before
            // asking is a closed loop.
            //
            // So ask. start_sync collects peer heights, and handle_sync_request decides
            // from them whether anything needs fetching: with everyone level it logs
            // "Not need sync" and goes straight back to Ready, which is the same
            // outcome this early return produced, only now it is a decision rather than
            // an assumption. See docs/TODO.md 1.1 and 0.75.
            eLog("[Dag] start_check: at section {}, asking peers whether we are behind", current_section_.load());
        } else {
            eLog("[Dag] start_check: no genesis section yet — running initial sync");
        }
    }
#endif

    if (status_ != DagStatus::Ready || status_ == DagStatus::Maybe) {
        start_sync();
        // eLog("BC 12 start_check return");
        return;
    }

    last_info_.clear();
    check_status_   = DagSyncStatus::LastInfo;
    requests_count_ = std::max(1, std::min(node->network()->active_connections_count(), min_req_count_));
    node->network()->send_message(true,
                                  MessageType::DagSyncLastInfo,
                                  SendMode::Neighbours,
                                  MessageStatus::Request);

    eLog("BC 9 start_check");
}

void Dag::network_status_sync_request(const Responder &responder) {
#ifdef IS_APP_UI_CLIENT
    return;
#endif

    eLog("[Dag] Peer asked for our height; we are at {}", current_section_.load().to_string());

    if (mode_ == DagMode::Light) {
        // A Light node is the only up-to-date peer of a Full node that fell behind
        // when no other Full node is online. Report the tip and the first kept
        // section, so that the Full node can fetch the missing tail as file sections.
        // The Light control chain starts at the local snapshot, so it is not reported.
        if (status_ != DagStatus::Ready || first_saved_section_ < SectionId(0)) {
            return;
        }
        auto section = this->read_section(current_section_.load());
        if (!section.has_value()) {
            return;
        }
        responder.send_response(DagLastInfo { .last_section_id         = section->id,
                                              .last_control_section_id = SectionId(-1),
                                              .last_control_hash       = std::string(),
                                              .zero_date               = 0,
                                              .status                  = status_,
                                              .mode                    = DagMode::Light,
                                              .first_section_id        = first_saved_section_ },
                                MessageType::DagSyncLastInfo,
                                SendMode::Focused,
                                MessageStatus::Response);
        return;
    }

    // if (status_ != DagStatus::Ready) {
    //     return;
    // }

    auto      section      = this->read_section(current_section_.load());
    SectionId section_id   = section.has_value() ? section->id : SectionId(-1);
    auto      hashs        = section.has_value() ? section->hashs() : std::set<std::string> {};
    auto      zero_section = this->read_section(SectionId(0));

    auto last_control = this->find_last_control();
    if (!last_control.has_value()) {
        this->start_control(Force::Active);
        last_control = this->find_last_control();
    }

    std::uint64_t zero_timestamp =
        zero_section.has_value() ? (zero_section->transactions.size() == 1 ? zero_section->middle() : 0) : 0;

    auto last_info = DagLastInfo {
        .last_section_id         = section_id,
        .last_control_section_id = last_control.has_value() ? last_control.value().section_id : SectionId(-1),
        .last_control_hash       = last_control.has_value() ? last_control.value().control : std::string(),
        .zero_date               = zero_section.has_value() ? zero_timestamp : 0,
        .status                  = status_,
        .mode                    = DagMode::Full,
        .first_section_id        = std::max(first_saved_section_, SectionId(0)),
    };
    // eLog("network_status_sync_request, send: {}", last_info);,
    responder.send_response(last_info, MessageType::DagSyncLastInfo, SendMode::Focused, MessageStatus::Response);
}

void Dag::network_status_sync_response(const DagLastInfo &last_info, const Responder &responder) {
    std::lock_guard sync_lock(sync_last_info_mutex_);
    if (responder.identifiers().empty()) {
        eWarning("[Dag] Sync response dropped because the peer identifier is missing");
        return;
    }

    if (sync_status_ != DagSyncStatus::LastInfo && check_status_ != DagSyncStatus::LastInfo) {
        // A late answer of a peer that a phase already counted out: routine, hundreds an hour on a busy node
        eDebug("[Dag] Sync response arrived outside the LastInfo phase");
        return;
    }

    // LastInfo is a response to an active, bounded synchronization phase. Its data is
    // only a fetch hint; sections, packs, and controls still pass their own checks.
    // Requiring prior luminance here blocks a new or passive peer from answering the
    // very request that would establish useful history with it.
    if (responder.luminance() < 2) {
        eTemp("[Dag] Accept LastInfo from a new peer {} with luminance {}",
              responder.identifiers().begin()->substr(0, 8),
              responder.luminance());
    }
    // min(connections size, 5)

    if (last_info.status != DagStatus::Ready) {
        // Light clients and peers still syncing answer so
        eDebug("[Dag] Sync response reports a peer that is not ready");
        return;
    }

    auto zero_section = this->read_section(SectionId(0));
    if (zero_section.has_value() && last_info.last_section_id != SectionId(-1)
        && zero_section->middle() < last_info.zero_date) {
        // TODO: clear dag?
        // this->clear_dag();
    }

    last_info_.insert({ *responder.identifiers().begin(), last_info });

    // A dense network must not synchronize from whichever peer answers first.
    // Give the other active peers a short bounded window, then let
    // handle_sync_request() select the responder with the highest section.
    if (last_info_.size() == 1) {
        node->schedule_dag_peer_info_collection(SYNC_LAST_INFO_COLLECTION_DELAY);
        return;
    }
    if (last_info_.size() >= static_cast<std::size_t>(requests_count_)) {
        node->cancel_dag_peer_info_collection();
        continue_with_collected_peer_info();
    }
}

void Dag::continue_with_collected_peer_info() {
    std::lock_guard sync_lock(sync_last_info_mutex_);
    if (last_info_.empty()) {
        return;
    }
    if (sync_status_ == DagSyncStatus::LastInfo) {
        set_sync_status(DagSyncStatus::Sections);
        check_status_ = DagSyncStatus::None;
        eLog("BC 6 sync status");
        handle_sync_request();
        return;
    }
    if (check_status_ == DagSyncStatus::LastInfo) {
        check_status_ = DagSyncStatus::Sections;
        eLog("BC 7 check status");
        handle_sync_request();
    }
}

void Dag::network_request_file_sections(const SectionId &from, const SectionId &to, const Responder &responder) {
    if (from < 0 || to < from || to > current_section_.load() || to - from >= SYNC_SECTIONS_MAX_REQ) {
        return;
    }
    if (from < first_saved_section_) {
        eLog("[Dag] File sections: from {} < first_saved {}", from, first_saved_section_);
        return;
    }

    // Pick the section file format the peer stores on disk: legacy peers expect
    // hex-serialized sections, post-0.26 peers decimal. A legacy peer has no
    // PeerMeta entry or advertises a pre-0.26 dag, so default to hex when unknown.
    auto peer_id     = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    auto meta        = node->network()->peer_meta_for(peer_id);
    bool peer_legacy = !meta.has_value() || meta->is_legacy_dag();

    // A request is a few bytes and its answer reads thousands of sections: a peer with a loop of them took the
    // storage threads from the packing and the snapshots
    auto reservation = section_serving_budget_.reserve(peer_id, 1);
    if (!reservation) {
        return;
    }
    node->post_storage([this, from, to, responder, peer_legacy, reservation = std::move(reservation)]() {
        if (reservation->stopped()) {
            return;
        }
        // The requester rejects a response above FILE_SYNC_MAX_UNCOMPRESSED_BYTES whole and
        // asks the next peer for the same range. Mining proofs made 2100 sections 400+ MB, so
        // each validator a lagging peer turned to built such a response and threw it away
        // (about 2 GB of heap each, one after another, on the Ubuntu stand). Stop as soon as
        // the response cannot pass, and refuse the same range for a while without reading it.
        if (oversized_file_range(from, to)) {
            return;
        }
        const auto budget = file_sync_response_budget_.value_or(FILE_SYNC_MAX_UNCOMPRESSED_BYTES
                                                                - FILE_SYNC_RESPONSE_MARGIN);
        std::vector<SectionFileData> sections;
        std::size_t                  section_bytes = 0;

        for (SectionId i = from; i <= to; i++) {
            // read_section falls back to packs, so cold (packed) history is served
            // to file-sync peers that can't speak pack-sync. file_bytes is the
            // peer's on-disk section format: legacy stores hex, post-0.26 decimal.
            auto section = this->read_section(i);
            if (!section.has_value()) {
                continue;
            }

            WireFormat::Scope disk_scope(peer_legacy ? WireFormat::Mode::Legacy : WireFormat::Mode::Canonical);
            auto              file_bytes = Json::serialize(section.value());
            section_bytes += file_bytes.size();
            if (section_bytes > budget) {
                remember_oversized_file_range(from, to);
                eWarning("[Dag] File sections {}..{} exceed {} bytes; refusing until a smaller range is asked",
                         from,
                         to,
                         budget);
                return;
            }
            sections.push_back(SectionFileData { .section_id = i, .file_bytes = std::move(file_bytes) });
        }

        // The message envelope (section ids in SectionFileData/FileSectionsSync)
        // travels in the wire format, symmetric with the request and response
        // decode, independent of the peer's on-disk file_bytes format above.
        WireFormat::Scope wire_scope(peer_legacy ? WireFormat::Mode::Legacy : WireFormat::Mode::Canonical);
        // Packed into a buffer of the final size and compressed from it, and nothing but the
        // compressed bytes outlives this: MessagePack::serialize grew its buffer by doubling and
        // copied it once more into a string, so a response used to take four times its size.
        const auto compressed = [&] {
            msgpack::sbuffer serialized(section_bytes + sections.size() * 32 + 64);
            {
                const auto file_sync = FileSectionsSync { .to           = to,
                                                          .sections     = std::move(sections),
                                                          .last_section = current_section_.load() };
                msgpack::pack(serialized, file_sync);
            }
            return LegacyCompression::compress(std::string_view(serialized.data(), serialized.size()));
        }();
        if (!compressed.has_value()) {
            eWarning("[Dag] Failed to compress file section response");
            return;
        }
        responder.send_response(compressed.value(),
                                MessageType::DagFileSections,
                                SendMode::Focused,
                                MessageStatus::Response);
    });
}

bool Dag::resolves_previous_sections(
    const std::map<SectionId, std::pair<std::set<std::string>, std::set<std::string>>> &links) const {
    for (const auto &[section_id, link] : links) {
        const auto &references = link.second;
        if (references.empty() || section_id <= SectionId(0)) {
            continue;
        }
        const auto previous_id = section_id - SectionId(1);
        const auto received    = links.find(previous_id);
        if (received != links.end()) {
            if (!std::ranges::includes(received->second.first, references)) {
                return false;
            }
            continue;
        }
        const auto local = read_section(previous_id);
        if (!local.has_value() || !std::ranges::includes(local->hashs(), references)) {
            return false;
        }
    }
    return true;
}

bool Dag::oversized_file_range(const SectionId &from, const SectionId &to) {
    std::lock_guard lock(oversized_file_ranges_mutex_);
    const auto      now = std::chrono::steady_clock::now();
    std::erase_if(oversized_file_ranges_, [now](const auto &entry) {
        return now - entry.second >= OVERSIZED_FILE_RANGE_TTL;
    });
    return oversized_file_ranges_.contains({ from, to });
}

void Dag::remember_oversized_file_range(const SectionId &from, const SectionId &to) {
    std::lock_guard lock(oversized_file_ranges_mutex_);
    if (oversized_file_ranges_.size() >= OVERSIZED_FILE_RANGES_LIMIT) {
        oversized_file_ranges_.erase(std::ranges::min_element(oversized_file_ranges_, {}, [](const auto &entry) {
            return entry.second;
        }));
    }
    oversized_file_ranges_.insert_or_assign({ from, to }, std::chrono::steady_clock::now());
}

int Dag::file_sync_batch() const {
    const auto batch = file_sync_batch_.load();
    return batch > 0 ? batch : SYNC_SECTIONS_BATCH;
}

void Dag::fit_file_sync_batch(std::size_t sections, std::size_t bytes) {
    // Judge the next range by the one just received: empty sections grow it back to the full
    // batch, sections of mining proofs shrink it to a few dozen, so a response stays near
    // FILE_SYNC_TARGET_BYTES on both ends instead of reaching the requester's limit.
    const auto per_section = std::max<std::size_t>(1, bytes / std::max<std::size_t>(1, sections));
    file_sync_batch_.store(static_cast<int>(std::clamp<std::size_t>(FILE_SYNC_TARGET_BYTES / per_section,
                                                                    FILE_SYNC_MINIMUM_BATCH,
                                                                    SYNC_SECTIONS_BATCH)));
}

void Dag::network_file_sections_response(const std::string &compressed, const Responder &responder) {
    if (waiting_for_start()) {
        return;
    }
    // The sync timeout is deliberately NOT cancelled here.
    //
    // It used to be, as the first statement of this function — before any of the
    // fourteen validation checks below, each of which can `return`. A malformed,
    // oversized or unnegotiated answer therefore disarmed the timeout and left with the
    // sync still in progress: nothing rearmed the timer, so `timer_tick` never fired,
    // and the retry it exists to trigger never happened. Measured on a six-node stand:
    // zero timer ticks across every node, and a node frozen in DagStatus::Sync at
    // section 1942 while the network reached 5157 — for an hour, emitting 3189
    // transactions that every peer rejected as TooSectionDiff.
    //
    // The timeout is now cancelled only once the answer is known to be usable, just
    // before this batch is applied. A rejected answer leaves the clock running, which
    // is exactly what a rejected answer should do.
    if (compressed.size() < sizeof(std::uint32_t) || compressed.size() > FILE_SYNC_MAX_COMPRESSED_BYTES) {
        eWarning("[Dag] Reject file sections with invalid compressed size {}", compressed.size());
        return;
    }
    if (!pending_sync_range(responder, std::nullopt, true).has_value()) {
        return;
    }
    const auto declared_size = LegacyCompression::declared_size(compressed);
    if (!declared_size.has_value() || declared_size.value() > FILE_SYNC_MAX_UNCOMPRESSED_BYTES) {
        eWarning("[Dag] Reject file sections with invalid declared size");
        return;
    }

    // A legacy server sends section file_bytes in hex; our disk is canonical
    // (decimal), so such sections need re-serializing before they're written.
    auto peer_id = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    auto meta    = node->network()->peer_meta_for(peer_id);
    if (!meta.has_value()) {
        eWarning("[Dag] Reject file sections from a peer without negotiated metadata");
        return;
    }
    bool peer_legacy = meta->is_legacy_dag();
    // Read here: the storage task holds file_sync_response_mutex_, which sync takes after this lock.
    const bool light_source = [&] {
        std::lock_guard sync_lock(sync_last_info_mutex_);
        const auto      info = last_info_.find(peer_id);
        return info != last_info_.end() && info->second.mode == DagMode::Light;
    }();

    auto reservation = file_sync_budget_.reserve(peer_id, compressed.size() + declared_size.value());
    if (!reservation) {
        return;
    }
    node->post_storage([this,
                        compressed,
                        responder,
                        peer_legacy,
                        light_source,
                        declared_bytes = static_cast<std::size_t>(declared_size.value()),
                        reservation    = std::move(reservation)]() {
        if (reservation->stopped()) {
            return;
        }
        // Dense paths can deliver the same response more than once. Serialize
        // state mutation so two workers cannot write sections and finish the
        // same sync at the same time.
        std::lock_guard response_lock(file_sync_response_mutex_);
        if (mode_ == DagMode::Light) {
            eLog("[Dag] Skip file sections response: light mode");
            return;
        }

        // Runs on a worker thread, so the dispatch-layer wire scope doesn't apply
        // here — set it explicitly so section ids decode in the wire format.
        WireFormat::Scope wire_scope(peer_legacy ? WireFormat::Mode::Legacy : WireFormat::Mode::Canonical);

        const auto uncompressed = LegacyCompression::decompress(compressed, FILE_SYNC_MAX_UNCOMPRESSED_BYTES);
        if (!uncompressed.has_value()) {
            eWarning("[Dag] File sections exceed the uncompressed size limit");
            return;
        }
        if (!MessagePack::has_bounded_structure(uncompressed.value(), 20'000, SYNC_SECTIONS_MAX_REQ, 8)) {
            return;
        }
        const auto file_sync = MessagePack::deserialize<FileSectionsSync>(uncompressed.value());

        if (!file_sync.has_value() || file_sync.value().sections.size() > SYNC_SECTIONS_MAX_REQ) {
            eLog("[Dag] File sections sync: failed to deserialize or exceeded section limit");
            return;
        }

        const auto expected_range = pending_sync_range(responder, file_sync->to, true);
        if (!expected_range.has_value() || file_sync->to != limit_file_sync_target(file_sync->to)
            || std::ranges::any_of(file_sync->sections, [&](const auto &section) {
                return section.section_id < expected_range.value().first
                       || section.section_id > expected_range.value().second;
            })) {
            eWarning("[Dag] Reject stale or out-of-range file section response {}", responder.message_id());
            return;
        }
        const bool repair_response = pending_sync_is_repair(responder);
        const auto expected_count  = (expected_range.value().second - expected_range.value().first + 1).to_int();
        if (!expected_count.has_value() || expected_count.value() <= 0
            || expected_count.value() > SYNC_SECTIONS_MAX_REQ
            || file_sync.value().sections.size() != static_cast<std::size_t>(expected_count.value())) {
            eWarning("[Dag] Reject incomplete file section response {}", responder.message_id());
            return;
        }

        const bool valid_hot_gap_response =
            hot_gap_request_.has_value() && file_sync->to == hot_gap_request_->second
            && std::ranges::any_of(file_sync->sections,
                                   [&](const auto &section) {
                                       return section.section_id == hot_gap_request_->first;
                                   })
            && std::ranges::all_of(file_sync->sections, [&](const auto &section) {
                   return section.section_id >= hot_gap_request_->first
                          && section.section_id <= hot_gap_request_->second;
               });
        if (file_sync->to <= current_section_.load() && !valid_hot_gap_response && !repair_response) {
            return;
        }

        std::map<SectionId, std::string> received_sections;
        // Transaction hashes and previous-section references of each received section.
        std::map<SectionId, std::pair<std::set<std::string>, std::set<std::string>>> links;
        std::optional<SectionId>                                                     invalid_controls_from;
        for (const auto &section_data : file_sync->sections) {
            if (mode_ == DagMode::Light) {
                eLog("[Dag] Skip file section write: light mode");
                return;
            }

            std::string disk_bytes = section_data.file_bytes;
            if (peer_legacy) {
                // Normalize hex section bytes from a legacy peer into our canonical
                // (decimal) on-disk format, so later read_section parses them.
                WireFormat::Scope legacy_scope(WireFormat::Mode::Legacy);
                auto              section = Json::deserialize<Section>(section_data.file_bytes);
                if (section.has_value()) {
                    WireFormat::Scope canon_scope(WireFormat::Mode::Canonical);
                    disk_bytes = Json::serialize(section.value());
                }
            }

            {
                WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
                auto              section = Json::deserialize<Section>(disk_bytes);
                const bool        wrong_section =
                    section.has_value() && std::ranges::any_of(section->transactions, [&](const auto &tx) {
                        return tx.section() != section_data.section_id;
                    });
                if (!section.has_value() || wrong_section) {
                    eWarning("[Dag] Reject invalid section {} in a sync batch", section_data.section_id);
                    return;
                }

                if (!repair_response && section_data.section_id <= current_section_.load()) {
                    const auto local = read_section(section_data.section_id);
                    if (!local.has_value() || local->transactions != section->transactions) {
                        if (!invalid_controls_from.has_value()
                            || section_data.section_id < invalid_controls_from.value()) {
                            invalid_controls_from = section_data.section_id;
                        }
                    }
                }

                // Full nodes derive controls from their verified local chain. A peer's
                // control is valid only for the peer's exact preceding control chain.
                section->control.reset();
                disk_bytes = Json::serialize(section.value());
                links.emplace(section_data.section_id, std::pair { section->hashs(), section->prev_hashs() });
            }

            if (!received_sections.emplace(section_data.section_id, std::move(disk_bytes)).second) {
                eWarning("[Dag] Reject duplicate section in a sync batch");
                return;
            }
        }

        // A Light peer has no control chain to prove its sections. A section that misses a
        // transaction breaks a reference of the next section, so each reference must resolve.
        if (light_source && !resolves_previous_sections(links)) {
            eWarning("[Dag] Reject Light peer sections {}..{} with an unresolved previous-section reference",
                     expected_range->first,
                     expected_range->second);
            return;
        }

        for (const auto &[section_id, bytes] : received_sections) {
            const auto    text   = section_id.to_string();
            std::uint64_t number = 0;
            const auto    parsed = std::from_chars(text.data(), text.data() + text.size(), number);
            if (parsed.ec != std::errc { } || parsed.ptr != text.data() + text.size()) {
                return;
            }
            if (node->consensus() != nullptr && node->consensus()->controls_section(number)) {
                eWarning("[Dag] Section sync requires Shadow finality verification at {}", section_id);
                return;
            }
        }

        // The first final block fixed the root of the old history: from then on two connections could still vote a
        // transfer out of it. Only a section this node knows to be damaged is repaired
        const bool closed_history = repair_response && legacy_admission_closed() && node->consensus() != nullptr
                                    && node->consensus()->requires_intent_v2();
        flush_admission();
        std::unique_lock<std::recursive_mutex> save_lock(save_mutex_);
        if (!repair_response) {
            auto validated = validated_sync_candidate(received_sections);
            if (!validated.has_value()) {
                eWarning("[Dag] Reject section sync after history validation");
                return;
            }
            received_sections = std::move(validated.value());
        }

        std::vector<DagRecoveryIncident> recovery_incidents;
        if (repair_response) {
            consume_pending_sync_response(responder, true);
            node->luminance_manager()->increment(responder.node_id());
            eWarning("[Dag] Received repair candidate {}..{} from {}",
                     expected_range->first,
                     expected_range->second,
                     responder.identifiers().empty() ? std::string("unknown") : *responder.identifiers().begin());
            const auto agreed_sections = collect_repair_vote(expected_range.value(), received_sections, responder);
            if (!agreed_sections.has_value()) {
                return;
            }
            auto validated_sections = validated_repair_candidate(agreed_sections.value());
            if (!validated_sections.has_value()) {
                eWarning("[Dag] Reject repair range {}..{} after transaction validation",
                         expected_range->first,
                         expected_range->second);
                return;
            }
            received_sections = std::move(validated_sections.value());
            if (recovery_journal_) {
                recovery_incidents =
                    recovery_journal_->pending_in_range(expected_range->first, expected_range->second);
                std::erase_if(recovery_incidents, [](const auto &incident) {
                    return incident.stage == DagRecoveryStage::Failed;
                });
                for (const auto &incident : recovery_incidents) {
                    if (incident.stage != DagRecoveryStage::Failed) {
                        static_cast<void>(recovery_journal_->advance(incident.id, DagRecoveryStage::Repairing));
                    }
                }
            }
        }

        // A repair round writes only what actually differs. Over a range we already
        // hold byte for byte (the mismatch was in a peer's claim, not in the
        // sections) it used to copy every packed section into the hot store, where
        // the copies then shadowed the pack on every node that took part.
        std::map<SectionId, std::string> changed_sections;
        if (repair_response) {
            for (const auto &[section_id, bytes] : received_sections) {
                const auto local = read_section(section_id);
                bool       same  = false;
                if (local.has_value()) {
                    WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
                    auto              copy = local.value();
                    copy.id                = section_id;
                    copy.control.reset();
                    same = Json::serialize(copy) == bytes;
                }
                if (!same) {
                    changed_sections.emplace(section_id, bytes);
                }
            }
            if (closed_history && recovery_incidents.empty() && !changed_sections.empty()) {
                eWarning("[Dag] Repair range {}..{} would change {} sections of closed history: refused",
                         expected_range.value().first,
                         expected_range.value().second,
                         changed_sections.size());
                return;
            }
            if (changed_sections.empty() && recovery_incidents.empty()) {
                // Equal transactions do not validate the stored controls, and right controls mean that the claim
                // of the peer was false: one peer could make the node rebuild its whole chain of controls
                const auto [first, last] = expected_range.value();
                eLog("[Dag] Repair range {}..{} matches the local sections; checking the controls", first, last);
                schedule_control_rebuild(first, last, true);
                return;
            }
        }
        const auto &sections_to_store = repair_response ? changed_sections : received_sections;

        if (!sections_to_store.empty() && (!hot_section_store_ || !hot_section_store_->is_open())) {
            eWarning("[Dag] Cannot apply section sync without atomic storage");
            return;
        }
        if (!sections_to_store.empty()) {
            // Whole sections go in here, so this has to serialize against
            // save_transaction the same way write_section_diff does: that path
            // read-modify-writes a section, and a sync write landing in between
            // silently drops whichever side wrote second.
            const auto                            received_first  = sections_to_store.begin()->first;
            const auto                            received_last   = sections_to_store.rbegin()->first;
            const auto                            committed_first = first_saved_section_ < SectionId(0)
                                                                        ? received_first
                                                                        : std::min(first_saved_section_, received_first);
            const auto committed_last = std::max(current_section_.load(), received_last);
            if (chain_index_enabled_ && chain_index_ && !chain_index_->invalidate_derived_index_from(received_first)) {
                eWarning("[Dag] Cannot retain pending index reconstruction before section sync");
                return;
            }
            if (!hot_section_store_->commit_batch(sections_to_store,
                                                  std::pair { committed_first, committed_last })) {
                eWarning("[Dag] Failed to store a section sync batch");
                return;
            }
        }
        save_lock.unlock();
        history_revision_.fetch_add(1, std::memory_order_release);
        // The answer survived every check and is about to be applied — only now is it
        // safe to stop the retry clock. See the note at the top of this function.
        if (!repair_response) {
            consume_pending_sync_response(responder, true);
            node->luminance_manager()->increment(responder.node_id());
            timer_stop_event_.publish();
        }

        if (control_index_) {
            for (const auto &[section_id, _] : received_sections) {
                if (is_aligned20(section_id)) {
                    control_index_->erase(section_id);
                }
            }
        }
        history_revision_.fetch_add(1, std::memory_order_release);

        if (mode_ == DagMode::Light) {
            return;
        }

        if (!repair_response && invalid_controls_from.has_value()) {
            invalidate_control_chain_from(invalid_controls_from.value());
            // A sync that rewrote local sections sums the balance cache again at its end
            std::lock_guard pack_sync_lock(pack_sync_mutex_);
            if (!file_sync_rewrote_from_.has_value() || invalid_controls_from.value() < *file_sync_rewrote_from_) {
                file_sync_rewrote_from_ = invalid_controls_from.value();
            }
        }

        if (repair_response) {
            if (received_sections.empty()) {
                return;
            }
            const auto invalid_from = received_sections.begin()->first;
            clear_controls(invalid_from);
            if (control_index_) {
                control_index_->clear();
                control_index_ready_.store(false);
            }
            if (recovery_incidents.empty() && invalid_from <= cache_.section()) {
                cache_.reset_db();
                cache_.init_db();
                cache_.check_and_update_cache_thread(current_section_.load());
            }
            if (chain_index_enabled_ && chain_index_) {
                chain_index_->rebuild_from_disk(index_rebuild_stop_.get_token());
            }
            if (!recovery_incidents.empty()
                && !replay_repaired_state(expected_range->first, expected_range->second)) {
                eCritical("[Dag] State replay failed after repairing range {}..{}",
                          expected_range->first,
                          expected_range->second);
                return;
            }
            start_control(Force::Active);
            eLog("[Dag] Repaired section range {}..{}", expected_range->first, expected_range->second);
            boost::asio::post(node->runtime_executor(), [this] {
                retry_contract_transactions();
            });
            return;
        }

        for (const auto &section_data : file_sync->sections) {
            if (first_saved_section_ == SectionId(-1) || section_data.section_id < first_saved_section_) {
                first_saved_section_ = section_data.section_id;
            }

            if (section_data.section_id > current_section_.load()) {
                this->set_current_section(section_data.section_id);
            }

            // ChainIndex is intentionally NOT fed per-section here: during sync
            // that would be thousands of wasted SQLite writes. It is rebuilt once
            // in bulk when sync completes (see below).
        }

        update_range();

        update_file_sync_target(file_sync->last_section);

        if (file_sync->to >= sync_last_index_ - 1) {
            hot_gap_request_.reset();
            eLog("[Dag] File sync completed");

            // A sync can replace existing control slots. Drop the derived index
            // once and rebuild it from the received chain on the next lookup.
            if (control_index_) {
                control_index_->clear();
                control_index_ready_.store(false);
            }

            bool pack_history_dirty;
            {
                std::lock_guard pack_sync_lock(pack_sync_mutex_);
                pack_history_dirty = pack_history_dirty_;
            }
            if (this->status_ != DagStatus::Ready || pack_history_dirty) {
                this->start_control();

                this->process_cached_transactions();
                set_status(DagStatus::Ready);
                set_sync_status(DagSyncStatus::None);
                sync_finish_event_.publish();

                // The balance cache is derived state, summed from the verified local sections only. A sync that
                // rewrote local sections sums it again from genesis; one that only extended the chain does not
                if (history_sync_needs_replay()) {
                    if (cache_.reset_db())
                        clear_pack_history_dirty();
                } else {
                    clear_pack_history_dirty();
                }
                cache_.init_db();
                cache_.check_and_update_cache_thread(current_section_.load());
                repair_control_chain();
            } else {
                std::lock_guard pack_sync_lock(pack_sync_mutex_);
                file_sync_rewrote_from_.reset();
            }

            // Sync is done — now do the deferred bookkeeping once: seal the cold
            // tail into packs and bulk-rebuild the tx index off the network thread.
            try_pack_hot();
            if (mode_ == DagMode::Full && chain_index_enabled_ && chain_index_) {
                schedule_index_rebuild();
            }
            return;
        }

        sync_progress_event_.publish(file_sync->to);
        timer_start_event_.publish(15002);
        fit_file_sync_batch(file_sync->sections.size(), declared_bytes);
        this->request_file_sections(file_sync->to + 1,
                                    std::min(sync_last_index_, file_sync->to + file_sync_batch()),
                                    responder);
    });
}

void Dag::request_file_sections(const SectionId &from,
                                const SectionId &to,
                                const Responder &responder,
                                bool             repair_response) {
    if (waiting_for_start()) {
        return;
    }
    if (mode_ == DagMode::Light) {
        eLog("[Dag] Skip file sections request: light mode");
        return;
    }

    const auto last = limit_file_sync_target(to);
    if (from > last) {
        return;
    }

    // SectionRange carries ids as bare strings outside the BigNumber wire path,
    // so encode them in the wire format (hex during the legacy transition) to
    // match what legacy peers send and parse. Decode mirrors this in the handler.
    bool wire_hex = WireFormat::wire() == WireFormat::Mode::Legacy;
    auto encode   = [wire_hex](const SectionId &s) {
        return wire_hex ? s.to_hex_string() : s.to_string();
    };
    const auto range = SectionRange { .first = from == -1 ? std::string("0") : encode(from), .last = encode(last) };
    auto       responder_new = responder.with_new_message_id();
    const auto priority      = repair_response ? SyncRequestPriority::Repair : SyncRequestPriority::Tip;
    if (!track_pending_sync_response(responder_new, from, last, true, repair_response, priority)) {
        eWarning("[Dag] Skip file section request because the pending response table is full");
        schedule_sync_check();
        return;
    }
    responder_new.send_response(range, MessageType::DagFileSections, SendMode::Focused, MessageStatus::Request);

    eTemp("[Dag] Request file sections from {} to {}", range.first, range.last);
}

bool Dag::matches_light_response(const Responder &responder) const {
    if (!pending_light_response_.has_value() || responder.identifiers().size() != 1) {
        return false;
    }
    const auto &request = pending_light_response_.value();
    const auto  now     = Utils::current_date_ms();
    return request.message_id == responder.message_id() && request.peers.contains(*responder.identifiers().begin())
           && now >= request.created_at_ms && now - request.created_at_ms < 30'000;
}

void Dag::request_light(const Responder &responder, bool again) {
    if (waiting_for_start() || mode_ != DagMode::Light || responder.identifiers().empty()) {
        return;
    }
    const auto request = responder.with_new_message_id();
    {
        std::lock_guard lock(light_response_mutex_);
        const auto      now = Utils::current_date_ms();
        if (!again && pending_light_response_.has_value() && now >= pending_light_response_.value().created_at_ms
            && now - pending_light_response_.value().created_at_ms < 5'000) {
            return;
        }
        pending_light_response_ =
            PendingLightResponse { request.message_id(), request.identifiers(), Utils::current_date_ms() };
    }
    node->network()->send_message(node->consensus()->light_snapshot_request(),
                                  MessageType::DagLightData,
                                  SendMode::Focused,
                                  MessageStatus::Request,
                                  request);
}

void Dag::network_request_light(const Responder                                     &responder,
                                const ExtraChain::Consensus::LightSnapshotRequestV1 &request) {
    if (mode_ != DagMode::Full || status_ != DagStatus::Ready || responder.identifiers().size() != 1) {
        return;
    }
    auto reservation = file_sync_budget_.reserve(*responder.identifiers().begin(), 1);
    if (!reservation) {
        return;
    }
    node->post_storage([this, responder, request, reservation = std::move(reservation)] {
        if (reservation->stopped() || node->consensus() == nullptr) {
            return;
        }
        const auto answer = node->consensus()->balance_snapshot(request);
        if (!answer.has_value()) {
            eLog("[Dag] Light snapshot is unavailable: {}", std::to_underlying(answer.error()));
            return;
        }
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        const auto        bytes =
            request.format == 0
                       ? MessagePack::serialize(answer.value().snapshot)
                       : ExtraChain::Consensus::encode_light_answer(answer.value().snapshot, answer.value().base_height);
        if (bytes.empty() || bytes.size() > ExtraChain::Consensus::MaximumBalanceSnapshotBytes) {
            return;
        }
        node->network()->send_message_send(bytes,
                                           bytes,
                                           MessageType::DagLightData,
                                           SendMode::Focused,
                                           MessageStatus::Response,
                                           responder);
    });
}

void Dag::network_request_legacy_light(const Responder &responder) {
    if (mode_ != DagMode::Full || status_ != DagStatus::Ready || responder.identifiers().size() != 1) {
        return;
    }
    auto reservation = file_sync_budget_.reserve(*responder.identifiers().begin(), 1);
    if (!reservation) {
        return;
    }
    node->post_storage([this, responder, reservation = std::move(reservation)] {
        if (reservation->stopped()) {
            return;
        }
        auto [cache_section, balances] = cache_.read_cached_balances();
        if (cache_section < SectionId(0)) {
            return;
        }
        DagLightPackage package { .cache = std::move(balances), .cache_section = cache_section };
        const auto      collect = [this, &package](const SectionId &section_id) {
            const auto section = read_section(section_id);
            if (!section.has_value()) {
                return;
            }
            if (section->control.has_value()) {
                package.controls.emplace_back(section_id, section->control.value());
            }
            package.txs.insert(section->transactions.begin(), section->transactions.end());
        };
        collect(SectionId(0));
        for (auto section_id = cache_section; section_id <= current_section_.load(); section_id++) {
            collect(section_id);
        }
        if (const auto before = read_section(cache_section - CONTROL_INTERVAL);
            before.has_value() && before->control.has_value()) {
            package.controls.emplace_back(cache_section - CONTROL_INTERVAL, before->control.value());
        }
        if (package.txs.empty()) {
            return;
        }
        eLog("[Dag] Sent legacy light data: cache section {}, {} balances, {} transactions",
             package.cache_section,
             package.cache.size(),
             package.txs.size());
        node->network()->send_message(package,
                                      MessageType::DagLightData,
                                      SendMode::Focused,
                                      MessageStatus::Response,
                                      responder);
    });
}

void Dag::network_response_light(const std::string &serialized, const Responder &responder) {
    if (waiting_for_start()) {
        return;
    }
    using namespace ExtraChain::Consensus;
    if (mode_ != DagMode::Light || serialized.empty() || serialized.size() > MaximumBalanceSnapshotBytes) {
        return;
    }
    {
        // While the storage checks one answer it holds the lock: the others of the same request wait behind it
        // instead of being dropped, so one refused proof does not cost the whole request
        std::unique_lock lock(light_response_mutex_, std::try_to_lock);
        if (lock.owns_lock() && !matches_light_response(responder)) {
            return;
        }
        if (responder.identifiers().size() != 1) {
            return;
        }
    }
    auto reservation = file_sync_budget_.reserve(*responder.identifiers().begin(), serialized.size());
    if (!reservation) {
        eLog("[Dag] Light snapshot from {} dropped: no sync budget",
             responder.identifiers().begin()->substr(0, 8));
        return;
    }
    node->post_storage([this, payload = serialized, responder, reservation = std::move(reservation)]() mutable {
        if (reservation->stopped()) {
            return;
        }
        std::unique_lock lock(light_response_mutex_);
        // Another node answered this request first
        if (mode_ != DagMode::Light || !matches_light_response(responder)) {
            return;
        }
        const auto peer   = responder.identifiers().begin()->substr(0, 8);
        const auto refuse = [&](std::string_view reason) {
            eLog("[Dag] Light snapshot from {} refused: {}", peer, reason);
        };
        if (!MessagePack::has_bounded_structure(payload, 1'000'000, MaximumSnapshotBalances, 16)) {
            refuse("malformed");
            return;
        }
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        SectionId         section;
        {
            auto answer = decode_light_answer(payload);
            if (!answer.has_value()) {
                refuse("undecodable");
                return;
            }
            section = SectionId(answer.value().snapshot.proof.finalized_proposal.header.dag_section);
            if (section < cache_.section()) {
                refuse(fmt::format("section {} is older than {}", section, cache_.section()));
                return;
            }
            if (node->consensus() == nullptr) {
                refuse("no consensus");
                return;
            }
            const auto snapshot = node->consensus()->complete_light_answer(std::move(answer.value()));
            if (!snapshot.has_value()) {
                refuse(snapshot.error());
                pending_light_response_.reset();
                lock.unlock();
                // The whole list now, not with the half-hourly turn
                boost::asio::post(node->serial_executor(), [this, responder] {
                    request_light(responder, true);
                });
                return;
            }
            if (const auto accepted = node->consensus()->accept_balance_snapshot(snapshot.value());
                !accepted.has_value()) {
                refuse(accepted.error());
                return;
            }
            if (!cache_.write_cached_balances(snapshot.value().balances, section)) {
                refuse("the balances could not be stored");
                return;
            }
        }
        // Completion callbacks can request the next snapshot immediately.
        // Release both decoded data and its budget before publishing readiness.
        std::string().swap(payload);
        reservation.reset();
        current_section_ = section;
        set_state_projection(StateProjectionStatus::Ready, section);
        pending_light_response_.reset();
        lock.unlock();
        update_range(true);
        timer_stop_event_.publish();
        set_status(DagStatus::Ready);
        set_sync_status(DagSyncStatus::None);
        sync_finish_event_.publish();
    });
}

void Dag::network_hash_interval(const HashInterval &hash_interval, const Responder &responder) {
    if (hash_interval.from < 0 || hash_interval.from > hash_interval.to
        || hash_interval.to > current_section_.load()
        || hash_interval.to - hash_interval.from >= SYNC_SECTIONS_MAX_REQ || !is_aligned20(hash_interval.to)
        || hash_interval.hash.size() != 64 || !std::ranges::all_of(hash_interval.hash, [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           })) {
        return;
    }
    if (status_ != DagStatus::Ready) {
        eLog("[Dag] Hash interval check: ignore", hash_interval);
        return;
    }

    if (responder.luminance() < 2) {
        return;
    }

    if (hash_interval.to > current_section_.load()) {
        eLog("[Dag] Hash interval check: ignore #2");
        return;
    }

    if (hash_interval.to + 100 < current_section_.load()) {
        eLog("[Dag] Hash interval check: ignore #3");
        return;
    }

    // Read the control AT the boundary the peer names. This used to call
    // find_last_control(to - 1), which returns our *latest* control, then compare its
    // section_id with `to` — so the moment we were one interval ahead the check bailed
    // out as "ignore #4". Measured on a six-node stand: half of all interval exchanges
    // died there (6 of 12), i.e. the live verification mostly did not run.
    // With ControlIndex this lookup is O(1), so there is no cost argument for the walk.
    auto last_control = this->read_control(hash_interval.to);

    if (!last_control.has_value()) {
        // The peer sealed this boundary before us. Keep the claim instead of discarding
        // it — we are Ready and only slightly behind, so our control is minutes away
        // and the comparison becomes possible then. Bounded to the newest few.
        std::lock_guard lock(pending_intervals_mutex_);
        pending_intervals_[hash_interval.to] = hash_interval.hash;
        while (pending_intervals_.size() > 8) {
            pending_intervals_.erase(pending_intervals_.begin());
        }
        eLog("[Dag] Hash interval check: no control at {} yet — remembered", hash_interval.to);
        return;
    }

    if (last_control->control != hash_interval.hash) {
        eCritical("[Dag] Control mismatch at {}: ours {}, peer {} — refetching interval {}..{}",
                  hash_interval.to,
                  last_control->control,
                  hash_interval.hash,
                  hash_interval.from,
                  hash_interval.to);

        // Was `return;` since the feature was written, so a node has never acted on a
        // control mismatch — it logged "Need sync" and carried on. Only the refetch
        // branch is enabled: the other one flips status_ to Maybe from a network
        // handler, which is the kind of side effect that likely got this disabled in
        // the first place. Re-fetching is idempotent (write_section merges), so the
        // worst case is redundant traffic, not corruption.
        //
        // Guard against a stampede: several peers reporting the same boundary would
        // otherwise each trigger their own refetch of the same range.
        {
            std::lock_guard lock(refetched_intervals_mutex_);
            const auto      now = Utils::current_date_ms();
            if (auto it = refetched_intervals_.find(hash_interval.to);
                it != refetched_intervals_.end() && now - it->second < 60'000) {
                eLog("[Dag] Interval {} already refetched recently — skipping", hash_interval.to);
                return;
            }
            refetched_intervals_[hash_interval.to] = now;
            while (refetched_intervals_.size() > 16) {
                refetched_intervals_.erase(refetched_intervals_.begin());
            }
        }

        reset_progressive_audit();
        // Start at the interval the mismatching control closes, whatever range the
        // peer named. A claim built over a wider span (a cache rebuilt from genesis
        // announces 0..tip) sent the repair back to section 0, and every node then
        // walked the chain from there in 20-section steps. The control-range search
        // that follows still finds an earlier divergence when there is one.
        const auto interval_start =
            hash_interval.to < CONTROL_INTERVAL ? SectionId(0) : hash_interval.to - CONTROL_INTERVAL_DIFF;
        schedule_section_repair(max_sid(hash_interval.from, interval_start));
    } else {
        eLog("[Dag] Hash interval check: true. {}", hash_interval);
    }
}

void Dag::set_sync_status(DagSyncStatus status) {
    sync_status_ = status;
}

std::optional<SectionId> Dag::pending_activation_boundary() const {
    if (mode_ != DagMode::Full || node->consensus() == nullptr) {
        return std::nullopt;
    }
    const auto boundary = node->consensus()->pending_activation_boundary();
    if (!boundary.has_value()) {
        return std::nullopt;
    }
    return SectionId(boundary.value());
}

SectionId Dag::limit_file_sync_target(const SectionId &target) const {
    const auto boundary = pending_activation_boundary();
    return boundary.has_value() ? std::min(target, boundary.value()) : target;
}

void Dag::update_file_sync_target(const SectionId &peer_tip) {
    const auto target = limit_file_sync_target(std::max(sync_last_index_, peer_tip));
    if (target != sync_last_index_) {
        sync_last_index_ = target;
        sync_start_event_.publish(current_section_.load(), sync_last_index_);
    }
}

std::optional<SectionId> Dag::shadow_activation() const {
    if (node->consensus() == nullptr) {
        return std::nullopt;
    }
    const auto activation = node->consensus()->activation_section();
    return activation.has_value() ? std::optional<SectionId>(SectionId(activation.value())) : std::nullopt;
}

bool Dag::legacy_settlement(const Transaction &transaction, const std::optional<SectionId> &activation) const {
    return transaction.type() == TransactionType::MiningSettlement && activation.has_value()
           && transaction.section() < activation.value() && !node->network_id().is_zero()
           && transaction.receiver() == node->network_id()
           && ExtraChain::Consensus::mining_settlement_deltas(transaction).has_value();
}

void Dag::handle_sync_request() {
    timer_stop_event_.publish();

    // if (search_control_) {
    //     eLog("[Dag] Ignore sync, because search control");
    //     return;
    // }

    auto section = this->read_section(current_section_.load());

    if (last_info_.empty()) {
        eLog("BC 5");
        return;
    }

    bool                     need_sync              = false;
    bool                     need_recontrol         = false;
    bool                     current_section_exists = false;
    std::optional<SectionId> hot_gap_from;

    // eLog("[Dag] current: {}; send_sync_request, last_info_: {}", current_section_, last_info_);

    auto last_control = this->find_last_control();
    if (mode_ == DagMode::Full && current_section_.load() >= SectionId(0)) {
        const auto hot_floor = current_section_.load() >= SectionId(HOT_PACK_LAG - 1)
                                   ? current_section_.load() - SectionId(HOT_PACK_LAG - 1)
                                   : SectionId(0);
        const auto scan_from =
            std::max(history_floor(),
                     first_saved_section_ == SectionId(-1) ? hot_floor : std::max(hot_floor, first_saved_section_));
        for (auto id = scan_from; id <= current_section_.load(); id += SectionId(1)) {
            if (!read_section(id).has_value()) {
                hot_gap_from = id;
                need_sync    = true;
                break;
            }
        }
    }

    // The first section that this node must get from a peer.
    const auto needed_from = [&] {
        if (hot_gap_from.has_value()) {
            return hot_gap_from.value();
        }
        const auto zero = this->read_section(SectionId(0));
        if (!zero.has_value() || zero->transactions.empty() || current_section_.load() < SectionId(0)) {
            return SectionId(0);
        }
        return current_section_.load() + SectionId(1);
    }();
    // A Full peer can send any range. A Light peer keeps only its recent sections and has no
    // snapshot to give, so it is a source only for a Full node whose gap starts in that range.
    const auto can_serve = [&](const DagLastInfo &info) {
        if (info.mode != DagMode::Light) {
            return true;
        }
        return mode_ == DagMode::Full && info.first_section_id >= SectionId(0)
               && info.first_section_id <= needed_from;
    };

    if (!section.has_value()) {
        for (const auto &[_, info] : last_info_) {
            // eLog("----- {}", info);
            if (can_serve(info) && info.last_section_id >= SectionId(0)) {
                need_sync = true;
                break;
            }
        }
    } else {
        current_section_exists = true;
        const auto my_index    = section->id;
        const auto my_hash     = section->prev_hashs();

        // TODO: better cons
        for (const auto &[_, info] : last_info_) {
            if (info.mode == DagMode::Light) {
                // A Light control is local to its snapshot and is not compared.
                if (can_serve(info) && info.last_section_id > my_index) {
                    need_sync = true;
                    break;
                }
                continue;
            }

            if (info.last_section_id > my_index) {
                // Matching closed controls cannot prove that a peer's newer tail is already local.
                need_sync = true;
                break;
            }

            if (!last_control.has_value()) {
                if (info.last_control_section_id < SectionId(0)) {
                    continue;
                }
                control_started_event_.publish();
                this->start_control(Force::Active);
                last_control = this->find_last_control();
            }

            if (!last_control.has_value()) {
                need_recontrol = true;
                break;
            }

            eLog("____ {} {} {} {}",
                 last_control.value().section_id,
                 info.last_control_section_id,
                 last_control.value().control,
                 info.last_control_hash);
            eLog("____ {} {} {} {}",
                 last_control.value().section_id.to_string(),
                 info.last_control_section_id.to_string(),
                 last_control.value().control,
                 info.last_control_hash);

            if (last_control.value().section_id < info.last_control_section_id
                && info.last_control_section_id <= current_section_.load()) {
                // Build the missing controls from local sections before a peer request.
                // The local result must still match the control reported by the peer.
                this->start_control(Force::Active);
                last_control = this->find_last_control();

                if (!last_control.has_value() || last_control.value().section_id < info.last_control_section_id
                    || (last_control.value().section_id == info.last_control_section_id
                        && last_control.value().control != info.last_control_hash)) {
                    need_recontrol = true;
                    break;
                }
            }

            if (last_control.value().section_id == info.last_control_section_id
                && last_control.value().control != info.last_control_hash) {
                need_recontrol = true;
                break;
            }
        }
    }

    // Finality installs the sections of Shadow and refuses them from a section sync: a start behind the network
    // downloaded the tail twice and held the wallet in Sync for 30 s until the request timed out
    if (need_sync && !need_recontrol && mode_ == DagMode::Full && node->consensus() != nullptr) {
        const auto first = needed_from.to_int();
        if (first.has_value() && first.value() >= 0
            && node->consensus()->controls_section(static_cast<std::uint64_t>(first.value()))) {
            eLog("[Dag] Sections from {} come with finality", needed_from.to_string());
            need_sync = false;
        }
    }

    if (!need_sync && !need_recontrol && mode_ == DagMode::Full) {
        std::string peers;
        for (const auto &[id, info] : last_info_) {
            peers += fmt::format("{}={} ", id.substr(0, 6), info.last_section_id.to_string());
        }
        eLog("[Dag] Sync decision: nothing to do at section {} (peers: {})",
             current_section_.load().to_string(),
             peers.empty() ? "none" : peers);
        this->set_sync_status(DagSyncStatus::None);
        check_status_ = DagSyncStatus::None;
        this->process_cached_transactions();
        this->try_pack_hot();
        schedule_progressive_audit();
        // timer_sync->stop();

        eLog("BC 4");
        return; // end sync
    }

    int connections = requests_count_;
    int max_nodes   = std::min(connections, 1);

    // A control request needs the control chain of a Full peer.
    const bool control_request = need_recontrol && !need_sync;

    std::vector<std::pair<std::string, SectionId>> nodes_by_block;
    for (const auto &[id, info] : last_info_) {
        if (info.last_section_id >= SectionId(0) && can_serve(info)
            && (!control_request || info.mode == DagMode::Full)) {
            nodes_by_block.emplace_back(id, info.last_section_id);
        }
    }

    // Before Shadow starts, the history comes from peers this node has no reason to trust, so they are checked
    // against one another: a height above what any second peer reports is left out, and one peer cannot lead
    // the sync somewhere the others do not go
    if (const auto boundary = pending_activation_boundary(); boundary.has_value() && nodes_by_block.size() > 1) {
        const auto clamped = [&](const SectionId &section) {
            return std::min(section, boundary.value());
        };
        std::vector<SectionId> heights;
        for (const auto &[_, section] : nodes_by_block)
            heights.push_back(clamped(section));
        std::ranges::sort(heights, std::greater<> { });
        const auto confirmed = heights[1];
        std::erase_if(nodes_by_block, [&](const auto &source) {
            if (clamped(source.second) <= confirmed)
                return false;
            eWarning("[Dag] Peer {} reports section {} that no other peer confirms ({} at most)",
                     source.first.substr(0, 8),
                     source.second.to_string(),
                     confirmed.to_string());
            return true;
        });
    }

    // TODO: recheck
    if (nodes_by_block.empty()) {
        eLog("BC 3");
        this->set_sync_status(DagSyncStatus::None);
        check_status_ = DagSyncStatus::None;
        this->process_cached_transactions();
        this->try_pack_hot();
        // timer_sync->stop();

        return;
    }

    const auto available_sources = std::ranges::count_if(nodes_by_block, [this](const auto &source) {
        return !timed_out_sync_sources_.contains(source.first);
    });
    if (available_sources == 0) {
        timed_out_sync_sources_.clear();
    } else {
        std::erase_if(nodes_by_block, [this](const auto &source) {
            return timed_out_sync_sources_.contains(source.first);
        });
    }

    if (nodes_by_block.size() > max_nodes) {
        std::partial_sort(nodes_by_block.begin(),
                          nodes_by_block.begin() + max_nodes,
                          nodes_by_block.end(),
                          [](const auto &a, const auto &b) {
                              return a.second > b.second;
                          });
        nodes_by_block.resize(max_nodes);
    } else {
        std::sort(nodes_by_block.begin(), nodes_by_block.end(), [](const auto &a, const auto &b) {
            return a.second > b.second;
        });
    }

    if (sync_status_ != DagSyncStatus::Sections) {
        if (check_status_ != DagSyncStatus::Sections) {
            start_sync();
            eLog("BC 1");
            return;
        }

        // The check already collected the same signed peer state that sync
        // needs. Keep it so live traffic cannot delay a duplicate round trip.
        pack_hot_generation_.fetch_add(1);
        {
            std::lock_guard pack_lock(pack_mutex_);
            status_ = DagStatus::Sync;
        }
        status_event_.publish(DagStatus::Sync);
        timer_start_event_.publish(15001);
        set_sync_status(DagSyncStatus::Sections);
        check_status_ = DagSyncStatus::None;
    }

    eLog("BC 2");
    Responder responder(node->network());
    for (const auto &[id, _] : nodes_by_block) {
        // TODO
        responder.add_identifier(id);
    }
    sync_source_identifier_ = nodes_by_block.front().first;

    auto last_block = this->read_section(current_section_.load());
    auto sync_index = hot_gap_from.value_or(last_block.has_value() ? last_block->id + 1 : SectionId(0));
    // Section 0 is the sync base (genesis tx carries the network id). If we never
    // received it — even though live traffic already advanced current_section_ —
    // pull the chain from the very beginning; section sync merges idempotently.
    {
        auto zero = this->read_section(SectionId(0));
        if (!zero.has_value() || zero->transactions.empty()) {
            eLog("[Dag] handle_sync_request: genesis section missing — syncing from 0");
            sync_index = SectionId(0);
        }
    }

    // A node with pending Shadow documents takes legacy history only up to the activation
    // boundary. Later sections need finality proofs, which it verifies after activation.
    sync_last_index_ = limit_file_sync_target(nodes_by_block.front().second);

    // A control mismatch can be a consequence of a missing section. Fetch the
    // section first; accepting a peer control before its source data would hide
    // the gap and leave this node unable to reproduce the control hash.
    if (need_recontrol && !need_sync && !hot_gap_from.has_value() && mode_ == DagMode::Full) {
        if (!last_control.has_value()) {
            last_control = this->find_last_control(current_section_.load(), true);
        }
        if (!last_control.has_value()) {
            if (current_section_.load() != SectionId(-1)) {
                eCritical("[Dag] Sync fatal error");
                return;
            }
        }

        if (current_section_.load() != SectionId(-1)) {
            this->request_control_section(last_control->section_id, responder);
            return;
        } else {
            need_sync = true;
        }
    }

    if (!hot_gap_from.has_value() && current_section_exists && current_section_.load() >= sync_last_index_) {
        eLog("[Dag] Not need sync");

        // Drain any transactions parked while we were deciding whether to sync,
        // then go Ready (process_cached_transactions sets Ready + sync None).
        check_status_ = DagSyncStatus::None;
        this->process_cached_transactions();
        this->try_pack_hot();
        // start_check();
        return;
    }

    eLog("[Dag] sync_last_index: {} sections", sync_last_index_.to_string());
    // sync(sync_index, responder);
    if (mode_ == DagMode::Full) {
        if (sync_index == SectionId(0) && current_section_.load() >= SectionId(0)) {
            request_file_sections(SectionId(0),
                                  std::min(sync_last_index_, SectionId(file_sync_batch())),
                                  responder);
        } else {
            // Pack-capable peer: fetch cold history wholesale, then file-sync only the
            // hot tail once pack-sync finishes (see issue_next_pack_request) so the
            // two paths never overlap. Legacy peers fall straight through to file-sync.
            // A Light peer has no full packs, so it always sends file sections.
            auto peer_id      = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
            auto meta         = node->network()->peer_meta_for(peer_id);
            const auto source = last_info_.find(peer_id);
            const bool light_source = source != last_info_.end() && source->second.mode == DagMode::Light;
            if (!hot_gap_from.has_value() && !light_source && meta.has_value() && meta->supports_pack_sync()) {
                start_pack_sync(responder);
            } else {
                const auto request_to = std::min(sync_last_index_, sync_index + file_sync_batch());
                if (hot_gap_from.has_value()) {
                    std::lock_guard response_lock(file_sync_response_mutex_);
                    hot_gap_request_ = std::pair { sync_index, request_to };
                }
                request_file_sections(sync_index, request_to, responder);
            }
        }
    } else {
        request_light(responder);
    }

    // request from to
    check_status_ = DagSyncStatus::None;
    sync_start_event_.publish(sync_index, sync_last_index_);
    timer_start_event_.publish(30000);
    // eLog("Timer start");
    eLog("syncStart, timer 30 secs");
}

void Dag::clear_dag_folder() {
#ifdef IS_APP_CLIENT
    const std::filesystem::path dag_path      = ChainConst::DAG_FOLDER;
    const std::filesystem::path remove_path   = ChainConst::DAG_FOLDER + "_to_remove";
    const std::filesystem::path migrated_path = ChainConst::DAG_FOLDER + "_migrated";
    std::error_code             error;

    if (std::filesystem::exists(remove_path, error)) {
        node->post_storage([remove_path]() {
            std::error_code remove_error;
            std::filesystem::remove_all(remove_path, remove_error);
        });
    }

    error.clear();
    if (std::filesystem::exists(dag_path, error) && !std::filesystem::exists(migrated_path, error)
        && FileIo::write_atomic(migrated_path, {}).has_value()) {
        std::filesystem::rename(dag_path, remove_path, error);
        if (!error) {
            node->post_storage([remove_path]() {
                std::error_code remove_error;
                std::filesystem::remove_all(remove_path, remove_error);
            });
        }
        for (const auto *suffix : { "", "-wal", "-shm" }) {
            std::filesystem::remove(ChainConst::BALANCE_CACHE + suffix, error);
        }
        std::filesystem::remove(ChainConst::DAG_RANGE_PATH, error);

        current_section_     = SectionId(-1);
        first_saved_section_ = SectionId(-1);
    }
#endif
}

void Dag::clear_dag() {
#ifdef IS_APP_CLIENT
    history_revision_.fetch_add(1, std::memory_order_release);
    eLog("[Dag] Clearing...");
    pack_hot_generation_.fetch_add(1);
    std::lock_guard pack_lock(pack_mutex_);
    auto            max_section = file_section(current_section_.load());

    // The balance cache is emptied by reset_db below: its file removed under the open connection turns read-only
    std::error_code error;
    std::filesystem::remove(ChainConst::DAG_RANGE_PATH, error);

    #if defined(__ANDROID__) || defined(__APPLE__)
    for (SectionId i = SectionId(0); i <= max_section; ++i) {
        std::filesystem::remove_all(std::filesystem::path(ChainConst::DAG_FOLDER) / i.to_string(), error);
    }
    #else
    std::vector<std::filesystem::path> to_delete;
    const std::filesystem::path        parent_dir = ChainConst::DAG_FOLDER;
    const auto                         suffix     = Utils::generate_random_hex(4);

    for (SectionId i = SectionId(0); i <= max_section; ++i) {
        const auto old_path = parent_dir / i.to_string();
        if (!std::filesystem::exists(old_path, error)) {
            continue;
        }
        const auto new_path = parent_dir / (i.to_string() + "_del_" + suffix);
        std::filesystem::rename(old_path, new_path, error);
        if (!error) {
            to_delete.push_back(new_path);
        }
        error.clear();
    }

    if (!to_delete.empty()) {
        node->post_storage([paths = std::move(to_delete)]() {
            for (const auto &path : paths) {
                std::error_code remove_error;
                std::filesystem::remove_all(path, remove_error);
            }
        });
    }
    #endif

    auto guard = cached_txs_.lock_mut();
    guard->clear();
    {
        std::lock_guard responder_lock(cached_tx_responders_mutex_);
        cached_tx_responders_.clear();
    }
    // sended_transactions.clear();
    current_section_     = SectionId(-1);
    first_saved_section_ = SectionId(-1);
    status_              = DagStatus::Started;
    {
        std::lock_guard base_lock(base_mutex_);
        base_.reset();
    }
    std::filesystem::remove(ChainConst::DAG_BASE_PATH, error);

    cache_.reset_db();
    cache_.init_db();

    // Also clear hot and packed storage. Keep the open SQLite files in place;
    // Windows does not allow removal of an open database.
    std::error_code ec;
    if (hot_section_store_)
        hot_section_store_->clear();
    for (const auto &entry : std::filesystem::directory_iterator(ChainConst::DAG_HOT_FOLDER, ec)) {
        if (ec)
            break;
        const auto name = entry.path().filename().string();
        if (name == "HotSections.db" || name == "HotSections.db-wal" || name == "HotSections.db-shm")
            continue;
        std::filesystem::remove_all(entry.path(), ec);
        if (ec)
            break;
    }
    if (pack_registry_)
        pack_registry_->close_readers();
    std::filesystem::remove_all(ChainConst::DAG_PACKS_FOLDER, ec);
    std::filesystem::create_directories(ChainConst::DAG_HOT_FOLDER);
    std::filesystem::create_directories(ChainConst::DAG_PACKS_FOLDER);
    if (pack_registry_)
        pack_registry_->rescan();
    next_pack_index_ = 0;
    if (chain_index_enabled_ && chain_index_)
        chain_index_->clear();
    transaction_cache_.clear();
    if (control_index_)
        control_index_->clear();

    history_revision_.fetch_add(1, std::memory_order_release);
    eLog("[Dag] Cleared");
#endif
}

// ---- Pack-level sync (peers with dag_version >= 100) ------------------------

void Dag::network_pack_list_request(const Responder &responder) {
    if (!pack_registry_)
        return;

    const auto peer_id = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    const auto meta    = node->network()->peer_meta_for(peer_id);
    if (!meta.has_value() || !meta->supports_pack_sync()) {
        eWarning("[Dag] Reject pack list request without negotiated pack support");
        return;
    }

    PackList list;
    auto     spans = pack_registry_->spans(); // in-memory metadata, no file I/O
    list.packs.reserve(spans.size());
    for (const auto &s : spans) {
        list.packs.push_back(PackInfo {
            .pack_id       = s.id,
            .first_section = s.first,
            .last_section  = s.last,
        });
    }

    node->network()->send_message(list,
                                  MessageType::DagPackList,
                                  SendMode::Focused,
                                  MessageStatus::Response,
                                  responder);
}

void Dag::network_pack_request(const PackRequest &req, const Responder &responder) {
    if (!pack_registry_)
        return;

    const auto peer_id = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    const auto meta    = node->network()->peer_meta_for(peer_id);
    if (!meta.has_value() || !meta->supports_pack_sync()) {
        eWarning("[Dag] Reject pack request without negotiated pack support");
        return;
    }

    auto total = pack_registry_->pack_byte_size(req.pack_id);
    if (!total.has_value() || *total == 0 || *total > PACK_SYNC_MAX_PACK_BYTES) {
        eWarning("[Dag] Pack {} requested but missing locally", req.pack_id);
        return; // peer will time out / move on
    }

    auto chunk = pack_registry_->read_chunk(req.pack_id, req.offset, PACK_SYNC_CHUNK);
    if (!chunk.has_value()) {
        eWarning("[Dag] Pack {} chunk at {} read failed", req.pack_id, req.offset);
        return;
    }

    PackData out {
        .pack_id    = req.pack_id,
        .offset     = req.offset,
        .total_size = *total,
        .bytes      = std::move(*chunk),
    };
    node->network()->send_message(out,
                                  MessageType::DagPackData,
                                  SendMode::Focused,
                                  MessageStatus::Response,
                                  responder);
}

void Dag::start_pack_sync(const Responder &responder) {
    {
        std::lock_guard lock(pack_sync_mutex_);
        pack_list_asked_ = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    }
    // Fresh message id: the core dedups Requests by message_id, so reusing the shared sync responder's id gets
    // dropped.
    node->network()->send_message(PackList {},
                                  MessageType::DagPackList,
                                  SendMode::Focused,
                                  MessageStatus::Request,
                                  responder.with_new_message_id());
}

void Dag::network_pack_list_response(const PackList &list, const Responder &responder) {
    if (waiting_for_start()) {
        return;
    }
    if (!pack_registry_)
        return;

    std::lock_guard response_lock(file_sync_response_mutex_);
    const auto peer_id = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    const auto meta    = node->network()->peer_meta_for(peer_id);
    if (!meta.has_value() || !meta->supports_pack_sync() || list.packs.size() > PACK_SYNC_MAX_PACKS) {
        eWarning("[Dag] Reject invalid or unnegotiated pack list");
        return;
    }
    {
        std::lock_guard lock(pack_sync_mutex_);
        if (peer_id.empty() || pack_list_asked_ != peer_id) {
            eWarning("[Dag] Reject a pack list that was not asked for");
            return;
        }
        pack_list_asked_.clear();
    }

    auto local_ids = pack_registry_->known_packs();
    std::sort(local_ids.begin(), local_ids.end());

    std::vector<Pack::PackId> missing;
    missing.reserve(list.packs.size());
    std::unordered_set<Pack::PackId> advertised;
    const auto                       boundary = pending_activation_boundary();
    // A pack of empty sections far ahead moved the tip there, and each leader then built its block over them
    const auto latest = node->consensus() == nullptr ? std::nullopt : node->consensus()->latest_possible_section();
    for (const auto &p : list.packs) {
        if (p.pack_id > PACK_SYNC_MAX_ID) {
            eWarning("[Dag] Reject pack list with overflowing id {}", p.pack_id);
            return;
        }
        const SectionId expected_first(p.pack_id * Pack::SECTIONS_PER_PACK);
        const SectionId expected_last = expected_first + Pack::SECTIONS_PER_PACK - 1;
        if (p.first_section != expected_first || p.last_section != expected_last
            || !advertised.insert(p.pack_id).second) {
            eWarning("[Dag] Reject pack list with invalid range for pack {}", p.pack_id);
            return;
        }
        // A pending Shadow activation takes no pack past its boundary (see handle_sync_request).
        if (!std::binary_search(local_ids.begin(), local_ids.end(), p.pack_id)
            && (!boundary.has_value() || expected_last <= boundary.value())
            && (!latest.has_value() || expected_last <= SectionId(latest.value()))) {
            missing.push_back(p.pack_id);
        }
    }
    std::sort(missing.begin(), missing.end()); // ascending — sync history forward

    const auto epoch = consensus_epoch();
    {
        std::lock_guard<std::mutex> lock(pack_sync_mutex_);
        if (failed_pack_.has_value()
            && (failed_pack_->epoch != epoch
                || std::chrono::steady_clock::now() - failed_pack_->at >= std::chrono::minutes(10))) {
            failed_pack_.reset();
        }
        if (failed_pack_.has_value()) {
            std::erase_if(missing, [&](Pack::PackId id) { return id >= failed_pack_->id; });
        }
        pack_sync_pending_       = std::move(missing);
        pack_sync_in_flight_     = false;
        pack_sync_peer_          = peer_id;
        pack_sync_fallback_from_ = std::nullopt;
    }

    eLog("[Dag] Pack sync: {} packs missing locally", pack_sync_pending_.size());
    issue_next_pack_request(responder);
}

void Dag::issue_next_pack_request(const Responder &responder) {
    Pack::PackId             next_id;
    bool                     has_next      = false;
    bool                     finished      = false;
    bool                     installed_any = false;
    std::optional<SectionId> fallback_from;
    {
        std::lock_guard<std::mutex> lock(pack_sync_mutex_);
        if (pack_sync_in_flight_)
            return;
        if (pack_sync_pending_.empty()) {
            eLog("[Dag] Pack sync: all packs received");
            finished                 = true;
            fallback_from            = pack_sync_fallback_from_;
            installed_any            = pack_history_dirty_;
        } else {
            next_id = pack_sync_pending_.front();
            pack_sync_pending_.erase(pack_sync_pending_.begin());
            pack_sync_in_flight_   = true;
            pack_sync_current_id_  = next_id;
            pack_sync_next_offset_ = PACK_SYNC_CHUNK;
            pack_sync_total_size_  = 0;
            pack_sync_outstanding_offsets_.clear();
            pack_sync_received_offsets_.clear();
            pack_sync_outstanding_offsets_.insert(0);
            has_next = true;
        }
    }

    if (finished) {
        // Installed packs extend history backwards, so pull first_saved_section_ down to their coverage.
        SectionId tail_from = current_section_.load() + 1;
        if (pack_registry_) {
            auto known_packs = pack_registry_->known_packs();
            std::sort(known_packs.begin(), known_packs.end());
            Pack::PackId contiguous_count = 0;
            for (const auto pack_id : known_packs) {
                if (pack_id != contiguous_count)
                    break;
                ++contiguous_count;
            }
            if (contiguous_count > 0) {
                const SectionId packed_last(contiguous_count * Pack::SECTIONS_PER_PACK - 1);
                if (first_saved_section_ == SectionId(-1) || SectionId(0) < first_saved_section_) {
                    first_saved_section_ = SectionId(0);
                }
                if (!fallback_from.has_value() && packed_last > current_section_.load()) {
                    set_current_section(packed_last);
                }
                // Only a contiguous prefix can move file sync past cold history.
                if (packed_last + 1 > tail_from) {
                    tail_from = packed_last + 1;
                }
            }
        }
        if (fallback_from.has_value() && *fallback_from < tail_from) {
            tail_from = *fallback_from;
        }
        update_range(/*allow_lower_first*/ true);

        // Cold history is in place; now pull the hot tail per-section.
        if (mode_ == DagMode::Full && tail_from <= sync_last_index_) {
            request_file_sections(tail_from,
                                  std::min(sync_last_index_, tail_from + file_sync_batch()),
                                  responder);
            return;
        }

        // A chain can end exactly at a pack boundary. There is no hot tail in
        // that case, so finish the same derived-state work as file sync.
        if (mode_ == DagMode::Full) {
            if (installed_any && control_index_) {
                control_index_->clear();
                control_index_ready_.store(false);
            }
            start_control();
            process_cached_transactions();
            sync_finish_event_.publish();

            // Packs that only add sections past the local tip leave the cache valid: it goes on from where it is
            if (installed_any && history_sync_needs_replay()) {
                if (cache_.reset_db())
                    clear_pack_history_dirty();
                cache_.init_db();
            } else {
                clear_pack_history_dirty();
            }
            cache_.check_and_update_cache_thread(current_section_.load());
            repair_control_chain();
            try_pack_hot();

            if (installed_any && chain_index_enabled_ && chain_index_) {
                schedule_index_rebuild();
            }
        }
    }
    if (!has_next)
        return;

    // Everything before this pack is already here
    sync_progress_event_.publish(SectionId(next_id * Pack::SECTIONS_PER_PACK));
    // Fresh message id per pack request: the core dedups Requests by message_id, dropping reuses of the sync
    // responder's id.
    PackRequest req { .pack_id = next_id, .offset = 0 };
    node->network()->send_message(req,
                                  MessageType::DagPackRequest,
                                  SendMode::Focused,
                                  MessageStatus::Request,
                                  responder.with_new_message_id());
}

void Dag::issue_pack_window(const Responder &responder) {
    std::vector<PackRequest> requests;
    {
        std::lock_guard<std::mutex> lock(pack_sync_mutex_);
        if (!pack_sync_in_flight_ || pack_sync_total_size_ == 0)
            return;
        const auto sync_window = node->runtime_limits().pack_sync_window;
        while (pack_sync_outstanding_offsets_.size() < sync_window
               && pack_sync_next_offset_ < pack_sync_total_size_) {
            const auto offset = pack_sync_next_offset_;
            pack_sync_next_offset_ += PACK_SYNC_CHUNK;
            if (pack_sync_received_offsets_.contains(offset)
                || !pack_sync_outstanding_offsets_.insert(offset).second) {
                continue;
            }
            requests.push_back(PackRequest { .pack_id = pack_sync_current_id_, .offset = offset });
        }
    }
    for (const auto &request : requests) {
        node->network()->send_message(request,
                                      MessageType::DagPackRequest,
                                      SendMode::Focused,
                                      MessageStatus::Request,
                                      responder.with_new_message_id());
    }
}

bool Dag::mark_pack_history_dirty(const SectionId &from, bool extends) {
    std::lock_guard lock(pack_sync_mutex_);
    if (chain_index_ && !chain_index_->invalidate_derived_index_from(from)) {
        eWarning("[Dag] Cannot retain pending index reconstruction");
        return false;
    }
    const bool keep   = extends && (!pack_history_dirty_ || pack_history_extends_);
    const auto lowest = pack_history_dirty_ ? std::min(pack_history_from_, from) : from;
    if (pack_history_dirty_ && pack_history_extends_ == keep && pack_history_from_ == lowest)
        return true;
    // Persist before the pack becomes visible: a stop between installation and
    // cache replay must not make the previous balance snapshot authoritative.
    // Only packs that add sections past the local tip leave that snapshot valid
    // Decimal on every thread: a pack handler runs in the hex wire format, and the start reads decimal only.
    // "extends 21fb24" became section 0 and a rebuild of the whole index
    const auto marker =
        fmt::format("{} {}", keep ? PackHistoryExtends : std::string_view("rewrites"), lowest.to_string());
    if (!FileIo::write_atomic(ChainConst::PACK_REPLAY_REQUIRED, marker).has_value()) {
        eWarning("[Dag] Cannot record pending pack history replay");
        return false;
    }
    pack_history_dirty_   = true;
    pack_history_extends_ = keep;
    pack_history_from_    = lowest;
    return true;
}

bool Dag::history_sync_needs_replay() {
    bool                     dirty   = false;
    bool                     extends = true;
    std::optional<SectionId> rewrote;
    {
        std::lock_guard lock(pack_sync_mutex_);
        dirty   = pack_history_dirty_;
        extends = pack_history_extends_;
        rewrote = file_sync_rewrote_from_;
        file_sync_rewrote_from_.reset();
    }
    if (!dirty && !rewrote.has_value()) {
        return false;
    }
    const bool replay = (dirty && !extends) || rewrote.has_value();
    if (rewrote.has_value()) {
        eLog("[Dag] Synced history rewrote local sections from {}: balance cache at {} is summed again from genesis",
             rewrote.value(),
             cache_.section());
    } else {
        eLog("[Dag] Synced packs {}: balance cache at {} {}",
             replay ? "rewrote local sections" : "only extended the chain",
             cache_.section(),
             replay ? "is summed again from genesis" : "is kept");
    }
    return replay;
}

std::uint64_t Dag::consensus_epoch() const {
    return node->consensus() != nullptr ? node->consensus()->epoch() : 0;
}

bool Dag::accept_received_pack(Pack::PackId id, const Pack::Reader &reader) {
    if (!validate_received_pack(id, reader))
        return false;
    // A replay rebuilds the balance cache from genesis: 52 s for 60k sections on the stand,
    // on a network thread, after every rejoin across a pack boundary. A node that already
    // holds the same sections has nothing to replay.
    const auto changed = received_pack_changes_from(reader);
    if (!changed.has_value()) {
        eLog("[Dag] Pack {} matches the local history; no replay needed", id);
        return true;
    }
    // A pack that only adds sections past the local tip leaves every balance summed so far as it was
    return mark_pack_history_dirty(changed.value(), current_section_.load() < changed.value());
}

namespace {
    // The pack's own section, or that section without its control as a section sync writes it. A row with another
    // control may be a control repair made after packing and stays
    bool adds_nothing_to_pack(const SectionId &id, const std::string &hot, const std::string &packed) {
        if (hot == packed)
            return true;
        auto row  = Json::deserialize<Section>(hot);
        auto pack = Json::deserialize<Section>(packed);
        if (!row.has_value() || !pack.has_value() || row.value().control.has_value())
            return false;
        row.value().id  = id;
        pack.value().id = id;
        pack.value().control.reset();
        return Json::serialize(row.value()) == Json::serialize(pack.value());
    }
} // namespace

// A refused pack sends the sync on section by section, and those rows have no controls. Read before the pack, they
// hid it: the next pack found no control to chain from and was refused on every round, so the node never caught
// up. Only such copies go: a row with other transactions or another control may be a repair
std::size_t Dag::drop_hot_copies_under_pack(Pack::PackId id) {
    std::lock_guard pack_lock(pack_mutex_);
    if (!hot_section_store_ || !pack_registry_ || id > PACK_SYNC_MAX_ID)
        return 0;
    const SectionId pack_first(id * Pack::SECTIONS_PER_PACK);
    const SectionId pack_last = pack_first + Pack::SECTIONS_PER_PACK - 1;
    const auto      bounds    = hot_section_store_->bounds();
    if (!bounds.has_value() || bounds.value().second < pack_first || pack_last < bounds.value().first)
        return 0;

    WireFormat::Scope canonical(WireFormat::Mode::Canonical);
    const auto        base    = this->base();
    std::size_t       dropped = 0;
    std::size_t       kept    = 0;
    for (auto first = pack_first; first <= pack_last; first += Pack::SECTIONS_PER_FRAME) {
        const auto last = std::min(pack_last, first + Pack::SECTIONS_PER_FRAME - 1);
        const auto hot  = hot_section_store_->read_range(first, last);
        if (hot.empty())
            continue;
        std::map<SectionId, std::string> packed;
        for (auto &[section, bytes] : pack_registry_->read_sections(first, last)) {
            packed.emplace(section, std::move(bytes));
        }
        for (const auto &[section, bytes] : hot) {
            if (base != nullptr && (section == SectionId(0) || section == SectionId(base->section)))
                continue;
            const auto stored = packed.find(section);
            if (stored == packed.end() || !adds_nothing_to_pack(section, bytes, stored->second)) {
                ++kept;
                continue;
            }
            if (hot_section_store_->erase_range(section, section))
                ++dropped;
        }
    }
    if (dropped != 0 || kept != 0) {
        eLog("[Dag] Pack {}: dropped {} hot copies of its sections, kept {} that differ", id, dropped, kept);
    }
    return dropped;
}

std::optional<SectionId> Dag::received_pack_changes_from(const Pack::Reader &reader) const {
    WireFormat::Scope canonical(WireFormat::Mode::Canonical);
    const auto        first = reader.first_section();
    const auto        last  = reader.last_section();
    for (SectionId frame_first = first; frame_first <= last; frame_first += Pack::SECTIONS_PER_FRAME) {
        const auto frame_last = std::min(last, frame_first + Pack::SECTIONS_PER_FRAME - 1);
        const auto rows       = reader.read_range(frame_first, frame_last);
        if (SectionId(rows.size()) != frame_last - frame_first + 1)
            return frame_first;
        std::optional<SectionId> changed;
        for (const auto &[section_id, payload] : rows) {
            if (changed.has_value() && *changed <= section_id)
                continue;
            auto received = Json::deserialize<Section>(payload);
            if (!received.has_value()) {
                changed = section_id;
                continue;
            }
            received.value().id = section_id;
            auto local          = read_section(section_id);
            if (!local.has_value()) {
                // Sync does not store empty sections.
                if (!received.value().transactions.empty() || received.value().control.has_value())
                    changed = section_id;
                continue;
            }
            local.value().id = section_id;
            if (Json::serialize(local.value()) != Json::serialize(received.value()))
                changed = section_id;
        }
        if (changed.has_value())
            return changed;
    }
    return std::nullopt;
}

bool Dag::received_pack_matches_history(const Pack::Reader &reader) const {
    return !received_pack_changes_from(reader).has_value();
}

void Dag::clear_pack_history_dirty() {
    const auto      cached = cache_.section();
    std::lock_guard lock(pack_sync_mutex_);
    if (!pack_history_dirty_)
        return;
    // Only a cache summed again, or packs that only extended the chain, let the marker go
    if (cached != SectionId(-1) && !pack_history_extends_)
        return;
    if (chain_index_ && !chain_index_->invalidate_derived_index_from(pack_history_from_)) {
        eWarning("[Dag] Cannot retain pending index reconstruction");
        return;
    }
    std::error_code error;
    std::filesystem::remove(ChainConst::PACK_REPLAY_REQUIRED, error);
    if (error) {
        eWarning("[Dag] Cannot clear pending pack history replay: {}", error.message());
        return;
    }
    pack_history_dirty_ = false;
}

void Dag::network_pack_data_response(const PackData &data, const Responder &responder) {
    if (waiting_for_start()) {
        return;
    }
    if (!pack_registry_)
        return;

    std::lock_guard response_lock(file_sync_response_mutex_);
    const auto peer_id = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    const auto meta    = node->network()->peer_meta_for(peer_id);
    if (!meta.has_value() || !meta->supports_pack_sync()) {
        eWarning("[Dag] Reject pack data without negotiated pack support");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(pack_sync_mutex_);
        if (!pack_sync_in_flight_ || peer_id != pack_sync_peer_ || data.pack_id != pack_sync_current_id_
            || !pack_sync_outstanding_offsets_.contains(data.offset) || data.total_size == 0
            || data.total_size > PACK_SYNC_MAX_PACK_BYTES || data.offset >= data.total_size || data.bytes.empty()
            || data.bytes.size() > PACK_SYNC_CHUNK || data.offset + data.bytes.size() > data.total_size
            || (pack_sync_total_size_ != 0 && pack_sync_total_size_ != data.total_size)) {
            eWarning("[Dag] Unexpected pack {} chunk at {}", data.pack_id, data.offset);
            return;
        }
        pack_sync_total_size_ = data.total_size;
    }

    auto res = pack_registry_->install_chunk(data.pack_id, data.offset, data.bytes, false);
    if (!res.has_value()) {
        eWarning("[Dag] Pack {} chunk at {} install failed: error {}",
                 data.pack_id,
                 data.offset,
                 static_cast<int>(res.error()));
        // Abort this pack; clear in_flight so the next pack can proceed.
        {
            std::lock_guard<std::mutex> lock(pack_sync_mutex_);
            pack_sync_in_flight_ = false;
            pack_sync_outstanding_offsets_.clear();
            pack_sync_received_offsets_.clear();
            const SectionId failed_from(data.pack_id * Pack::SECTIONS_PER_PACK);
            if (!pack_sync_fallback_from_.has_value() || failed_from < *pack_sync_fallback_from_)
                pack_sync_fallback_from_ = failed_from;
        }
        issue_next_pack_request(responder);
        return;
    }

    bool complete = false;
    {
        std::lock_guard<std::mutex> lock(pack_sync_mutex_);
        pack_sync_outstanding_offsets_.erase(data.offset);
        pack_sync_received_offsets_.insert(data.offset);
        const auto expected = static_cast<std::size_t>((data.total_size + PACK_SYNC_CHUNK - 1) / PACK_SYNC_CHUNK);
        complete = pack_sync_received_offsets_.size() == expected && pack_sync_outstanding_offsets_.empty();
    }

    // A chunk shows the source is alive. The sync watchdog counted only from the start of the sync, so it
    // restarted a sync that was doing well; a whole pack is also verified here, which takes its own time
    keep_sync_alive(complete ? 180000 : 30000);
    if (!complete) {
        issue_pack_window(responder);
        return;
    }

    // All offsets are present. Finalization verifies the complete pack before
    // it becomes visible in the registry.
    auto finalized =
        pack_registry_->install_chunk(data.pack_id,
                                      data.total_size,
                                      { },
                                      true,
                                      [this, id = data.pack_id](const Pack::Reader &reader) {
                                          return accept_received_pack(id, reader);
                                      });
    if (!finalized.has_value()) {
        eWarning("[Dag] Pack {} finalization failed: error {}", data.pack_id, static_cast<int>(finalized.error()));
        const auto epoch = consensus_epoch();
        {
            std::lock_guard<std::mutex> lock(pack_sync_mutex_);
            pack_sync_in_flight_ = false;
            pack_sync_outstanding_offsets_.clear();
            pack_sync_received_offsets_.clear();
            const SectionId failed_from(data.pack_id * Pack::SECTIONS_PER_PACK);
            if (!pack_sync_fallback_from_.has_value() || failed_from < *pack_sync_fallback_from_)
                pack_sync_fallback_from_ = failed_from;
            // A node behind by an epoch cannot check the records of the next one, and every later pack failed the
            // same way: a phone downloaded ~900 MB in 90 minutes to throw it away. The sections go on from here, and
            // the packs from this one wait for the next epoch or ten minutes
            pack_sync_pending_.clear();
            failed_pack_ = FailedPack { .id = data.pack_id, .epoch = epoch, .at = std::chrono::steady_clock::now() };
        }
        issue_next_pack_request(responder);
        return;
    }

    // Pack fully received and installed.
    history_revision_.fetch_add(1, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(pack_sync_mutex_);
        pack_sync_in_flight_ = false;
        pack_sync_outstanding_offsets_.clear();
        pack_sync_received_offsets_.clear();
    }
    eLog("[Dag] Pack {} installed ({} bytes)", data.pack_id, data.total_size);
    drop_hot_copies_under_pack(data.pack_id);
    sync_progress_event_.publish(SectionId((data.pack_id + 1) * Pack::SECTIONS_PER_PACK - 1));
    keep_sync_alive(30000);

    issue_next_pack_request(responder);
}

bool Dag::validate_pack_controls(Pack::PackId                                                    id,
                                 const std::function<std::optional<Section>(const SectionId &)> &read) const {
    const auto reject = [id](std::string_view reason) {
        eWarning("[Dag] Reject pack {}: {}", id, reason);
        return false;
    };
    if (id > PACK_SYNC_MAX_ID)
        return reject("pack id overflow");

    const SectionId expected_first(id * Pack::SECTIONS_PER_PACK);
    const SectionId expected_last    = expected_first + Pack::SECTIONS_PER_PACK - 1;
    const auto      read_for_control = [&](const SectionId &section_id) -> std::optional<Section> {
        if (section_id >= expected_first && section_id <= expected_last)
            return read(section_id);
        return read_section(section_id);
    };

    SectionId  control_id = expected_first;
    const auto remainder  = control_id % CONTROL_INTERVAL;
    if (remainder != 0)
        control_id = control_id + (CONTROL_INTERVAL - remainder);

    for (; control_id <= expected_last; control_id = control_id + CONTROL_INTERVAL) {
        const auto control_section = read_for_control(control_id);
        if (!control_section.has_value() || !control_section.value().control.has_value())
            return reject("missing control section");

        const SectionId interval_first =
            control_id == SectionId(0) ? SectionId(0) : control_id - CONTROL_INTERVAL_DIFF;
        std::string section_hashes;
        for (SectionId section_id = interval_first; section_id <= control_id; section_id = section_id + 1) {
            const auto section = read_for_control(section_id);
            if (!section.has_value())
                return reject("incomplete control interval");
            const auto input = section.value().transactions.empty()
                                   ? section_id.to_string()
                                   : section_id.to_string() + section.value().calculate_hash();
            section_hashes += Utils::calculate_hash(input);
        }

        auto expected_control = Utils::calculate_hash(section_hashes);
        if (control_id != SectionId(0)) {
            const auto previous = read_for_control(control_id - CONTROL_INTERVAL);
            if (!previous.has_value() || !previous.value().control.has_value())
                return reject("missing previous control");
            expected_control = Utils::calculate_hash(previous.value().control.value() + expected_control);
        }
        if (control_section.value().control.value() != network_control(control_id, expected_control))
            return reject("control hash mismatch");
    }

    return true;
}

// The old hash joins the amount and the time without a mark between them: 100 at 1733456789012 and 1001 at
// 733456789012 share one hash and one signature. A digit moved over takes the time out of the life of the network
bool Dag::legacy_time_valid(const Transaction &transaction, std::optional<std::uint64_t> start) const {
    static constexpr std::uint64_t MillisecondTime = 1'000'000'000'000ULL;
    static constexpr std::uint64_t ClockTolerance  = 24ULL * 60 * 60 * 1000;
    if (transaction.consensus_intent().has_value() || transaction.type() == TransactionType::Genesis
        || transaction.type() == TransactionType::Balance || is_system_record(transaction.type())) {
        return true;
    }
    if (!start.has_value()) {
        start = network_start_time_.load(std::memory_order_acquire);
        if (start.value() == 0) {
            const auto genesis = read_section(SectionId(0));
            if (!genesis.has_value()) {
                return true;
            }
            for (const auto &first : genesis.value().transactions) {
                if (first.type() == TransactionType::Genesis) {
                    start = first.timestamp();
                }
            }
            network_start_time_.store(start.value(), std::memory_order_release);
        }
    }
    return start.value() < MillisecondTime
           || (transaction.timestamp() >= start.value()
               && transaction.timestamp() <= Utils::current_date_ms() + ClockTolerance);
}

bool Dag::validate_received_pack(Pack::PackId id, const Pack::Reader &reader) const {
    const auto reject = [id](std::string_view reason) {
        eWarning("[Dag] Reject pack {}: {}", id, reason);
        return false;
    };
    if (id > PACK_SYNC_MAX_ID)
        return reject("pack id overflow");

    const SectionId expected_first(id * Pack::SECTIONS_PER_PACK);
    const SectionId expected_last = expected_first + Pack::SECTIONS_PER_PACK - 1;
    if (reader.id() != id || reader.first_section() != expected_first || reader.last_section() != expected_last
        || reader.count() != Pack::SECTIONS_PER_PACK) {
        return reject("header range mismatch");
    }

    std::unordered_map<std::string, Actor<KeyPublic>> actor_cache;
    const auto                                        activation = shadow_activation();
    std::optional<std::uint64_t>                      network_start;

    const auto valid_control = [](const std::optional<std::string> &control) {
        if (!control.has_value())
            return true;
        return control->size() == 64 && std::ranges::all_of(*control, [](unsigned char value) {
                   return std::isxdigit(value) != 0;
               });
    };

    for (SectionId frame_first = expected_first; frame_first <= expected_last;
         frame_first += Pack::SECTIONS_PER_FRAME) {
        const auto frame_last = std::min(expected_last, frame_first + Pack::SECTIONS_PER_FRAME - 1);
        const auto rows       = reader.read_range(frame_first, frame_last);
        if (SectionId(rows.size()) != frame_last - frame_first + 1)
            return reject("incomplete section range");
        for (const auto &[section_id, payload] : rows) {
            WireFormat::Scope canonical(WireFormat::Mode::Canonical);
            auto              section = Json::deserialize<Section>(payload);
            if (!section.has_value())
                return reject("section parse failed");
            // The pack frame index is the authoritative section location. Existing
            // readers apply the same normalization to older packed payloads.
            section.value().id = section_id;
            if (!valid_control(section.value().control))
                return reject("invalid control encoding");

            for (const auto &tx : section.value().transactions) {
                if (tx.section() != section_id)
                    return reject("transaction section mismatch");
                if (tx.hash() != tx.calculate_hash() && tx.hash() != tx.calculate_hash_hex())
                    return reject("transaction hash mismatch");
                if (tx.type() == TransactionType::Genesis || tx.type() == TransactionType::Balance) {
                    if (validate_initial_transaction(tx) != TransactionProveError::NoError) {
                        return reject("invalid network initialization transaction");
                    }
                    if (tx.type() == TransactionType::Genesis)
                        network_start = tx.timestamp();
                    continue;
                }
                if (!legacy_time_valid(tx, network_start))
                    return reject("transaction outside the life of the network");
                if (is_system_record(tx.type())) {
                    if ((node->consensus() == nullptr || !node->consensus()->verify_mining_transaction(tx))
                        && !legacy_settlement(tx, activation)) {
                        return reject("invalid system record");
                    }
                    continue;
                }
                if ((tx.type() == TransactionType::IntentCancel || tx.type() == TransactionType::ContractRejected
                     || tx.type() == TransactionType::TransferRejected
                     || tx.type() == TransactionType::MiningRejected)
                    && !tx.consensus_intent().has_value())
                    return reject("missing cancellation or rejection intent");
                // The blocks of the consensus hold requests and system records only
                if (activation.has_value() && section_id >= SectionId(activation.value())
                    && !tx.consensus_intent().has_value())
                    return reject("a transaction of the old network above the activation");
                if (Utils::is_container_empty(tx.signature()))
                    return reject("missing transaction signature");

                const auto sender_id = tx.sender().to_string();
                auto       sender    = actor_cache.find(sender_id);
                if (sender == actor_cache.end()) {
                    auto loaded = node->actor_index()->read_actor_old(tx.sender());
                    if (loaded.empty())
                        return reject("unknown transaction sender");
                    sender = actor_cache.emplace(sender_id, std::move(loaded)).first;
                }

                // History below the activation was finalized under earlier protocols too
                if (tx.consensus_intent().has_value() && activation.has_value()
                    && section_id < activation.value()) {
                    if (!ExtraChain::Consensus::verify_materialized_intent(
                            tx, Utils::to_base64(sender->second.key().public_key()), true)) {
                        return reject("invalid transaction signature");
                    }
                    continue;
                }
                // The content hash was checked above. Verify the signature against
                // that exact stored hash, instead of recalculating and checking both
                // canonical and legacy preimages for every transaction.
                if (!tx.verify(sender->second))
                    return reject("invalid transaction signature");
            }
        }
    }

    std::map<SectionId, std::string> frame;
    return validate_pack_controls(id, [&](const SectionId &section_id) -> std::optional<Section> {
        if (!frame.contains(section_id)) {
            frame.clear();
            const SectionId first = section_id - (section_id - expected_first) % Pack::SECTIONS_PER_FRAME;
            for (auto &[key, payload] :
                 reader.read_range(first, std::min(expected_last, first + Pack::SECTIONS_PER_FRAME - 1))) {
                frame.emplace(key, std::move(payload));
            }
        }
        const auto found = frame.find(section_id);
        if (found == frame.end())
            return std::nullopt;
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        auto              section = Json::deserialize<Section>(found->second);
        if (!section.has_value())
            return std::nullopt;
        section.value().id = section_id;
        return std::move(section.value());
    });
}

// ---- Balance-cache snapshot (peers with dag_version >= 100) ------------------

void Dag::network_cache_snapshot_request(const Responder &responder) {
    (void)responder;
    eWarning("[Dag] Ignore cache snapshot request: network snapshots are not trusted");
}

void Dag::network_cache_snapshot_response(const std::string &compressed, const Responder &responder) {
    (void)compressed;
    (void)responder;
    eWarning("[Dag] Reject cache snapshot: rebuild balances from verified sections");
}

void Dag::request_cache_snapshot(const Responder &responder) {
    (void)responder;
}

// -----------------------------------------------------------------------------

void Dag::try_pack_hot() {
    if (waiting_for_start()) {
        return;
    }
    if (!pack_registry_)
        return;
    // A light chain holds the genesis and loose sections, no history: each start tried pack 0 and was refused
    if (mode_ == DagMode::Light) {
        return;
    }

    // Sealing a pack is irreversible. Never do it while a sync is in flight:
    // set_current_section() only moves forward, so a high section arriving first
    // can push current_section_ ahead of sections that are still downloading, and
    // we'd seal their slots as empty. Packing only the at-rest cold tail (status
    // Ready, or at startup before any sync starts) avoids that race.
    if (status_ == DagStatus::Sync)
        return;

    // Sync can complete several pack ranges at once. Start at the first range
    // that is not sealed. Do not scan every old pack on every live write.
    auto      section_size = Config::DataStorage::SECTION_SIZE;
    SectionId lag(HOT_PACK_LAG);
    // We pack [N*size .. N*size+size-1] only after `current` is HOT_PACK_LAG
    // sections past pack_last, so reorgs and out-of-order delivery can still
    // mutate the trailing window without rewriting an immutable pack.
    if (current_section_.load() < section_size + lag)
        return;

    SectionId max_pack_idx = ((current_section_.load() - lag) / section_size) - SectionId(1);
    if (max_pack_idx < SectionId(0))
        return;

    const auto first_saved = first_saved_section_;
    const auto generation  = pack_hot_generation_.load();
    if (!started_.load()) {
        pack_hot_sections(max_pack_idx, first_saved, generation);
        return;
    }

    bool expected = false;
    if (!pack_hot_completion_->scheduled.compare_exchange_strong(expected, true))
        return;

    // The guard, not the handler body, marks the worker finished: a handler queued
    // on the storage pool after the pool was stopped (runtime stopped before
    // Dag::stop, as the audit tool does) never executes, and stop() must not wait
    // for it — it waits for `running` only. Destroying the guard clears both flags
    // whichever way the handler goes (#77).
    const auto guard = std::shared_ptr<void>(nullptr, [state = pack_hot_completion_](void *) {
        {
            std::lock_guard completion_lock(state->mutex);
            state->running.store(false);
            state->scheduled.store(false);
        }
        state->finished.notify_all();
    });

    try {
        node->post_storage([this,
                            guard,
                            state = pack_hot_completion_,
                            stop  = index_rebuild_stop_.get_token(),
                            max_pack_idx,
                            first_saved,
                            generation]() {
            state->running.store(true);
            try {
                pack_hot_sections(max_pack_idx, first_saved, generation);
                if (chain_index_ && mode_ == DagMode::Full)
                    chain_index_->index_sealed(*this, stop);
                if (control_index_)
                    control_index_->index_sealed(*this, stop);
            } catch (const std::exception &error) {
                eWarning("[Dag] Pack worker failed: {}", error.what());
            } catch (...) {
                eWarning("[Dag] Pack worker failed");
            }
        });
    } catch (const std::exception &error) {
        eWarning("[Dag] Failed to schedule pack worker: {}", error.what());
    } catch (...) {
        eWarning("[Dag] Failed to schedule pack worker");
    }
}

void Dag::finish_pack_hot() {
    {
        std::lock_guard completion_lock(pack_hot_completion_->mutex);
        pack_hot_completion_->running.store(false);
        pack_hot_completion_->scheduled.store(false);
    }
    pack_hot_completion_->finished.notify_all();
}

void Dag::pack_hot_sections(const SectionId    &max_pack_idx,
                            const SectionId    &first_saved_section,
                            const std::uint64_t generation) {
    std::lock_guard pack_lock(pack_mutex_);
    if (generation != pack_hot_generation_.load() || status_ == DagStatus::Sync)
        return;
    const auto section_size = Config::DataStorage::SECTION_SIZE;

    // On-disk pack payloads are canonical (decimal) — the empty placeholder and
    // any re-read content must not pick up an ambient wire (hex) scope.
    WireFormat::Scope disk_scope(WireFormat::Mode::Canonical);

    while (SectionId(next_pack_index_.load()) <= max_pack_idx) {
        if (generation != pack_hot_generation_.load() || status_ == DagStatus::Sync)
            return;

        const Pack::PackId pid        = next_pack_index_;
        SectionId          pack_first = SectionId(pid) * section_size;

        if (const auto kept = base(); kept != nullptr && pack_first <= SectionId(kept->section)) {
            next_pack_index_ = first_pack_after(kept->section);
            continue;
        }
        if (pack_registry_->find_pack_for_section(pack_first).has_value()) {
            if (hot_section_store_) {
                const SectionId packed_last = pack_first + section_size - 1;
                // A hot row over an already-packed range is usually a leftover copy,
                // but it can also be a repair that landed after packing. Dropping it
                // wholesale rolls that repair back to the stale pack contents, so
                // only discard rows the pack already agrees with.
                for (auto first = pack_first; first <= packed_last; first += Pack::SECTIONS_PER_FRAME) {
                    const auto last = std::min(packed_last, first + Pack::SECTIONS_PER_FRAME - 1);
                    const auto hot  = hot_section_store_->read_range(first, last);
                    if (hot.empty())
                        continue;
                    std::map<SectionId, std::string> packed;
                    for (auto &[section, bytes] : pack_registry_->read_sections(first, last)) {
                        packed.emplace(section, std::move(bytes));
                    }
                    for (const auto &[section, bytes] : hot) {
                        const auto stored = packed.find(section);
                        if (stored != packed.end() && stored->second == bytes) {
                            hot_section_store_->erase_range(section, section);
                        } else {
                            eWarning("[Dag] Hot section {} differs from its pack; keeping the hot copy", section);
                        }
                    }
                }
            }
            next_pack_index_ += 1;
            continue;
        }

        SectionId pack_last = pack_first + section_size - 1;

        // A genuinely-empty section legitimately has no hot file. But a section
        // missing because it hasn't been downloaded yet must NOT be sealed as
        // empty — that would silently corrupt control hashes and fork the node.
        // We only treat absence as "empty" for ranges that sit entirely above
        // first_saved_section_ (i.e. fully within our synced history). A range
        // that dips below first_saved_section_ is incompletely synced; skip it.
        if (first_saved_section != SectionId(-1) && pack_first < first_saved_section) {
            next_pack_index_ += 1;
            continue;
        }

        const auto first_int = pack_first.to_int();
        const auto last_int  = pack_last.to_int();
        if (!first_int.has_value() || !last_int.has_value() || *first_int < 0 || *last_int < *first_int) {
            eCritical("[Dag] Invalid pack range: {}..{}", pack_first, pack_last);
            return;
        }
        const auto pack_count = static_cast<std::size_t>(*last_int - *first_int) + 1;

        // Read the range in bounded windows instead of holding the whole pack at once:
        // SECTIONS_PER_PACK JSON payloads are tens of megabytes, and every such peak
        // stayed resident in the allocator after packing. Missing file == empty section
        // (sync skips sections with no transactions). With HOT_PACK_LAG already
        // guarding the moment, every id in this range has been "passed by" sync
        // — so absence is an empty section, not pending data.
        constexpr std::size_t            PackReadWindow   = 256;
        const std::string                empty_serialized = Json::serialize(Section { .id = SectionId(0) });
        std::map<SectionId, std::string> window;
        std::optional<std::size_t>       window_start;
        const auto payload_at = [&](std::size_t offset) -> std::string {
            const std::size_t start = offset - offset % PackReadWindow;
            if (window_start != start) {
                const SectionId from(static_cast<int>(*first_int + start));
                const SectionId to(static_cast<int>(*first_int + std::min(pack_count - 1, start + PackReadWindow - 1)));
                window       = hot_section_store_ ? hot_section_store_->read_range(from, to)
                                                  : std::map<SectionId, std::string> { };
                window_start = start;
            }
            const SectionId section_id(static_cast<int>(*first_int + offset));
            if (const auto found = window.find(section_id); found != window.end())
                return found->second;
            auto fsp = FsPath::create(this->file_path(section_id));
            if (fsp.has_value() && fsp->exists()) {
                auto content = Utils::read_file_content(fsp.value());
                if (content.has_value())
                    return std::string(content->begin(), content->end());
            }
            // Missing or unreadable -> empty placeholder section.
            return empty_serialized;
        };

        // Validation and writing read the sources separately. Remember what each
        // section looked like when it was validated, so a hot row replaced in between
        // (a repair) defers the pack instead of sealing content nobody checked.
        std::vector<std::optional<std::size_t>> validated(pack_count);
        const auto offset_of = [&](const SectionId &section_id) -> std::optional<std::size_t> {
            if (section_id < pack_first || section_id > pack_last)
                return std::nullopt;
            const auto value = section_id.to_int();
            if (!value.has_value())
                return std::nullopt;
            return static_cast<std::size_t>(*value - *first_int);
        };
        // A sync bumps the generation and then waits for pack_mutex_. Sealing one range
        // took 100 s on a loaded host, and every network thread queued behind that sync,
        // so the pack gives the lock back as soon as it notices and is sealed later.
        struct YieldToSync { };
        const auto superseded = [&] {
            return generation != pack_hot_generation_.load();
        };
        const auto read_candidate = [&](const SectionId &section_id) -> std::optional<Section> {
            if (superseded())
                throw YieldToSync { };
            const auto offset = offset_of(section_id);
            if (!offset.has_value())
                return std::nullopt;
            const auto payload = payload_at(*offset);
            const auto digest  = std::hash<std::string_view> {}(payload);
            if (validated[*offset].has_value() && validated[*offset] != digest)
                return std::nullopt;
            validated[*offset] = digest;
            auto section       = Json::deserialize<Section>(payload);
            if (!section.has_value())
                return std::nullopt;
            section.value().id = section_id;
            return std::move(section.value());
        };
        try {
            if (!validate_pack_controls(pid, read_candidate)) {
                eWarning("[Dag] Defer pack {} until its control intervals are complete", pid);
                return;
            }
            for (auto section_id = pack_last - CONTROL_INTERVAL_DIFF + 1; section_id <= pack_last;
                 section_id += 1) {
                if (!read_candidate(section_id).has_value()) {
                    eWarning("[Dag] Defer pack {}: section {} cannot be parsed", pid, section_id);
                    return;
                }
            }
        } catch (const YieldToSync &) {
            eLog("[Dag] Pack {} yields to a sync and is sealed later", pid);
            return;
        }

        bool       changed = false;
        bool       yielded = false;
        const auto res     = pack_registry_->create_pack(
            pid,
            pack_first,
            pack_last,
            [&](const SectionId &section_id) -> std::optional<std::string> {
                if (superseded()) {
                    yielded = true;
                    return std::nullopt;
                }
                const auto offset = offset_of(section_id);
                if (!offset.has_value())
                    return std::nullopt;
                auto payload = payload_at(*offset);
                if (validated[*offset].has_value()
                    && validated[*offset] != std::hash<std::string_view> {}(payload)) {
                    changed = true;
                    return std::nullopt;
                }
                return payload;
            });
        if (yielded) {
            eLog("[Dag] Pack {} yields to a sync and is sealed later", pid);
            return;
        }
        if (changed) {
            eWarning("[Dag] Defer pack {}: a section changed while it was being packed", pid);
            return;
        }
        if (!res.has_value()) {
            eWarning("[Dag] Failed to pack sections {}..{} (error {})",
                     pack_first,
                     pack_last,
                     static_cast<int>(res.error()));
            return;
        }

        // The immutable pack is valid and visible. The corresponding mutable
        // rows can now be removed in one database transaction.
        if (hot_section_store_ && !hot_section_store_->erase_range(pack_first, pack_last)) {
            eWarning("[Dag] Failed to remove packed hot rows {}..{}", pack_first, pack_last);
        }

        // Remove hot files that are now safely packed.
        for (SectionId s = pack_first; s <= pack_last; s = s + 1) {
            std::error_code ec;
            std::filesystem::remove(this->file_path(s), ec);
        }

        eLog("[Dag] Packed sections {}..{} into pack {}", pack_first, pack_last, pid);
        next_pack_index_ += 1;
    }
}

void Dag::remove_sections(const SectionId &from) {
#ifndef IS_APP_CLIENT
    return;
#endif
    history_revision_.fetch_add(1, std::memory_order_release);
    pack_hot_generation_.fetch_add(1);
    std::lock_guard pack_lock(pack_mutex_);

    cache_.reset_db();
    auto to           = current_section_.load();
    auto correct_from = std::max(SectionId(0), from);
    current_section_  = correct_from;
    this->update_range(true);

    if (hot_section_store_)
        hot_section_store_->erase_from(correct_from);

    eLog("[Dag] Clear from {}", correct_from);

    for (SectionId i = to; i >= correct_from; --i) {
        auto p    = this->file_path(i);
        auto path = FsPath::create(p);

        if (!path.has_value()) {
            continue;
        }

        auto path_str = path.value().string();
        if (!path_str.has_value()) {
            continue;
        }

        std::error_code error;
        std::filesystem::remove(path_str.value(), error);

        if (i % Config::DataStorage::SECTION_SIZE == 0) {
            std::filesystem::remove_all(this->file_folder(i), error);
        }
    }
    history_revision_.fetch_add(1, std::memory_order_release);
}

void Dag::tx_list_log(const ActorId &actor_id, bool ignore_reward) {
    eLog("Start tx_list_log");
    Balances                 balances;
    std::vector<std::string> logs;

    for (SectionId i = SectionId(1); i <= current_section_.load(); i++) {
        auto section = read_section(i);
        if (!section.has_value()) {
            continue;
        }
        if (section->transactions.empty()) {
            continue;
        }

        if (i % SectionId(10000) == 0) {
            eLog("tx_list_log on {} / {}", i.to_printable_string(), current_section_.load().to_printable_string());
        }

        // Process each transaction
        for (const auto *ordered : ExtraChain::Contracts::execution_order(section->transactions)) {
            const auto &tx = *ordered;
            if (ignore_reward && tx.type() == TransactionType::Reward) {
                continue;
            }

            cache_.process_transaction(tx, balances);

            if (tx.sender() == ActorId(actor_id) || tx.receiver() == ActorId(actor_id)) {
                logs.push_back(
                    fmt::format("[TX] Section: {}, sender: {}, receiver: {}, type: {}, token: {}, amount: {}, "
                                "timestamp: {}, balance: {}",
                                tx.section(),
                                tx.sender(),
                                tx.receiver(),
                                tx.type(),
                                tx.token(),
                                tx.amount().to_string(),
                                tx.timestamp(),
                                balances[{ actor_id, tx.token() }].to_string()));
            }
        }
    }

    for (const auto &log : logs) {
        eInfo("{}", log);
    }

    eLog("End tx_list_log");
}

void Dag::cache_log() {
    const auto [cached_section, balances] = cache_.read_cached_balances();

    std::vector<std::pair<std::pair<ActorId, TokenId>, BigNumberFloat>> sorted_balances(balances.begin(),
                                                                                        balances.end());

    std::sort(sorted_balances.begin(), sorted_balances.end(), [](const auto &a, const auto &b) {
        return a.second > b.second;
    });

    eLog("=== Cached Balances (sorted by amount, descending) ===");
    eLog("Total entries: {}", sorted_balances.size());

    for (const auto &[key, balance] : sorted_balances) {
        const auto &[actor_id, token_id] = key;

        eLog("ActorId: {}, TokenId: {}, Balance: {} (hex: {})",
             actor_id,
             token_id,
             balance.to_string(),
             balance.to_string());
    }

    eLog("=== End of cached balances ===");
}

std::map<TokenId, BigNumberFloat> Dag::sum() {
    std::map<TokenId, BigNumberFloat> token_sums;
    ActorId                           network_id = node->network_id();
    const auto                        balances   = cache_.read_cached_balances();

    for (const auto &balance_entry : balances.second) {
        const auto &balance_key   = balance_entry.first;
        const auto &balance_value = balance_entry.second;

        const ActorId &actor_id = balance_key.first;
        const TokenId &token_id = balance_key.second;

        if (actor_id == network_id || token_id == frozen_mint_token()) {
            continue;
        }

        token_sums[token_id] += balance_value;
    }

    return token_sums;
}

std::set<ActorId> Dag::last_month() {
    eLog("Start reward month scanning...");
    std::set<ActorId> actors;

    auto now       = Utils::current_date_ms();
    auto month_ago = now - (30LL * 24 * 60 * 60 * 1000);

    for (SectionId i = current_section_.load(); i >= SectionId(0); i--) {
        auto section = read_section(i);
        if (!section.has_value()) {
            continue;
        }

        bool found_older = false;

        for (const auto &tx : section->transactions) {
            if (tx.type() != TransactionType::Reward) {
                continue;
            }

            auto timestamp = tx.timestamp();

            if (timestamp < month_ago) {
                found_older = true;
                break;
            }

            ActorId sender = tx.sender();
            actors.insert(sender);
        }

        if (found_older) {
            eLog("Stop at section {}", i);
            break;
        }
    }

    eLog("Last month reward actors summary:");
    eLog("  Total count: {}", actors.size());
    if (!actors.empty()) {
        eLog("  Actor ids: {}", fmt::join(actors, ", "));
    } else {
        eLog("  No reward actors found in the last 30 days");
    }

    return actors;
}

BigNumberFloat Dag::sum_all_rewards() {
    eLog("Start summing all rewards...");
    BigNumberFloat total_rewards = BigNumberFloat(0);

    for (SectionId i = SectionId(1); i <= current_section_.load(); i++) {
        auto section = read_section(i);
        if (!section.has_value()) {
            continue;
        }

        if (i % SectionId(1000) == 0) {
            eLog("Processing section {} from {}", i.to_string(), current_section_.load());
        }

        for (const auto &tx : section->transactions) {
            if (tx.type() == TransactionType::Reward) {
                total_rewards += BigNumberFloat(tx.amount());
            }
        }
    }

    eLog("Total rewards sum: {}", total_rewards.to_string());
    return total_rewards;
}

void Dag::ensure_control_index() {
    if (control_index_ready_.load())
        return;
    if (!control_index_) {
        control_index_ready_.store(true);
        return;
    }
    // Nothing to populate yet (chain not loaded) — do NOT latch ready, so a later
    // call still rebuilds once the chain is present.
    if (current_section_.load() <= SectionId(0)) {
        return;
    }
    // First control lookup with a chain present: populate the index once from disk
    // if it is cold, then latch ready so this runs only once.
    if (control_index_->row_count() == 0 || control_index_->rebuild_required()) {
        control_index_->rebuild_from_dag();
    }
    control_index_ready_.store(true);
}

void Dag::repair_control_chain() {
    if (mode_ != DagMode::Full || !control_index_) {
        return;
    }

    const auto closed_tip = align_down20(std::min(current_section_.load(), cache_.section()));
    if (closed_tip < SectionId(0)) {
        return;
    }

    ensure_control_index();
    const auto closed_value = closed_tip.to_int();
    if (!closed_value.has_value()) {
        return;
    }
    // A chain that begins with a state has the control of that state and no sections to compute older ones from
    const SectionId start = history_floor();
    if (closed_tip < start) {
        return;
    }
    const auto expected_controls = static_cast<std::uint64_t>(
        (closed_tip - start).to_int().value_or(0) / static_cast<std::int64_t>(CONTROL_INTERVAL_MOD) + 1);
    const auto older_controls =
        start == SectionId(0) ? 0 : control_index_->row_count_at_or_below(start - SectionId(1));
    if (control_index_->row_count_at_or_below(closed_tip) - older_controls == expected_controls) {
        return;
    }

    std::vector<std::pair<SectionId, SectionId>> gaps;
    for (SectionId section_id = start; section_id <= closed_tip; section_id += CONTROL_INTERVAL) {
        const auto section = read_section(section_id);
        if (section.has_value() && section->control.has_value()) {
            continue;
        }
        if (!gaps.empty() && gaps.back().second + CONTROL_INTERVAL == section_id) {
            gaps.back().second = section_id;
        } else {
            gaps.emplace_back(section_id, section_id);
        }
    }

    // The rows of the index may name controls that the sections lost: only the sections count here
    if (!gaps.empty()) {
        control_index_->clear();
        control_index_ready_.store(true);
    }
    for (const auto &[first, last] : gaps) {
        // A new node has the first section only, and that one comes without its control
        if (last == SectionId(0)) {
            eLog("[Dag] The first section gets its control");
        } else {
            eWarning("[Dag] Repair control chain from section {} to {}", first, last);
        }
        for (std::optional<SectionId> next = first; next.has_value();) {
            next = rebuild_controls(next.value(), last, true);
        }
    }
    control_index_->rebuild_from_dag();
    control_index_ready_.store(true);
}

std::optional<DagControl> Dag::find_last_control(const SectionId from, bool disable_break) {
    // `skips`: sections scanned since we last saw a control-aligned slot.
    // `missing_aligned`: control-aligned slots with no section file at all.
    // The `// jj++` in the missing-section branch is intentionally disabled:
    // a missing aligned section currently resets `skips` only — preserve the existing
    // consensus behaviour, but keep the variable as a guard-rail for future tuning.
    int skips           = 0;
    int missing_aligned = 0;

    // Lazy one-time population: the index may be cold (fresh file, or built before
    // the chain range was loaded). Build it on first use so the fast path works
    // regardless of init order. Cheap once warm (flag short-circuits).
    ensure_control_index();

    // Fast path: the control index answers the common "highest control <= from"
    // query in O(1) instead of walking and decompressing section frames. Only
    // for the normal (skip-limited) call; disable_break has special section-0
    // semantics handled by the scan below. The result must be within the kept
    // range; otherwise fall through to the authoritative scan.
    if (!disable_break && control_index_) {
        SectionId top = from < SectionId(0) ? current_section_.load() : from;
        if (auto hit = control_index_->last_at_or_below(top); hit.has_value()) {
            if (hit->first >= first_saved_section_ && hit->first <= top) {
                return DagControl { .section_id = hit->first, .control = hit->second };
            }
        }
    }

    if (disable_break) {
        auto section = this->read_section(SectionId(0));
        if (section.has_value()) {
            if (!section->control.has_value()) {
                return std::nullopt;
            }
        }
    }

    for (SectionId i = from < 0 ? current_section_.load() : from; i >= SectionId(0); i--) {
        if (i < first_saved_section_) {
            eCritical("[Dag] Try to find section < current first");
            break;
        }

        auto section = this->read_section(i);
        if (!section.has_value()) {
            if (i % CONTROL_INTERVAL_MOD == 0) {
                eLog("[Dag] No section: {}", i);
                skips = 0;
                // missing_aligned++;  // kept intentionally disabled, see note above
            }
            continue;
        }

        if (section->control.has_value()) {
            if (section->id % CONTROL_INTERVAL_MOD != 0) {
                eCritical("[Dag] Control for section {}", section->id.to_string());
                continue;
            }

            return DagControl { .section_id = i, .control = section->control.value() };
        }

        skips += 1;
        if (!disable_break && (skips > CONTROL_SEARCH_SKIP_LIMIT || missing_aligned > CONTROL_SEARCH_MISS_LIMIT)) {
            break;
        }
    }

    return std::nullopt;
}

std::optional<DagControl> Dag::read_control(const SectionId &section_id) {
    ensure_control_index();
    // Fast path: the control index answers without reading/decompressing a section.
    if (control_index_) {
        if (auto h = control_index_->get(section_id); h.has_value()) {
            return DagControl { .section_id = section_id, .control = h.value() };
        }
    }

    // Fallback: read from the section (index cold/missing). Backfill the index.
    auto section = read_section(section_id);
    if (!section.has_value()) {
        return std::nullopt;
    }

    if (!section->control.has_value()) {
        return std::nullopt;
    }

    if (control_index_)
        control_index_->put(section_id, section->control.value());
    return DagControl { .section_id = section_id, .control = section->control.value() };
}

std::optional<DagControl> Dag::read_control_prev(const SectionId &section_id) {
    for (SectionId i = section_id; i >= SectionId(0); i--) {
        if (i % CONTROL_INTERVAL_MOD == 0) {
            return read_control(i);
        }
    }

    return std::nullopt;
}

std::optional<DagControl> Dag::read_control_next(const SectionId &section_id) {
    for (SectionId i = section_id; i <= current_section_.load(); i++) {
        if (i % CONTROL_INTERVAL_MOD == 0) {
            return read_control(i);
        }
    }

    return std::nullopt;
}

std::optional<std::string> Dag::generate_hash_for_interval(const SectionId &start, std::string &last_hash) {
    const SectionId interval_end = control_interval_end(start);

    if (!control_interval_is_closed(start, current_section_.load(), cache_.section())) {
        return std::nullopt;
    }

    if (start != 0 && start % 20 == 0) {
#ifdef IS_APP_UI_CLIENT
        eCritical("DAG ERROR 1: {} {}", start, interval_end);
        return std::nullopt;
#endif

        eFatal("DAG ERROR 1: {} {}", start, interval_end);
    }
    if (start != 0 && (start - 1) % 20 != 0) {
#ifdef IS_APP_UI_CLIENT
        eCritical("DAG ERROR 2: {} {}", start, interval_end);
        return std::nullopt;
#endif

        eFatal("DAG ERROR 2: {} {}", start, interval_end);
    }

    // SectionId interval_end;
    // if (start == 0) {
    //     interval_end = 0;
    // } else {
    //     // start = 1,21,41,...
    //     interval_end = start + 19; // => 1..20, 21..40, ...
    // }

    const auto control = interval_control(start, last_hash);
    if (!control.has_value()) {
        return std::nullopt;
    }
    last_hash = control.value();

    auto res = this->write_control(interval_end, last_hash);
    if (!res.has_value()) {
        return std::nullopt;
    }
    control_committed_event_.publish(interval_end);

    return last_hash;
}

std::optional<std::string> Dag::interval_control(const SectionId &start, const std::string &previous) {
    const auto end  = control_interval_end(start);
    const auto hash = hash_interval(start, end);
    if (!hash.has_value() || hash.value().empty()) {
        return std::nullopt;
    }
    return network_control(end,
                           start == SectionId(0) ? hash.value() : Utils::calculate_hash(previous + hash.value()));
}

std::optional<SectionId> Dag::rebuild_controls(const SectionId &first,
                                               const SectionId &through,
                                               bool             replace_wrong) {
    auto        start = first <= SectionId(0) ? SectionId(0) : align_down20(first - SectionId(1)) + SectionId(1);
    std::string previous;
    if (start > SectionId(0)) {
        auto base = read_control(start - SectionId(1));
        if (!base.has_value()) {
            base = find_last_control(start - SectionId(1));
        }
        start    = base.has_value() ? base.value().section_id + SectionId(1) : SectionId(0);
        previous = base.has_value() ? base.value().control : std::string();
    }
    if (start < first_saved_section_) {
        return std::nullopt;
    }

    for (int interval = 0; interval < CONTROL_REBUILD_BATCH; ++interval) {
        const auto end    = control_interval_end(start);
        const auto number = end.to_int();
        // Consensus certified its controls: one that does not fit means a damaged section, and the audit finds it
        const bool certified = replace_wrong && number.has_value() && node->consensus() != nullptr
                               && node->consensus()->controls_section(static_cast<std::uint64_t>(number.value()));

        std::lock_guard generation_lock(controls_generation_mutex_);
        if (!node_enabled.load()
            || !control_interval_is_closed(start, current_section_.load(), cache_.section())) {
            return std::nullopt;
        }
        const auto control = interval_control(start, previous);
        if (!control.has_value()) {
            return std::nullopt;
        }
        const auto stored = read_control(end);
        if (stored.has_value() && stored.value().control == control.value()) {
            if (end >= through) {
                return std::nullopt;
            }
        } else if (stored.has_value() && (!replace_wrong || certified)) {
            eLog("[Dag] Control {} does not fit the sections before it", end);
            return std::nullopt;
        } else {
            const auto written = write_control(end, control.value());
            if (!written.has_value()) {
                return std::nullopt;
            }
            // The section had the right control and only its row in the index was wrong
            if (written.value() == WriteResult::NoChanges && control_index_) {
                control_index_->put(end, control.value());
            }
            control_committed_event_.publish(end);
        }
        previous = control.value();
        start    = end + SectionId(1);
    }
    return start;
}

void Dag::schedule_control_rebuild(const SectionId &first, const SectionId &through, bool replace_wrong) {
    if (control_rebuild_scheduled_.exchange(true)) {
        return;
    }
    node->post_storage([this, first, through, replace_wrong] {
        control_rebuild_scheduled_ = false;
        if (const auto next = rebuild_controls(first, through, replace_wrong); next.has_value()) {
            schedule_control_rebuild(next.value(), through, replace_wrong);
        }
    });
}

std::optional<std::string> Dag::generate_hash_from_section(const SectionId &start,
                                                           Force            full_generation,
                                                           Force            qt_signals) {
    std::lock_guard generation_lock(controls_generation_mutex_);

    std::string last_hash;
    SectionId   current_start = start;

    if (start > SectionId(0)) {
        auto last_control = this->find_last_control(start - SectionId(1));
        if (last_control.has_value()) {
            last_hash              = last_control.value().control;
            const auto resume_from = last_control.value().section_id + SectionId(1);
            if (resume_from < current_start) {
                // A previous control pass can be skipped when another pass is
                // still active. The balance cache can advance meanwhile. Resume
                // after the last control that is actually stored, so no interval
                // is omitted from the control chain.
                current_start = resume_from;
            }
        } else {
            current_start = SectionId(0);
        }
    }

    if (current_start == SectionId(0)) {
        if (!this->generate_hash_for_interval(SectionId(0), last_hash).has_value()) {
            return std::nullopt;
        }
        if (full_generation == Force::None) {
            return last_hash;
        }
        current_start = SectionId(1);
    }

    for (; control_interval_is_closed(current_start, current_section_.load(), cache_.section());
         current_start += CONTROL_INTERVAL) {
        if (!this->generate_hash_for_interval(current_start, last_hash).has_value()) {
            return std::nullopt;
        }

        if (current_start % 600 == 1) {
            if (!node_enabled.load()) {
                return std::nullopt;
            }

            if (qt_signals == Force::Active) {
                control_progress_event_.publish(current_start);
            }
        }
    }

    return last_hash;
}

bool Dag::generate_hash(const SectionId &start_section, Force qt_signals) {
#ifndef IS_APP_CLIENT
    eTemp("[Dag] Generate AcyclicChain controls from {}...", start_section);
#endif

    eTemp("[Dag] Generate hash from {}", start_section);

    if (start_section == BigNumber(0) && current_section_.load() > 20 && mode_ == DagMode::Light) {
        return false;
    }

    if (qt_signals == Force::Active) {
        control_started_event_.publish();
    }

    if (start_section > cache_.section() && start_section != SectionId(0)) {
        control_ended_event_.publish();
        return true;
    }

    auto result = this->generate_hash_from_section(start_section, Force::Active, qt_signals);

    if (qt_signals == Force::Active) {
        control_ended_event_.publish();
    }

    return result.has_value();
}

std::optional<std::string> Dag::hash_interval(const SectionId &from, const SectionId &to) {
    if (from < 0 || to < from || to > current_section_.load()) {
        return std::nullopt;
    }
    std::string section_hashs;

    // TODO: if first < from or to

    if (status_ != DagStatus::Sync) {
        eLog("[Dag] Hash interval from {} to {}", from.to_string(), to.to_string());
    }

    // current or to?
    if (to > current_section_.load()) {
        eCritical("[Dag] Section to ({}) > current ({})", to.to_string(), current_section_.load().to_string());
        return std::nullopt;
    }

    for (SectionId i = from; i <= to; i++) {
        auto section = this->read_section(i);

        bool is_empty = false;
        if (!section.has_value()) {
            is_empty = true;
        }
        if (section.has_value() && section->transactions.empty()) {
            is_empty = true;
        }

        if (is_empty) {
            auto hash = Utils::calculate_hash(i.to_string());
            section_hashs += hash;
            // eTemp("[Dag] section_hashs: no section +{} {}, {}", i, i.to_string(), hash);
            continue;
        }

        auto hash = Utils::calculate_hash(i.to_string() + section->calculate_hash());
        section_hashs += hash;
        // eTemp("[Dag] section_hashs: section +{} {}, {}", i, i.to_string(), hash);
    }

    return Utils::calculate_hash(section_hashs);
}

void Dag::start_control(Force force, Force qt_signals) {
    if (waiting_for_start()) {
        return;
    }
    // for tests
    // generate_hash();
    // return;

    // for tests 2
    // this->clear_controls();

#ifndef IS_APP_CLIENT
    eLog("[Dag] Check controls...");
#endif
    // TODO: make signal about do something?

    auto find_result = this->find_last_control();
    if (find_result.has_value()) {
        auto section_id = find_result->section_id;
        // write last control?
        // eTemp("[Dag] Find control in section 0x{} / {}", section_id, section_id.to_string());

        if (section_id % 20 != 0) {
            eCritical("[Dag] Incorrect control section % 20 != 0: {}, remove wrong control", section_id);
            this->remove_control(section_id);
            this->start_control(Force::Active);
            return;
        }

        if (force == Force::None) {
            return;
        }
    }

    auto find_result_full = this->find_last_control(current_section_.load(), true);

    SectionId start_from = SectionId(0);
    if (find_result_full) {
        if (find_result_full->section_id % 20 == 0) {
            start_from = find_result_full->section_id + 1;
        } else if (find_result) {
            start_from = find_result->section_id;
        }
    }

    this->generate_hash(start_from, qt_signals);
}

void Dag::clear_controls(const SectionId &from) {
    eLog("[Dag] Clear controls from {}...", from);
    auto       section_id = from;
    const auto remainder  = section_id % CONTROL_INTERVAL;
    if (remainder != SectionId(0)) {
        section_id += CONTROL_INTERVAL - remainder;
    }
    for (; section_id <= current_section_.load(); section_id += CONTROL_INTERVAL) {
        auto section = read_section(section_id);
        if (!section.has_value()) {
            continue;
        }

        if (section->control.has_value()) {
            this->remove_control(section_id);
        } else if (control_index_) {
            control_index_->erase(section_id);
        }
    }
}

void Dag::clear_controls_async(const SectionId &from) {
    node->post_storage([this, from] {
        clear_controls(from);
    });
}

void Dag::request_control_section(const SectionId &from_top, const Responder &responder) {
    const auto now = Utils::current_date_ms();
    if (search_control_) {
        if (search_control_started_ms_ != 0 && now - search_control_started_ms_ < 30'000) {
            eTemp("[Dag] No need request control search");
            return;
        }
        search_control_ = false;
        search_control_message_id_.clear();
    }

    SectionId hi = align_down20(from_top < current_section_.load() ? from_top : current_section_.load());

    const int       COUNT = 16;                             // temp?
    const SectionId TOTAL = CONTROL_INTERVAL * (COUNT - 1); // 15*20

    SectionId lo;
    if (hi >= TOTAL) {
        lo = hi - TOTAL;
    } else {
        lo = SectionId(0);
    }
    // Below its beginning the chain here has no controls to compare: the search went down to section 0 and asked for
    // a repair of the first sections
    lo = std::min(hi, std::max(lo, history_floor()));

    search_control_            = true;
    search_control_started_ms_ = now;
    control_search_started_event_.publish();
    sync_start_event_.publish(current_section_.load(), current_section_.load());

    DagControlRangeRequest req { .from = lo, .to = hi };
    auto                   responder_new = responder.with_new_message_id();
    search_control_message_id_           = responder_new.message_id();
    search_control_requests_             = { search_control_message_id_ };
    node->network()->send_message(req,
                                  MessageType::DagControlRangeRequest,
                                  responder.empty() ? SendMode::Neighbours : SendMode::Focused,
                                  MessageStatus::Request,
                                  responder_new);
}

void Dag::network_request_control_section(const DagControlRangeRequest &control_request,
                                          const Responder              &responder) {
    if (mode_ == DagMode::Light) {
        return;
    }

    if (!is_aligned20(control_request.from) || !is_aligned20(control_request.to) || control_request.from < 0
        || control_request.to < control_request.from || control_request.to > current_section_.load()
        || control_request.to - control_request.from >= SYNC_SECTIONS_MAX_REQ) {
        eLog("[Dag] network_request_control_section Can't send control from {} to {}",
             control_request.to,
             control_request.from);
        return;
    }

    DagControlRangeResponse control_response { .from = control_request.from, .to = control_request.to };
    const auto peer_id   = responder.identifiers().empty() ? std::string() : *responder.identifiers().begin();
    const auto peer_meta = node->network()->peer_meta_for(peer_id);
    const bool supports_repair = peer_meta.has_value() && peer_meta->supports_dag_repair();
    const auto send_response   = [&]() {
        if (supports_repair) {
            responder.send_response(control_response,
                                    MessageType::DagControlRangeResponse,
                                    SendMode::Focused,
                                    MessageStatus::Response);
            return;
        }
        responder.send_response(LegacyDagControlRangeResponse { .from     = control_response.from,
                                                                  .to       = control_response.to,
                                                                  .controls = control_response.controls },
                                MessageType::DagControlRangeResponse,
                                SendMode::Focused,
                                MessageStatus::Response);
    };

    for (SectionId s = control_request.from; s <= control_request.to; s += CONTROL_INTERVAL_MOD) {
        auto dag_control = this->read_control(s);
        if (!dag_control.has_value()) {
            control_response.complete = false;
            control_response.missing_controls.push_back(s);
            continue;
        }

        control_response.controls.emplace_back(dag_control.value());
    }

    // The request of a peer erased every control from the missing one to the tip and built them again right here.
    // The peer asks again after an incomplete answer, so only the gap is filled, and later
    const auto &missing = control_response.missing_controls;
    if (!missing.empty() && missing.front() <= cache_.section() && missing.front() >= first_saved_section_) {
        eLog("[Dag] The controls from {} to {} are missing for a peer", missing.front(), missing.back());
        schedule_control_rebuild(missing.front(), missing.back(), false);
    }
    send_response();
}

void Dag::network_control_range_response(const DagControlRangeResponse &control_response,
                                         const Responder               &responder) {
    if (waiting_for_start()) {
        return;
    }
    const bool correlated = search_control_ && !search_control_message_id_.empty()
                            && responder.message_id() == search_control_message_id_;
    if (!correlated) {
        if (!search_control_requests_.contains(responder.message_id())) {
            eWarning("[Dag] Ignore uncorrelated control response {}", responder.message_id());
        }
        return;
    }

    if (!is_aligned20(control_response.from) || !is_aligned20(control_response.to)
        || control_response.to < control_response.from) {
        eLog("[Dag] network_request_control_section Can't read control from {} to {}",
             control_response.to,
             control_response.from);
        search_control_            = false;
        search_control_started_ms_ = 0;
        search_control_message_id_.clear();
        control_search_ended_event_.publish();
        clear_pending_progressive_audit();
        historical_audit_started_ms_ = 0;
        return;
    }

    const auto expected_controls = ((control_response.to - control_response.from) / CONTROL_INTERVAL).to_int();
    const bool complete_controls =
        expected_controls.has_value()
        && control_response.controls.size() == static_cast<std::size_t>(expected_controls.value() + 1) && [&]() {
               for (std::size_t index = 0; index < control_response.controls.size(); ++index) {
                   const auto &control = control_response.controls[index];
                   if (control.section_id != control_response.from + CONTROL_INTERVAL * index
                       || control.control.size() != 64
                       || !std::ranges::all_of(control.control, [](unsigned char value) {
                              return std::isxdigit(value) != 0;
                          })) {
                       return false;
                   }
               }
               return true;
           }();
    if (!control_response.complete || !complete_controls) {
        search_control_            = false;
        search_control_started_ms_ = 0;
        search_control_message_id_.clear();
        control_search_ended_event_.publish();
        clear_pending_progressive_audit();
        historical_audit_started_ms_ = 0;
        schedule_sync_check();
        return;
    }

    SectionId sync_from  = SectionId(-1);
    bool      force_next = false;

    for (std::size_t i = 0; i != control_response.controls.size(); ++i) {
        auto section_id    = control_response.controls[i].section_id;
        auto control       = control_response.controls[i].control;
        auto local_control = this->read_control(section_id);

        // if (section_id > current_section_) {
        //     sync_from = current_section_;
        //     break;
        // }

        if (!local_control.has_value() && i == 0) {
            force_next = true;
            break;
        }

        if (!local_control.has_value() && i != 0) {
            sync_from = section_id;
            break;
        }

        if (local_control.has_value()) {
            if (local_control->control != control) {
                sync_from = section_id;

                if (i == 0) {
                    force_next = true;
                } else {
                    force_next = false;
                }

                break;
            }
        }
    }

    if (sync_from == SectionId(-1) && !force_next) {
        // eFatal("[Dag] Sync complete!");

        if (sync_last_index_ <= current_section_.load()) {
            node->luminance_manager()->increment(responder.node_id());
            commit_progressive_audit();
            search_control_            = false;
            search_control_started_ms_ = 0;
            search_control_message_id_.clear();
            control_search_ended_event_.publish();
            this->process_cached_transactions();
            return;
        } else {
            sync_from = current_section_.load();
        }
    }

    if (force_next) { // TODO: better search? counter of requests?
        if (control_response.from > history_floor()) {
            const int       COUNT   = 16;
            SectionId       next_hi = (control_response.from >= CONTROL_INTERVAL_MOD)
                                          ? (control_response.from - CONTROL_INTERVAL_MOD)
                                          : SectionId(0);
            const SectionId step    = SectionId(CONTROL_INTERVAL_MOD);
            const SectionId total   = step * (COUNT - 1);
            SectionId       next_lo =
                std::max((next_hi >= total) ? (next_hi - total) : SectionId(0), std::min(next_hi, history_floor()));

            DagControlRangeRequest req { .from = next_lo, .to = next_hi };
            // eTemp("[Dag] Request controls: {}", req);
            control_progress_event_.publish(next_lo);
            auto responder_new         = responder.with_new_message_id();
            search_control_message_id_ = responder_new.message_id();
            search_control_requests_.insert(search_control_message_id_);
            search_control_started_ms_ = Utils::current_date_ms();
            node->network()->send_message(req,
                                          MessageType::DagControlRangeRequest,
                                          SendMode::Neighbours,
                                          MessageStatus::Request,
                                          responder_new);
        } else {
            search_control_            = false;
            search_control_started_ms_ = 0;
            search_control_message_id_.clear();
            control_search_ended_event_.publish();
            reset_progressive_audit();
            // The control that this chain begins with is signed: a peer with another one is on another chain
            if (base() == nullptr) {
                schedule_section_repair(SectionId(0));
            }
        }

        return;
    }

    if (sync_from != SectionId(-1)) {
        eLog("[Dag] Control mismatch starts at section {}", sync_from);
        check_status_              = DagSyncStatus::None;
        search_control_            = false;
        search_control_started_ms_ = 0;
        search_control_message_id_.clear();
        control_search_ended_event_.publish();
        reset_progressive_audit();
        schedule_section_repair(sync_from);
    }
}

std::set<std::string> Section::prev_hashs() const {
    std::set<std::string> hashs;

    for (const auto &tx : transactions) {
        const auto &prev_hashes = tx.prev_hashs();
        hashs.insert(prev_hashes.begin(), prev_hashes.end());
    }

    return hashs;
}

std::set<std::string> Section::hashs() const {
    std::set<std::string> hashs;

    for (const auto &tx : transactions) {
        hashs.insert(tx.hash());
    }

    return hashs;
}

std::uint64_t Section::middle() const {
    if (transactions.empty()) {
        return 0;
    }

    std::uint64_t sum = 0;

    for (const auto &tx : transactions) {
        sum += tx.timestamp();
    }

    return sum / transactions.size();
}

std::string Section::calculate_hash() const {
    std::string tx_hashs;
    for (const auto &transaction : transactions) {
        tx_hashs += transaction.hash();
    }
    return Utils::calculate_hash(tx_hashs);
}
