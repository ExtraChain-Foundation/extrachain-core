/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/consensus_service.h"

#include <tuple>

#include <algorithm>
#include <charconv>
#include <iterator>
#include <ranges>
#include <thread>

#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/proof_history.h"
#include "consensus/voting_rules.h"
#include "contracts/contract_transaction.h"
#include "contracts/contract_order.h"
#include "contracts/standard_token.h"
#include "core/extrachain_node.h"
#include "managers/token_manager.h"
#include "managers/data_mining_manager.h"
#include "network/network_service.h"
#include "network/peer_meta.h"
#include "network/responder.h"
#include "utils/exc_logs.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"
#include "utils/serialization.h"
#include "utils/file_io.h"

namespace ExtraChain::Consensus {
    namespace {
        // The manifest of a block that is not checked yet can name any size
        std::uint64_t real_bytes(const SectionBatchData& batch) {
            std::uint64_t bytes = 0;
            for (const auto& [_, section] : batch.sections)
                bytes += section.size();
            for (const auto& hash : batch.manifest.transaction_hashes)
                bytes += hash.size();
            return bytes;
        }

        // Finalized batches kept whole in the safety store below the applied checkpoint. Older
        // ones keep only their manifest and are rebuilt from the DAG on request; keeping every
        // batch whole duplicated the chain there (5 GB per node per hour with mining proofs).
        constexpr std::uint64_t RetainedStoredBatches = 64;

        // Upper bound of the pacemaker delay in a view, without the per-node jitter.
        std::uint64_t view_timeout_ms(const ShadowConfiguration& configuration, std::uint64_t doublings) {
            const auto multiplier = std::uint64_t(1) << std::min<std::uint64_t>(doublings, 10);
            return configuration.proposal_timeout_ms > configuration.maximum_timeout_ms / multiplier
                       ? configuration.maximum_timeout_ms
                       : configuration.proposal_timeout_ms * multiplier;
        }

        // The wait for the proposals of a view is this share of the proposal timeout. A quarter second let the
        // votes of four proposers split in one view of five, and each timeout cost seconds
        constexpr std::uint64_t ProposalWindowShare = 2;
        // How often a closed window looks again for the batch of a lower rank that is still in validation
        constexpr std::uint64_t ProposalPollMs = 50;
        // While it waits, it asks one more connected validator for that batch this often
        constexpr std::uint64_t LateBatchAskMs = 200;

        // reset_timeout adds up to 250 ms of jitter; one more second covers delivery. A validator
        // that has not voted for this long is past its own timeout, so a certificate resent after
        // it can no longer postpone that validator's next timeout vote.
        constexpr std::uint64_t QuietValidatorMarginMs = 1'250;

        // The files of past epochs, one per storage job: the other work of that thread goes on between them
        struct PastEpochFiles {
            Core::ExtraChainNode&              node;
            std::vector<std::filesystem::path> files;
            bool                               remove = false;
            std::shared_ptr<std::atomic<bool>> running;
            std::uintmax_t                     before = 0;
            std::uintmax_t                     after  = 0;
            std::size_t                        done   = 0;
        };

        std::uintmax_t size_of(const std::filesystem::path& path) {
            std::error_code error;
            const auto      size = std::filesystem::file_size(path, error);
            return error ? 0 : size;
        }

        void tidy_next_epoch_file(std::shared_ptr<PastEpochFiles> work) {
            if (work->files.empty()) {
                if (work->done != 0) {
                    eLog("[Shadow] {} {} files of past epochs: {} MB, now {} MB",
                         work->remove ? "Removed" : "Compacted",
                         work->done,
                         work->before >> 20,
                         work->after >> 20);
                }
                work->running->store(false);
                return;
            }
            const auto path = std::move(work->files.back());
            work->files.pop_back();
            std::error_code error;
            const auto      before = size_of(path);
            if (work->remove) {
                if (std::filesystem::remove(path, error)) {
                    work->before += before;
                    ++work->done;
                }
                for (const std::string_view suffix : { "-wal", "-shm" }) {
                    std::filesystem::remove(std::filesystem::path(path.string() + std::string(suffix)), error);
                }
            } else {
                std::expected<bool, ConsensusError> compacted =
                    std::unexpected(ConsensusError::StorageUnavailable);
                {
                    SafetyStore store(path);
                    if (store.open_past().has_value()) {
                        compacted = store.compact_closed_epoch();
                    }
                }
                if (!compacted.has_value()) {
                    eLog("[Shadow] {} was not compacted: error {}",
                         path.filename().string(),
                         std::to_underlying(compacted.error()));
                } else if (compacted.value()) {
                    work->before += before;
                    work->after += size_of(path);
                    ++work->done;
                }
            }
            work->node.post_storage([work] {
                tidy_next_epoch_file(work);
            });
        }

        template <typename Map>
        std::vector<std::pair<std::string, std::string>> state_entries(const Map& values) {
            return { values.begin(), values.end() };
        }

        std::string contract_state_value(const ExtraChain::Contracts::ContractSummary& summary) {
            return MessagePack::serialize(std::tuple { summary.owner_id,
                                                       summary.kind,
                                                       summary.language,
                                                       summary.version,
                                                       summary.revision,
                                                       summary.module_hash,
                                                       summary.state_hash,
                                                       summary.transaction_hash,
                                                       summary.section });
        }

        std::string contract_state_value(std::string_view               owner_id,
                                         const ContractTransactionData& metadata,
                                         std::string_view               transaction_hash,
                                         std::uint64_t                  section) {
            return MessagePack::serialize(std::tuple { std::string(owner_id),
                                                       metadata.kind,
                                                       metadata.language,
                                                       metadata.version,
                                                       metadata.revision,
                                                       metadata.module_hash,
                                                       metadata.state_hash,
                                                       std::string(transaction_hash),
                                                       section });
        }

        std::string contract_state_value(std::string_view              owner_id,
                                         const ContractTransitionData& transition,
                                         std::string_view              transaction_hash,
                                         std::uint64_t                 section) {
            return MessagePack::serialize(std::tuple { std::string(owner_id),
                                                       transition.kind,
                                                       transition.language,
                                                       transition.version,
                                                       transition.revision,
                                                       transition.module_hash,
                                                       transition.state_hash,
                                                       std::string(transaction_hash),
                                                       section });
        }

        std::string token_registry_state_value(std::string_view owner_id,
                                               std::string_view contract_id,
                                               std::string_view kind,
                                               std::string_view language,
                                               std::string_view transaction_hash,
                                               std::uint64_t    section) {
            return MessagePack::serialize(std::tuple { std::string(owner_id),
                                                       std::string(contract_id),
                                                       std::string(kind),
                                                       std::string(language),
                                                       std::string(transaction_hash),
                                                       section });
        }

        std::expected<std::map<ActorId, std::uint64_t>, ConsensusError> advance_nonces(
            std::map<ActorId, std::uint64_t> nonces,
            const std::vector<Transaction>&  transactions) {
            std::map<ActorId, std::map<std::uint64_t, SectionId>> by_sender;
            for (const auto& transaction : transactions) {
                if (!transaction.consensus_intent().has_value())
                    continue;
                const auto envelope = intent_from_transaction(transaction);
                if (!envelope.has_value())
                    return std::unexpected(envelope.error());
                if (!by_sender[envelope.value().intent.sender]
                         .emplace(envelope.value().intent.account_nonce, transaction.section())
                         .second)
                    return std::unexpected(ConsensusError::InvalidNonce);
            }
            for (const auto& [sender, entries] : by_sender) {
                auto&     nonce = nonces[sender];
                SectionId previous(-1);
                for (const auto& [next, section] : entries) {
                    if (nonce == UINT64_MAX || next != nonce + 1 || section < previous)
                        return std::unexpected(ConsensusError::InvalidNonce);
                    nonce    = next;
                    previous = section;
                }
            }
            return nonces;
        }

        std::uint64_t wall_clock_millis() {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::system_clock::now().time_since_epoch())
                                                  .count());
        }

        // A height with nothing to finalize only moves mining forward by block time; epochs and proof
        // windows last tens of seconds, so one such height this often is enough.
        constexpr std::uint64_t EmptyHeightIntervalMs = 2'000;

        // A local request without its own window stays valid for this many heights: hours under load,
        // and an idle network does not advance heights at all.
        constexpr std::uint64_t LocalIntentLifetimeHeights = 10'000;

        std::vector<std::string> request_hashes(const std::vector<IntentEnvelope>& requests) {
            std::vector<std::string> hashes;
            hashes.reserve(requests.size());
            for (const auto& request : requests)
                hashes.push_back(hash_intent(request.intent));
            return hashes;
        }

        // More than any leader puts in a block
        constexpr std::size_t MaximumBatchTransactions = 2 * 20 * 256;

        // A light client asks for a snapshot every few seconds; one older than this may predate the window.
        constexpr std::chrono::minutes LightIntentSnapshotAge { 10 };
        // How long the final height stands before the node asks for it: a shorter stop heals itself
        constexpr std::chrono::seconds FirstSyncRetry { 8 };
    } // namespace

    ConsensusService::ConsensusService(Core::ExtraChainNode& node, std::filesystem::path directory)
        : node_(node)
        , directory_(std::move(directory))
        , waiting_for_start_(!pinned_start_hash().empty()) {
    }

    ConsensusService::~ConsensusService() {
        deactivate();
    }

    std::expected<bool, ConsensusError> ConsensusService::activate(const ActorId& network_id) {
        std::lock_guard lock(mutex_);
        if (node_.dag()->mode() == DagMode::Light) {
            const auto activated = activate_light(network_id);
            return activated.has_value() ? std::expected<bool, ConsensusError>(false)
                                         : std::unexpected(activated.error());
        }
        if (consensus_) {
            return true;
        }
        if (!ShadowConsensus::start_document(directory_, network_id).has_value()) {
            return false;
        }
        auto loaded = ShadowConsensus::load(directory_, network_id, [this](const Proposal& proposal) {
            return validate_proposal(proposal);
        });
        if (!loaded.has_value()) {
            return std::unexpected(loaded.error());
        }
        const auto& configuration = loaded.value()->configuration();
        const auto& safety        = loaded.value()->engine().safety_state();
        // Installed Finality documents govern this node from now on, also while it cannot start
        // them: it takes no later sections without proofs and sends no legacy transactions.
        if (configuration.mode == ShadowMode::Finality) {
            pending_activation_section_ = configuration.activation_dag_section;
            node_.dag()->close_legacy_admission();
        }
        if (configuration.mode == ShadowMode::Finality
            && safety.finalized_height < configuration.activation_height) {
            if (configuration.activation_dag_section < ShadowSectionInterval) {
                return std::unexpected(ConsensusError::InvalidHeight);
            }
            const auto boundary = SectionId(configuration.activation_dag_section - ShadowSectionInterval);
            const bool observer = !loaded.value()->engine().identity().has_value();
            const auto state    = node_.dag()->state_projection();
            if ((observer ? node_.dag()->current_section() < boundary : node_.dag()->current_section() != boundary)
                || state.status != StateProjectionStatus::Ready || state.verified_section < boundary
                || (observer && state.verified_section != boundary)
                || !node_.dag()->read_control(boundary).has_value()) {
                return std::unexpected(ConsensusError::BootstrapIncomplete);
            }
            if (!pinned_start_hash().empty()) {
                const auto verified =
                    node_.dag()->verify_shadow_boundary(boundary, loaded.value()->start().boundary_section_root);
                if (!verified.has_value())
                    return std::unexpected(verified.error());
            }
        }
        consensus_    = std::move(loaded.value());
        // A store of protocol 8 names a height this start has not reached: a phone updated in place never activated.
        // It is set aside, as the transition set aside the whole folder of each validator
        {
            std::optional<std::uint64_t> stale_height;
            {
                IntentStore earlier(directory_ / "intent-pool.sqlite");
                if (earlier.open().has_value()) {
                    const auto applied = earlier.load_applied_checkpoint();
                    if (applied.has_value() && applied.value().has_value()
                        && applied.value().value().height > consensus_->engine().safety_state().finalized_height) {
                        stale_height = applied.value().value().height;
                    }
                }
            }
            if (stale_height.has_value()) {
                for (const std::string name : { "intent-pool.sqlite", "intent-pool.sqlite-wal", "intent-pool.sqlite-shm" }) {
                    std::error_code error;
                    if (std::filesystem::exists(directory_ / name, error)) {
                        std::filesystem::rename(directory_ / name, directory_ / (name + ".stale"), error);
                    }
                }
                eWarning("[Shadow] The intent store applied height {}, above the final height {} here: set aside",
                         stale_height.value(),
                         consensus_->engine().safety_state().finalized_height);
            }
        }
        intent_store_ = std::make_unique<IntentStore>(directory_ / "intent-pool.sqlite");
        if (!intent_store_->open().has_value()) {
            consensus_.reset();
            intent_store_.reset();
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        // Ten minutes of light mode on a small disk left a validator the nonces of a later snapshot: the next
        // final block took them for replays, and it never caught up again
        const auto light_nonces = intent_store_->drop_light_nonces();
        if (!light_nonces.has_value()) {
            consensus_.reset();
            intent_store_.reset();
            return std::unexpected(light_nonces.error());
        }
        if (light_nonces.value() > 0) {
            eInfo("[Shadow] Nonces of {} senders from a light snapshot went back to the full state",
                  light_nonces.value());
        }
        auto committed_nonces = intent_store_->load_committed_nonces();
        if (!committed_nonces.has_value()) {
            consensus_.reset();
            intent_store_.reset();
            return std::unexpected(committed_nonces.error());
        }
        const auto applied_checkpoint = intent_store_->load_applied_checkpoint();
        if (!applied_checkpoint.has_value()) {
            consensus_.reset();
            intent_store_.reset();
            return std::unexpected(applied_checkpoint.error());
        }
        const auto& continuation = consensus_->start().continuation;
        if (continuation.has_value() && !continuation.value().nonces.empty()) {
            const auto& baseline = continuation.value().nonces;
            if (!applied_checkpoint.value().has_value() && committed_nonces.value().empty()) {
                const auto initialized = intent_store_->initialize_continuation_nonces(baseline);
                if (!initialized.has_value()) {
                    consensus_.reset();
                    intent_store_.reset();
                    return std::unexpected(initialized.error());
                }
                committed_nonces = intent_store_->load_committed_nonces();
            }
            const auto consistent = committed_nonces.has_value()
                                    && (applied_checkpoint.value().has_value()
                                            ? std::ranges::all_of(baseline, [&](const auto& item) {
                                                  const auto it = committed_nonces.value().find(item.first);
                                                  return it != committed_nonces.value().end() && it->second >= item.second;
                                              })
                                            : committed_nonces.value() == baseline);
            if (!consistent) {
                consensus_.reset();
                intent_store_.reset();
                return std::unexpected(ConsensusError::InvalidNonce);
            }
        }
        committed_nonces_     = std::move(committed_nonces.value());
        nonce_frontier_.reset();
        known_nonce_frontier_.clear();
        applied_checkpoint_   = applied_checkpoint.value();
        missing_batches_after_.reset();
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        const auto verified_rotations = initialize_mining_state();
        if (!verified_rotations.has_value()) {
            consensus_.reset();
            intent_store_.reset();
            return std::unexpected(verified_rotations.error());
        }
#endif
        const auto reconciled = reconcile_finalized_checkpoint();
        if (!reconciled.has_value() && reconciled.error() == ConsensusError::DataUnavailable) {
            missing_batches_after_ =
                applied_checkpoint_.has_value() ? applied_checkpoint_.value().height : std::uint64_t { 0 };
            eWarning("[Shadow] Final heights after {} up to {} lack their batches; asking peers",
                     missing_batches_after_.value(),
                     consensus_->engine().safety_state().finalized_height);
        } else if (!reconciled.has_value()) {
            consensus_.reset();
            intent_store_.reset();
            return std::unexpected(reconciled.error());
        }
        // The last block of an epoch can be final in a node that stopped before the next epoch started.
        while (!missing_batches_after_.has_value()) {
            const auto epoch_started = start_due_epoch();
            if (!epoch_started.has_value()) {
                request_epoch_repair();
                consensus_.reset();
                intent_store_.reset();
                return std::unexpected(epoch_started.error());
            }
            if (!epoch_started.value()) {
                break;
            }
        }
        if (consensus_->engine().identity().has_value()) {
            const auto* local_validator =
                consensus_->engine().validators().find(consensus_->engine().identity().value().validator_id);
            if (local_validator == nullptr || local_validator->node_identifier != node_.node_identifier()) {
                consensus_.reset();
                intent_store_.reset();
                return std::unexpected(ConsensusError::InvalidValidator);
            }
        }
        const auto restored = restore_pending_intents();
        if (!restored.has_value() && restored.error() != ConsensusError::DataUnavailable
            && restored.error() != ConsensusError::NotReady) {
            consensus_.reset();
            intent_store_.reset();
            return std::unexpected(restored.error());
        }
        authenticator_ = std::make_unique<PeerAuthenticator>(consensus_->engine().validators(),
                                                             consensus_->engine().identity());
        voting_enabled_    = consensus_->engine().identity().has_value() && !missing_batches_after_.has_value();
        voting_paused_     = false;
        timeout_task_      = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
            timeout_elapsed();
        });
        proposal_window_task_ = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
            std::lock_guard lock(mutex_);
            vote_for_candidate();
        });
        intent_batch_task_ = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
            std::lock_guard lock(mutex_);
            if (!latest_proposal_.has_value() || latest_proposal_.value().header.height != intent_height()) {
                pending_checkpoints_.clear();
                pending_batches_.clear();
            }
            queue_next_checkpoint();
        });
        intent_fetch_task_    = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
            retry_intent_fetches();
        });
        relay_fetch_task_     = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
            std::lock_guard lock(mutex_);
            request_offered_relays();
        });
        start_storage_work();
        state_start_live_ = ShadowConsensus::follows_live(directory_);
        node_.post_storage([this] {
            index_base_states();
            begin_thin_history();
        });
        read_history_from_records();
        connections_.emplace_back(node_.network()->socket_activated_event().subscribe(
            [this](const std::string&, const std::string& identifier) {
                peer_connected(identifier);
            }));
        connections_.emplace_back(node_.dag()->control_committed_event().subscribe([this](SectionId section) {
            std::uint64_t value  = 0;
            const auto    text   = section.to_string();
            const auto    parsed = std::from_chars(text.data(), text.data() + text.size(), value);
            if (parsed.ec == std::errc {} && parsed.ptr == text.data() + text.size()) {
                node_.post_storage([this, value] {
                    checkpoint_ready(value);
                });
            }
        }));
        pending_activation_section_.reset();
        catching_up_since_ = std::chrono::steady_clock::now();
        eInfo("[Consensus] Shadow certification enabled for epoch {} with {} validators",
              consensus_->engine().validators().document().epoch,
              consensus_->engine().validators().active().size());
        if (!rules_known_locked())
            voting_enabled_ = false;
        reset_timeout();
        queue_next_checkpoint();
        // The socket subscription above sees only later connections. A node that activates
        // after it connected (a delayed activation) must challenge its current peers, or it
        // drops their batches and certificates as unauthenticated and stops following.
        for (const auto& identifier :
             node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY)) {
            challenge_peer(identifier, true);
        }
        // Nor did it ask them for the heights it lacks: a phone that mines sat at height 0 of epoch 1
        request_sync_from({});
        return true;
    }

    std::expected<void, ConsensusError> ConsensusService::prepare_observer_bootstrap(const ActorId& network_id) {
        std::optional<SectionId> boundary;
        {
            std::lock_guard lock(mutex_);
            if (consensus_) {
                return {};
            }
            const auto loaded = ShadowConsensus::load(directory_, network_id);
            if (!loaded.has_value()) {
                return std::unexpected(loaded.error());
            }
            const auto& configuration = loaded.value()->configuration();
            if (configuration.mode != ShadowMode::Finality || loaded.value()->engine().identity().has_value()
                || loaded.value()->engine().safety_state().finalized_height >= configuration.activation_height
                || configuration.activation_dag_section < ShadowSectionInterval) {
                return std::unexpected(ConsensusError::BootstrapIncomplete);
            }
            boundary = SectionId(configuration.activation_dag_section - ShadowSectionInterval);
        }
        // Admission callbacks can ask consensus for state. Never wait for those
        // callbacks while holding the consensus mutex during prefix replay.
        const auto prepared = node_.dag()->prepare_shadow_activation(boundary);
        if (!prepared.has_value()) {
            return std::unexpected(prepared.error());
        }
        return {};
    }

    void ConsensusService::leave() {
        constexpr auto Limit = std::chrono::seconds(4);
        constexpr auto Pause = std::chrono::milliseconds(20);
        // The certificate of the view is on its way out
        constexpr auto Flush = std::chrono::milliseconds(150);
        const auto     open  = [this] {
            std::lock_guard lock(mutex_);
            leaving_ = true;
            return consensus_ && voting_enabled_ && latest_proposal_.has_value()
                   && latest_proposal_.value().header.view == consensus_->engine().safety_state().current_view
                   && node_.network()->active_connections_count() > 0;
        };
        if (!open()) {
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        while (open() && std::chrono::steady_clock::now() - started < Limit) {
            std::this_thread::sleep_for(Pause);
        }
        std::this_thread::sleep_for(Flush);
        eInfo("[Shadow] Waited {} ms for the view of the own proposal to end",
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
                  .count());
    }

    void ConsensusService::deactivate() {
        std::lock_guard lock(mutex_);
        leaving_ = false;
        waiting_for_start_.store(!pinned_start_hash().empty());
        start_request_peer_.clear();
        start_request_id_.clear();
        start_retry_at_ = {};
        // The last final state: when the chain stopped, a continuation start document carries it.
        if (consensus_ && finalized_mining_.has_value() && !finalized_mining_.value().header_hash.empty()
            && applied_checkpoint_.has_value()
            && applied_checkpoint_.value().header_hash == finalized_mining_.value().header_hash) {
            const ContinuationV1 final_state {
                .previous_start_document_hash = hash_start_document(consensus_->start()),
                .previous_final_header_hash   = finalized_mining_.value().header_hash,
                .state                        = MessagePack::serialize(finalized_mining_.value().state),
                .nonces                       = committed_nonces_,
            };
            if (!FileIo::write_atomic(directory_ / FinalStateFile, MessagePack::serialize(final_state))
                     .has_value())
                eWarning("[Shadow] {} was not written", std::string(FinalStateFile));
        }
        connections_.clear();
        missing_batches_after_.reset();
        authenticator_.reset();
        relay_transport_.clear();
        relay_context_.reset();
        light_snapshot_.reset();
        light_snapshot_received_.reset();
        light_verifier_.reset();
        watched_light_contracts_.clear();
        light_contracts_asked_.reset();
        light_base_lost_ = false;
        balance_journal_ = BalanceJournal {};
        intent_store_.reset();
        intent_pool_ = IntentPool {};
        deferred_contract_intents_.clear();
        failing_requests_.clear();
        proposals_of_view_.clear();
        asked_work_.clear();
        pending_intents_restored_ = false;
        committed_nonces_.clear();
        nonce_frontier_.reset();
        known_nonce_frontier_.clear();
        stop_storage_work();
        if (timeout_task_) {
            timeout_task_->cancel();
        }
        timeout_task_.reset();
        if (proposal_window_task_) {
            proposal_window_task_->cancel();
        }
        proposal_window_task_.reset();
        proposal_candidate_.reset();
        if (intent_batch_task_) {
            intent_batch_task_->cancel();
        }
        intent_batch_task_.reset();
        if (intent_fetch_task_) {
            intent_fetch_task_->cancel();
        }
        intent_fetch_task_.reset();
        intent_fetches_.clear();
        if (relay_fetch_task_) {
            relay_fetch_task_->cancel();
        }
        relay_fetch_task_.reset();
        relay_fetches_.clear();
        stop_thin_fetch();
        if (state_start_task_) {
            state_start_task_->cancel();
        }
        state_start_task_.reset();
        state_start_.reset();
        consensus_.reset();
        pending_activation_section_.reset();
        applied_checkpoint_.reset();
        finalized_mining_.reset();
        staged_mining_.clear();
        projected_mining_.clear();
        mining_verifier_.reset();
        latest_proposal_.reset();
        latest_certificate_.reset();
        latest_timeout_certificate_.reset();
        observed_timeouts_.clear();
        pending_checkpoints_.clear();
        pending_batches_.clear();
        pending_proposals_.clear();
        orphan_batches_.clear();
        ancestor_requests_.clear();
        last_sync_request_    = {};
        last_sync_height_     = 0;
        stalled_sync_since_   = std::chrono::steady_clock::now();
        stalled_sync_height_  = 0;
        stalled_sync_retries_ = 0;
        last_sync_peer_.clear();
        sync_unsent_        = false;
        empty_sync_height_  = 0;
        empty_sync_answers_ = 0;
        voting_enabled_ = false;
        voting_paused_  = false;
    }

    std::expected<void, ConsensusError> ConsensusService::drop_full_files() {
        std::lock_guard lock(mutex_);
        if (consensus_ || intent_store_) {
            return std::unexpected(ConsensusError::NotReady);
        }
        // A validator never gets here: its safety state is what keeps it from signing twice
        if (std::filesystem::exists(directory_ / "identity.msgpack")) {
            return std::unexpected(ConsensusError::InvalidValidator);
        }
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
            const auto name = entry.path().filename().string();
            if (name.starts_with("safety") || name.starts_with("mining-state")) {
                std::filesystem::remove(entry.path(), error);
                if (error) {
                    return std::unexpected(ConsensusError::StorageFailure);
                }
            }
        }
        if (error) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> ConsensusService::reset_full_state() {
        const auto dropped = drop_full_files();
        if (!dropped.has_value()) {
            return dropped;
        }
        std::lock_guard lock(mutex_);
        IntentStore     store(directory_ / "intent-pool.sqlite");
        const auto  opened = store.open();
        if (!opened.has_value()) {
            return opened;
        }
        return store.reset_finalized_state();
    }

    bool ConsensusService::prepare_pinned_start() {
        if (!waiting_for_start())
            return true;
        std::lock_guard lock(mutex_);
        const auto      now = std::chrono::steady_clock::now();
        if (now < start_retry_at_)
            return false;
        start_retry_at_ = now + std::chrono::seconds(2);
        // Keep legacy admission closed while no authenticated activation boundary is known.
        if (node_.dag()->mode() != DagMode::Light)
            node_.dag()->close_legacy_admission();
        std::error_code error;
        if (std::filesystem::exists(directory_ / "start.msgpack", error)) {
            const auto local     = node_.network_id();
            const auto installed = ShadowConsensus::pinned_profile_start(directory_, local);
            if (!installed.has_value()) {
                eWarning("[Shadow] Existing start does not match the pinned network; preserving the profile");
                start_retry_at_ = now + std::chrono::minutes(1);
                return false;
            }
            if (local.is_zero())
                node_.actor_index()->set_network_id(installed.value().network_id);
            // The authenticated boundary governs file sync even if engine initialization fails.
            if (node_.dag()->mode() == DagMode::Full)
                pending_activation_section_ = installed.value().activation_dag_section;
            start_request_peer_.clear();
            start_request_id_.clear();
            waiting_for_start_.store(false);
            return true;
        }
        if (error || !node_.network())
            return false;
        auto peers = node_.network()->active_full_peers_with_capability(SHADOW_START_CAPABILITY);
        if (peers.empty())
            return false;
        std::ranges::sort(peers);
        auto next           = std::ranges::upper_bound(peers, start_request_peer_);
        start_request_peer_ = next == peers.end() ? peers.front() : *next;
        auto target         = Responder(node_.network()).with_new_message_id();
        target.add_identifier(start_request_peer_);
        start_request_id_ = target.message_id();
        start_retry_at_   = now + std::chrono::seconds(8);
        if (node_.network()
                ->send_message(std::string(pinned_start_hash()),
                               MessageType::ConsensusStartRequest,
                               SendMode::Focused,
                               MessageStatus::Request,
                               target)
                .empty()) {
            start_request_id_.clear();
            start_retry_at_ = now + std::chrono::seconds(2);
        }
        return false;
    }

    void ConsensusService::receive_start_document(MessageType        type,
                                                  MessageStatus      status,
                                                  const std::string& serialized,
                                                  const Responder&   responder,
                                                  std::string_view   peer) {
        constexpr std::size_t MaximumBytes = 24 * 1024 * 1024;
        if (peer.empty() || responder.message_id().empty())
            return;
        std::lock_guard lock(mutex_);
        const auto      now = std::chrono::steady_clock::now();
        if (type == MessageType::ConsensusStartRequest) {
            if (status != MessageStatus::Request || !consensus_ || serialized.size() > 128
                || now < start_reply_at_)
                return;
            const auto requested = MessagePack::deserialize<std::string>(serialized);
            if (!requested.has_value() || requested->size() != 64)
                return;
            start_reply_at_ = now + std::chrono::milliseconds(250);
            if (*requested != hash_start_document(consensus_->start()))
                return;
            const auto bytes = MessagePack::serialize(consensus_->start());
            if (bytes.size() <= MaximumBytes)
                responder.send_response(bytes,
                                        MessageType::ConsensusStartResponse,
                                        SendMode::Focused,
                                        MessageStatus::Response);
            return;
        }
        if (status != MessageStatus::Response || !waiting_for_start() || peer != start_request_peer_
            || responder.message_id() != start_request_id_ || now >= start_retry_at_
            || serialized.size() > MaximumBytes + 5)
            return;
        start_request_id_.clear();
        start_retry_at_  = {};
        const auto bytes = MessagePack::deserialize<std::string>(serialized);
        if (!bytes.has_value() || bytes->size() > MaximumBytes)
            return;
        auto document = verify_pinned_start(*bytes, node_.network_id());
        if (!document.has_value())
            return;
        if (!ShadowConsensus::write_start_document(directory_, *document).has_value()) {
            eWarning("[Shadow] Cannot install the pinned start in the existing profile");
            return;
        }
        // The sync timer reopens the durable copy and starts both full and light nodes.
        eInfo("[Shadow] Installed the pinned network start from a peer");
    }

    void ConsensusService::receive_network_message(MessageType        type,
                                                   MessageStatus      status,
                                                   const std::string& serialized,
                                                   const Responder&   responder,
                                                   std::string_view   peer_identifier) {
        const auto meta = node_.network()->peer_meta_for(std::string(peer_identifier));
        if (!meta.has_value() || !meta.value().supports_shadow_consensus()) {
            return;
        }
        if (type == MessageType::ConsensusStartRequest || type == MessageType::ConsensusStartResponse) {
            if (meta.value().supports_shadow_start())
                receive_start_document(type, status, serialized, responder, peer_identifier);
            return;
        }
        if (waiting_for_start())
            return;
        if (type == MessageType::ConsensusRelay) {
            if (!meta.value().capabilities.contains(std::string(SHADOW_RELAY_CAPABILITY))
                || serialized.size() > RelayTransport::MaximumBytes + 4096) {
                return;
            }
            const auto envelope = MessagePack::deserialize<RelayEnvelope>(serialized);
            if (envelope.has_value()) {
                receive_relay(envelope.value(), peer_identifier);
            }
            return;
        }
        dispatch_message(type, status, serialized, responder, peer_identifier);
    }

    void ConsensusService::dispatch_message(MessageType        type,
                                            MessageStatus      status,
                                            const std::string& serialized,
                                            const Responder&   responder,
                                            std::string_view   peer_identifier) {
        switch (type) {
        case MessageType::ConsensusChallenge: {
            const auto value = MessagePack::deserialize<AuthenticationChallenge>(serialized);
            if (status == MessageStatus::Request && value.has_value()) {
                receive_challenge(value.value(), responder);
            }
            break;
        }
        case MessageType::ConsensusAuthentication: {
            const auto value = MessagePack::deserialize<AuthenticationResponse>(serialized);
            if (status == MessageStatus::Response && value.has_value()) {
                receive_authentication(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusProposal: {
            const auto value = MessagePack::deserialize<Proposal>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_proposal(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusVote: {
            const auto value = MessagePack::deserialize<Vote>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_vote(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusCertificate: {
            const auto value = MessagePack::deserialize<QuorumCertificate>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_certificate(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusTimeoutVote: {
            const auto value = MessagePack::deserialize<TimeoutVote>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_timeout_vote(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusTimeoutCertificate: {
            const auto value = MessagePack::deserialize<TimeoutCertificate>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_timeout_certificate(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusBatchRequest: {
            const auto value = MessagePack::deserialize<SectionBatchRequest>(serialized);
            if (status == MessageStatus::Request && value.has_value()) {
                receive_batch_request(value.value(), responder, peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusBatchData: {
            auto value = MessagePack::deserialize<SectionBatchBody>(serialized);
            if (status == MessageStatus::Response && value.has_value()) {
                receive_batch_data(std::move(value.value()), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusSyncRequest: {
            const auto value = MessagePack::deserialize<ShadowSyncRequest>(serialized);
            if (status == MessageStatus::Request && value.has_value()) {
                receive_sync_request(value.value(), responder, peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusSyncResponse: {
            const auto value = MessagePack::deserialize<ShadowSyncResponse>(serialized);
            if (status == MessageStatus::Response && value.has_value()) {
                receive_sync_response(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusIntent: {
            const auto value = MessagePack::deserialize<IntentEnvelope>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_intent(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusIntentOffer: {
            const auto value = MessagePack::deserialize<std::vector<std::string>>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_intent_offer(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusIntentRequest: {
            const auto value = MessagePack::deserialize<std::vector<std::string>>(serialized);
            if (status == MessageStatus::Request && value.has_value()) {
                receive_intent_request(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusRelayOffer: {
            const auto value = MessagePack::deserialize<RelayOffer>(serialized);
            if (status == MessageStatus::NoStatus && value.has_value()) {
                receive_relay_offer(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusRelayRequest: {
            const auto value = MessagePack::deserialize<std::vector<std::string>>(serialized);
            if (status == MessageStatus::Request && value.has_value()) {
                receive_relay_request(value.value(), peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusStorageChallenge: {
            const auto value = MessagePack::deserialize<PackedChallenge>(serialized);
            if (status == MessageStatus::Request && value.has_value()) {
                receive_storage_challenge(value.value(), responder);
            }
            break;
        }
        case MessageType::ConsensusStorageAnswer: {
            const auto value = MessagePack::deserialize<PackedAnswer>(serialized);
            if (status == MessageStatus::Response && value.has_value()) {
                receive_storage_answer(value.value());
            }
            break;
        }
        case MessageType::ConsensusStorageReady: {
            if (status != MessageStatus::NoStatus || serialized.size() > PackedReadiness::MaximumBytes)
                break;
            const auto value = MessagePack::deserialize<PackedReadiness>(serialized);
            if (value.has_value())
                receive_storage_readiness(value.value(), responder.node_id().actor_id, peer_identifier);
            break;
        }
        case MessageType::ConsensusBaseStateRequest: {
            if (serialized.size() > 4ULL * 1024ULL)
                break;
            const auto value = MessagePack::deserialize<BaseStateRequest>(serialized);
            if (status == MessageStatus::Request && value.has_value())
                receive_base_state_request(value.value(), responder, peer_identifier);
            break;
        }
        case MessageType::ConsensusBaseStateChunk: {
            if (serialized.size() > BaseStateChunkBytes + 4ULL * 1024ULL)
                break;
            auto value = MessagePack::deserialize<BaseStateChunk>(serialized);
            if (status == MessageStatus::Response && value.has_value())
                receive_base_state_chunk(std::move(value.value()), peer_identifier);
            break;
        }
        case MessageType::ConsensusBootstrapRequest: {
            if (serialized.size() > 64ULL * 1024ULL) {
                break;
            }
            const auto value = MessagePack::deserialize<ShadowBootstrapRequest>(serialized);
            if (status == MessageStatus::Request && value.has_value()) {
                receive_bootstrap_request(value.value(), responder, peer_identifier);
            }
            break;
        }
        case MessageType::ConsensusBootstrapResponse: {
            if (serialized.size() > MaximumBootstrapBytes) {
                break;
            }
            const auto value = MessagePack::deserialize<ShadowBootstrapResponse>(serialized);
            if (status == MessageStatus::Response && value.has_value()) {
                if (accept_light_history(value.value().page, peer_identifier)) {
                    // The snapshot that came before the history was refused in the same second, and the limit of
                    // one request in five seconds dropped this one: the balance waited for its half-hourly turn
                    boost::asio::post(node_.serial_executor(), [this, responder] {
                        node_.dag()->request_light(responder, true);
                    });
                }
                accept_state_history(value.value().page, peer_identifier, serialized.size());
                accept_far_look(value.value().page, peer_identifier);
                repair_epoch_start(value.value().page);
                bootstrap_event_.publish(value.value(), peer_identifier);
            }
            break;
        }
        default:
            break;
        }
    }

    void ConsensusService::receive_challenge(const AuthenticationChallenge& challenge,
                                             const Responder&               responder) {
        std::lock_guard lock(mutex_);
        if (!authenticator_) {
            return;
        }
        const auto response = authenticator_->answer_challenge(challenge, node_.node_identifier());
        if (response.has_value()) {
            responder.send_response(response.value(),
                                    MessageType::ConsensusAuthentication,
                                    SendMode::Focused,
                                    MessageStatus::Response);
        } else if (!authenticator_->signs()) {
            eLog("[Consensus] A challenge is not answered: this node signs nothing");
        } else if (consensus_ && challenge.epoch != consensus_->engine().validators().document().epoch) {
            // A peer still in another epoch: a phone that caught up after half an hour asked every 5 s for 90 s
            eLog("[Consensus] A challenge of epoch {} is not answered in epoch {}",
                 challenge.epoch,
                 consensus_->engine().validators().document().epoch);
        } else {
            eWarning("[Consensus] Validator challenge could not be answered: {}",
                     std::to_underlying(response.error()));
        }
    }

    void ConsensusService::receive_authentication(const AuthenticationResponse& response,
                                                  std::string_view              peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!authenticator_) {
            return;
        }
        const auto verified = authenticator_->verify_response(response, peer_identifier);
        if (!verified.has_value()) {
            // The epoch changed between the question and the answer: the peer is asked again in the new one
            const auto epoch = consensus_ ? consensus_->engine().validators().document().epoch : 0;
            if (response.epoch != epoch)
                eLog("[Consensus] The answer of peer {} is for epoch {}, here it is {}",
                     peer_identifier,
                     response.epoch,
                     epoch);
            else
                eWarning("[Consensus] Validator authentication failed for peer {}", peer_identifier);
            return;
        }
        eLog("[Consensus] Authenticated validator {} on peer {}", verified.value(), peer_identifier);
        // A validator drops what an observer sends it: an observer only asks for the chain
        const bool validator = consensus_ && consensus_->engine().identity().has_value();
        if (validator && latest_proposal_.has_value()) {
            send_to_peer(latest_proposal_.value(),
                         MessageType::ConsensusProposal,
                         std::string(peer_identifier),
                         MessageStatus::NoStatus);
        }
        if (validator && latest_certificate_.has_value()) {
            send_to_peer(latest_certificate_.value(),
                         MessageType::ConsensusCertificate,
                         std::string(peer_identifier),
                         MessageStatus::NoStatus);
        }
        if (validator && latest_timeout_certificate_.has_value()) {
            send_to_peer(latest_timeout_certificate_.value(),
                         MessageType::ConsensusTimeoutCertificate,
                         std::string(peer_identifier),
                         MessageStatus::NoStatus);
        }
        // The request of the start went before the first connection, and nobody got it: a restarted node waited
        // 3.6 s more for the blocks it missed
        if (sync_unsent_)
            last_sync_request_ = {};
        // Only in case it is behind: an epoch authenticates the validators again, and an active one warned of it
        request_sync_from(peer_identifier, false, std::nullopt, SyncReason::Routine);
    }

    void ConsensusService::receive_proposal(const Proposal& proposal, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !authenticator_) {
            return;
        }
        // A proposal lost here splits the votes of its view, and the timeout costs the chain ten seconds
        if (!(authenticated_sender(peer_identifier) == proposal.proposer_id)) {
            eDebug("[Shadow] Proposal at height {} view {} of {} dropped: peer {} is not authenticated as it",
                   proposal.header.height,
                   proposal.header.view,
                   proposal.proposer_id.substr(0, 8),
                   peer_identifier.substr(0, 8));
            return;
        }
        // Each differing block of a view is stored, fetched and checked in full. An honest validator makes one,
        // and the second proves the fault: a faulty one held the others with hundreds
        if (proposal.batch.transaction_hashes.size() > MaximumBatchTransactions) {
            return;
        }
        auto& made = proposals_of_view_[{ proposal.header.epoch, proposal.header.view, proposal.proposer_id }];
        if (!made.contains(hash_header(proposal.header)) && made.size() >= 2) {
            return;
        }
        made.insert(hash_header(proposal.header));
        while (proposals_of_view_.size() > 1024) {
            proposals_of_view_.erase(proposals_of_view_.begin());
        }
        // A proposal carries its parent quorum certificate. Applying it before
        // judging the child lets a node that missed the certificate broadcast
        // advance along the certified branch (and unlock from a competing one):
        // the proposal channel is the one delivery path such a node demonstrably
        // still has. apply_certificate validates quorum and signatures itself, so
        // nothing is trusted beyond what the certificate proves.
        learn_certificate(proposal.parent_certificate, peer_identifier);
        // A node that cannot vote for this proposal must still follow its view.
        if (proposal.timeout_certificate.has_value()
            && proposal.timeout_certificate.value().view >= consensus_->engine().safety_state().current_view) {
            apply_timeout_certificate(proposal.timeout_certificate.value());
        }
        const auto observed = consensus_->engine().observe_proposal(proposal);
        if (!observed.has_value()) {
            if (observed.error() == ConsensusError::Replay) {
                eDebug("[Shadow] Ignored finalized proposal at height {}", proposal.header.height);
            } else {
                eWarning("[Shadow] Proposal {} at height {} was rejected with error {}",
                         hash_header(proposal.header),
                         proposal.header.height,
                         std::to_underlying(observed.error()));
            }
            if (observed.error() == ConsensusError::InvalidNonce || observed.error() == ConsensusError::Replay) {
                // A stale proposer may have missed our certificate. Send the tip
                // so it can recover instead of repeating the same old proposal.
                // Observers answered a losing proposal too, and every validator dropped their certificates
                const auto& state = consensus_->engine().safety_state();
                if (consensus_->engine().identity().has_value() && state.highest_certificate.has_value()
                    && state.highest_certificate.value().height >= proposal.header.height) {
                    send_to_peer(state.highest_certificate.value(),
                                 MessageType::ConsensusCertificate,
                                 std::string(peer_identifier),
                                 MessageStatus::NoStatus);
                }
            }
            return;
        }
        if (voting_enabled_ && consensus_->engine().safety_state().last_voted_view < proposal.header.view) {
            note_proposal_rank(proposal);
        }
        // Two validators that build an empty batch in the same millisecond propose one header. The payload offers
        // the pending one, so the lower rank keeps it: the later one took it, and the votes split between the two
        const auto header_hash = hash_header(proposal.header);
        const auto twin        = pending_proposals_.find(header_hash);
        if (twin != pending_proposals_.end() && twin->second.proposer_id != proposal.proposer_id) {
            eDebug("[Shadow] {} and {} proposed the same header at height {} view {}",
                   twin->second.proposer_id.substr(0, 8),
                   proposal.proposer_id.substr(0, 8),
                   proposal.header.height,
                   proposal.header.view);
        }
        if (twin == pending_proposals_.end() || twin->second.proposer_id == proposal.proposer_id
            || lower_rank(consensus_->engine().proposal_rank(proposal),
                          consensus_->engine().proposal_rank(twin->second))) {
            pending_proposals_.insert_or_assign(header_hash, proposal);
        }
        std::string missing_ancestor;
        const auto  available = validate_proposal(proposal, &missing_ancestor);
        if (!available.has_value()) {
            if (available.error() == ConsensusError::DataUnavailable) {
                // Distinguish the two gaps: our own payload is fetched from the peer
                // that proposed it, an ancestor's from whoever still holds it.
                if (missing_ancestor.empty()) {
                    // An observer of an application asks for the batch once a certificate names the block: three
                    // candidates a height from a phone slowed the votes of the validator that served them
                    if (!defers_candidate(proposal)) {
                        request_batch(proposal, peer_identifier);
                    }
                } else {
                    request_ancestor_batch(missing_ancestor, peer_identifier);
                }
            } else {
                eWarning("[Shadow] Proposal {} contains invalid batch data", hash_header(proposal.header));
            }
            return;
        }
        offer_proposal(proposal, peer_identifier);
    }

    void ConsensusService::receive_vote(const Vote& vote, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !authenticator_) {
            return;
        }
        if (!(authenticated_sender(peer_identifier) == vote.validator_id)) {
            eDebug("[Shadow] Vote of {} at height {} view {} dropped: peer {} is not authenticated as it",
                   vote.validator_id.substr(0, 8),
                   vote.height,
                   vote.view,
                   peer_identifier.substr(0, 8));
            return;
        }
        const auto accepted = consensus_->receive_vote(vote, peer_identifier);
        if (!accepted.has_value()) {
            eDebug("[Shadow] Vote of {} at height {} view {} was refused: {}",
                   vote.validator_id.substr(0, 8),
                   vote.height,
                   vote.view,
                   std::to_underlying(accepted.error()));
            return;
        }
        eDebug("[Shadow] Vote of {} at height {} view {} with {} seats",
               vote.validator_id.substr(0, 8),
               vote.height,
               vote.view,
               vote.seats);
        if (accepted.value().double_vote.has_value()) {
            eCritical("[Consensus] Double vote detected for validator {} at height {} view {}",
                      vote.validator_id,
                      vote.height,
                      vote.view);
        }
        if (accepted.value().certificate.has_value()) {
            const auto& certificate = accepted.value().certificate.value();
            apply_certificate(certificate, true);
            return;
        }
        // Three of four voted while the window of this node was still open, and its vote was lost: 17-19 % of the
        // views of one validator. A vote for its candidate shows the votes meet, and the window waits for nothing
        if (proposal_candidate_.has_value() && proposal_candidate_->proposal.header.view == vote.view
            && vote.view == consensus_->engine().safety_state().current_view
            && vote_ends_window(vote.header_hash,
                                hash_header(proposal_candidate_->proposal.header),
                                proposal_candidate_->rank,
                                lowest_seen_rank_.has_value() && lowest_seen_rank_->view == vote.view
                                    ? std::string_view(lowest_seen_rank_->rank)
                                    : std::string_view())) {
            proposal_window_closes_ = std::chrono::steady_clock::now();
            vote_for_candidate();
        }
    }

    void ConsensusService::receive_certificate(const QuorumCertificate& certificate,
                                               std::string_view         peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !authenticator_) {
            return;
        }
        if (peer_identifier != node_.node_identifier() && !authenticated_sender(peer_identifier).has_value()) {
            eWarning("[Shadow] Certificate at height {} dropped: peer {} is not an authenticated validator",
                     certificate.height,
                     peer_identifier.substr(0, 12));
            return;
        }
        // A certificate of a later epoch cannot be verified here: the node is behind and asks for its own epoch
        if (certificate.epoch > consensus_->engine().validators().document().epoch) {
            request_sync_from(peer_identifier);
            return;
        }
        // A certificate at or below the final height decides nothing new, and its block is no longer in memory:
        // a restarted validator sent its old ones, and each warned InvalidParent
        if (certificate.height <= consensus_->engine().safety_state().finalized_height) {
            return;
        }
        // A certificate of a block not seen here yet asks for the chain up to it: applying it first only warned
        // InvalidParent on every start behind the network
        if (!consensus_->engine().proposal_for(certificate.header_hash).has_value()
            && consensus_->engine().verify_certificate(certificate)) {
            request_sync_from(peer_identifier, false, std::nullopt, SyncReason::CertifiedGap);
            return;
        }
        apply_certificate(certificate);
    }

    void ConsensusService::receive_timeout_vote(const TimeoutVote& vote, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !authenticator_ || !(authenticated_sender(peer_identifier) == vote.validator_id)) {
            return;
        }
        const auto accepted = consensus_->receive_timeout_vote(vote, peer_identifier);
        if (!accepted.has_value())
            return;
        if (auto& observed = observed_timeouts_[vote.validator_id]; vote.view >= observed.view) {
            observed = ObservedTimeout { .view = vote.view, .seen = std::chrono::steady_clock::now() };
        }
        // Validators split across two views can each hold less than a quorum of timeout votes and stop
        // for good (Ubuntu stand, 6-hour run: 4 and 3 validators, after a partition and a restart).
        if (vote.view < consensus_->engine().safety_state().current_view) {
            send_view_end(vote.view, std::string(peer_identifier));
        }
        if (accepted.value().has_value() && apply_timeout_certificate(accepted.value().value())) {
            send_to_validators(accepted.value().value(), MessageType::ConsensusTimeoutCertificate);
        }
        learn_certificate(vote.highest_certificate, peer_identifier);
    }

    void ConsensusService::receive_timeout_certificate(const TimeoutCertificate& certificate,
                                                       std::string_view          peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !authenticator_ || !authenticated_sender(peer_identifier).has_value()) {
            return;
        }
        if (apply_timeout_certificate(certificate)) {
            // A certificate newer than this timeout means that its whole quorum is behind us. Do not
            // answer with a timeout certificate: the peer could answer it in the same way, forever.
            const auto& highest = consensus_->engine().safety_state().highest_certificate;
            if (consensus_->engine().identity().has_value() && highest.has_value()
                && highest.value().view > certificate.view) {
                send_to_peer(highest.value(),
                             MessageType::ConsensusCertificate,
                             std::string(peer_identifier),
                             MessageStatus::NoStatus);
            }
            learn_certificate(certificate.highest_certificate, peer_identifier);
        }
    }

    void ConsensusService::learn_certificate(const QuorumCertificate& certificate,
                                             std::string_view         peer_identifier) {
        const auto& engine = consensus_->engine();
        if (certificate.phase == Phase::Genesis || certificate.height <= engine.safety_state().finalized_height
            || engine.certified(certificate.header_hash)) {
            return;
        }
        if (!engine.proposal_for(certificate.header_hash).has_value()) {
            if (engine.verify_certificate(certificate)) {
                request_sync_from(peer_identifier, false, std::nullopt, SyncReason::CertifiedGap);
            }
            return;
        }
        apply_certificate(certificate);
    }

    void ConsensusService::receive_batch_request(const SectionBatchRequest& request,
                                                 const Responder&           responder,
                                                 std::string_view           peer_identifier) {
        std::lock_guard lock(mutex_);
        const auto      peer_meta = node_.network()->peer_meta_for(std::string(peer_identifier));
        if (!consensus_ || !authenticator_
            || (!relay_context_.has_value()
                && (!peer_meta.has_value() || !peer_meta.value().supports_shadow_consensus()))
            || request.protocol_version != ProtocolVersion
            || request.network_id != consensus_->engine().validators().document().network_id
            || request.epoch != consensus_->engine().validators().document().epoch
            || !may_ask(peer_identifier, 1)) {
            return;
        }
        // Observers need these public payloads to verify certificates. They have no validator identity.
        auto batch = consensus_->engine().batch_for(request.header_hash);
        if (!batch.has_value()) {
            auto proposal = consensus_->engine().proposal_for(request.header_hash);
            if (!proposal.has_value()) {
                const auto manifest = consensus_->engine().archived_manifest_for(request.header_hash);
                if (manifest.has_value()) {
                    const auto proof =
                        consensus_->engine().finality_proof_for_section(manifest.value().last_section);
                    if (proof.has_value() && proof.value().has_value()
                        && hash_header(proof.value().value().finalized_proposal.header) == request.header_hash)
                        proposal = proof.value().value().finalized_proposal;
                }
            }
            if (proposal.has_value())
                batch = finalized_batch(proposal.value());
        }
        if (batch.has_value()) {
            const auto body = cut_batch(std::move(batch.value()), request.held, intent_pool_);
            eDebug("[Shadow] Serving batch {} to {}, {} of {} requests by name",
                   request.header_hash.substr(0, 12),
                   peer_identifier,
                   body.gaps.size(),
                   body.manifest.transaction_hashes.size());
            if (relay_context_.has_value()) {
                send_to_peer(body,
                             MessageType::ConsensusBatchData,
                             std::string(peer_identifier),
                             MessageStatus::Response);
            } else {
                responder.send_response(body,
                                        MessageType::ConsensusBatchData,
                                        SendMode::Focused,
                                        MessageStatus::Response);
            }
        } else {
            eDebug("[Shadow] Batch {} requested by {} is not stored",
                   request.header_hash.substr(0, 12),
                   peer_identifier);
        }
    }

    void ConsensusService::remember_rejected_batch(const std::string& header_hash, std::uint64_t finalized) {
        // Entries from earlier finalized heights are stale by definition; drop them
        // here so the map stays as small as the current height's rejections.
        std::erase_if(rejected_batches_, [finalized](const auto& entry) { return entry.second != finalized; });
        rejected_batches_.insert_or_assign(header_hash, finalized);
    }

    void ConsensusService::receive_batch_data(SectionBatchBody body, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !authenticator_ || !authenticated_sender(peer_identifier).has_value()) {
            return;
        }
        const auto header_hash = body.header_hash;
        const auto proposal    = pending_proposals_.find(header_hash);
        if (proposal == pending_proposals_.end() || consensus_->engine().has_batch(header_hash)) {
            accept_batch_data(SectionBatchData { .header_hash = header_hash }, peer_identifier);
            return;
        }
        const auto batch =
            fill_batch(std::move(body), intent_pool_, consensus_->configuration().maximum_batch_bytes);
        if (!batch.has_value()) {
            if (whole_batches_.size() >= 64) {
                whole_batches_.clear();
            }
            if (whole_batches_.emplace(header_hash, peer_identifier).second) {
                eInfo("[Shadow] Batch {} names requests this node lost; asking {} for all of it",
                      header_hash.substr(0, 12),
                      peer_identifier.substr(0, 8));
                send_batch_request(proposal->second, std::string(peer_identifier), true);
            }
            return;
        }
        accept_batch_data(batch.value(), peer_identifier);
    }

    void ConsensusService::accept_batch_data(const SectionBatchData& batch,
                                             std::string_view        peer_identifier,
                                             bool                    needed) {
        // Batch requests go to the whole committee, so one payload comes back from
        // every validator that holds it. Staging the same bytes again changes
        // nothing, but each copy still pays a full deserialize-and-validate pass
        // under the mutex — hundreds of milliseconds for a batch this size, and a
        // lagging node receives them by the dozen exactly when it can least afford
        // the delay. Asking batch_for here copied the staged batch (up to 16 MB) per copy.
        if (consensus_->engine().has_batch(batch.header_hash)) {
            eDebug("[Shadow] Dropped a duplicate copy of batch {}", batch.header_hash.substr(0, 12));
            const auto pending = pending_proposals_.find(batch.header_hash);
            if (pending != pending_proposals_.end()) {
                // The payload is already ours; retry the vote itself, which is cheap,
                // rather than the validation that produced it.
                offer_proposal(pending->second, peer_identifier);
            }
            return;
        }
        const auto proposal = pending_proposals_.find(batch.header_hash);
        if (proposal == pending_proposals_.end()) {
            eDebug("[Shadow] Dropped batch {} without a pending proposal", batch.header_hash.substr(0, 12));
            return;
        }
        // A candidate of a height another block made final: that block committed its requests, and an observer
        // that caught up several heights at once checked the losers after it and warned of InvalidNonce
        if (proposal->second.header.height <= consensus_->engine().safety_state().finalized_height
            && !consensus_->engine().certified(batch.header_hash)) {
            eDebug("[Shadow] Dropped batch {}: its height {} is final with another block",
                   batch.header_hash.substr(0, 12),
                   proposal->second.header.height);
            pending_proposals_.erase(proposal);
            return;
        }
        // A batch that failed validation or admission is never staged, so the
        // duplicate check above cannot catch its other copies: every validator's
        // reply gets the full validate-and-admit pass again. Its outcome only
        // changes with the finalized state, so retry once per finalized height.
        const auto finalized = consensus_->engine().safety_state().finalized_height;
        if (const auto rejected = rejected_batches_.find(batch.header_hash);
            rejected != rejected_batches_.end() && rejected->second == finalized) {
            eDebug("[Shadow] Dropped a copy of batch {} that already failed at finalized height {}",
                   batch.header_hash.substr(0, 12),
                   finalized);
            return;
        }
        if (!needed && defers_candidate(proposal->second)) {
            keep_deferred_batch(batch, peer_identifier);
            return;
        }
        eDebug("[Shadow] Resuming validation for batch {}", batch.header_hash.substr(0, 12));
        std::string missing_ancestor;
        auto        ancestors = staged_ancestors_for(proposal->second, &missing_ancestor);
        if (!ancestors.has_value()) {
            if (ancestors.error() == ConsensusError::DataUnavailable && !missing_ancestor.empty()) {
                // The branch is sound, we are simply a batch short of it. Batch
                // replies race each other, so a payload can land before its own
                // parent's and leave a hole no other path ever asks about again.
                keep_orphan_batch(batch, peer_identifier);
                request_ancestor_batch(missing_ancestor, peer_identifier);
                return;
            }
            eWarning("[Shadow] Batch {} has an unusable ancestor chain: {}",
                     batch.header_hash,
                     std::to_underlying(ancestors.error()));
            return;
        }
        const auto valid = node_.dag()->validate_shadow_batch(proposal->second,
                                                              batch,
                                                              consensus_->configuration().maximum_batch_bytes,
                                                              std::move(ancestors.value()));
        if (!valid.has_value()) {
            eWarning("[Shadow] Batch {} from {} failed validation with error {}",
                     batch.header_hash,
                     peer_identifier,
                     std::to_underlying(valid.error()));
            if (valid.error() != ConsensusError::DataUnavailable)
                remember_rejected_batch(batch.header_hash, finalized);
            return;
        }
        const auto admitted = admit_batch_intents(proposal->second, batch);
        if (!admitted.has_value()) {
            eWarning("[Shadow] Batch {} intents could not be admitted: {}",
                     batch.header_hash,
                     std::to_underlying(admitted.error()));
            remember_rejected_batch(batch.header_hash, finalized);
            return;
        }
        auto&      engine            = consensus_->engine();
        const bool already_certified = engine.certified(batch.header_hash)
                                       || proposal->second.header.height <= engine.safety_state().finalized_height;
        const bool keep_for_repair   = !voting_enabled_ && engine.identity().has_value();
        const auto staged =
            already_certified || keep_for_repair ? engine.stage_batch(batch) : engine.stage_batch_for_vote(batch);
        if (!staged.has_value()) {
            eWarning("[Shadow] Batch {} could not be staged", batch.header_hash);
            return;
        }
        ancestor_requests_.erase(batch.header_hash);
        orphan_batches_.erase(batch.header_hash);
        // A child requested before this payload arrived can now be retried.
        if (!ancestor_requests_.empty()) {
            for (const auto& [header_hash, pending] : pending_proposals_) {
                if (pending.parent_certificate.header_hash == batch.header_hash) {
                    ancestor_requests_.erase(header_hash);
                }
            }
        }
        retry_orphan_children(batch.header_hash);
        // This payload may be exactly what an earlier certificate was waiting for.
        catch_up_deferred_finalization();
        if (already_certified) {
            pending_proposals_.erase(batch.header_hash);
        } else if (const auto pending = pending_proposals_.find(batch.header_hash);
                   pending != pending_proposals_.end()) {
            // A remote batch nearly always arrives after its proposal: the vote goes through the window too
            offer_proposal(pending->second, peer_identifier);
        }
        // An ancestor can unblock pending requests on followers and observers too.
        queue_next_checkpoint();
    }

    std::optional<ShadowSyncResponse> ConsensusService::make_sync_response(
        const ShadowSyncRequest& request) const {
        const auto current = consensus_ ? consensus_->engine().validators().document().epoch : 0;
        if (!consensus_ || request.protocol_version != ProtocolVersion
            || request.network_id != consensus_->engine().validators().document().network_id || request.epoch == 0
            || request.epoch > current) {
            return std::nullopt;
        }

        ShadowSyncResponse response {
            .protocol_version = ProtocolVersion,
            .network_id       = request.network_id,
            .epoch            = request.epoch,
        };
        // A node that missed the end of an epoch asks for that epoch and starts the next one itself: answered only
        // for the current epoch, a validator three heights behind at the end of epoch 2 and every phone that mines
        // stayed behind for good
        std::unique_ptr<SafetyStore> past;
        if (request.epoch < current) {
            std::error_code error;
            const auto      path = directory_ / fmt::format("safety-epoch-{}.sqlite", request.epoch);
            if (!std::filesystem::exists(path, error)) {
                return std::nullopt;
            }
            past = std::make_unique<SafetyStore>(path);
            if (!past->open_past().has_value()) {
                return std::nullopt;
            }
        }
        const auto proofs =
            past ? past->load_finality_proofs_after(request.finalized_height, MaximumShadowSyncProofs)
                 : consensus_->engine().finality_proofs_after(request.finalized_height, MaximumShadowSyncProofs);
        if (!proofs.has_value()) {
            eWarning("[Shadow] Cannot load finality proofs for a sync response");
            return std::nullopt;
        }
        std::uint64_t total_bytes = 0;
        for (const auto& proof : proofs.value()) {
            if (proof.finalized_proposal.header.epoch != request.epoch) {
                break;
            }
            const auto batch = finalized_batch(proof.finalized_proposal, past.get());
            if (!batch.has_value()) {
                eWarning("[Shadow] A sync answer stops at height {} of epoch {}: its batch is not available",
                         proof.finalized_proposal.header.height,
                         request.epoch);
            }
            if (!batch.has_value()
                || batch.value().manifest.payload_bytes > consensus_->configuration().maximum_batch_bytes
                || batch.value().manifest.payload_bytes > MaximumShadowSyncBytes
                || total_bytes > MaximumShadowSyncBytes - batch.value().manifest.payload_bytes) {
                break;
            }
            // A proof can contain many blocks. The first one is always sent, so the peer can continue.
            const auto proof_bytes = MessagePack::serialize(proof).size();
            total_bytes += batch.value().manifest.payload_bytes;
            if (!response.proofs.empty()
                && (proof_bytes > MaximumShadowSyncBytes || total_bytes > MaximumShadowSyncBytes - proof_bytes)) {
                break;
            }
            total_bytes = std::min<std::uint64_t>(total_bytes + proof_bytes, MaximumShadowSyncBytes);
            response.proofs.push_back(proof);
            response.batches.push_back(batch.value());
        }
        if (past) {
            return response;
        }
        const auto& state = consensus_->engine().safety_state();
        const auto  last  = response.proofs.empty() ? request.finalized_height
                                                    : response.proofs.back().finalized_proposal.header.height;
        if (last >= state.finalized_height && state.highest_certificate.has_value()) {
            response.certified_tip = state.highest_certificate;
            for (auto certificate = state.highest_certificate.value();
                 certificate.phase != Phase::Genesis && certificate.height > state.finalized_height
                 && response.certified.size() < MaximumStagedAncestors;) {
                const auto proposal = consensus_->engine().proposal_for(certificate.header_hash);
                if (!proposal.has_value()) {
                    break;
                }
                certificate = proposal.value().parent_certificate;
                response.certified.push_back(proposal.value());
            }
            std::ranges::reverse(response.certified);
        }
        return response;
    }

    // The answers are read, checked and built on the strand of the votes: one peer that repeated a small request
    // took the time of every view. A validator is not counted; the others share what the node can spare
    bool ConsensusService::may_ask(std::string_view peer, unsigned cost) {
        if (authenticated_sender(peer).has_value())
            return true;
        const auto now    = std::chrono::steady_clock::now();
        const auto refill = [now](AskedWork& work, double rate, double burst) {
            const auto passed = std::chrono::duration<double>(now - work.at).count();
            work.left         = std::min(burst, work.left + passed * rate);
            work.at           = now;
        };
        if (asked_work_.size() > 2048)
            std::erase_if(asked_work_, [now](const auto& entry) {
                return now - entry.second.at > std::chrono::minutes(1);
            });
        if (asked_work_.size() > 4096)
            asked_work_.clear();
        auto& own = asked_work_.try_emplace(std::string(peer), AskedWork { now, 160.0 }).first->second;
        refill(own, 80.0, 160.0);
        refill(all_asked_work_, 400.0, 800.0);
        if (own.left < cost || all_asked_work_.left < cost)
            return false;
        own.left -= cost;
        all_asked_work_.left -= cost;
        return true;
    }

    void ConsensusService::receive_sync_request(const ShadowSyncRequest& request,
                                                const Responder&         responder,
                                                std::string_view         peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!may_ask(peer_identifier, 8))
            return;
        const auto response = make_sync_response(request);
        if (!response.has_value()) {
            return;
        }
        if (relay_context_.has_value()) {
            send_to_peer(response.value(),
                         MessageType::ConsensusSyncResponse,
                         std::string(peer_identifier),
                         MessageStatus::Response);
        } else {
            responder.send_response(response.value(),
                                    MessageType::ConsensusSyncResponse,
                                    SendMode::Focused,
                                    MessageStatus::Response);
        }
    }

    std::optional<SectionBatchData> ConsensusService::finalized_batch(const Proposal& proposal, SafetyStore* past) const {
        const auto header_hash = hash_header(proposal.header);
        std::optional<SectionBatchData> batch;
        if (past == nullptr) {
            batch = consensus_->engine().batch_for(header_hash);
        } else if (auto stored = past->load_batch(header_hash); stored.has_value()) {
            batch = std::move(stored.value());
        }
        if (batch.has_value() || node_.dag()->mode() != DagMode::Full)
            return batch;
        // Archived after installation: the DAG holds the sections, the kept manifest holds the
        // previous section root the DAG cannot reproduce (a leader takes it from the parent
        // proposal, the DAG from its control chain). Both roots and the signed batch root must
        // agree before the rebuild is served.
        std::optional<SectionBatchManifest> manifest;
        if (past == nullptr) {
            manifest = consensus_->engine().archived_manifest_for(header_hash);
        } else if (auto stored = past->load_batch_manifest(header_hash); stored.has_value()) {
            manifest = std::move(stored.value());
        }
        // A node whose own proposal lost the height never stored the batch of the winner: the signed proposal
        // carries the same manifest. Without it the answer stopped there, and a phone waited a minute
        if (!manifest.has_value())
            manifest = proposal.batch;
        if (hash_batch_manifest(manifest.value()) != proposal.header.batch_root)
            return std::nullopt;
        auto rebuilt = node_.dag()->build_shadow_batch(SectionId(manifest.value().first_section),
                                                       SectionId(manifest.value().last_section),
                                                       header_hash);
        if (!rebuilt.has_value() || rebuilt.value().manifest.transaction_hashes != manifest.value().transaction_hashes
            || rebuilt.value().manifest.transaction_root != manifest.value().transaction_root
            || rebuilt.value().manifest.data_root != manifest.value().data_root
            || rebuilt.value().manifest.payload_bytes != manifest.value().payload_bytes)
            return std::nullopt;
        rebuilt.value().manifest = std::move(manifest.value());
        return std::move(rebuilt.value());
    }

    void ConsensusService::tidy_past_epochs() {
        const auto now = std::chrono::steady_clock::now();
        if (!consensus_ || now < next_tidy_ || tidy_running_->load()) {
            return;
        }
        // The current epoch and the one before it stay whole: a peer that missed the end of an epoch asks for it
        const auto current = consensus_->engine().validators().document().epoch;
        if (current < 3 || tidied_epoch_ == current) {
            return;
        }
        next_tidy_       = now + std::chrono::minutes(10);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // Rotation replay needs the proofs of each epoch even on a full DAG in an app profile.
        const bool app   = false;
#else
        const bool app   = node_.runtime_profile() != RuntimeProfile::FullNode;
#endif
        auto       below = current - 1;
        if (app) {
            // A start replays the mining state from the one on disk: the epochs from it on stay
            const auto reached = saved_mining_section_.has_value()
                                     ? consensus_->epoch_at_section(saved_mining_section_.value())
                                     : 0;
            if (reached >= below) {
                tidied_epoch_ = current;
            }
            below = std::min(below, reached);
        } else {
            tidied_epoch_ = current;
            // A light DAG cannot rebuild the batches that a compaction drops
            if (node_.dag()->mode() != DagMode::Full) {
                return;
            }
        }
        constexpr std::string_view         prefix = "safety-epoch-";
        constexpr std::string_view         suffix = ".sqlite";
        std::vector<std::filesystem::path> files;
        std::error_code                    error;
        for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
            const auto name = entry.path().filename().string();
            if (!name.starts_with(prefix) || !name.ends_with(suffix)) {
                continue;
            }
            std::uint64_t epoch = 0;
            const auto    digits =
                std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size());
            const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), epoch);
            if (parsed.ec == std::errc() && parsed.ptr == digits.data() + digits.size() && epoch < below
                && epoch >= tidied_before_) {
                files.push_back(entry.path());
            }
        }
        // Each epoch opened every file again to see that it is compact: 24 more with each day of the chain. One that
        // failed gets another try with the look at all of them
        constexpr std::uint64_t EpochsBetweenFullLooks = 24;
        if (!app) {
            tidied_before_ = current % EpochsBetweenFullLooks == 0 ? 0 : below;
        }
        if (files.empty()) {
            return;
        }
        tidy_running_->store(true);
        auto work = std::make_shared<PastEpochFiles>(PastEpochFiles {
            .node    = node_,
            .files   = std::move(files),
            .remove  = app,
            .running = tidy_running_,
        });
        node_.post_storage([work] {
            tidy_next_epoch_file(work);
        });
    }

    static std::expected<void, ConsensusError> check_state_commitment(
        const std::expected<StateCommitmentV2, ConsensusError>& state,
        const Proposal&                                         proposal) {
        if (!state.has_value()) {
            eWarning("[Shadow] The state of the proposal at height {} cannot be built here: {}",
                     proposal.header.height,
                     std::to_underlying(state.error()));
            return std::unexpected(state.error());
        }
        const auto& mine = state.value();
        if (hash_state_commitment(mine) == proposal.header.state_commitment) {
            return {};
        }
        const auto& their = proposal.state;
        std::string fields;
        const auto  differs = [&](bool different, std::string_view name) {
            if (different)
                fields.append(fields.empty() ? "" : ", ").append(name);
        };
        differs(mine.previous_state_commitment != their.previous_state_commitment, "previous");
        differs(mine.section_root != their.section_root, "sections");
        differs(mine.account_state_root != their.account_state_root, "accounts");
        differs(mine.contract_state_root != their.contract_state_root, "contracts");
        differs(mine.token_registry_root != their.token_registry_root, "tokens");
        differs(mine.mining_state_root != their.mining_state_root, "mining");
        differs(mine.validator_set_hash != their.validator_set_hash, "validators");
        differs(mine.next_validator_set_hash != their.next_validator_set_hash, "next validators");
        differs(mine.proof_history != their.proof_history, "storage proof history");
        eWarning("[Shadow] The proposal at height {} commits another state here: {}",
                 proposal.header.height,
                 fields.empty() ? "the commitment hash only" : fields);
        return std::unexpected(ConsensusError::InvalidRoot);
    }

    std::optional<std::uint64_t> pipelined_sync_height(const ShadowSyncResponse& response,
                                                       std::uint64_t             finalized_height) {
        if (response.proofs.size() != MaximumShadowSyncProofs
            || response.proofs.front().finalized_proposal.header.height != finalized_height + 1)
            return std::nullopt;
        const auto& last = response.proofs.back().finalized_proposal.header;
        if (last.height != finalized_height + MaximumShadowSyncProofs || last.height == last.last_height)
            return std::nullopt;
        return last.height;
    }

    // Half the timeout ended before the window of a proposer closed, and the votes of a view split; a fifth is left
    // for the vote and the certificate
    std::uint64_t lower_rank_wait_ms(std::uint64_t view_timeout_ms) {
        return view_timeout_ms - view_timeout_ms / 5;
    }

    bool lower_rank(std::string_view rank, std::string_view other) {
        return !rank.empty() && (other.empty() || rank < other);
    }

    bool vote_ends_window(std::string_view vote_header,
                          std::string_view candidate_header,
                          std::string_view candidate_rank,
                          std::string_view lowest_seen_rank) {
        return !candidate_header.empty() && vote_header == candidate_header
               && !lower_rank(lowest_seen_rank, candidate_rank);
    }

    // Two heights of a new epoch take some 5 s: an early proof is in its window by then, a late one is refused
    bool mining_request_waits(std::map<std::string, std::chrono::steady_clock::time_point>& first_refusals,
                              const std::string&                                            request,
                              ConsensusError                                                error,
                              std::chrono::steady_clock::time_point                         now) {
        constexpr auto MiningRequestWait = std::chrono::seconds(8);
        if (error != ConsensusError::InvalidHeight) {
            return false;
        }
        if (first_refusals.size() > 1024) {
            first_refusals.clear();
        }
        const auto first = first_refusals.try_emplace(request, now).first->second;
        return now - first < MiningRequestWait;
    }

    void ConsensusService::receive_sync_response(const ShadowSyncResponse& response,
                                                 std::string_view          peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || response.protocol_version != ProtocolVersion
            || response.network_id != consensus_->engine().validators().document().network_id
            || response.epoch != consensus_->engine().validators().document().epoch
            || response.proofs.size() > MaximumShadowSyncProofs
            || response.certified.size() > MaximumStagedAncestors
            || response.batches.size() != response.proofs.size()) {
            return;
        }
        if (missing_batches_after_.has_value()) {
            recover_missing_batches(response, peer_identifier);
            return;
        }

        std::map<std::string, SectionBatchData> batches;
        std::uint64_t                           total_bytes = 0;
        for (const auto& batch : response.batches) {
            if (batch.manifest.payload_bytes > consensus_->configuration().maximum_batch_bytes
                || batch.manifest.payload_bytes > MaximumShadowSyncBytes
                || total_bytes > MaximumShadowSyncBytes - batch.manifest.payload_bytes) {
                return;
            }
            total_bytes += batch.manifest.payload_bytes;
            batches.insert_or_assign(batch.header_hash, batch);
        }

        const auto initial_height  = consensus_->engine().safety_state().finalized_height;
        auto       expected_height = initial_height + 1;
        // Only while the page is applied: the blocks that come after it one by one are live
        struct FullPage {
            bool& flag;
            ~FullPage() {
                flag = false;
            }
        } const full_page { full_sync_page_ };
        full_sync_page_ = response.proofs.size() == MaximumShadowSyncProofs;
        // Applying a page took about a second and the next request waited for it; ask now instead.
        const auto pipelined =
            peer_identifier == last_sync_peer_ ? pipelined_sync_height(response, initial_height) : std::nullopt;
        if (pipelined.has_value())
            request_sync_from(peer_identifier, true, pipelined);
        for (const auto& proof : response.proofs) {
            // A reply answers the height we had when we asked. By the time it is
            // processed we may have moved on, so proofs we no longer need are the
            // normal case, not a malformed answer: skip that prefix and keep the
            // rest instead of discarding a response that carries what we still lack.
            // One certificate can also make later blocks of this reply final, if we
            // have their batches. A final block cannot pass the checks again.
            expected_height = std::max(expected_height, consensus_->engine().safety_state().finalized_height + 1);
            if (proof.finalized_proposal.header.height < expected_height) {
                continue;
            }
            if (proof.finalized_proposal.header.height != expected_height) {
                eWarning("[Shadow] Non-contiguous finality proof from {}", peer_identifier);
                return;
            }
            if (!consensus_->engine().verify_finality_proof(proof)) {
                eWarning("[Shadow] Invalid finality proof from {}", peer_identifier);
                return;
            }
            // The live validator ran these proposals through the same checks as
            // a fresh proposal, which a node that is behind cannot pass: it
            // lacks the sections and the staged ancestors those checks need.
            // The proof already verified the certificates over these headers;
            // store them, and let the batch validation below judge the payload.
            auto observed = consensus_->engine().observe_certified_proposal(proof.finalized_proposal);
            for (const auto& descendant : proof.descendants) {
                if (observed.has_value()) {
                    observed = consensus_->engine().observe_certified_proposal(descendant);
                }
            }
            if (!observed.has_value()) {
                eWarning("[Shadow] Invalid proposal in the finality proof of height {} from {}: {}",
                         proof.finalized_proposal.header.height,
                         peer_identifier,
                         std::to_underlying(observed.error()));
                return;
            }

            const auto finalized_hash = hash_header(proof.finalized_proposal.header);
            const auto batch          = batches.find(finalized_hash);
            if (batch == batches.end()) {
                eWarning("[Shadow] Finality proof {} has no batch data", finalized_hash);
                return;
            }
            // The line names the check that refused: a validator stuck at one height said only "failed" for a day
            auto                                ancestors = staged_ancestors_for(proof.finalized_proposal);
            std::expected<void, ConsensusError> valid;
            if (ancestors.has_value()) {
                valid = node_.dag()->validate_shadow_batch(proof.finalized_proposal,
                                                           batch->second,
                                                           consensus_->configuration().maximum_batch_bytes,
                                                           std::move(ancestors.value()));
            } else {
                valid = std::unexpected(ancestors.error());
            }
            if (valid.has_value()) {
                valid = admit_batch_intents(proof.finalized_proposal, batch->second);
            }
            if (valid.has_value()) {
                valid = consensus_->engine().stage_batch(batch->second);
            }
            if (!valid.has_value()) {
                eWarning("[Shadow] Finality proof batch {} of height {} failed validation: {}",
                         finalized_hash,
                         proof.finalized_proposal.header.height,
                         std::to_underlying(valid.error()));
                return;
            }

            // An earlier certificate can make this block final, and it can also decide later blocks whose
            // batches come with the next proofs. The last block of an epoch starts a new engine, which
            // does not accept the other certificates.
            const auto is_final = [&] {
                return consensus_->engine().safety_state().finalized_height >= expected_height;
            };
            for (const auto& descendant : proof.descendants) {
                if (!is_final() && !apply_certificate(descendant.parent_certificate)) {
                    return;
                }
            }
            if (!is_final() && (!apply_certificate(proof.decision_certificate) || !is_final())) {
                return;
            }
            ++expected_height;
            if (response.epoch != consensus_->engine().validators().document().epoch) {
                break;
            }
        }
        const auto reconciled = reconcile_finalized_checkpoint();
        if (!reconciled.has_value()) {
            eCritical("[Shadow] Synchronized finality could not be applied: {}",
                      std::to_underlying(reconciled.error()));
            pause_voting("synchronized finality could not be applied");
            return;
        }
        learn_certified_blocks(response, peer_identifier);
        // The parents of kept batches can come in a reply too.
        for (const auto& batch : response.batches)
            retry_orphan_children(batch.header_hash);
        reset_timeout();
        const auto finalized_height = consensus_->engine().safety_state().finalized_height;
        if (finalized_height > initial_height + 1) {
            synced_page_ = std::chrono::steady_clock::now();
        }
        const bool changed_epoch = response.epoch != consensus_->engine().validators().document().epoch;
        // A peer that served the closing proof may also have the next epoch. Any outstanding prefetch
        // belongs to the old epoch, and applying the proof may have selected a different peer.
        if (finalized_height > initial_height
            && (changed_epoch || (peer_identifier == last_sync_peer_ && pipelined != finalized_height))) {
            request_sync_from(peer_identifier, true, finalized_height);
        } else if (response.proofs.empty() && !response.certified_tip.has_value()
                   && peer_identifier == last_sync_peer_) {
            // Neither a proof nor a tip: the peer has later heights but could not serve the next one. A phone
            // waited a minute for the stall retry at every such hole, so the next peer is asked now, once per peer
            if (finalized_height != empty_sync_height_) {
                empty_sync_height_  = finalized_height;
                empty_sync_answers_ = 0;
            }
            if (++empty_sync_answers_ <= MaximumEmptySyncAnswers) {
                last_sync_request_ = { };
                request_sync_from({ });
            }
        }
    }

    void ConsensusService::learn_certified_blocks(const ShadowSyncResponse& response,
                                                  std::string_view          peer_identifier) {
        auto& engine = consensus_->engine();
        if (!response.certified_tip.has_value() || response.certified.empty()
            || response.epoch != engine.validators().document().epoch
            || response.certified.front().header.height > engine.safety_state().finalized_height + 1) {
            return;
        }
        for (std::size_t index = 0; index < response.certified.size(); ++index) {
            const auto& proposal    = response.certified[index];
            const auto& certificate = index + 1 < response.certified.size()
                                          ? response.certified[index + 1].parent_certificate
                                          : response.certified_tip.value();
            // The quorum checked the content of this block, so a node that is behind can store it. Its
            // batch comes separately, and this node checks it before its own votes.
            if (certificate.header_hash != hash_header(proposal.header) || !engine.verify_certificate(certificate)
                || !engine.observe_certified_proposal(proposal).has_value()) {
                eWarning("[Shadow] Invalid certified block at height {} from {}",
                         proposal.header.height,
                         peer_identifier);
                return;
            }
            learn_certificate(certificate, peer_identifier);
            if (response.epoch != consensus_->engine().validators().document().epoch) {
                return;
            }
        }
        // The batches of this tail are asked for now: a node back from a restart otherwise waited for the next
        // block to miss them, and that block was applied 40 seconds late
        for (const auto& proposal : response.certified) {
            const auto header_hash = hash_header(proposal.header);
            if (proposal.header.height > engine.safety_state().finalized_height
                && !engine.batch_for(header_hash).has_value())
                request_ancestor_batch(header_hash, peer_identifier);
        }
    }

    void ConsensusService::receive_bootstrap_request(const ShadowBootstrapRequest& request,
                                                     const Responder&              responder,
                                                     std::string_view              peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!may_ask(peer_identifier, 4) || !consensus_ || request.protocol_version != ProtocolVersion
            || request.network_id != consensus_->engine().validators().document().network_id
            || request.start_document_hash != hash_start_document(consensus_->start())
            || request.maximum_entries == 0 || request.maximum_entries > MaximumBootstrapEntries) {
            return;
        }
        // The first epoch comes from the start document, which the client has already.
        auto starts =
            consensus_->epoch_starts_after(request.after_epoch, request.maximum_entries + std::size_t { 2 });
        std::erase_if(starts, [](const EpochStartV1& start) {
            return !start.previous_end.has_value();
        });
        const bool more = starts.size() > request.maximum_entries;
        if (more) {
            starts.erase(starts.begin() + request.maximum_entries, starts.end());
        }
        BootstrapHistoryPageV1 page {
            .network_id          = request.network_id,
            .start_document_hash = request.start_document_hash,
            .after_epoch         = request.after_epoch,
        };
        page.entries = std::move(starts);
        if (more) {
            page.next_after_epoch = page.entries.back().validators.epoch;
        }

        const auto  finalized_height = consensus_->engine().safety_state().finalized_height;
        std::string latest_header_hash;
        if (finalized_height != 0) {
            const auto proof = consensus_->engine().finality_proofs_after(finalized_height - 1, 1);
            if (proof.has_value() && proof.value().size() == 1) {
                latest_header_hash = hash_header(proof.value().front().finalized_proposal.header);
            }
        }
        ShadowBootstrapResponse response {
            .network_id                   = request.network_id,
            .page                         = std::move(page),
            .latest_epoch                 = consensus_->engine().validators().document().epoch,
            .latest_finalized_height      = finalized_height,
            .latest_finalized_header_hash = std::move(latest_header_hash),
        };
        while (!response.page.entries.empty() && MessagePack::serialize(response).size() > MaximumBootstrapBytes) {
            if (response.page.entries.size() == 1) {
                eWarning("[Shadow] Epoch {} exceeds the bootstrap response limit",
                         response.page.entries.front().validators.epoch);
                return;
            }
            response.page.entries.pop_back();
            response.page.next_after_epoch = response.page.entries.back().validators.epoch;
        }
        if (MessagePack::serialize(response).size() > MaximumBootstrapBytes) {
            return;
        }
        responder.send_response(response,
                                MessageType::ConsensusBootstrapResponse,
                                SendMode::Focused,
                                MessageStatus::Response);
    }

    void ConsensusService::receive_intent(const IntentEnvelope& envelope, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (node_.dag()->mode() == DagMode::Light)
            return;
        const auto hash = hash_intent(envelope.intent);
        const bool held = intent_pool_.find(hash) != nullptr;
        intent_fetches_.erase(hash);
        const auto accepted = accept_intent(envelope, false);
        if (accepted.has_value() || accepted.error() == ConsensusError::DuplicateIntent) {
            // The relay forwards what came through it
            if (accepted.has_value() && !held && !relay_context_.has_value()) {
                share_intent(envelope, peer_identifier);
            }
            return;
        }
        // A late copy of a request final or expired here, or one this node cannot check while it catches up: a
        // phone behind took and sent again requests of the last minutes, and each validator warned of each of
        // them. A number too far ahead is the same: a node that just started misses the last blocks
        if (accepted.error() == ConsensusError::DataUnavailable || accepted.error() == ConsensusError::NotReady
            || accepted.error() == ConsensusError::IntentExpired
            || accepted.error() == ConsensusError::InvalidNonce) {
            eLog("[Shadow] Intent {} is not taken here, error {}", hash, std::to_underlying(accepted.error()));
            return;
        }
        if (!refused_admissions_.contains(hash)) {
            if (catching_up()) {
                eLog("[Shadow] Intent {} was rejected with error {}", hash, std::to_underlying(accepted.error()));
            } else {
                eWarning(
                    "[Shadow] Intent {} was rejected with error {}", hash, std::to_underlying(accepted.error()));
            }
            return;
        }
        // A spammer sends a thousand of them a second: a line for each filled the log
        ++refused_admission_count_;
        const auto now = std::chrono::steady_clock::now();
        if (now - refused_admission_logged_ >= RefusedAdmissionTime) {
            eInfo("[Shadow] The pool refused {} requests beyond the balance or the mining state, the last {} with "
                  "error {}",
                  refused_admission_count_,
                  hash,
                  std::to_underlying(accepted.error()));
            refused_admission_count_  = 0;
            refused_admission_logged_ = now;
        }
    }

    std::expected<std::string, ConsensusError> ConsensusService::submit_intent(const IntentEnvelope& envelope) {
        std::lock_guard lock(mutex_);
        return accept_intent(envelope, true);
    }

    std::expected<std::string, ConsensusError> ConsensusService::submit_local_intent(
        TransactionIntentV2      intent,
        std::string              metadata,
        const Actor<KeyPrivate>& sender) {
        const auto submitted = submit_local_intent_envelope(std::move(intent), std::move(metadata), sender);
        return submitted.has_value()
                   ? std::expected<std::string, ConsensusError>(hash_intent(submitted.value().intent))
                   : std::unexpected(submitted.error());
    }

    std::expected<IntentEnvelope, ConsensusError> ConsensusService::submit_local_intent_envelope(
        TransactionIntentV2      intent,
        std::string              metadata,
        const Actor<KeyPrivate>& sender) {
        std::lock_guard lock(mutex_);
        // A light request expires relative to the trusted height, and a snapshot restored from disk can be
        // hours old. Sign only after a recent snapshot from a peer.
        if (!consensus_
            && (!light_snapshot_.has_value() || !light_snapshot_received_.has_value()
                || std::chrono::steady_clock::now() - light_snapshot_received_.value() > LightIntentSnapshotAge)) {
            // An idle client refreshes every half an hour, so a transfer after ten quiet minutes found the
            // snapshot old and failed; it is asked for now, and the caller tries again
            node_.refresh_light_state();
            return std::unexpected(ConsensusError::NotReady);
        }
        const auto nonce = next_local_nonce(sender.id());
        if (!nonce.has_value())
            return std::unexpected(nonce.error());
        if (intent.expires_after_height == 0) {
            const auto height = intent_height();
            if (height > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                             - LocalIntentLifetimeHeights)
                return std::unexpected(ConsensusError::InvalidHeight);
            intent.valid_after_height   = 0;
            intent.expires_after_height = height + LocalIntentLifetimeHeights;
        }
        intent.account_nonce     = nonce.value();
        const auto signed_intent = make_intent(std::move(intent), metadata, sender);
        if (!signed_intent.has_value())
            return std::unexpected(signed_intent.error());
        IntentEnvelope envelope { signed_intent.value(), std::move(metadata) };
        const auto     accepted = accept_intent(envelope, true, IntentStore::LocalIntent {});
        if (!accepted.has_value())
            return std::unexpected(accepted.error());
        local_senders_.insert(sender.id());
        local_intent_sent_ = std::chrono::steady_clock::now();
        return envelope;
    }

    void ConsensusService::replace_displaced_intents(const LocalSigner& signer) {
        std::vector<IntentStore::DisplacedIntent> displaced;
        {
            std::lock_guard lock(mutex_);
            if (!intent_store_)
                return;
            auto found = intent_store_->displaced();
            if (!found.has_value() || found.value().empty())
                return;
            displaced = std::move(found.value());
        }
        // The profile has its own lock: the key is taken outside this one
        for (const auto& request : displaced) {
            const auto key = signer(request.envelope.intent.sender);
            std::lock_guard lock(mutex_);
            replace_displaced(request, key);
        }
    }

    void ConsensusService::replace_displaced(const IntentStore::DisplacedIntent&       displaced,
                                             const std::optional<Actor<KeyPrivate>>& signer) {
        const auto& lost = displaced.envelope;
        const auto  hash = hash_intent(lost.intent);
        const auto  drop = [&](ConsensusError error) {
            const auto stored = error == ConsensusError::IntentExpired ? intent_store_->expire({ hash })
                                                                       : intent_store_->reject({ hash }, error);
            eInfo("[Shadow] Transfer {} lost its nonce {} to another request of the sender and ends with error {}",
                  hash,
                  lost.intent.account_nonce,
                  std::to_underlying(error));
            if (!stored.has_value())
                eWarning("[Shadow] Cannot store the end of transfer {}: {}", hash, std::to_underlying(stored.error()));
        };
        if (displaced.generation >= MaximumIntentReplacements)
            return drop(ConsensusError::InvalidNonce);
        if (lost.intent.expires_after_height < intent_height())
            return drop(ConsensusError::IntentExpired);
        if (!signer.has_value())
            return;
        const auto nonce = next_local_nonce(lost.intent.sender);
        if (!nonce.has_value())
            return;
        auto intent             = lost.intent;
        intent.protocol_version = ProtocolVersion;
        intent.account_nonce    = nonce.value();
        intent.signature.clear();
        const auto signed_intent = make_intent(std::move(intent), lost.metadata, signer.value());
        if (!signed_intent.has_value())
            return drop(signed_intent.error());
        const IntentEnvelope replacement { signed_intent.value(), lost.metadata };
        const auto accepted = accept_intent(replacement, true, IntentStore::LocalIntent { .replaces = hash });
        if (!accepted.has_value()) {
            // A busy pool or state that is not ready yet waits for the next tick
            if (accepted.error() == ConsensusError::NotReady || accepted.error() == ConsensusError::DataUnavailable
                || accepted.error() == ConsensusError::PoolFull
                || accepted.error() == ConsensusError::StorageUnavailable)
                return;
            return drop(accepted.error());
        }
        local_senders_.insert(lost.intent.sender);
        local_intent_sent_ = std::chrono::steady_clock::now();
        eInfo("[Shadow] Transfer {} lost its nonce {} to another request of the sender, signed again as {} with "
              "nonce {}",
              hash,
              lost.intent.account_nonce,
              accepted.value(),
              nonce.value());
    }

    bool ConsensusService::behind_network() const {
        std::lock_guard lock(mutex_);
        if (!consensus_) {
            return false;
        }
        constexpr std::uint64_t BehindMs = 30'000;
        // Blocks that are numbered and not dated tell nothing about the clock
        constexpr std::uint64_t MillisecondTime = 1'000'000'000'000ULL;
        const auto final = consensus_->engine().proposal_for(consensus_->engine().safety_state().finalized_hash);
        return final.has_value() && final->header.logical_time > MillisecondTime
               && final->header.logical_time + BehindMs < Utils::current_date_ms();
    }

    void ConsensusService::resend_local_intents() {
        std::vector<IntentEnvelope> pending;
        {
            std::lock_guard lock(mutex_);
            // A Light node sends its pending intents to each new peer (see peer_connected).
            if (!consensus_ || node_.dag()->mode() == DagMode::Light || local_senders_.empty())
                return;
            // A phone back from a stop sent the requests of its account that the network took meanwhile: its
            // committed nonces were still those of the stop, and every validator refused them as InvalidNonce
            if (behind_network()) {
                return;
            }
            for (auto& envelope : intent_pool_.ready(committed_nonces_, intent_height(), 64, 4 * 1024 * 1024)) {
                if (local_senders_.contains(envelope.intent.sender))
                    pending.push_back(std::move(envelope));
            }
        }
        // Receivers ignore an intent that they already hold (DuplicateIntent).
        for (const auto& envelope : pending) {
            share_intent(envelope);
        }
    }

    BigNumberFloat ConsensusService::pending_transfer_total(const ActorId&   sender,
                                                            const ActorId&   token,
                                                            std::string_view except_signature) const {
        const auto     committed = committed_nonces_.find(sender);
        BigNumberFloat total(0);
        for (const auto* envelope :
             intent_pool_.pending_after(sender, committed == committed_nonces_.end() ? 0 : committed->second)) {
            const auto& intent = envelope->intent;
            if (intent.operation != IntentOperation::Transfer || intent.token != token
                || intent.signature == except_signature)
                continue;
            const auto amount = BigNumberFloat::create(intent.amount);
            if (amount.has_value())
                total += amount.value();
        }
        return total;
    }

    // A refusal goes in the chain and costs it, so the pool takes only a request that the state lets through:
    // a request from an empty account came for free
    std::expected<void, ConsensusError> ConsensusService::admit_request(const IntentEnvelope& envelope) const {
        const auto& intent = envelope.intent;
        // No block can hold these: each of them cost every leader a proposal, and its sender nothing
        if (intent.operation == IntentOperation::Transfer) {
            const auto amount = BigNumberFloat::create(intent.amount);
            if (!amount.has_value() || amount.value().to_string() != intent.amount
                || intent.sender == intent.receiver) {
                return std::unexpected(ConsensusError::InvalidIntent);
            }
        }
        if (intent.operation == IntentOperation::Transfer && node_.dag()->state_projection_ready()) {
            const auto amount = BigNumberFloat::create(intent.amount);
            if (!amount.has_value())
                return std::unexpected(ConsensusError::InvalidIntent);
            const TokenId   token(intent.token);
            const std::pair sender_key { intent.sender, token };
            const std::pair frozen_key { intent.sender, frozen_mint_token() };
            auto            balances  = node_.dag()->calculate_actors_balance({ intent.sender });
            auto            available = balances[sender_key];
            if (token == TokenId(ChainConst::ROCC_TOKEN_ID))
                available -= balances[frozen_key];
            // Every transfer of the sender on its way counts, whatever its nonce: the pool never holds more than
            // the balance
            if (available - pending_transfer_total(intent.sender, intent.token, intent.signature) < amount.value())
                return std::unexpected(ConsensusError::InsufficientFunds);
            return {};
        }
        if (!consensus_ || !is_mining_state_operation(intent.operation))
            return {};
        const auto& highest = consensus_->engine().safety_state().highest_certificate;
        if (!highest.has_value())
            return {};
        // Without the state the leader decides
        const auto parent = mining_state_for(highest.value());
        if (!parent.has_value())
            return {};
        std::uint64_t parent_time = 0;
        if (highest.value().phase != Phase::Genesis) {
            const auto certified = consensus_->engine().proposal_for(highest.value().header_hash);
            if (!certified.has_value())
                return {};
            parent_time = certified.value().header.logical_time;
        }
        parent_time = batch_collection_time(parent_time);
        // The leader applies a request on the state of the next section: a proof sent as its window opened was
        // refused, and every miner made each proof twice
        auto       state    = *parent.value();
        const auto verifier = mining_verifier();
        if (!verifier.has_value() || state.section == UINT64_MAX
            || !advance_mining_state(
                    state,
                    state.section + 1,
                    parent_time,
                    consensus_->mining_policy(),
                    [&](auto target) {
                        return branch_finality(highest.value(), target);
                    },
                    *verifier.value())
                    .has_value()) {
            return {};
        }
        // The earlier requests of the sender go first: a proof follows its registration, the units their stake
        const auto committed = committed_nonces_.find(intent.sender);
        auto       earlier =
            intent_pool_.pending_after(intent.sender, committed == committed_nonces_.end() ? 0 : committed->second);
        std::erase_if(earlier, [&](const IntentEnvelope* other) {
            return other->intent.account_nonce >= intent.account_nonce
                   || !is_mining_state_operation(other->intent.operation);
        });
        std::ranges::sort(earlier, {}, [](const IntentEnvelope* other) { return other->intent.account_nonce; });
        for (const auto* other : earlier) {
            auto scratch = state;
            if (apply_mining_state_request(scratch, consensus_->mining_policy(), *other, parent_time).has_value())
                state = std::move(scratch);
        }
        return apply_mining_state_request(state, consensus_->mining_policy(), envelope, parent_time);
    }

    std::vector<IntentEnvelope> ConsensusService::ready_intents(std::size_t maximum_count,
                                                                std::size_t maximum_bytes) const {
        std::lock_guard lock(mutex_);
        return consensus_ ? intent_pool_.ready(committed_nonces_, intent_height(), maximum_count, maximum_bytes)
                          : std::vector<IntentEnvelope> {};
    }

    std::expected<std::optional<IntentReceipt>, ConsensusError> ConsensusService::intent_receipt(
        std::string_view requested_hash) {
        std::lock_guard lock(mutex_);
        if (!intent_store_)
            return std::unexpected(ConsensusError::NotReady);
        // A transfer signed again after another device took its nonce answers with its replacement
        const auto resolved = intent_store_->resolve(requested_hash);
        if (!resolved.has_value())
            return std::unexpected(resolved.error());
        const std::string_view intent_hash = resolved.value();
        if (node_.dag()->mode() == DagMode::Light) {
            const auto proof = intent_store_->receipt_proof(intent_hash);
            if (!proof.has_value())
                return std::unexpected(proof.error());
            if (proof.value().has_value()) {
                const auto& inclusion = proof.value().value();
                const bool  refused   = inclusion.transaction_hash == rejected_intent_leaf(intent_hash);
                if (!light_verifier_.has_value() || (inclusion.transaction_hash != intent_hash && !refused)
                    || inclusion.height > light_verifier_.value().trusted_height()
                    || !light_verifier_.value().verify_transaction_proof(inclusion))
                    return std::unexpected(ConsensusError::InvalidProof);
                // The store keeps the reason of a refusal: the operation of the request decides it
                if (refused) {
                    const auto stored = intent_store_->receipt(intent_hash);
                    if (stored.has_value() && stored.value().has_value()
                        && stored.value().value().status == IntentStatus::Rejected)
                        return stored;
                }
                return std::optional<IntentReceipt> { IntentReceipt {
                    .intent_hash      = std::string(intent_hash),
                    .status           = refused ? IntentStatus::Rejected : IntentStatus::Finalized,
                    .consensus_height = inclusion.height,
                    .error            = refused ? ConsensusError::InsufficientFunds : ConsensusError::NotReady,
                } };
            }
            // Only a proof gives a light client a final answer
            const auto receipt = intent_store_->receipt(intent_hash);
            if (receipt.has_value() && receipt.value().has_value()
                && (receipt.value().value().status == IntentStatus::Finalized
                    || (receipt.value().value().status == IntentStatus::Rejected
                        && receipt.value().value().consensus_height != 0)))
                return std::unexpected(ConsensusError::InvalidProof);
            return receipt;
        }
        return intent_store_->receipt(intent_hash);
    }

    std::expected<void, ConsensusError> ConsensusService::finalize_intents(
        const std::vector<std::pair<IntentEnvelope, IntentReceipt>>& finalized,
        std::optional<AppliedCheckpoint>                             checkpoint) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !intent_store_) {
            return std::unexpected(ConsensusError::NotReady);
        }
        auto ordered = finalized;
        std::ranges::sort(ordered, [](const auto& left, const auto& right) {
            return std::tie(left.first.intent.sender, left.first.intent.account_nonce)
                   < std::tie(right.first.intent.sender, right.first.intent.account_nonce);
        });
        auto next_nonces = committed_nonces_;
        for (const auto& [envelope, receipt] : ordered) {
            const auto hash          = hash_intent(envelope.intent);
            const auto current_nonce = next_nonces[envelope.intent.sender];
            if ((receipt.status != IntentStatus::Finalized && receipt.status != IntentStatus::Rejected)
                || receipt.intent_hash != hash || envelope.intent.account_nonce > current_nonce + 1) {
                return std::unexpected(ConsensusError::InvalidNonce);
            }
            if (envelope.intent.account_nonce == current_nonce + 1) {
                next_nonces[envelope.intent.sender] = envelope.intent.account_nonce;
            }
        }
        const auto committed =
            intent_store_->commit_finalized(ordered,
                                            checkpoint,
                                            consensus_ && consensus_->engine().identity().has_value());
        if (!committed.has_value()) {
            return std::unexpected(committed.error());
        }
        committed_nonces_ = std::move(next_nonces);
        nonce_frontier_.reset();
        if (checkpoint.has_value()) {
            applied_checkpoint_ = std::move(checkpoint);
        }
        intent_pool_.discard_committed(committed_nonces_);
        bool local = false;
        for (const auto& [envelope, _] : ordered) {
            refused_requests_.erase(hash_intent(envelope.intent));
            local = local || local_senders_.contains(envelope.intent.sender);
        }
        // Another device of the account may have taken the nonce of a local transfer; the tick covers a restart
        if (local)
            node_.replace_displaced_intents();
        return {};
    }

    std::expected<std::string, ConsensusError> ConsensusService::accept_intent(
        const IntentEnvelope&                   envelope,
        bool                                    broadcast,
        std::optional<IntentStore::LocalIntent> local) {
        const bool light = node_.dag()->mode() == DagMode::Light && light_snapshot_.has_value();
        if ((!consensus_ && !light) || !intent_store_)
            return std::unexpected(ConsensusError::NotReady);
        const auto network =
            consensus_ ? consensus_->engine().validators().document().network_id : node_.network_id();
        if (envelope.intent.network_id != network)
            return std::unexpected(ConsensusError::InvalidNetwork);
        const auto hash = hash_intent(envelope.intent);
        // A sender sends its requests again on every tick: a refused one costs no signature check for a minute
        if (const auto refused = refused_admissions_.find(hash); refused != refused_admissions_.end()) {
            if (std::chrono::steady_clock::now() - refused->second.second < RefusedAdmissionTime)
                return std::unexpected(refused->second.first);
            refused_admissions_.erase(refused);
        }
        const auto restored = restore_pending_intents();
        if (!restored.has_value())
            return std::unexpected(restored.error());
        const auto actor = node_.actor_index()->read_actor(envelope.intent.sender, ActorGetType::NoRequest);
        if (!actor.has_value()) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
        const auto accepted = intent_pool_.submit(envelope,
                                                  Utils::to_base64(actor.value().key().public_key()),
                                                  committed_nonces_[envelope.intent.sender],
                                                  intent_height());
        if (!accepted.has_value()) {
            return accepted.error() == ConsensusError::DuplicateIntent
                       ? std::expected<std::string, ConsensusError>(hash)
                       : std::unexpected(accepted.error());
        }
        // After the signature: a forged request costs no balance or state lookup
        const auto admitted = admit_request(envelope);
        if (!admitted.has_value()) {
            intent_pool_.erase({ hash });
            if (refused_admissions_.size() >= MaximumRefusedAdmissions)
                refused_admissions_.clear();
            refused_admissions_.insert_or_assign(hash,
                                                 std::pair { admitted.error(), std::chrono::steady_clock::now() });
            return std::unexpected(admitted.error());
        }
        const auto stored = intent_store_->put(envelope, std::move(local));
        if (!stored.has_value()) {
            intent_pool_.erase({ hash });
            return std::unexpected(stored.error());
        }
        if (broadcast) {
            share_intent(envelope);
        }
        if (!light) {
            if (intent_batch_task_)
                intent_batch_task_->schedule_earlier(std::chrono::milliseconds(25));
            else
                queue_next_checkpoint();
        }
        return hash;
    }

    std::uint64_t ConsensusService::intent_height() const noexcept {
        if (!consensus_) {
            const auto height = light_verifier_.has_value() ? light_verifier_.value().trusted_height() : 0;
            return height == std::numeric_limits<std::uint64_t>::max() ? height : height + 1;
        }
        const auto& certificate = consensus_->engine().safety_state().highest_certificate;
        return certificate.has_value() ? certificate.value().height + 1 : 1;
    }

    bool ConsensusService::apply_certificate(const QuorumCertificate& certificate, bool announce) {
        const auto view     = consensus_->engine().safety_state().current_view;
        const auto accepted = consensus_->receive_certificate(certificate);
        if (!accepted.has_value()) {
            if (accepted.error() == ConsensusError::ConflictingFinality) {
                eCritical(
                    "[Shadow] Certificate {} at height {} makes a chain final without our final block at "
                    "height {}; voting halted",
                    hash_certificate(certificate),
                    certificate.height,
                    consensus_->engine().safety_state().finalized_height);
                halt_voting();
                return false;
            }
            eWarning("[Consensus] Certificate {} at height {} was rejected with error {}",
                     hash_certificate(certificate),
                     certificate.height,
                     std::to_underlying(accepted.error()));
            return false;
        }
        latest_certificate_ = certificate;
        // Checked here, two views before its height can be final; one never asked for is asked now
        if (!check_deferred_batch(certificate.header_hash) && defers_candidates()
            && !consensus_->engine().identity().has_value()
            && !consensus_->engine().has_batch(certificate.header_hash)
            && pending_proposals_.contains(certificate.header_hash)) {
            request_ancestor_batch(certificate.header_hash, {});
        }
        // Mining callbacks can reuse expired nonces; peers must receive their new height first.
        if (announce)
            send_to_validators(certificate, MessageType::ConsensusCertificate);
        if (latest_proposal_.has_value()
            && certificate.header_hash == hash_header(latest_proposal_.value().header)) {
            pending_batches_.erase(latest_proposal_.value().batch.last_section);
            pending_checkpoints_.erase(latest_proposal_.value().batch.last_section);
        }
        // A certificate that does not change the view must not restart its timer. On the stand, copies
        // of one certificate restarted a 16-second timer every few seconds, and it never fired.
        if (consensus_->engine().safety_state().current_view != view) {
            if (voting_enabled_ && consensus_->engine().safety_state().last_voted_view < view) {
                note_missed_vote(view);
            }
            view_opened_ = std::chrono::steady_clock::now();
            reset_timeout();
        }
        for (const auto& checkpoint : accepted.value().finalized) {
            if (!apply_finalized_checkpoint(checkpoint)) {
                return false;
            }
        }
        catch_up_deferred_finalization();
        if (accepted.value().deferred) {
            const auto& engine = consensus_->engine();
            const auto  reason = certificate.epoch == engine.validators().document().epoch
                                         && certificate.height > engine.safety_state().finalized_height
                                     ? SyncReason::CertifiedGap
                                     : SyncReason::Recovery;
            request_sync_from({}, false, std::nullopt, reason);
        }
        const auto finalized_height = consensus_->engine().safety_state().finalized_height;
        const auto applied_height =
            consensus_->configuration().mode == ShadowMode::Finality
                ? (applied_checkpoint_.has_value() ? applied_checkpoint_.value().height : 0)
                : finalized_height;
        std::erase_if(pending_proposals_,
                      [height = std::min(finalized_height, applied_height)](const auto& entry) {
                          return entry.second.header.height <= height;
                      });
        queue_next_checkpoint();
        return true;
    }

    bool ConsensusService::apply_finalized_checkpoint(const FinalizedCheckpoint& checkpoint) {
        if (consensus_->configuration().mode == ShadowMode::Finality) {
            const auto reconciled = reconcile_finalized_checkpoint();
            if (!reconciled.has_value()) {
                eCritical("[Shadow] Finalized checkpoint {} could not be applied: {}",
                          checkpoint.header_hash,
                          std::to_underlying(reconciled.error()));
                pause_voting("a finalized checkpoint could not be applied");
                return false;
            }
            return true;
        }
        finalized_event_.publish(checkpoint);
        eInfo("[Shadow] Finalized height {} at Dag section {}", checkpoint.height, checkpoint.dag_section);
        return true;
    }

    void ConsensusService::catch_up_deferred_finalization() {
        if (!consensus_) {
            return;
        }
        for (const auto& checkpoint : consensus_->engine().resume_deferred_finalization()) {
            eInfo("[Shadow] Deferred checkpoint at height {} is finalizable now", checkpoint.height);
            if (!apply_finalized_checkpoint(checkpoint)) {
                return;
            }
        }
    }

    std::expected<void, ConsensusError> ConsensusService::apply_finality_proof(const FinalityProof& proof) {
        const auto& proposal   = proof.finalized_proposal;
        const auto  checkpoint = AppliedCheckpoint {
             .height      = proposal.header.height,
             .header_hash = hash_header(proposal.header),
        };
        const auto activation_height = consensus_->engine().epoch_bootstrap().has_value()
                                           ? consensus_->engine().epoch_bootstrap().value().activation_height
                                           : consensus_->configuration().activation_height;
        const auto first_height      = std::max<std::uint64_t>(1, activation_height);
        if (applied_checkpoint_.has_value()
            && applied_checkpoint_.value().height == std::numeric_limits<std::uint64_t>::max()) {
            return std::unexpected(ConsensusError::InvalidHeight);
        }
        const auto expected_height =
            applied_checkpoint_.has_value() ? applied_checkpoint_.value().height + 1 : first_height;
        if (checkpoint.height != expected_height
            || proposal.header.dag_section < consensus_->configuration().activation_dag_section) {
            return std::unexpected(ConsensusError::InvalidHeight);
        }
        // Any peer may have served the history before Shadow; the first block ties it to the validators
        const auto activation_section = consensus_->configuration().activation_dag_section;
        if (activation_section > ShadowSectionInterval
            && proposal.batch.first_section == activation_section - ShadowSectionInterval + 1) {
            const auto boundary =
                node_.dag()->read_control(SectionId(activation_section - ShadowSectionInterval));
            const auto local =
                boundary.has_value() ? std::optional<std::string>(boundary.value().control) : std::nullopt;
            if (!continues_legacy_history(proposal.batch, activation_section, local)) {
                eCritical("[Shadow] The first block continues root {}, the history before Shadow here ends at {}",
                          proposal.batch.previous_section_root.substr(0, 12),
                          local.value_or("nothing").substr(0, 12));
                return std::unexpected(ConsensusError::InvalidParent);
            }
        }
        auto batch = consensus_->engine().batch_for(checkpoint.header_hash);
        if (!batch.has_value()) {
            auto rebuilt = node_.dag()->build_shadow_batch(SectionId(proposal.batch.first_section),
                                                           SectionId(proposal.batch.last_section),
                                                           checkpoint.header_hash,
                                                           proposal.batch.parent_time);
            if (!rebuilt.has_value()
                || hash_batch_manifest(rebuilt.value().manifest) != proposal.header.batch_root) {
                return std::unexpected(ConsensusError::DataUnavailable);
            }
            batch = std::move(rebuilt.value());
        }
        const auto initialized_mining = initialize_mining_state();
        if (!initialized_mining.has_value())
            return std::unexpected(initialized_mining.error());
        // The certified proposal's state is usually staged already: the node projected
        // it when that certificate became its highest. The signed root is checked below.
        const bool        already_final = finalized_mining_.value().header_hash == checkpoint.header_hash;
        SharedMiningState mining;
        if (!already_final) {
            const auto staged    = staged_mining_.find(checkpoint.header_hash);
            const auto projected = staged != staged_mining_.end()
                                       ? std::expected<SharedMiningState, ConsensusError> { staged->second }
                                       : project_mining_state(batch.value(), proposal.parent_certificate);
            if (!projected.has_value())
                return std::unexpected(projected.error());
            mining = projected.value();
        }
        if ((already_final ? mining_state_root(finalized_mining_.value().state) : mining->root)
            != proposal.state.mining_state_root)
            return std::unexpected(ConsensusError::InvalidRoot);
        const auto installed = node_.dag()->install_shadow_batch(proposal,
                                                                 batch.value(),
                                                                 consensus_->configuration().maximum_batch_bytes,
                                                                 hash_certificate(proof.decision_certificate));
        if (!installed.has_value()) {
            return std::unexpected(installed.error());
        }
        AccountBalances touched;
        const auto      finalized =
            finalized_intents(proposal, batch.value(), balance_journal_.empty() ? nullptr : &touched);
        if (!finalized.has_value()) {
            return std::unexpected(finalized.error());
        }
        if (!already_final) {
            const auto mining_committed = persist_mining_state(proof, mining->state);
            if (!mining_committed.has_value())
                return std::unexpected(mining_committed.error());
        }
        const auto intents_committed = finalize_intents(finalized.value(), checkpoint);
        if (!intents_committed.has_value()) {
            return std::unexpected(intents_committed.error());
        }
        if (!balance_journal_.empty()) {
            std::vector<ActorId> senders;
            for (const auto& [envelope, receipt] : finalized.value()) {
                senders.push_back(envelope.intent.sender);
            }
            balance_journal_.touch(checkpoint.height, touched, senders);
        }
        const auto epoch_started = advance_epoch();
        if (!epoch_started.has_value()) {
            return std::unexpected(epoch_started.error());
        }
        request_epoch_repair();
        // Only a full DAG can rebuild what is pruned here; a light node keeps its batches.
        if (node_.dag()->mode() == DagMode::Full && proposal.header.height > RetainedStoredBatches) {
            const auto pruned =
                consensus_->engine().prune_stored_batches(proposal.header.height - RetainedStoredBatches);
            if (!pruned.has_value())
                eWarning("[Shadow] Cannot prune stored batches below height {}",
                         proposal.header.height - RetainedStoredBatches);
        }
        const auto finalized_checkpoint = FinalizedCheckpoint {
            .height            = proposal.header.height,
            .dag_section       = proposal.header.dag_section,
            .first_dag_section = proposal.batch.first_section,
            .header_hash       = checkpoint.header_hash,
            .section_root      = proposal.header.section_root,
            .transaction_root  = proposal.header.transaction_root,
            .batch_root        = proposal.header.batch_root,
            .certificate_hash  = hash_certificate(proof.decision_certificate),
        };
        finalized_event_.publish(finalized_checkpoint);
        eInfo("[Shadow] Finalized height {} at Dag section {} block time {}",
              finalized_checkpoint.height,
              finalized_checkpoint.dag_section,
              proposal.header.logical_time);
        // Full pages of old blocks say that the node is behind, and the time of a block that the clock agrees
        if (!state_start_live_ && !full_sync_page_) {
            const auto now  = Utils::current_date_ms();
            const auto time = proposal.header.logical_time;
            if ((now > time ? now - time : time - now) < 30'000) {
                state_start_live_ = true;
                ShadowConsensus::mark_live(directory_);
            }
        }
        tidy_past_epochs();
        return {};
    }

    std::expected<void, ConsensusError> ConsensusService::reconcile_finalized_checkpoint() {
        if (!consensus_ || consensus_->configuration().mode != ShadowMode::Finality) {
            return {};
        }
        const auto finalized_height  = consensus_->engine().safety_state().finalized_height;
        const auto activation_height = consensus_->engine().epoch_bootstrap().has_value()
                                           ? consensus_->engine().epoch_bootstrap().value().activation_height
                                           : consensus_->configuration().activation_height;
        if (finalized_height < activation_height || finalized_height == 0) {
            return {};
        }
        if (applied_checkpoint_.has_value() && applied_checkpoint_.value().height > finalized_height) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto first_height = std::max<std::uint64_t>(1, activation_height);
        auto cursor = applied_checkpoint_.has_value() ? applied_checkpoint_.value().height : first_height - 1;
        while (cursor < finalized_height) {
            const auto proofs = consensus_->engine().finality_proofs_after(cursor, MaximumShadowSyncProofs);
            if (!proofs.has_value() || proofs.value().empty()) {
                return std::unexpected(proofs.has_value() ? ConsensusError::StorageFailure : proofs.error());
            }
            for (const auto& proof : proofs.value()) {
                const auto height = proof.finalized_proposal.header.height;
                if (height > finalized_height) {
                    break;
                }
                if (height != cursor + 1) {
                    return std::unexpected(ConsensusError::InvalidHeight);
                }
                const auto applied = apply_finality_proof(proof);
                if (!applied.has_value()) {
                    return std::unexpected(applied.error());
                }
                cursor = height;
            }
        }
        return {};
    }

    void ConsensusService::retry_stalled_sync() {
        std::lock_guard lock(mutex_);
        if (!consensus_) {
            return;
        }
        const auto now    = std::chrono::steady_clock::now();
        const auto height = consensus_->engine().safety_state().finalized_height;
        if (height != stalled_sync_height_) {
            stalled_sync_height_ = height;
            stalled_sync_since_  = now;
            stalled_sync_retries_ = 0;
        }
        look_far_ahead();
        constexpr std::array RetryDelays {
            FirstSyncRetry,
            std::chrono::seconds(8),
            std::chrono::seconds(16),
            std::chrono::seconds(30),
        };
        if (sync_unsent_
            && !node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY).empty()) {
            request_sync_from({}, false, std::nullopt, SyncReason::Routine);
        } else if (now - std::max(stalled_sync_since_, last_sync_request_) >= RetryDelays[stalled_sync_retries_]) {
            request_sync_from({}, false, std::nullopt,
                              stalled_sync_retries_ != 0 ? SyncReason::Routine : SyncReason::Recovery);
            stalled_sync_retries_ = std::min(stalled_sync_retries_ + 1, RetryDelays.size() - 1);
        }
    }

    void ConsensusService::recover_missing_batches(const ShadowSyncResponse& response,
                                                   std::string_view          peer_identifier) {
        const auto after = missing_batches_after_.value();
        // The node's own proofs decide which payloads it takes: the proofs of the peer are not needed
        const auto own = consensus_->engine().finality_proofs_after(after, MaximumShadowSyncProofs);
        if (!own.has_value()) {
            return;
        }
        std::size_t staged = 0;
        for (const auto& proof : own.value()) {
            const auto header_hash = hash_header(proof.finalized_proposal.header);
            if (consensus_->engine().has_batch(header_hash)) {
                continue;
            }
            const auto batch = std::ranges::find_if(response.batches, [&](const SectionBatchData& candidate) {
                return candidate.header_hash == header_hash;
            });
            if (batch == response.batches.end()) {
                continue;
            }
            if (!consensus_->engine().observe_certified_proposal(proof.finalized_proposal).has_value()
                || !consensus_->engine().stage_batch(*batch).has_value()) {
                eWarning("[Shadow] The batch of final height {} from {} does not match its proof",
                         proof.finalized_proposal.header.height,
                         peer_identifier);
                break;
            }
            ++staged;
        }
        const auto reconciled = reconcile_finalized_checkpoint();
        if (reconciled.has_value()) {
            eInfo("[Shadow] Final heights up to {} have their batches again ({} from {})",
                  consensus_->engine().safety_state().finalized_height,
                  staged,
                  peer_identifier);
            missing_batches_after_.reset();
            voting_enabled_ = consensus_->engine().identity().has_value();
            queue_next_checkpoint();
            request_sync_from(peer_identifier, true);
            return;
        }
        if (reconciled.error() != ConsensusError::DataUnavailable) {
            eCritical("[Shadow] Final heights could not be replayed: {}", std::to_underlying(reconciled.error()));
            return;
        }
        if (staged == 0) {
            eWarning("[Shadow] The sync answer of {} carried none of the batches after height {} ({} proofs)",
                     peer_identifier,
                     after,
                     response.proofs.size());
        }
        missing_batches_after_ = applied_checkpoint_.has_value() ? applied_checkpoint_.value().height : after;
        // A peer that had none of them is not asked again at once
        request_sync_from(staged == 0 ? std::string_view {} : peer_identifier,
                          staged != 0,
                          missing_batches_after_);
    }

    bool ConsensusService::apply_timeout_certificate(const TimeoutCertificate& certificate) {
        const auto view     = consensus_->engine().safety_state().current_view;
        const auto accepted = consensus_->receive_timeout_certificate(certificate);
        if (!accepted.has_value()) {
            eWarning("[Shadow] Timeout certificate for view {} was rejected with error {}",
                     certificate.view,
                     std::to_underlying(accepted.error()));
            return false;
        }
        latest_timeout_certificate_ = consensus_->engine().safety_state().highest_timeout_certificate;
        if (consensus_->engine().safety_state().current_view != view) {
            view_opened_ = std::chrono::steady_clock::now();
            eInfo("[Shadow] Timeout certificate opens view {}", consensus_->engine().safety_state().current_view);
            reset_timeout();
        }
        // A new leader must materialize a checkpoint for the engine's current view.
        queue_next_checkpoint();
        return true;
    }

    std::expected<LightClientVerifier, ConsensusError> ConsensusService::load_light_verifier() const {
        std::error_code error;
        if (std::filesystem::exists(directory_ / "light-client.msgpack", error)) {
            auto loaded = LightClientVerifier::load(directory_ / "light-client.msgpack");
            if (loaded.has_value() && !pinned_start_hash().empty()) {
                const auto& snapshot = loaded->snapshot();
                if (!snapshot.start.has_value() || hash_start_document(*snapshot.start) != pinned_start_hash())
                    return std::unexpected(ConsensusError::InvalidNetwork);
            }
            if (loaded.has_value() && !node_.network_id().is_zero()
                && loaded.value().snapshot().active_validators.network_id != node_.network_id())
                return std::unexpected(ConsensusError::InvalidNetwork);
            if (loaded.has_value())
                return loaded;
            // The state only caches the walk from the start document. A phone updated from protocol 8 kept a state
            // this build cannot read and never activated: start again from the document
            eLog("[Shadow] Light client state cannot be loaded ({}); restarting from the start document",
                 std::to_underlying(loaded.error()));
        }
        if (error) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        auto network = node_.network_id();
        if (network.is_zero()) {
            const auto installed = ShadowConsensus::installed_network(directory_);
            if (!installed.has_value()) {
                return std::unexpected(ConsensusError::StorageUnavailable);
            }
            network = installed.value();
        }
        auto start = ShadowConsensus::start_document(directory_, network);
        if (!start.has_value()) {
            return std::unexpected(ConsensusError::InvalidNetwork);
        }
        return LightClientVerifier::bootstrap(std::move(start.value()), LightHistory::Recent);
    }

    void ConsensusService::request_light_history(std::string_view answered) {
        // The limit held back the request after a good page too: a new phone got 64 epochs per balance request,
        // each half a minute, and after a year of epochs it would show no balance for an hour
        const auto now = std::chrono::steady_clock::now();
        if (!light_verifier_.has_value()
            || (answered.empty() && now - last_light_history_request_ < std::chrono::seconds(5))) {
            return;
        }
        const auto trusted = light_verifier_.value().snapshot();
        if (trusted.start.has_value()) {
            last_light_history_request_ = now;
            const ShadowBootstrapRequest request {
                .network_id          = trusted.start.value().network_id,
                .start_document_hash = hash_start_document(trusted.start.value()),
                .after_epoch         = trusted.active_validators.epoch,
                .maximum_entries     = static_cast<std::uint16_t>(MaximumBootstrapEntries),
            };
            if (!answered.empty()) {
                send_to_peer(request,
                             MessageType::ConsensusBootstrapRequest,
                             std::string(answered),
                             MessageStatus::Request);
                return;
            }
            // Each page proves itself, so one peer is enough when the phone has no more
            const auto peers = node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY);
            for (std::size_t index = 0; index < std::min<std::size_t>(3, peers.size()); ++index) {
                send_to_peer(request, MessageType::ConsensusBootstrapRequest, peers[index], MessageStatus::Request);
            }
        }
    }

    bool ConsensusService::accept_light_history(const BootstrapHistoryPageV1& page,
                                                std::string_view              peer_identifier) {
        std::lock_guard lock(mutex_);
        if (node_.dag()->mode() != DagMode::Light || page.network_id != node_.network_id()
            || page.entries.empty()) {
            return false;
        }
        if (!light_verifier_.has_value()) {
            auto loaded = load_light_verifier();
            if (!loaded.has_value()) {
                return false;
            }
            light_verifier_ = std::move(loaded.value());
        }
        auto candidate = light_verifier_.value();
        if (!candidate.apply_history_page(page).has_value()
            || !candidate.save(directory_ / "light-client.msgpack").has_value()) {
            return false;
        }
        light_verifier_ = std::move(candidate);
        if (page.next_after_epoch.has_value()) {
            request_light_history(peer_identifier);
            return false;
        }
        return true;
    }

    void ConsensusService::request_epoch_repair() {
        const auto now = std::chrono::steady_clock::now();
        if (!consensus_ || node_.dag()->mode() == DagMode::Light
            || now - last_epoch_repair_check_ < std::chrono::seconds(5)) {
            return;
        }
        last_epoch_repair_check_ = now;
        if (!consensus_->disputed_next_validators().has_value()) {
            epoch_repair_.reset();
            return;
        }
        const auto epoch = consensus_->engine().validators().document().epoch;
        if (epoch_repair_ != epoch) {
            eWarning("[Shadow] The final blocks of epoch {} name other participants of the next epoch than this "
                     "node took from the last block of epoch {}: asking peers for the start of epoch {}",
                     epoch,
                     epoch - 1,
                     epoch);
        }
        epoch_repair_    = epoch;
        const auto peers = node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY);
        const ShadowBootstrapRequest request {
            .network_id          = consensus_->start().network_id,
            .start_document_hash = hash_start_document(consensus_->start()),
            .after_epoch         = epoch - 1,
            .maximum_entries     = 1,
        };
        // A peer that took the same proposal sends the same start: the next request begins at other peers
        for (std::size_t sent = 0; sent < peers.size() && sent < 4; ++sent) {
            send_to_peer(request,
                         MessageType::ConsensusBootstrapRequest,
                         peers[(epoch_repair_peer_ + sent) % peers.size()],
                         MessageStatus::Request);
        }
        epoch_repair_peer_ += 4;
    }

    void ConsensusService::repair_epoch_start(const BootstrapHistoryPageV1& page) {
        std::lock_guard lock(mutex_);
        if (!epoch_repair_.has_value() || node_.dag()->mode() == DagMode::Light || page.entries.size() != 1
            || page.entries.front().validators.epoch != epoch_repair_.value()) {
            return;
        }
        const auto& start = page.entries.front();
        if (consensus_) {
            const auto replaced = consensus_->replace_current_start(start);
            if (!replaced.has_value()) {
                eLog("[Shadow] A peer sent a start of epoch {} that the final blocks do not confirm: error {}",
                     start.validators.epoch,
                     std::to_underlying(replaced.error()));
                return;
            }
            epoch_repair_.reset();
            eWarning("[Shadow] Epoch {} took its start from a peer: the next participants are the ones the final "
                     "blocks name",
                     start.validators.epoch);
            static_cast<void>(advance_epoch());
            return;
        }
        // The activation stopped at the start of the next epoch: the next attempt loads the history written here
        const auto network = ShadowConsensus::installed_network(directory_);
        if (!network.has_value()) {
            return;
        }
        auto loaded = ShadowConsensus::load(directory_, network.value());
        if (!loaded.has_value()) {
            return;
        }
        const auto replaced = loaded.value()->replace_current_start(start);
        if (!replaced.has_value()) {
            eLog("[Shadow] A peer sent a start of epoch {} that the final blocks do not confirm: error {}",
                 start.validators.epoch,
                 std::to_underlying(replaced.error()));
            return;
        }
        epoch_repair_.reset();
        eWarning("[Shadow] Epoch {} took its start from a peer: the next participants are the ones the final "
                 "blocks name",
                 start.validators.epoch);
    }

    bool ConsensusService::active() const noexcept {
        std::lock_guard lock(mutex_);
        return consensus_ != nullptr;
    }

    bool ConsensusService::voting() const noexcept {
        std::lock_guard lock(mutex_);
        return consensus_ && voting_enabled_ && consensus_->engine().identity().has_value();
    }

    bool ConsensusService::activation_pending() const noexcept {
        std::lock_guard lock(mutex_);
        return !consensus_ && pending_activation_section_.has_value();
    }

    void ConsensusService::note_pending_activation() {
        std::lock_guard lock(mutex_);
        if (consensus_ || pending_activation_section_.has_value()) {
            return;
        }
        const auto network = ShadowConsensus::installed_network(directory_);
        if (!network.has_value())
            return;
        const auto loaded = ShadowConsensus::load(directory_, network.value());
        if (loaded.has_value() && loaded.value()->configuration().mode == ShadowMode::Finality) {
            pending_activation_section_ = loaded.value()->configuration().activation_dag_section;
            node_.dag()->close_legacy_admission();
        }
    }

    std::optional<std::uint64_t> ConsensusService::pending_activation_boundary() const noexcept {
        std::lock_guard lock(mutex_);
        if (consensus_ || !pending_activation_section_.has_value()
            || pending_activation_section_.value() < ShadowSectionInterval) {
            return std::nullopt;
        }
        return pending_activation_section_.value() - ShadowSectionInterval;
    }

    std::optional<std::uint64_t> ConsensusService::activation_section() const noexcept {
        std::lock_guard lock(mutex_);
        if (consensus_ && consensus_->configuration().mode == ShadowMode::Finality) {
            return consensus_->configuration().activation_dag_section;
        }
        return pending_activation_section_;
    }

    bool ConsensusService::controls_section(std::uint64_t section) const {
        std::lock_guard lock(mutex_);
        if (!consensus_) {
            // A pending activation still owns the sections from its activation section on.
            return pending_activation_section_.has_value() && section >= pending_activation_section_.value();
        }
        return consensus_->configuration().mode == ShadowMode::Finality
               && section >= consensus_->configuration().activation_dag_section;
    }

    std::optional<std::uint64_t> ConsensusService::latest_possible_section() const {
        std::lock_guard lock(mutex_);
        if (!consensus_ || consensus_->configuration().mode != ShadowMode::Finality) {
            return std::nullopt;
        }
        // The last block this node proved, and as many after it as fit into the time since then
        constexpr std::uint64_t ShortestBlockMs = 1'000;
        std::uint64_t           section         = consensus_->start().activation_dag_section;
        std::uint64_t           time            = consensus_->start().start_time_ms;
        const auto              height          = consensus_->engine().safety_state().finalized_height;
        if (height != 0) {
            const auto proofs = consensus_->engine().finality_proofs_after(height - 1, 1);
            if (proofs.has_value() && !proofs.value().empty()) {
                const auto& header = proofs.value().front().finalized_proposal.header;
                section            = header.dag_section;
                time               = header.logical_time;
            }
        }
        const auto now = Utils::current_date_ms();
        return section + (now > time ? (now - time) / ShortestBlockMs + 1 : 1) * ShadowSectionInterval;
    }

    bool ConsensusService::requires_intent_v2() const noexcept {
        std::lock_guard lock(mutex_);
        if (node_.dag()->mode() == DagMode::Light)
            return light_snapshot_.has_value();
        if (!consensus_ || consensus_->configuration().mode != ShadowMode::Finality
            || !consensus_->engine().safety_state().highest_certificate.has_value()) {
            return false;
        }
        const auto height = consensus_->engine().safety_state().highest_certificate.value().height;
        return height != std::numeric_limits<std::uint64_t>::max()
               && height + 1 >= consensus_->configuration().activation_height;
    }

    bool ConsensusService::repair_section(std::uint64_t section) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || consensus_->configuration().mode != ShadowMode::Finality
            || section < consensus_->configuration().activation_dag_section) {
            return false;
        }
        const auto proof = consensus_->engine().finality_proof_for_section(section);
        if (proof.has_value() && proof.value().has_value()) {
            const auto& proof_value = proof.value().value();
            const auto  header_hash = hash_header(proof_value.finalized_proposal.header);
            const auto  batch       = consensus_->engine().batch_for(header_hash);
            if (batch.has_value()) {
                const auto installed =
                    node_.dag()->install_shadow_batch(proof_value.finalized_proposal,
                                                      batch.value(),
                                                      consensus_->configuration().maximum_batch_bytes,
                                                      hash_certificate(proof_value.decision_certificate));
                if (installed.has_value()) {
                    eInfo("[Shadow] Repaired DAG section {} from finality proof {}", section, header_hash);
                    return true;
                }
            }
        }

        request_sync_from({ });
        eWarning("[Shadow] DAG section {} waits for a finality proof", section);
        return false;
    }

    std::expected<std::optional<TransactionInclusionProofV1>, ConsensusError> ConsensusService::
        transaction_inclusion_proof(std::string_view transaction_hash) const {
        std::lock_guard lock(mutex_);
        if (!consensus_) {
            return std::unexpected(ConsensusError::NotReady);
        }
        return consensus_->engine().transaction_inclusion_proof(transaction_hash);
    }

    bool ConsensusService::verify_transaction_inclusion_proof(const TransactionInclusionProofV1& proof) const {
        std::lock_guard lock(mutex_);
        return consensus_ && consensus_->engine().verify_transaction_inclusion_proof(proof);
    }

    ConsensusMetricsSnapshot ConsensusService::metrics() const noexcept {
        std::lock_guard lock(mutex_);
        return consensus_ ? consensus_->engine().metrics() : ConsensusMetricsSnapshot {};
    }

    Core::Event<const FinalizedCheckpoint&>& ConsensusService::finalized_event() noexcept {
        return finalized_event_;
    }

    Core::Event<const ShadowBootstrapResponse&, std::string_view>& ConsensusService::bootstrap_event() noexcept {
        return bootstrap_event_;
    }

    void ConsensusService::peer_connected(const std::string& identifier) {
        std::lock_guard lock(mutex_);
        if (node_.dag()->mode() == DagMode::Light) {
            if (light_snapshot_.has_value() && restore_pending_intents().has_value()) {
                for (const auto& envelope :
                     intent_pool_.ready(committed_nonces_, intent_height(), 64, 4 * 1024 * 1024))
                    send_to_peer(envelope, MessageType::ConsensusIntent, identifier, MessageStatus::NoStatus);
            }
            return;
        }
        if (!authenticator_) {
            return;
        }
        // Sync is asked once the validator answers the challenge: a request sent as the socket opened reached it
        // before it knew this peer, was dropped, and held back the request after authentication for 2 seconds
        challenge_peer(identifier, true);
    }

    void ConsensusService::challenge_peer(const std::string& identifier, bool reset_existing) {
        if (!authenticator_) {
            return;
        }
        if (reset_existing) {
            authenticator_->forget_peer(identifier);
        } else if (authenticator_->authenticated_validator(identifier).has_value()) {
            return;
        }
        const auto meta = node_.network()->peer_meta_for(identifier);
        if (!meta.has_value() || !meta.value().supports_shadow_consensus()) {
            return;
        }
        const auto challenge = authenticator_->create_challenge(node_.node_identifier(), identifier);
        if (challenge.has_value()) {
            Responder responder(node_.network());
            responder.add_identifier(identifier);
            node_.network()->send_message(challenge.value(),
                                          MessageType::ConsensusChallenge,
                                          SendMode::Focused,
                                          MessageStatus::Request,
                                          responder);
        } else if (challenge.error() != ConsensusError::InvalidValidator) {
            // A full client also offers the capability: that it is no validator needs no line
            eWarning("[Consensus] Validator challenge could not be created for peer {}: {}",
                     identifier,
                     std::to_underlying(challenge.error()));
        }
    }

    void ConsensusService::refresh_peer_authentication() {
        if (!authenticator_) {
            return;
        }
        for (const auto& identifier :
             node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY)) {
            challenge_peer(identifier, false);
        }
    }

    void ConsensusService::challenge_before_request(const std::string& identifier) {
        // An observer or a node outside the set has no pacemaker to refresh its peers, and a reply from a peer
        // it has not authenticated in this epoch is dropped: its batches stopped at every epoch boundary
        if (!authenticator_ || identifier.empty()
            || authenticator_->authenticated_validator(identifier).has_value()) {
            return;
        }
        const auto now  = std::chrono::steady_clock::now();
        auto&      sent = request_challenges_[identifier];
        if (now - sent < std::chrono::seconds(5)) {
            return;
        }
        sent = now;
        challenge_peer(identifier, false);
    }

    void ConsensusService::checkpoint_ready(std::uint64_t section) {
        std::lock_guard lock(mutex_);
        // Only a member of the set proposes: an observer built a batch and a state commitment for every control
        if (!consensus_ || !consensus_->engine().identity().has_value()) {
            return;
        }
        const auto& highest = consensus_->engine().safety_state().highest_certificate;
        if (!highest.has_value()) {
            return;
        }
        // A control is also committed behind every finalized Shadow batch, so this
        // fires for sections the chain has certified already. Re-reading and
        // re-committing them costs a batch build on every node and can only end in
        // InvalidParent against a parent that covers them; leave early instead.
        std::uint64_t parent_time = 0;
        if (highest.value().phase != Phase::Genesis) {
            const auto certified = consensus_->engine().proposal_for(highest.value().header_hash);
            if (certified.has_value() && certified.value().batch.last_section >= section) {
                return;
            }
            if (!certified.has_value()) {
                return;
            }
            parent_time = certified.value().header.logical_time;
        } else if (const auto& bootstrap = consensus_->engine().epoch_bootstrap();
                   bootstrap.has_value() && section < bootstrap.value().first_dag_section) {
            // The previous epoch covered it: the control of its last sections came after this epoch began, and
            // its batch failed at every node each hour
            return;
        }
        const auto control = node_.dag()->read_control(SectionId(section));
        const auto first   = section == 0 ? SectionId(0) : SectionId(section) - CONTROL_INTERVAL_DIFF;
        const auto batch =
            node_.dag()->build_shadow_batch(first, SectionId(section), {}, batch_collection_time(parent_time));
        if (!control.has_value() || !batch.has_value()
            || batch.value().manifest.payload_bytes > consensus_->configuration().maximum_batch_bytes) {
            return;
        }
        const auto state = build_state_commitment(batch.value(),
                                                  control.value().control,
                                                  highest.value().height + 1,
                                                  highest.value());
        if (!state.has_value()) {
            eWarning("[Shadow] Cannot build state commitment for section {}: {}",
                     section,
                     std::to_underlying(state.error()));
            return;
        }
        pending_checkpoints_.insert_or_assign(section,
                                              ShadowCheckpoint {
                                                  .batch       = batch.value().manifest,
                                                  .state       = state.value(),
                                                  .parent_hash = highest.value().header_hash,
                                              });
        pending_batches_.insert_or_assign(section, batch.value());
        propose_checkpoint();
    }

    void ConsensusService::queue_next_checkpoint() {
        if (!consensus_ || !consensus_->engine().safety_state().highest_certificate.has_value()) {
            return;
        }
        // Mining builds on the final state without this payload: an observer after an epoch boundary
        // advanced it only once a minute and missed every other proof epoch
        if (node_.data_mining_manager() != nullptr)
            node_.data_mining_manager()->consensus_progress();
        std::string missing_ancestor;
        const auto  nonces = local_nonce_frontier(&missing_ancestor);
        if (!nonces.has_value()) {
            if (nonces.error() == ConsensusError::DataUnavailable && !missing_ancestor.empty())
                request_ancestor_batch(missing_ancestor, { });
            return;
        }
        if (!restore_pending_intents().has_value() || !expire_pending_intents(nonces.value()).has_value())
            return;
        const auto&             highest = consensus_->engine().safety_state().highest_certificate.value();
        auto                    target  = consensus_->configuration().activation_dag_section;
        std::optional<Proposal> highest_proposal;
        if (highest.phase == Phase::Genesis) {
            if (consensus_->engine().epoch_bootstrap().has_value()) {
                const auto first = consensus_->engine().epoch_bootstrap().value().first_dag_section;
                if (first > std::numeric_limits<std::uint64_t>::max() - (ShadowSectionInterval - 1)) {
                    return;
                }
                target = first + ShadowSectionInterval - 1;
            } else {
                target = target == 0 ? ShadowSectionInterval : target;
            }
        } else {
            highest_proposal = consensus_->engine().proposal_for(highest.header_hash);
            if (!highest_proposal.has_value()) {
                // A certificate can arrive before its proposal, so recovery must use authenticated sync.
                eWarning("[Shadow] Proposal for certified height {} is not stored yet; requesting sync",
                         highest.height);
                request_sync_from({ });
                return;
            }
            if (highest_proposal.value().batch.last_section
                > std::numeric_limits<std::uint64_t>::max() - ShadowSectionInterval) {
                return;
            }
            target = highest_proposal.value().batch.last_section + ShadowSectionInterval;
        }
        if (requires_intent_v2()) {
            const auto& safety = consensus_->engine().safety_state();
            if (leaving_ || !consensus_->engine().has_proposal_seat()
                || safety.last_voted_view >= safety.current_view) {
                return;
            }
            if (pending_checkpoints_.contains(target)) {
                propose_checkpoint();
                return;
            }
            const auto parent_mining = mining_state_for(highest);
            if (!parent_mining.has_value()) {
                eWarning("[Shadow] Mining parent state is unavailable: {}",
                         std::to_underlying(parent_mining.error()));
                return;
            }
            const auto settlement =
                next_mining_settlement(*parent_mining.value(), highest, target - ShadowSectionInterval + 1);
            if (!settlement.has_value()) {
                eWarning("[Shadow] Mining settlement is unavailable: {}", std::to_underlying(settlement.error()));
                return;
            }
            // The budget of a period no height reached is never reserved, so the reserved total can stay short
            // for good: registered storage keeps empty heights going only while later periods have budget.
            const auto schedule_left = consensus_->mining_policy().has_value()
                                           ? mining_policy_remaining(consensus_->mining_policy().value(),
                                                                     parent_mining.value()->next_epoch)
                                                 .value_or(0)
                                           : 0;
            const bool mining_pending = !parent_mining.value()->epochs.empty()
                                        || (!parent_mining.value()->registrations.empty() && schedule_left != 0);
            const auto projected_nonces = staged_nonces_for(highest, target - ShadowSectionInterval + 1);
            if (!projected_nonces.has_value()) {
                eWarning("[Shadow] Certified account nonces are unavailable: {}",
                         std::to_underlying(projected_nonces.error()));
                return;
            }
            // The blocks after the last block of an epoch are never final, so they carry no requests. The leader
            // still makes them until the last block is final, also when no request waits.
            const auto last_height =
                highest_proposal.has_value() ? highest_proposal.value().header.last_height : 0;
            const bool epoch_ended = last_height != 0;
            const auto flush_pipeline =
                has_unfinalized_intents() || last_block_pending(last_height, safety.finalized_height);
            const auto            now_retry      = std::chrono::steady_clock::now();
            std::set<std::string> deferred_requests;
            for (auto iterator = deferred_contract_intents_.begin();
                 iterator != deferred_contract_intents_.end();) {
                if (iterator->second <= now_retry) {
                    iterator = deferred_contract_intents_.erase(iterator);
                } else {
                    deferred_requests.insert(iterator->first);
                    if (intent_batch_task_)
                        intent_batch_task_->schedule_earlier(
                            std::chrono::duration_cast<std::chrono::milliseconds>(iterator->second - now_retry));
                    ++iterator;
                }
            }
            const auto intents =
                epoch_ended || (flush_pipeline && !consensus_->mining_policy().has_value())
                    ? std::vector<IntentEnvelope> {}
                    : intent_pool_.ready(projected_nonces.value(),
                                         intent_height(),
                                         20 * 256 - static_cast<std::size_t>(settlement.value().has_value()),
                                         consensus_->configuration().maximum_batch_bytes / 2,
                                         deferred_requests);
            const bool opens_epoch = opens_without_requests(highest.phase,
                                                            consensus_->mining_policy().has_value(),
                                                            consensus_->engine().validators().document().epoch);
            if (intents.empty() && !flush_pipeline && !mining_pending && !opens_epoch) {
                return;
            }
            // An idle network proposed an empty height every second for mining alone. Requests and the
            // heights that finalize them still go out at once.
            if (intents.empty() && !flush_pipeline && !settlement.value().has_value()
                && highest_proposal.has_value()) {
                const auto due = highest_proposal.value().header.logical_time + EmptyHeightIntervalMs;
                const auto now = wall_clock_millis();
                if (now < due) {
                    if (intent_batch_task_)
                        intent_batch_task_->schedule_earlier(std::chrono::milliseconds(due - now));
                    return;
                }
            }
            const auto first = target == 0 ? SectionId(0) : SectionId(target) - CONTROL_INTERVAL_DIFF;
            std::optional<std::string> previous_section_bytes;
            std::string                previous_section_root;
            if (highest.phase != Phase::Genesis) {
                const auto& parent       = highest_proposal.value();
                const auto  parent_batch = consensus_->engine().batch_for(highest.header_hash);
                if (!parent_batch.has_value()) {
                    // A certified proposal can arrive before its batch payload.
                    eWarning("[Shadow] Batch for certified height {} is not stored yet; requesting it",
                             highest.height);
                    pending_proposals_.insert_or_assign(highest.header_hash, parent);
                    send_to_validators(
                        SectionBatchRequest {
                            .protocol_version = ProtocolVersion,
                            .network_id       = consensus_->engine().validators().document().network_id,
                            .epoch            = consensus_->engine().validators().document().epoch,
                            .header_hash      = highest.header_hash,
                            .held             = held_requests(parent.batch, intent_pool_),
                        },
                        MessageType::ConsensusBatchRequest,
                        MessageStatus::Request);
                    return;
                }
                if (parent_batch.value().sections.empty()
                    || parent_batch.value().sections.back().first != parent.batch.last_section) {
                    pause_voting("the parent batch of our highest certificate is inconsistent");
                    return;
                }
                previous_section_bytes = parent_batch.value().sections.back().second;
                previous_section_root  = parent.header.section_root;
            }
            // A request takes the time its batch was collected at: the batch is built before the proposal and may
            // be proposed again in a later view, so it cannot take its own block's time
            const auto parent_time = batch_collection_time(
                highest.phase == Phase::Genesis ? 0 : highest_proposal.value().header.logical_time);
            const auto ancestors   = unapplied_ancestor_transactions(highest, target - ShadowSectionInterval + 1);
            if (!ancestors.has_value()) {
                eWarning("[Shadow] Certified ancestor transactions are unavailable: {}",
                         std::to_underlying(ancestors.error()));
                return;
            }
            // The stakes whose evidence period ended at the batch time go back in its first section.
            std::vector<Transaction> system_records;
            if (settlement.value().has_value())
                system_records.push_back(settlement.value().value());
            const StakeReleaseCommittees committees { consensus_->engine().validators().document(),
                                                      consensus_->next_validators() };
            {
                auto       released_state = *parent_mining.value();
                const auto released       = release_stakes(released_state, parent_time, &committees);
                if (!released.empty()) {
                    auto release = make_stake_release_transaction(
                        consensus_->engine().validators().document().network_id,
                        target - ShadowSectionInterval + 1,
                        released);
                    if (!release.has_value()) {
                        eWarning("[Shadow] The stake release is not valid: {}",
                                 std::to_underlying(release.error()));
                        return;
                    }
                    system_records.push_back(std::move(release.value()));
                }
            }
            std::vector<std::string> rejected_contracts;
            std::vector<std::string> deferred_contracts;
            auto                     batch = node_.dag()->build_shadow_intent_batch(first,
                                                                SectionId(target),
                                                                parent_time,
                                                                intents,
                                                                consensus_->configuration().maximum_batch_bytes,
                                                                                    {},
                                                                std::move(previous_section_bytes),
                                                                std::move(previous_section_root),
                                                                std::move(system_records),
                                                                &rejected_contracts,
                                                                &deferred_contracts,
                                                                ancestors.value(),
                                                                highest.header_hash,
                                                                &refused_requests_);
            if (!rejected_contracts.empty()) {
                if (!intent_store_
                    || !intent_store_->reject(rejected_contracts, ConsensusError::InvalidIntent).has_value()) {
                    pause_voting("a contract rejection receipt could not be stored");
                    return;
                }
                intent_pool_.erase(rejected_contracts);
            }
            for (const auto& hash : deferred_contracts)
                deferred_contract_intents_.insert_or_assign(hash, now_retry + std::chrono::seconds(2));
            if ((!rejected_contracts.empty() || !deferred_contracts.empty()) && intent_batch_task_)
                intent_batch_task_->schedule_earlier(std::chrono::milliseconds(25));
            if (!batch.has_value()) {
                // A leader far behind lacks the state of the tip: the view times out either way
                if (catching_up()) {
                    eLog("[Shadow] Leader could not materialize the next intent batch: {}",
                         std::to_underlying(batch.error()));
                } else {
                    eWarning("[Shadow] Leader could not materialize the next intent batch: {}",
                             std::to_underlying(batch.error()));
                }
                set_aside_failing_requests(request_hashes(intents), batch.error());
                return;
            }
            if (batch.value().manifest.transaction_hashes.empty() && !intents.empty() && !flush_pipeline
                && !mining_pending && !opens_epoch)
                return;
            if (batch.value().manifest.payload_bytes > consensus_->configuration().maximum_batch_bytes) {
                eWarning("[Shadow] Leader intent batch exceeds the configured byte limit");
                return;
            }
            const auto section_root = node_.dag()->shadow_batch_section_root(batch.value());
            if (!section_root.has_value()) {
                eWarning("[Shadow] Leader could not calculate the intent batch root");
                set_aside_failing_requests(request_hashes(intents), section_root.error());
                return;
            }
            const auto state =
                build_state_commitment(batch.value(), section_root.value(), highest.height + 1, highest);
            if (!state.has_value()) {
                std::string                           invalid_request;
                std::map<std::string, ConsensusError> refused;
                const auto                            verifier = mining_verifier();
                if (verifier.has_value()) {
                    const auto replayed = replay_mining_batch(
                        *parent_mining.value(),
                        consensus_->mining_policy(),
                        batch.value(),
                        [&](auto section) {
                            return branch_finality(highest, section);
                        },
                        *verifier.value(),
                        &invalid_request,
                        &refused,
                        &committees);
                    if (!replayed.has_value() && !invalid_request.empty()) {
                        refused.insert_or_assign(invalid_request, replayed.error());
                    }
                    if (!refused.empty()) {
                        set_aside_mining_requests(refused);
                        return;
                    }
                }
                eWarning("[Shadow] Leader could not calculate the state commitment: {}",
                         std::to_underlying(state.error()));
                set_aside_failing_requests(request_hashes(intents), state.error());
                return;
            }
            // The block time decides the end of the epoch.
            pending_checkpoints_.insert_or_assign(target,
                                                  ShadowCheckpoint {
                                                      .batch       = batch.value().manifest,
                                                      .state       = state.value(),
                                                      .parent_hash = highest.header_hash,
                                                      .requests    = request_hashes(intents),
                                                  });
            pending_batches_.insert_or_assign(target, std::move(batch.value()));
            propose_checkpoint();
            return;
        }
        if (node_.dag()->read_control(SectionId(target)).has_value()) {
            checkpoint_ready(target);
        }
    }

    void ConsensusService::discard_stale_checkpoints(std::uint64_t next_section) {
        // Drop every prepared checkpoint that does not start where our parent ends,
        // then build a fresh one. Guarded against recursion: queue_next_checkpoint
        // calls propose_checkpoint, which is what brought us here.
        if (rebuilding_checkpoints_) {
            return;
        }
        std::erase_if(pending_checkpoints_, [next_section](const auto& entry) {
            return entry.second.batch.first_section != next_section;
        });
        std::erase_if(pending_batches_, [this](const auto& entry) {
            return !pending_checkpoints_.contains(entry.first);
        });
        rebuilding_checkpoints_ = true;
        queue_next_checkpoint();
        rebuilding_checkpoints_ = false;
    }

    void ConsensusService::propose_checkpoint() {
        if (!consensus_ || !voting_enabled_ || pending_checkpoints_.empty()) {
            return;
        }
        const auto view    = consensus_->engine().safety_state().current_view;
        const auto highest = consensus_->engine().safety_state().highest_certificate;
        if (!highest.has_value()) {
            return;
        }
        // The vote and batch are already durable. New intents must not repeat
        // that work or reset the pacemaker for the same proposal.
        if (latest_proposal_.has_value() && latest_proposal_.value().header.view == view) {
            return;
        }
        std::uint64_t next_section = 0;
        if (highest.value().phase != Phase::Genesis) {
            const auto parent = consensus_->engine().proposal_for(highest.value().header_hash);
            if (!parent.has_value()
                || parent.value().batch.last_section == std::numeric_limits<std::uint64_t>::max()) {
                return;
            }
            next_section = parent.value().batch.last_section + 1;
        }
        while (!pending_checkpoints_.empty()
               && pending_checkpoints_.begin()->second.batch.last_section < next_section) {
            pending_batches_.erase(pending_checkpoints_.begin()->first);
            pending_checkpoints_.erase(pending_checkpoints_.begin());
        }
        if (pending_checkpoints_.empty()) {
            return;
        }
        if (next_section != 0 && pending_checkpoints_.begin()->second.batch.first_section != next_section) {
            // The pending checkpoint was built against a certificate we have since
            // moved past. Keeping it means proposing a batch that no longer extends
            // our parent, which every future view rejects the same way, so drop it
            // and let the rebuild below produce one for the current parent.
            eWarning("[Shadow] Pending checkpoint {}..{} does not start at expected section {}; rebuilding",
                     pending_checkpoints_.begin()->second.batch.first_section,
                     pending_checkpoints_.begin()->second.batch.last_section,
                     next_section);
            discard_stale_checkpoints(next_section);
            return;
        }
        // Two certificates of one height end at the same section, but the state of a batch is that of its parent:
        // leaders proposed one built on the other branch for 25 minutes, and every validator refused it
        if (next_section != 0 && pending_checkpoints_.begin()->second.parent_hash != highest.value().header_hash) {
            eInfo("[Shadow] Pending checkpoint {}..{} was built on another parent; rebuilding",
                  pending_checkpoints_.begin()->second.batch.first_section,
                  pending_checkpoints_.begin()->second.batch.last_section);
            pending_batches_.erase(pending_checkpoints_.begin()->first);
            pending_checkpoints_.erase(pending_checkpoints_.begin());
            discard_stale_checkpoints(next_section);
            return;
        }
        const auto proposal = consensus_->make_checkpoint_proposal(pending_checkpoints_.begin()->second);
        if (!proposal.has_value()) {
            // The parent block is still on its way to a node that just started: the next try finds it
            if (proposal.error() == ConsensusError::DataUnavailable) {
                eLog("[Shadow] No proposal for view {} yet: the parent block is not here", view);
            } else {
                eWarning("[Shadow] Cannot create proposal for view {}: {}",
                         view,
                         std::to_underlying(proposal.error()));
            }
            // InvalidParent means this checkpoint cannot extend our highest
            // certificate at all: a leader that keeps it proposes nothing for the
            // rest of the run while the pacemaker burns views (measured: a whole
            // committee frozen at height 3 for seven minutes after its leader was
            // killed mid-proposal). Rebuild against the parent we actually hold. A
            // checkpoint of a competing parent can also start at the right section.
            if (proposal.error() == ConsensusError::InvalidParent) {
                pending_batches_.erase(pending_checkpoints_.begin()->first);
                pending_checkpoints_.erase(pending_checkpoints_.begin());
                discard_stale_checkpoints(next_section);
            }
            // The newest certificate of the last timeout is for a block that this node does not have.
            if (proposal.error() == ConsensusError::DataUnavailable) {
                request_sync_from({});
            }
            return;
        }
        if (!proposal.value().has_value()) {
            return;
        }

        const auto& proposal_value = proposal.value().value();
        const auto  stored_batch   = pending_batches_.find(proposal_value.batch.last_section);
        if (stored_batch == pending_batches_.end()) {
            eWarning("[Shadow] Checkpoint for section {} has no stored batch; not proposing",
                     proposal_value.batch.last_section);
            return;
        }
        auto batch        = stored_batch->second;
        batch.header_hash = hash_header(proposal_value.header);
        // The batch and its checkpoint go away with the requests set aside, so the next one is built without them
        const auto set_aside = [&, section = proposal_value.batch.last_section](ConsensusError error) {
            const auto checkpoint = pending_checkpoints_.find(section);
            if (checkpoint == pending_checkpoints_.end())
                return;
            const auto requests = std::move(checkpoint->second.requests);
            pending_checkpoints_.erase(checkpoint);
            pending_batches_.erase(section);
            set_aside_failing_requests(requests, error);
        };
        bool ancestors_known = true;
        if (hash_batch_manifest(batch.manifest) != proposal_value.header.batch_root) {
            eWarning("[Shadow] Stored batch for section {} does not match the checkpoint root; not proposing",
                     proposal_value.batch.last_section);
            return;
        }
        const auto validation_started = std::chrono::steady_clock::now();
        const auto valid = [&]() -> std::expected<void, ConsensusError> {
            try {
                auto ancestors = staged_ancestors_for(proposal_value);
                if (!ancestors.has_value()) {
                    ancestors_known = false;
                    return std::unexpected(ancestors.error());
                }
                return node_.dag()->validate_shadow_batch(proposal_value,
                                                          batch,
                                                          consensus_->configuration().maximum_batch_bytes,
                                                          std::move(ancestors.value()));
            } catch (const std::exception& exception) {
                eCritical("[Shadow] Leader batch validation failed with an exception: {}", exception.what());
                return std::unexpected(ConsensusError::StorageFailure);
            }
        }();
        if (!valid.has_value()) {
            eWarning("[Shadow] Leader batch validation failed: {}", std::to_underlying(valid.error()));
            if (ancestors_known
                && (valid.error() != ConsensusError::InvalidRoot
                    || !evict_unprovable_intents(proposal_value, batch)))
                set_aside(valid.error());
            return;
        }
        const auto admitted = admit_batch_intents(proposal_value, batch);
        if (!admitted.has_value()) {
            eWarning("[Shadow] Leader intent admission failed: {}", std::to_underlying(admitted.error()));
            set_aside(admitted.error());
            return;
        }
        const auto staged = consensus_->engine().stage_batch_for_vote(batch);
        if (!staged.has_value()) {
            eWarning("[Shadow] Leader could not stage the proposed batch: {}", std::to_underlying(staged.error()));
            return;
        }
        latest_proposal_ = proposal.value();
        send_to_validators(proposal_value, MessageType::ConsensusProposal);
        // The proposer votes like the others: for the lowest rank that it sees in the window.
        offer_proposal(proposal_value, node_.node_identifier());
        const auto now = std::chrono::steady_clock::now();
        eInfo("[Shadow] Proposed height {} view {} at +{} ms (leader checks {} ms, {} intents, {} bytes)",
              proposal_value.header.height,
              proposal_value.header.view,
              std::chrono::duration_cast<std::chrono::milliseconds>(now - view_opened_).count(),
              std::chrono::duration_cast<std::chrono::milliseconds>(now - validation_started).count(),
              batch.manifest.transaction_hashes.size(),
              batch.manifest.payload_bytes);
        reset_timeout();
    }

    void ConsensusService::request_sync_from(std::string_view             peer_identifier,
                                             bool                         page_progress,
                                             std::optional<std::uint64_t> after_height,
                                             SyncReason                   reason) {
        if (!consensus_) {
            return;
        }
        const auto now    = std::chrono::steady_clock::now();
        const auto height = after_height.value_or(
            missing_batches_after_.value_or(consensus_->engine().safety_state().finalized_height));
        // A validator catching up can ask at the new height before its previous request expires.
        // A verified certificate identifies the gap. Repeats at the same height keep the usual rate.
        const bool progressed_gap = reason == SyncReason::CertifiedGap && height > last_sync_height_
                                    && active_validator() && catching_up();
        const auto interval = progressed_gap ? std::chrono::milliseconds(250) : std::chrono::milliseconds(2000);
        if (!page_progress && now - last_sync_request_ < interval) {
            return;
        }
        const auto  connected = node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY);
        std::string selected(peer_identifier);
        if (selected.empty() || selected == node_.node_identifier()) {
            auto peers = connected;
            std::erase(peers, node_.node_identifier());
            // A node outside our validator set can still serve proofs from an epoch it has already left.
            std::ranges::stable_partition(peers, [&](const auto& peer) {
                return std::ranges::any_of(consensus_->engine().validators().active(), [&](const auto& validator) {
                    return validator.node_identifier == peer;
                });
            });
            if (peers.empty()) {
                for (const auto& validator : consensus_->engine().validators().active())
                    if (validator.node_identifier != node_.node_identifier())
                        peers.push_back(validator.node_identifier);
            }
            if (peers.empty())
                return;
            const auto previous = std::ranges::find(peers, last_sync_peer_);
            selected = previous == peers.end() || std::next(previous) == peers.end() ? peers.front()
                                                                                     : *std::next(previous);
        }
        last_sync_peer_ = selected;
        // Two seconds without the network warned on every node, though the next block closed the gap
        const bool stalled = now - stalled_sync_since_ >= FirstSyncRetry;
        if (active_validator() && reason != SyncReason::Routine && stalled && !catching_up())
            eWarning("[Shadow] Requesting finality sync from {} at finalized height {}", selected, height);
        else
            eLog("[Shadow] Requesting finality sync from {} at finalized height {}", selected, height);
        const ShadowSyncRequest request {
            .protocol_version = ProtocolVersion,
            .network_id       = consensus_->engine().validators().document().network_id,
            .epoch            = consensus_->engine().validators().document().epoch,
            .finalized_height = height,
        };
        // A relay envelope is checked against the set of the sender's epoch: a validator behind by an epoch was
        // heard by nobody. A connected peer is asked directly, and answers the same way
        last_sync_request_ = now;
        last_sync_height_  = height;
        if (std::ranges::find(connected, selected) != connected.end()) {
            Responder responder(node_.network());
            responder.add_identifier(selected);
            node_.network()->send_message(
                request, MessageType::ConsensusSyncRequest, SendMode::Focused, MessageStatus::Request, responder);
        } else if (!send_relay(MessageType::ConsensusSyncRequest,
                               MessageStatus::Request,
                               MessagePack::serialize(request),
                               selected)) {
            Responder responder(node_.network());
            responder.add_identifier(selected);
            node_.network()->send_message(
                request, MessageType::ConsensusSyncRequest, SendMode::Focused, MessageStatus::Request, responder);
            sync_unsent_ = true;
            return;
        }
        sync_unsent_ = connected.empty();
    }

    bool ConsensusService::catching_up() const {
        // A restarted validator repaired its tip for 0-5 s and warned 4-8 times, after its first vote too
        if (catching_up_since_.has_value()
            && std::chrono::steady_clock::now() - catching_up_since_.value() < std::chrono::seconds(60)) {
            return true;
        }
        // Pages of proofs mean the node is behind: one back after a day warned of each ancestor the tip lacked
        return synced_page_.has_value()
               && std::chrono::steady_clock::now() - synced_page_.value() < std::chrono::seconds(30);
    }

    bool ConsensusService::active_validator() const {
        if (!consensus_ || !consensus_->engine().identity().has_value())
            return false;
        return consensus_->engine().validators().find(consensus_->engine().identity().value().validator_id) != nullptr;
    }

    void ConsensusService::request_ancestor_batch(const std::string& header_hash,
                                                  std::string_view   peer_identifier) {
        if (!consensus_ || header_hash.empty()) {
            return;
        }
        if (check_deferred_batch(header_hash)) {
            return;
        }
        const auto now  = std::chrono::steady_clock::now();
        const auto last = ancestor_requests_.find(header_hash);
        if (last != ancestor_requests_.end() && now - last->second.sent < std::chrono::seconds(2))
            return;
        // We may hold the payload already, waiting for its own parent: retry it instead. The
        // retry validates the whole batch, so it keeps the same pace as a network request.
        if (const auto orphan = orphan_batches_.find(header_hash);
            orphan != orphan_batches_.end() && pending_proposals_.contains(header_hash)) {
            auto held = std::move(orphan->second);
            orphan_batches_.erase(orphan);
            ancestor_requests_[header_hash] = AncestorRequest { now, held.peer };
            accept_batch_data(held.batch, held.peer);
            return;
        }
        std::vector<std::string> peers;
        for (const auto& validator : consensus_->engine().validators().active())
            if (validator.node_identifier != node_.node_identifier())
                peers.push_back(validator.node_identifier);
        // An observer is connected to some validators only. A request to another one was
        // dropped as "reached no connected target" and cost a whole view timeout.
        const auto connected = node_.network() != nullptr ? node_.network()->active_connection_identifiers()
                                                          : std::vector<std::string> {};
        if (std::ranges::any_of(peers, [&](const auto& peer) {
                return std::ranges::find(connected, peer) != connected.end();
            })) {
            std::erase_if(peers, [&](const auto& peer) {
                return std::ranges::find(connected, peer) == connected.end();
            });
        }
        if (peers.empty())
            return;
        std::string selected(peer_identifier);
        if (last != ancestor_requests_.end()) {
            const auto previous = std::ranges::find(peers, last->second.peer);
            selected = previous == peers.end() || std::next(previous) == peers.end() ? peers.front()
                                                                                     : *std::next(previous);
        } else if (std::ranges::find(peers, selected) == peers.end()) {
            // Each block from another validator: every phone asked the first one of the set for every block
            selected = peers[std::hash<std::string> {}(header_hash) % peers.size()];
        }
        const bool retry = last != ancestor_requests_.end();
        std::erase_if(ancestor_requests_, [now](const auto& entry) {
            return now - entry.second.sent > std::chrono::minutes(5);
        });
        ancestor_requests_[header_hash] = AncestorRequest { now, selected };
        const auto proposal = consensus_->engine().proposal_for(header_hash);
        if (!proposal.has_value()) {
            request_sync_from(selected);
            return;
        }
        pending_proposals_.insert_or_assign(header_hash, proposal.value());
        // The first request is routine: each restart of a validator made the others warn 4-5 times while the
        // first peer answered. A second request means that peer did not
        if (retry && active_validator() && !catching_up())
            eWarning("[Shadow] Ancestor batch {} is missing; requesting it from {}",
                     header_hash.substr(0, 12),
                     selected);
        else
            eLog("[Shadow] Ancestor batch {} is missing; requesting it from {}", header_hash.substr(0, 12), selected);
        challenge_before_request(selected);
        send_to_peer(
            SectionBatchRequest {
                .protocol_version = ProtocolVersion,
                .network_id       = consensus_->engine().validators().document().network_id,
                .epoch            = consensus_->engine().validators().document().epoch,
                .header_hash      = header_hash,
                .held             = held_requests(proposal.value().batch, intent_pool_),
            },
            MessageType::ConsensusBatchRequest,
            selected,
            MessageStatus::Request);
    }

    void ConsensusService::set_deferred_candidates(std::optional<bool> enabled) {
        std::lock_guard lock(mutex_);
        deferred_candidates_ = enabled;
        if (!defers_candidates()) {
            std::vector<std::string> held;
            for (const auto& [header_hash, _] : deferred_batches_)
                held.push_back(header_hash);
            for (const auto& header_hash : held)
                check_deferred_batch(header_hash);
        }
    }

    bool ConsensusService::defers_candidates() const {
        return deferred_candidates_.value_or(node_.runtime_profile() != RuntimeProfile::FullNode);
    }

    bool ConsensusService::defers_candidate(const Proposal& proposal) const {
        return defers_candidates() && !consensus_->engine().identity().has_value()
               && !consensus_->engine().certified(hash_header(proposal.header))
               && proposal.header.height > consensus_->engine().safety_state().finalized_height;
    }

    void ConsensusService::keep_deferred_batch(const SectionBatchData& batch, std::string_view peer) {
        // Each validator sends the same batch
        if (deferred_batches_.contains(batch.header_hash))
            return;
        // Three candidates a view and a certificate a view later: a few views of them, and a phone holds no more
        // than 32 MB. One dropped here is asked from the network if a block names it
        constexpr std::size_t   MaximumDeferredBatches = 16;
        constexpr std::uint64_t MaximumDeferredBytes   = 32ULL * 1024 * 1024;
        const auto              finalized              = consensus_->engine().safety_state().finalized_height;
        std::erase_if(deferred_batches_, [&](const auto& entry) {
            const auto pending = pending_proposals_.find(entry.first);
            return pending == pending_proposals_.end() || pending->second.header.height <= finalized;
        });
        const auto held_bytes = [&] {
            std::uint64_t bytes = real_bytes(batch);
            for (const auto& [_, held] : deferred_batches_)
                bytes += real_bytes(held.batch);
            return bytes;
        };
        while (!deferred_batches_.empty()
               && (deferred_batches_.size() >= MaximumDeferredBatches || held_bytes() > MaximumDeferredBytes)) {
            const auto oldest = std::ranges::min_element(deferred_batches_, {}, [](const auto& entry) {
                return entry.second.received;
            });
            deferred_batches_.erase(oldest);
        }
        deferred_batches_.insert_or_assign(batch.header_hash,
                                           OrphanBatch { .batch    = batch,
                                                         .peer     = std::string(peer),
                                                         .received = std::chrono::steady_clock::now() });
    }

    bool ConsensusService::check_deferred_batch(const std::string& header_hash) {
        const auto deferred = deferred_batches_.find(header_hash);
        if (deferred == deferred_batches_.end())
            return false;
        auto held = std::move(deferred->second);
        deferred_batches_.erase(deferred);
        accept_batch_data(held.batch, held.peer, true);
        return true;
    }

    void ConsensusService::keep_orphan_batch(const SectionBatchData& batch, std::string_view peer_identifier) {
        // A view brings a block of each validator. With room for eight a restarted node dropped the oldest ones,
        // which it needed first, and asked for them again 2.5 s later
        constexpr std::size_t   MaximumOrphanBatches = 48;
        constexpr std::uint64_t MaximumOrphanBytes   = 32ULL * 1024 * 1024;
        const auto              now                  = std::chrono::steady_clock::now();
        std::erase_if(orphan_batches_, [&](const auto& entry) {
            return entry.first == batch.header_hash || !pending_proposals_.contains(entry.first)
                   || now - entry.second.received > std::chrono::minutes(5);
        });
        const auto held_bytes = [&] {
            std::uint64_t bytes = real_bytes(batch);
            for (const auto& [_, held] : orphan_batches_)
                bytes += real_bytes(held.batch);
            return bytes;
        };
        while (!orphan_batches_.empty()
               && (orphan_batches_.size() >= MaximumOrphanBatches || held_bytes() > MaximumOrphanBytes)) {
            // The chain goes on through the certified ones, so they stay the longest
            const auto worst = std::ranges::min_element(orphan_batches_, {}, [&](const auto& entry) {
                return std::pair { consensus_->engine().certified(entry.first), entry.second.received };
            });
            orphan_batches_.erase(worst);
        }
        orphan_batches_.insert_or_assign(batch.header_hash,
                                         OrphanBatch { .batch    = batch,
                                                       .peer     = std::string(peer_identifier),
                                                       .received = now });
    }

    void ConsensusService::retry_orphan_children(const std::string& parent_hash) {
        std::vector<std::string> children;
        for (const auto& [header_hash, _] : orphan_batches_) {
            const auto pending = pending_proposals_.find(header_hash);
            if (pending != pending_proposals_.end()
                && pending->second.parent_certificate.header_hash == parent_hash)
                children.push_back(header_hash);
        }
        for (const auto& header_hash : children) {
            const auto orphan = orphan_batches_.find(header_hash);
            if (orphan == orphan_batches_.end())
                continue;
            auto held = std::move(orphan->second);
            orphan_batches_.erase(orphan);
            accept_batch_data(held.batch, held.peer);
        }
    }

    std::vector<std::string> ConsensusService::connected_validators() const {
        std::vector<std::string> result;
        if (node_.network() == nullptr)
            return result;
        const auto connected = node_.network()->active_connection_identifiers();
        for (const auto& validator : consensus_->engine().validators().active()) {
            if (validator.node_identifier != node_.node_identifier()
                && std::ranges::find(connected, validator.node_identifier) != connected.end())
                result.push_back(validator.node_identifier);
        }
        return result;
    }

    void ConsensusService::request_batch(const Proposal& proposal, std::string_view peer_identifier) {
        // A relayed proposal names its author, and an observer is connected to some validators only: the request
        // went nowhere about once a height. A connected validator holds the batch as well. A voter reaches the
        // author through the relay: the connected one often lacks a new block too. Eight voters behind one node
        // lost a view in four
        std::string target(peer_identifier);
        const auto  peers = node_.network() != nullptr ? node_.network()->active_connection_identifiers()
                                                       : std::vector<std::string> {};
        if (!active_validator() && std::ranges::find(peers, target) == peers.end()) {
            const auto connected = connected_validators();
            if (!connected.empty())
                target = connected.front();
        }
        send_batch_request(proposal, target);
    }

    void ConsensusService::send_batch_request(const Proposal& proposal, const std::string& target, bool whole) {
        const SectionBatchRequest request {
            .protocol_version = ProtocolVersion,
            .network_id       = proposal.header.network_id,
            .epoch            = proposal.header.epoch,
            .header_hash      = hash_header(proposal.header),
            .held = whole ? std::vector<std::uint32_t> {} : held_requests(proposal.batch, intent_pool_),
        };
        challenge_before_request(target);
        send_to_peer(request, MessageType::ConsensusBatchRequest, target, MessageStatus::Request);
    }

    void ConsensusService::ask_again_for_lowest_batch() {
        if (!lowest_seen_rank_.has_value())
            return;
        const auto& lowest = lowest_seen_rank_.value();
        const auto  found  = std::ranges::find_if(pending_proposals_, [&](const auto& item) {
            return item.second.header.view == lowest.view && item.second.proposer_id == lowest.proposer;
        });
        if (found == pending_proposals_.end() || consensus_->engine().has_batch(found->first))
            return;
        const auto now = std::chrono::steady_clock::now();
        if (late_batch_.header_hash != found->first) {
            late_batch_        = LateBatch { .header_hash = found->first };
            const auto* author = consensus_->engine().validators().find(lowest.proposer);
            if (author != nullptr)
                late_batch_.asked.insert(author->node_identifier);
        } else if (now - late_batch_.asked_at < std::chrono::milliseconds(LateBatchAskMs)) {
            return;
        }
        for (const auto& identifier : connected_validators()) {
            if (late_batch_.asked.insert(identifier).second) {
                late_batch_.asked_at = now;
                send_batch_request(found->second, identifier);
                return;
            }
        }
    }

    void ConsensusService::offer_proposal(const Proposal& proposal, std::string_view peer_identifier) {
        const auto& safety = consensus_->engine().safety_state();
        const auto  rank   = consensus_->engine().proposal_rank(proposal);
        if (!voting_enabled_ || !proposal_window_task_ || rank.empty() || proposal.header.view != safety.current_view
            || safety.last_voted_view >= proposal.header.view) {
            if (peer_identifier == node_.node_identifier()) {
                vote_for_own_proposal(proposal);
            } else {
                vote_for_proposal(proposal, peer_identifier);
            }
            return;
        }
        note_proposal_rank(proposal);
        if (proposal_candidate_.has_value() && proposal_candidate_.value().proposal.header.view == proposal.header.view) {
            if (rank < proposal_candidate_.value().rank) {
                proposal_candidate_ = ProposalCandidate { proposal, std::string(peer_identifier), rank };
            }
            return;
        }
        // An older candidate lost its view: nobody votes for it any more.
        proposal_candidate_ = ProposalCandidate { proposal, std::string(peer_identifier), rank };
        const auto window =
            consensus_->configuration().proposal_timeout_ms / ProposalWindowShare;
        // The window of a view that the others certified first was still armed: it closed the new one 160 ms after
        // the own block, and the vote went to it alone in 9 views of 283
        proposal_window_closes_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(window);
        proposal_window_task_->schedule_after(std::chrono::milliseconds(window));
    }

    void ConsensusService::note_proposal_rank(const Proposal& proposal) {
        if (proposal.header.view != consensus_->engine().safety_state().current_view) {
            return;
        }
        auto rank = consensus_->engine().proposal_rank(proposal);
        if (rank.empty()) {
            return;
        }
        if (!lowest_seen_rank_.has_value() || lowest_seen_rank_.value().view != proposal.header.view
            || rank < lowest_seen_rank_.value().rank) {
            lowest_seen_rank_ = SeenRank { proposal.header.view, std::move(rank), proposal.proposer_id };
        }
    }

    void ConsensusService::vote_for_candidate() {
        if (!consensus_ || !proposal_candidate_.has_value()) {
            return;
        }
        // The window of the view before fired while the certificate and the new block held the lock, and then
        // voted for that block 100 ms after it: cancelling the timer does not stop a handler that already waits
        if (const auto now = std::chrono::steady_clock::now(); now < proposal_window_closes_) {
            proposal_window_task_->schedule_after(proposal_window_closes_ - now);
            return;
        }
        // A lower rank of this view is still on its way or in validation: wait for it up to 4/5 of the view timeout
        const auto& waiting = proposal_candidate_.value();
        if (lowest_seen_rank_.has_value() && lowest_seen_rank_.value().view == waiting.proposal.header.view
            && lowest_seen_rank_.value().rank < waiting.rank
            && waiting.proposal.header.view == consensus_->engine().safety_state().current_view) {
            const auto limit = std::chrono::milliseconds(lower_rank_wait_ms(
                view_timeout_ms(consensus_->configuration(), consensus_->engine().timer_doublings())));
            if (std::chrono::steady_clock::now() - view_opened_ < limit) {
                // The votes split when a part of the nodes gives up on this block
                ask_again_for_lowest_batch();
                proposal_window_task_->schedule_after(std::chrono::milliseconds(ProposalPollMs));
                return;
            }
            eInfo("[Shadow] The proposal of {} in view {} was not ready in {} ms: the vote goes to {}",
                  lowest_seen_rank_.value().proposer.substr(0, 8),
                  waiting.proposal.header.view,
                  limit.count(),
                  waiting.proposal.proposer_id.substr(0, 8));
        }
        auto candidate = std::move(proposal_candidate_.value());
        proposal_candidate_.reset();
        if (candidate.proposal.header.view != consensus_->engine().safety_state().current_view) {
            return;
        }
        if (candidate.peer == node_.node_identifier()) {
            vote_for_own_proposal(candidate.proposal);
        } else {
            vote_for_proposal(candidate.proposal, candidate.peer);
        }
    }

    void ConsensusService::note_missed_vote(std::uint64_t view) const {
        const auto  now       = std::chrono::steady_clock::now();
        std::size_t pending   = 0;
        std::size_t validated = 0;
        for (const auto& [hash, proposal] : pending_proposals_) {
            if (proposal.header.view == view) {
                ++pending;
                validated += consensus_->engine().has_batch(hash) ? 1 : 0;
            }
        }
        std::string candidate = "none";
        if (proposal_candidate_.has_value() && proposal_candidate_->proposal.header.view == view) {
            candidate =
                fmt::format("{}, its window {} ms",
                            proposal_candidate_->proposal.proposer_id.substr(0, 8),
                            std::chrono::duration_cast<std::chrono::milliseconds>(proposal_window_closes_ - now)
                                .count());
        }
        eDebug(
            "[Shadow] View {} closed after {} ms without a vote here: {} of {} proposals validated, candidate {}, "
            "lowest rank seen {}",
            view,
            std::chrono::duration_cast<std::chrono::milliseconds>(now - view_opened_).count(),
            validated,
            pending,
            candidate,
            lowest_seen_rank_.has_value() && lowest_seen_rank_->view == view
                ? lowest_seen_rank_->proposer.substr(0, 8)
                : std::string("none"));
    }

    void ConsensusService::vote_for_own_proposal(const Proposal& proposal) {
        const auto self_vote = consensus_->engine().accept_proposal(proposal);
        if (!self_vote.has_value()) {
            if (self_vote.error() != ConsensusError::NotSelected) {
                eWarning("[Shadow] Proposer could not persist its vote: {}", std::to_underlying(self_vote.error()));
            }
            return;
        }
        const auto accepted = consensus_->engine().accept_vote(self_vote.value());
        if (!accepted.has_value()) {
            eWarning("[Shadow] Proposer could not accept its vote");
            return;
        }
        eInfo("[Shadow] Voted height {} view {} for own proposal at +{} ms",
              proposal.header.height,
              proposal.header.view,
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                    - view_opened_)
                  .count());
        if (accepted.value().certificate.has_value())
            apply_certificate(accepted.value().certificate.value(), true);
    }

    void ConsensusService::vote_for_proposal(const Proposal& proposal, std::string_view peer_identifier) {
        const auto header_hash = hash_header(proposal.header);
        if (proposal.header.height <= consensus_->engine().safety_state().finalized_height
            || consensus_->engine().certified(header_hash)) {
            pending_proposals_.erase(header_hash);
            return;
        }
        if (!voting_enabled_) {
            return;
        }
        const auto vote = consensus_->engine().accept_proposal(proposal);
        // Without a vote seat in the view the node keeps the block and only follows.
        if (!vote.has_value() && vote.error() == ConsensusError::NotSelected) {
            pending_proposals_.erase(header_hash);
            return;
        }
        if (!vote.has_value()) {
            const auto batch = consensus_->engine().batch_for(hash_header(proposal.header));
            if (batch.has_value() && !consensus_->engine().stage_batch(batch.value()).has_value()) {
                eCritical("[Shadow] Rejected proposal batch could not be persisted");
                pause_voting("a rejected proposal batch could not be persisted");
            }
            const auto& st   = consensus_->engine().safety_state();
            const auto  line = fmt::format(
                "[Shadow] Proposal {} at height {} view {} was not voted for: {} "
                 "(my: last voted view {}, current view {}, highest view {}, locked view {}, finalized {}) "
                 "at +{} ms",
                hash_header(proposal.header),
                proposal.header.height,
                proposal.header.view,
                std::to_underlying(vote.error()),
                st.last_voted_view,
                st.current_view,
                st.highest_certificate.has_value() ? st.highest_certificate.value().view : 0,
                st.locked_view,
                st.finalized_height,
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                      - view_opened_)
                    .count());
            // Every validator proposes and a node votes once a view: the other proposals of a voted view are
            // expected (2–14 a minute on each node) and hid the refusals that matter
            if (vote.error() == ConsensusError::UnsafeProposal && st.last_voted_view >= proposal.header.view) {
                eDebug("{}", line);
            } else if (const bool late = vote.error() == ConsensusError::UnsafeProposal
                                         && st.current_view > proposal.header.view;
                       late || catching_up()) {
                // A proposal of a view decided without this node came late: its missed vote is the whole story
                eLog("{}", line);
            } else {
                eWarning("{}", line);
            }
            return;
        }
        // Only the proposer makes the certificate, and the batch may have come from another validator
        const auto* proposer = consensus_->engine().validators().find(proposal.proposer_id);
        send_to_peer(vote.value(),
                     MessageType::ConsensusVote,
                     proposer != nullptr ? proposer->node_identifier : std::string(peer_identifier),
                     MessageStatus::NoStatus);
        eInfo("[Shadow] Voted height {} view {} for {} at +{} ms",
              proposal.header.height,
              proposal.header.view,
              proposal.proposer_id.substr(0, 8),
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                    - view_opened_)
                  .count());
        pending_proposals_.erase(header_hash);
        reset_timeout();
    }

    void ConsensusService::timeout_elapsed() {
        std::lock_guard lock(mutex_);
        // The timer of a view fired while a slow write held the lock and the next view opened: the handler that
        // waited gave the timeout vote of the new view 0.7 s into it, and this node had no vote there. The new
        // view has armed the timer again
        if (std::chrono::steady_clock::now() < timeout_due_) {
            return;
        }
        if (voting_paused_ && consensus_ && consensus_->engine().identity().has_value()) {
            // Retry whatever we could not finish, and only rejoin the vote if it
            // now goes through.
            catch_up_deferred_finalization();
            if (consensus_->configuration().mode != ShadowMode::Finality
                || reconcile_finalized_checkpoint().has_value()) {
                eInfo("[Shadow] Voting resumed after a transient failure");
                voting_enabled_ = true;
                voting_paused_  = false;
            } else if (timeout_task_) {
                arm_timeout(std::chrono::milliseconds(consensus_->configuration().proposal_timeout_ms));
                return;
            }
        }
        if (!consensus_ || !voting_enabled_ || !consensus_->engine().identity().has_value()
            || !consensus_->engine().safety_state().highest_certificate.has_value()) {
            if (consensus_ && consensus_->engine().identity().has_value() && !voting_enabled_ && !voting_paused_
                && !reported_stopped_pacemaker_) {
                reported_stopped_pacemaker_ = true;
                eWarning("[Shadow] Pacemaker stopped: voting is disabled for this validator");
            }
            return;
        }
        refresh_peer_authentication();
        const auto view = consensus_->engine().safety_state().current_view;
        const auto vote = consensus_->make_timeout_vote();
        if (!vote.has_value()) {
            const auto failure = std::pair { view, vote.error() };
            if (last_timeout_failure_ != failure) {
                last_timeout_failure_ = failure;
                eWarning("[Shadow] Cannot create a timeout vote for view {}: {}",
                         view,
                         std::to_underlying(vote.error()));
            }
            reset_timeout();
            return;
        }
        last_timeout_failure_.reset();
        // Without a timeout seat in the view the node only waits for the certificate of the others.
        if (vote.value().has_value()) {
            const auto accepted = consensus_->engine().accept_timeout_vote(vote.value().value());
            if (accepted.has_value() && accepted.value().has_value()
                && apply_timeout_certificate(accepted.value().value())) {
                send_to_validators(accepted.value().value(), MessageType::ConsensusTimeoutCertificate);
            }
            send_to_validators(vote.value().value(), MessageType::ConsensusTimeoutVote);
        }
        resend_missed_view_ends(std::chrono::steady_clock::now());
        queue_next_checkpoint();
        reset_timeout();
    }

    void ConsensusService::send_view_end(std::uint64_t view, const std::string& identifier) {
        // A validator drops it from an observer: after a restart a lagging validator got 2–4 such certificates a
        // minute from the consoles that follow the chain
        if (!consensus_->engine().identity().has_value()) {
            return;
        }
        const auto& state = consensus_->engine().safety_state();
        if (state.highest_certificate.has_value() && state.highest_certificate.value().view >= view) {
            send_to_peer(state.highest_certificate.value(),
                         MessageType::ConsensusCertificate,
                         identifier,
                         MessageStatus::NoStatus);
        }
        if (state.highest_timeout_certificate.has_value()
            && state.highest_timeout_certificate.value().view >= view) {
            send_to_peer(state.highest_timeout_certificate.value(),
                         MessageType::ConsensusTimeoutCertificate,
                         identifier,
                         MessageStatus::NoStatus);
        }
    }

    void ConsensusService::resend_missed_view_ends(std::chrono::steady_clock::time_point now) {
        const auto view  = consensus_->engine().safety_state().current_view;
        const auto quiet = std::chrono::milliseconds(
            view_timeout_ms(consensus_->configuration(), consensus_->engine().timer_doublings())
            + QuietValidatorMarginMs);
        for (const auto& validator : consensus_->engine().validators().active()) {
            const auto observed = observed_timeouts_.find(validator.validator_id);
            if (validator.node_identifier == node_.node_identifier() || observed == observed_timeouts_.end()
                || observed->second.view >= view
                || now - observed->second.resent.value_or(observed->second.seen) < quiet) {
                continue;
            }
            observed->second.resent = now;
            send_view_end(observed->second.view, validator.node_identifier);
        }
    }

    void ConsensusService::reset_timeout() {
        if (!timeout_task_ || !consensus_ || !voting_enabled_) {
            return;
        }
        const auto& configuration = consensus_->configuration();
        const auto  base          = view_timeout_ms(configuration, consensus_->engine().timer_doublings());
        const auto  jitter = std::hash<std::string> {}(node_.node_identifier()) % 251;
        arm_timeout(std::chrono::milliseconds(std::min(configuration.maximum_timeout_ms, base + jitter)));
    }

    void ConsensusService::arm_timeout(std::chrono::milliseconds delay) {
        timeout_due_ = std::chrono::steady_clock::now() + delay;
        timeout_task_->schedule_after(delay);
    }

    void ConsensusService::halt_voting() {
        voting_enabled_ = false;
        voting_paused_  = false;
        if (timeout_task_) {
            timeout_task_->cancel();
        }
    }

    void ConsensusService::pause_voting(std::string_view reason) {
        if (!voting_enabled_ && !voting_paused_) {
            return;
        }
        eWarning("[Shadow] Voting paused: {}", reason);
        voting_enabled_ = false;
        voting_paused_  = true;
        if (timeout_task_) {
            // Deliberately not cancelled: the pacemaker is what gets us back, and it
            // also drives peer re-authentication, which a halted node loses too.
            arm_timeout(
                std::chrono::milliseconds(consensus_ ? consensus_->configuration().proposal_timeout_ms : 4000));
        }
    }

    void ConsensusService::send_to_peer(const auto&        payload,
                                        MessageType        message_type,
                                        const std::string& identifier,
                                        MessageStatus      status) {
        if (send_relay(message_type, status, MessagePack::serialize(payload), identifier)) {
            return;
        }
        Responder responder(node_.network());
        responder.add_identifier(identifier);
        node_.network()->send_message(payload, message_type, SendMode::Focused, status, responder);
    }

    // The storage checks send their challenges from consensus_service_storage.cpp, a state start its requests from
    // state_start.cpp.
    template void ConsensusService::send_to_peer(const ShadowBootstrapRequest&,
                                                 MessageType,
                                                 const std::string&,
                                                 MessageStatus);
    template void ConsensusService::send_to_peer(const BaseStateRequest&,
                                                 MessageType,
                                                 const std::string&,
                                                 MessageStatus);
    template void ConsensusService::send_to_peer(const PackedChallenge&,
                                                 MessageType,
                                                 const std::string&,
                                                 MessageStatus);

    void ConsensusService::send_to_validators(const auto& payload, MessageType message_type) {
        send_to_validators(payload, message_type, MessageStatus::NoStatus);
    }

    void ConsensusService::send_to_validators(const auto&   payload,
                                              MessageType   message_type,
                                              MessageStatus status) {
        if (status == MessageStatus::NoStatus
            && send_relay(message_type, status, MessagePack::serialize(payload))) {
            return;
        }
        if (consensus_ && consensus_->engine().identity().has_value()) {
            for (const auto& validator : consensus_->engine().validators().active()) {
                if (validator.node_identifier != node_.node_identifier()) {
                    send_to_peer(payload, message_type, validator.node_identifier, status);
                }
            }
            return;
        }
        for (const auto& identifier :
             node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY)) {
            send_to_peer(payload, message_type, identifier, status);
        }
    }

    std::expected<std::vector<Transaction>, ConsensusError> ConsensusService::staged_ancestor_transactions(
        const QuorumCertificate&     parent,
        std::uint64_t                first_section,
        std::string*                 missing_ancestor,
        std::optional<std::uint64_t> applied_height) const {
        // Stored sections use decimal numbers even inside a legacy wire callback.
        WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
        if (!consensus_) {
            return std::unexpected(ConsensusError::NotReady);
        }

        std::vector<std::vector<Transaction>> ancestors;
        std::set<std::string>                 seen;
        auto                                  certificate = parent;
        auto                                  frontier    = first_section;
        const auto finalized = applied_height.value_or(consensus_->engine().safety_state().finalized_height);

        while (certificate.phase != Phase::Genesis && certificate.height > finalized) {
            if (certificate.header_hash.empty() || !seen.insert(certificate.header_hash).second
                || ancestors.size() == MaximumStagedAncestors) {
                return std::unexpected(ConsensusError::InvalidParent);
            }

            const auto staged   = consensus_->engine().batch_for(certificate.header_hash);
            const auto proposal = consensus_->engine().proposal_for(certificate.header_hash);
            // Not holding an ancestor's payload yet is a fetchable gap, not a broken
            // chain: report it as such so the caller can ask for that batch instead
            // of abandoning the whole branch.
            if (!staged.has_value() || !proposal.has_value()) {
                if (missing_ancestor != nullptr) {
                    *missing_ancestor = certificate.header_hash;
                }
                return std::unexpected(ConsensusError::DataUnavailable);
            }
            if (hash_header(proposal.value().header) != certificate.header_hash
                || proposal.value().header.height != certificate.height
                || staged.value().header_hash != certificate.header_hash
                || hash_batch_manifest(staged.value().manifest) != proposal.value().header.batch_root
                || staged.value().manifest.first_section > staged.value().manifest.last_section
                || staged.value().manifest.last_section == std::numeric_limits<std::uint64_t>::max()
                || staged.value().manifest.last_section + 1 != frontier) {
                return std::unexpected(ConsensusError::InvalidParent);
            }

            const auto& manifest = staged.value().manifest;
            if (manifest.payload_bytes > consensus_->configuration().maximum_batch_bytes
                || staged.value().sections.size() != manifest.last_section - manifest.first_section + 1
                || calculate_data_root(staged.value().sections) != manifest.data_root) {
                return std::unexpected(ConsensusError::InvalidParent);
            }
            std::uint64_t            expected_section = manifest.first_section;
            std::uint64_t            payload_bytes    = 0;
            std::vector<std::string> transaction_hashes;
            std::vector<Transaction> ancestor_transactions;
            for (const auto& [section_value, bytes] : staged.value().sections) {
                if (section_value != expected_section
                    || bytes.size() > consensus_->configuration().maximum_batch_bytes - payload_bytes) {
                    return std::unexpected(ConsensusError::InvalidParent);
                }
                payload_bytes += bytes.size();
                auto section = Json::deserialize<Section>(bytes);
                if (!section.has_value()) {
                    return std::unexpected(ConsensusError::InvalidParent);
                }
                const auto section_id = SectionId(section_value);
                section.value().id    = section_id;
                section.value().control.reset();
                if (Json::serialize(section.value()) != bytes
                    || std::ranges::any_of(section.value().transactions, [&](const auto& transaction) {
                           return transaction.section() != section_id;
                       })) {
                    return std::unexpected(ConsensusError::InvalidParent);
                }
                auto& decoded_transactions = section.value().transactions;
                while (!decoded_transactions.empty()) {
                    auto transaction = decoded_transactions.extract(decoded_transactions.begin());
                    transaction_hashes.push_back(consensus_transaction_hash(transaction.value()));
                    ancestor_transactions.push_back(std::move(transaction.value()));
                }
                ++expected_section;
            }
            if (payload_bytes != manifest.payload_bytes || transaction_hashes != manifest.transaction_hashes
                || calculate_transaction_root(transaction_hashes) != manifest.transaction_root) {
                return std::unexpected(ConsensusError::InvalidParent);
            }

            ancestors.push_back(std::move(ancestor_transactions));
            frontier    = staged.value().manifest.first_section;
            certificate = proposal.value().parent_certificate;
        }

        std::vector<Transaction> transactions;
        for (auto& ancestor : std::ranges::reverse_view(ancestors)) {
            for (auto& transaction : ancestor) {
                transactions.push_back(std::move(transaction));
            }
        }
        return transactions;
    }

    std::expected<std::set<Transaction>, ConsensusError> ConsensusService::staged_ancestors_for(
        const Proposal& proposal,
        std::string*    missing_ancestor) const {
        if (!consensus_) {
            return std::unexpected(ConsensusError::NotReady);
        }
        auto ancestry = staged_ancestor_transactions(proposal.parent_certificate,
                                                     proposal.batch.first_section,
                                                     missing_ancestor);
        if (!ancestry.has_value()) {
            return std::unexpected(ancestry.error());
        }
        return std::set<Transaction> { std::make_move_iterator(ancestry.value().begin()),
                                       std::make_move_iterator(ancestry.value().end()) };
    }

    std::expected<StateCommitmentV2, ConsensusError> ConsensusService::build_state_commitment(
        const SectionBatchData&  batch,
        std::string_view         section_root,
        std::uint64_t            height,
        const QuorumCertificate& parent) const {
        WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
        if (!consensus_) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        // The batch and the chain it extends decide the state; the local state a node reads it with is in the key
        // too, so that a node that catches up meanwhile builds it again
        const auto key = fmt::format("{}|{}|{}|{}|{}|{}|{}",
                                     hash_batch_manifest(batch.manifest),
                                     section_root,
                                     height,
                                     parent.header_hash,
                                     consensus_->engine().validators().document().epoch,
                                     consensus_->engine().safety_state().finalized_height,
                                     node_.dag()->cache().section().to_string());
        {
            std::lock_guard lock(kept_states_mutex_);
            const auto      kept = std::ranges::find(kept_states_, key, &KeptStateCommitment::key);
            if (kept != kept_states_.end()) {
                auto state                    = kept->state;
                state.validator_set_hash      = consensus_->engine().validators().hash();
                state.next_validator_set_hash = hash_validator_set(consensus_->next_validators());
                return state;
            }
        }
        auto state = compute_state_commitment(batch, section_root, height, parent);
        if (state.has_value()) {
            constexpr std::size_t KeptStates = 4;
            std::lock_guard       lock(kept_states_mutex_);
            kept_states_.push_back({ .key = key, .state = state.value() });
            if (kept_states_.size() > KeptStates) {
                kept_states_.pop_front();
            }
        }
        return state;
    }

    std::expected<StateCommitmentV2, ConsensusError> ConsensusService::compute_state_commitment(
        const SectionBatchData&  batch,
        std::string_view         section_root,
        std::uint64_t            height,
        const QuorumCertificate& parent) const {
        WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
        if (!consensus_ || batch.sections.empty() || section_root.empty()
            || batch.manifest.first_section > batch.manifest.last_section) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }

        std::string mining_root;
        if (consensus_->configuration().mode == ShadowMode::Finality) {
            const auto mining = project_mining_state(batch, parent);
            if (!mining.has_value())
                return std::unexpected(mining.error());
            mining_root = mining.value()->root;
        }

        const auto proof_samples = configured_proof_samples(consensus_->engine().validators().document().epoch);
        std::vector<std::string> proof_leaves;
        auto ancestry = staged_ancestor_transactions(parent, batch.manifest.first_section);
        if (!ancestry.has_value()) {
            return std::unexpected(ancestry.error());
        }

        std::vector<Transaction> transactions = std::move(ancestry.value());
        for (const auto& [section, bytes] : batch.sections) {
            auto decoded = Json::deserialize<Section>(bytes);
            if (!decoded.has_value() || section < batch.manifest.first_section
                || section > batch.manifest.last_section) {
                return std::unexpected(ConsensusError::InvalidRoot);
            }
            auto& decoded_transactions = decoded.value().transactions;
            while (!decoded_transactions.empty()) {
                if (proof_samples != 0) {
                    auto leaf = storage_proof_leaf(*decoded_transactions.begin());
                    if (leaf.has_value())
                        proof_leaves.push_back(std::move(leaf.value()));
                }
                transactions.push_back(
                    std::move(decoded_transactions.extract(decoded_transactions.begin()).value()));
            }
        }
        for (const auto& transaction : transactions) {
            if (transaction.type() == TransactionType::MiningSettlement) {
                const auto deltas = mining_settlement_deltas(transaction);
                if (!deltas.has_value())
                    return std::unexpected(deltas.error());
            } else if (transaction.type() == TransactionType::StakeRelease) {
                const auto deltas = stake_release_deltas(transaction);
                if (!deltas.has_value())
                    return std::unexpected(deltas.error());
            }
        }

        Balances balances;
        if (batch.manifest.first_section != 0) {
            // Without a balance cache the sum walks the whole chain on the thread that handles every message: a
            // restarted validator answered nothing for minutes. The cache rebuilds in the background meanwhile
            constexpr long long LongestUncachedWalk = 20'000;
            if (node_.dag()->cache().section() == BigNumber(-1)
                && SectionId(batch.manifest.first_section)
                       > node_.dag()->first_saved_section() + LongestUncachedWalk) {
                return std::unexpected(ConsensusError::DataUnavailable);
            }
            // Of every account, not of those in the index of this node: a transfer to an account that half of the
            // validators had not heard of split their roots, and the chain stood until they met
            balances = node_.dag()->calculate_every_balance(SectionId(batch.manifest.first_section - 1));
        }
        // Replay the certified-but-unfinalized ancestors first: their spends are not
        // in the canonical balances above, and our own batch is only valid relative
        // to the state they produced.
        const auto ordered = Contracts::execution_order(transactions);
        for (const auto* transaction : ordered) {
            node_.dag()->cache().process_transaction(*transaction, balances);
        }
        std::vector<std::pair<std::string, std::string>> account_state;
        account_state.reserve(balances.size());
        for (const auto& [key, balance] : balances) {
            if (balance == 0) {
                continue;
            }
            account_state.emplace_back(key.first.to_string() + ':' + key.second.to_string(), balance.to_string());
        }

        const auto account_nonces = advance_nonces(committed_nonces_, transactions);
        if (!account_nonces.has_value())
            return std::unexpected(account_nonces.error());
        const auto balance_rows = static_cast<std::ptrdiff_t>(account_state.size());
        for (const auto& [actor, nonce] : account_nonces.value()) {
            if (nonce != 0)
                account_state.emplace_back("@nonce:" + actor.to_string(), std::to_string(nonce));
        }
        // Both lists come in their order: the cached root needs one list in the order of the keys
        std::ranges::inplace_merge(account_state, account_state.begin() + balance_rows);
        if (!std::ranges::is_sorted(account_state))
            std::ranges::sort(account_state);

        // Tokens come from the DAG like contracts do. The registry vector is written after
        // finality and replicated through ExDFS, so validators saw different rows of it.
        std::map<std::string, std::string>           contract_state;
        std::map<std::string, std::string>           contract_owners;
        std::map<std::string, std::string>           token_state;
        ExtraChain::Contracts::ContractCatalogFilter filter { .limit = 100 };
        do {
            const auto page = node_.dag()->cache().list_contracts(filter);
            for (const auto& summary : page.items) {
                if (summary.section < batch.manifest.first_section) {
                    contract_state.insert_or_assign(summary.contract_id, contract_state_value(summary));
                    contract_owners.insert_or_assign(summary.contract_id, summary.owner_id);
                }
                if (ExtraChain::Contracts::is_system_token_kind(summary.kind)
                    && summary.deploy_section < batch.manifest.first_section) {
                    token_state.insert_or_assign(summary.contract_id,
                                                 token_registry_state_value(summary.owner_id,
                                                                            summary.contract_id,
                                                                            summary.kind,
                                                                            summary.language,
                                                                            summary.deploy_transaction_hash,
                                                                            summary.deploy_section));
                }
            }
            filter.cursor = page.next_cursor;
        } while (filter.cursor.has_value());
        for (const auto& imported : node_.dag()->cache().token_imports()) {
            const auto section = imported.section.to_int();
            if (section.has_value() && section.value() >= 0
                && static_cast<std::uint64_t>(section.value()) < batch.manifest.first_section) {
                token_state.insert_or_assign(imported.token_id.to_string(),
                                             token_registry_state_value(imported.owner_id.to_string(),
                                                                        imported.contract_id.to_string(),
                                                                        imported.kind,
                                                                        imported.language,
                                                                        imported.transaction_hash,
                                                                        static_cast<std::uint64_t>(
                                                                            section.value())));
            }
        }

        for (const auto* ordered_transaction : ordered) {
            const auto& transaction = *ordered_transaction;
            if (!is_contract_transaction(transaction.type()) || !transaction.meta().has_value()) {
                continue;
            }
            const auto metadata = Json::deserialize<ContractTransactionData>(transaction.meta().value());
            const auto section  = transaction.section().to_int();
            if (!metadata.has_value() || !section.has_value() || metadata.value().schema != 4) {
                return std::unexpected(ConsensusError::InvalidRoot);
            }
            const auto contract_id = transaction.receiver().to_string();
            auto       owner_id    = transaction.sender().to_string();
            if (transaction.type() != TransactionType::ContractDeploy) {
                const auto owner = contract_owners.find(contract_id);
                if (owner == contract_owners.end()) {
                    return std::unexpected(ConsensusError::InvalidRoot);
                }
                owner_id = owner->second;
            }
            contract_state.insert_or_assign(contract_id,
                                            contract_state_value(owner_id,
                                                                 metadata.value(),
                                                                 transaction.hash(),
                                                                 static_cast<std::uint64_t>(section.value())));
            contract_owners.insert_or_assign(contract_id, owner_id);
            if (ExtraChain::Contracts::is_system_token_kind(metadata.value().kind)
                && (transaction.type() == TransactionType::ContractDeploy
                    || (transaction.type() == TransactionType::ContractCall
                        && metadata.value().method == "import_legacy"
                        && metadata.value().legacy_migration.has_value()
                        && completes_legacy_import(metadata.value().legacy_migration.value())))) {
                const auto token_id = metadata.value().legacy_migration.has_value()
                                          ? metadata.value().legacy_migration.value().legacy_token_id
                                          : contract_id;
                token_state.insert_or_assign(token_id,
                                             token_registry_state_value(transaction.sender().to_string(),
                                                                        contract_id,
                                                                        metadata.value().kind,
                                                                        metadata.value().language,
                                                                        transaction.hash(),
                                                                        static_cast<std::uint64_t>(
                                                                            section.value())));
            }
            for (const auto& transition : metadata.value().transitions) {
                const auto owner = contract_owners.find(transition.contract_id);
                if (owner == contract_owners.end()) {
                    return std::unexpected(ConsensusError::InvalidRoot);
                }
                contract_state.insert_or_assign(transition.contract_id,
                                                contract_state_value(owner->second,
                                                                     transition,
                                                                     transaction.hash(),
                                                                     static_cast<std::uint64_t>(section.value())));
            }
        }

        std::string  previous_state_commitment;
        ProofHistory previous_proof_history;
        if (parent.phase == Phase::Genesis) {
            if (consensus_->engine().epoch_bootstrap().has_value()) {
                previous_state_commitment =
                    consensus_->engine().epoch_bootstrap().value().previous_state_commitment;
            }
        } else {
            const auto parent_proposal = consensus_->engine().proposal_for(parent.header_hash);
            if (!parent_proposal.has_value()) {
                return std::unexpected(ConsensusError::InvalidParent);
            }
            previous_state_commitment = parent_proposal.value().header.state_commitment;
            if (proof_samples != 0) {
                previous_proof_history = parent_proposal.value().state.proof_history;
                if (previous_proof_history.samples != proof_samples)
                    return std::unexpected(ConsensusError::InvalidProof);
            }
        }
        ProofHistory proof_history;
        if (proof_samples != 0) {
            auto projected = extend_proof_history(previous_proof_history, proof_samples, proof_leaves);
            if (!projected.has_value())
                return std::unexpected(projected.error());
            proof_history = std::move(projected.value());
        }

        return StateCommitmentV2 {
            .protocol_version          = ProtocolVersion,
            .network_id                = consensus_->engine().validators().document().network_id,
            .epoch                     = consensus_->engine().validators().document().epoch,
            .height                    = height,
            .previous_state_commitment = std::move(previous_state_commitment),
            .section_root              = std::string(section_root),
            .account_state_root        = account_root_.root(account_state),
            .contract_state_root       = segmented_state_root("contracts", state_entries(contract_state)),
            .token_registry_root       = segmented_state_root("tokens", state_entries(token_state)),
            .mining_state_root         = std::move(mining_root),
            .validator_set_hash        = consensus_->engine().validators().hash(),
            .next_validator_set_hash   = hash_validator_set(consensus_->next_validators()),
            .proof_history             = std::move(proof_history),
        };
    }

    std::expected<void, ConsensusError> ConsensusService::validate_proposal(const Proposal& proposal,
                                                                            std::string*    missing_ancestor) {
        if (!consensus_ || proposal.batch.payload_bytes > consensus_->configuration().maximum_batch_bytes) {
            return std::unexpected(ConsensusError::DataTooLarge);
        }
        const auto stored = consensus_->engine().batch_for(hash_header(proposal.header));
        if (stored.has_value()) {
            auto ancestors = staged_ancestors_for(proposal, missing_ancestor);
            if (!ancestors.has_value()) {
                return std::unexpected(ancestors.error());
            }
            const auto valid = node_.dag()->validate_shadow_batch(proposal,
                                                                  stored.value(),
                                                                  consensus_->configuration().maximum_batch_bytes,
                                                                  std::move(ancestors.value()));
            if (!valid.has_value()) {
                return valid;
            }
            const auto state = build_state_commitment(stored.value(),
                                                      proposal.header.section_root,
                                                      proposal.header.height,
                                                      proposal.parent_certificate);
            const auto commitment = check_state_commitment(state, proposal);
            if (!commitment.has_value()) {
                return commitment;
            }
            return admit_batch_intents(proposal, stored.value());
        }

        auto local = node_.dag()->build_shadow_batch(SectionId(proposal.batch.first_section),
                                                     SectionId(proposal.batch.last_section),
                                                     hash_header(proposal.header),
                                                     proposal.batch.parent_time);
        if (!local.has_value()) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
        if (hash_batch_manifest(local.value().manifest) != proposal.header.batch_root) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
        auto ancestors = staged_ancestors_for(proposal, missing_ancestor);
        if (!ancestors.has_value()) {
            return std::unexpected(ancestors.error());
        }
        const auto valid = node_.dag()->validate_shadow_batch(proposal,
                                                              local.value(),
                                                              consensus_->configuration().maximum_batch_bytes,
                                                              std::move(ancestors.value()));
        if (!valid.has_value()) {
            return std::unexpected(valid.error());
        }
        const auto state = build_state_commitment(local.value(),
                                                  proposal.header.section_root,
                                                  proposal.header.height,
                                                  proposal.parent_certificate);
        const auto commitment = check_state_commitment(state, proposal);
        if (!commitment.has_value()) {
            return commitment;
        }
        const auto admitted = admit_batch_intents(proposal, local.value());
        if (!admitted.has_value()) {
            return admitted;
        }
        // The engine also calls this check before it keeps a new proposal, and it cannot store the batch
        // of an unknown proposal. A received proposal is checked again after that.
        if (!consensus_->engine().proposal_for(local.value().header_hash).has_value()) {
            return {};
        }
        auto& engine = consensus_->engine();
        if (voting_enabled_ || (!engine.identity().has_value() && !engine.certified(local.value().header_hash))) {
            return engine.stage_batch_for_vote(std::move(local.value()));
        }
        return engine.stage_batch(std::move(local.value()));
    }

    std::expected<std::vector<Transaction>, ConsensusError> ConsensusService::unapplied_ancestor_transactions(
        const QuorumCertificate& parent,
        std::uint64_t            first_section,
        std::string*             missing_ancestor) const {
        const auto applied = consensus_->configuration().mode == ShadowMode::Finality
                                 ? std::optional<std::uint64_t> { applied_checkpoint_.has_value()
                                                                      ? applied_checkpoint_.value().height
                                                                      : 0 }
                                 : std::nullopt;
        return staged_ancestor_transactions(parent, first_section, missing_ancestor, applied);
    }

    std::expected<std::map<ActorId, std::uint64_t>, ConsensusError> ConsensusService::staged_nonces_for(
        const QuorumCertificate& parent,
        std::uint64_t            first_section,
        std::string*             missing_ancestor) const {
        const auto ancestors = unapplied_ancestor_transactions(parent, first_section, missing_ancestor);
        if (!ancestors.has_value())
            return std::unexpected(ancestors.error());
        return advance_nonces(committed_nonces_, ancestors.value());
    }

    std::expected<std::map<ActorId, std::uint64_t>, ConsensusError> ConsensusService::local_nonce_frontier(
        std::string* missing_ancestor) const {
        if (!consensus_) {
            if (light_snapshot_.has_value())
                return committed_nonces_;
            return std::unexpected(ConsensusError::NotReady);
        }
        auto        nonces  = committed_nonces_;
        const auto& highest = consensus_->engine().safety_state().highest_certificate;
        if (consensus_->configuration().mode == ShadowMode::Finality && highest.has_value()
            && highest.value().phase != Phase::Genesis) {
            const auto certificate_hash = hash_certificate(highest.value());
            if (nonce_frontier_.has_value() && nonce_frontier_.value().certificate_hash == certificate_hash)
                return nonce_frontier_.value().nonces;
            const auto proposal = consensus_->engine().proposal_for(highest.value().header_hash);
            if (!proposal.has_value()) {
                if (missing_ancestor != nullptr)
                    *missing_ancestor = highest.value().header_hash;
                return std::unexpected(ConsensusError::DataUnavailable);
            }
            if (proposal.value().batch.last_section
                >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                return std::unexpected(ConsensusError::InvalidHeight);
            const auto staged =
                staged_nonces_for(highest.value(), proposal.value().batch.last_section + 1, missing_ancestor);
            if (!staged.has_value())
                return std::unexpected(staged.error());
            nonces = staged.value();
            // Certified payloads are immutable; retain only their checked nonce frontier.
            nonce_frontier_ = NonceFrontier { certificate_hash, nonces };
            known_nonce_frontier_ = nonces;
        }
        return nonces;
    }

    std::expected<void, ConsensusError> ConsensusService::restore_pending_intents() {
        if (pending_intents_restored_)
            return { };
        if ((!consensus_ && !light_snapshot_.has_value()) || !intent_store_)
            return std::unexpected(ConsensusError::NotReady);
        // Observers can restart with certified headers but no unfinalized payloads.
        // Keep their pending requests on disk until the certified nonce frontier is known.
        std::string missing_ancestor;
        const auto  nonce_frontier = local_nonce_frontier(&missing_ancestor);
        if (!nonce_frontier.has_value()) {
            if (nonce_frontier.error() == ConsensusError::DataUnavailable && !missing_ancestor.empty())
                request_ancestor_batch(missing_ancestor, {});
            return std::unexpected(nonce_frontier.error());
        }
        const auto pending_intents = intent_store_->load_pending();
        if (!pending_intents.has_value())
            return std::unexpected(pending_intents.error());
        IntentPool               restored_pool;
        std::vector<std::string> expired_intents;
        for (const auto& envelope : pending_intents.value()) {
            const auto certified = nonce_frontier.value().find(envelope.intent.sender);
            if (certified != nonce_frontier.value().end() && envelope.intent.account_nonce <= certified->second)
                continue;
            const auto actor = node_.actor_index()->read_actor(envelope.intent.sender, ActorGetType::NoRequest);
            if (!actor.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            const auto accepted = restored_pool.submit(envelope,
                                                       Utils::to_base64(actor.value().key().public_key()),
                                                       committed_nonces_[envelope.intent.sender],
                                                       intent_height());
            // A kept request the pool no longer takes is dropped, whatever the reason: it expired, or its
            // nonce is out of reach of what this node has applied. Returned as an error, it stopped the
            // activation of a node that reads the chain from the start again, and such a node never reaches
            // the height at which the request would expire
            if (!accepted.has_value())
                expired_intents.push_back(hash_intent(envelope.intent));
        }
        if (!expired_intents.empty()) {
            const auto expired = intent_store_->expire(expired_intents);
            if (!expired.has_value())
                return std::unexpected(expired.error());
        }
        intent_pool_              = std::move(restored_pool);
        pending_intents_restored_ = true;
        return { };
    }

    std::expected<void, ConsensusError> ConsensusService::expire_pending_intents(
        const std::map<ActorId, std::uint64_t>& nonces) {
        if (!intent_store_ || (!consensus_ && !light_snapshot_.has_value()))
            return std::unexpected(ConsensusError::NotReady);
        if (!consensus_) {
            const auto expired = intent_pool_.expired_uncommitted(intent_height(), committed_nonces_);
            if (!expired.empty()) {
                const auto stored = intent_store_->expire(expired);
                if (!stored.has_value())
                    return std::unexpected(stored.error());
                intent_pool_.erase(expired);
            }
            return {};
        }
        // A certified batch can lose to another one certified at the same height in a later view, and
        // either may be finalized. Expiring a request by the highest certificate freed its nonce for a new
        // request while the other batch, which carried it, was finalized, so the new one was rejected.
        // With finality, a request expires only once its last height is applied.
        const bool finality = consensus_->configuration().mode == ShadowMode::Finality;
        const auto applied  = applied_checkpoint_.has_value() ? applied_checkpoint_.value().height : 0;
        const auto expired  = finality ? intent_pool_.expired_uncommitted(applied + (applied != UINT64_MAX),
                                                                          committed_nonces_)
                                       : intent_pool_.expired_uncommitted(intent_height(), nonces);
        if (!expired.empty()) {
            const auto stored = intent_store_->expire(expired);
            if (!stored.has_value())
                return std::unexpected(stored.error());
            intent_pool_.erase(expired);
        }
        return { };
    }

    std::expected<std::uint64_t, ConsensusError> ConsensusService::next_local_nonce(const ActorId& sender) {
        const auto restored = restore_pending_intents();
        if (!restored.has_value())
            return std::unexpected(restored.error());
        auto nonces = local_nonce_frontier();
        // A certificate or a finality proof often arrives before its batch, so on a busy node the exact
        // frontier was missing for a minute and local requests could not be made at all. The last known
        // one is safe: the pool keeps every local request until its height is applied.
        if (!nonces.has_value() && nonces.error() == ConsensusError::DataUnavailable)
            nonces = known_nonce_frontier_;
        if (!nonces.has_value())
            return std::unexpected(nonces.error());
        const auto expired = expire_pending_intents(nonces.value());
        if (!expired.has_value())
            return std::unexpected(expired.error());
        const auto found = nonces.value().find(sender);
        const auto committed = committed_nonces_.find(sender);
        return intent_pool_.next_nonce(sender,
                                       committed == committed_nonces_.end() ? 0 : committed->second,
                                       found == nonces.value().end() ? 0 : found->second);
    }

    std::expected<bool, ConsensusError> ConsensusService::repair_local_nonce_gap(const Actor<KeyPrivate>& sender) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || consensus_->configuration().mode != ShadowMode::Finality)
            return std::unexpected(ConsensusError::NotReady);
        const auto nonce = next_local_nonce(sender.id());
        if (!nonce.has_value())
            return std::unexpected(nonce.error());
        if (!intent_pool_.has_pending_after(sender.id(), nonce.value()))
            return false;
        const auto height = intent_height();
        if (height > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - 64)
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto intent =
            make_intent(TransactionIntentV2 { .network_id =
                                                  consensus_->engine().validators().document().network_id,
                                              .sender               = sender.id(),
                                              .receiver             = sender.id(),
                                              .amount               = "0",
                                              .operation            = IntentOperation::Cancel,
                                              .account_nonce        = nonce.value(),
                                              .valid_after_height   = height,
                                              .expires_after_height = height + 64 },
                        "",
                        sender);
        if (!intent.has_value())
            return std::unexpected(intent.error());
        const auto accepted = accept_intent({ intent.value(), "" }, true);
        if (!accepted.has_value())
            return std::unexpected(accepted.error());
        return true;
    }

    bool ConsensusService::has_unfinalized_intents() const {
        if (!consensus_) {
            return false;
        }
        const auto& state = consensus_->engine().safety_state();
        if (!state.highest_certificate.has_value()) {
            return false;
        }
        auto certificate = state.highest_certificate.value();
        while (certificate.phase != Phase::Genesis && certificate.height > state.finalized_height) {
            const auto proposal = consensus_->engine().proposal_for(certificate.header_hash);
            if (!proposal.has_value()) {
                return true;
            }
            if (!proposal.value().batch.transaction_hashes.empty()) {
                return true;
            }
            certificate = proposal.value().parent_certificate;
        }
        return false;
    }

    std::expected<std::vector<std::pair<IntentEnvelope, IntentReceipt>>, ConsensusError> ConsensusService::
        finalized_intents(const Proposal&         proposal,
                          const SectionBatchData& batch,
                          AccountBalances*        touched) const {
        std::vector<std::pair<IntentEnvelope, IntentReceipt>> result;
        WireFormat::Scope                                     canonical_scope(WireFormat::Mode::Canonical);
        for (const auto& [section, bytes] : batch.sections) {
            const auto decoded = Json::deserialize<Section>(bytes);
            if (!decoded.has_value()) {
                return std::unexpected(ConsensusError::InvalidIntent);
            }
            std::uint32_t position = 0;
            for (const auto& transaction : decoded.value().transactions) {
                if (touched != nullptr) {
                    node_.dag()->cache().apply_transaction_delta(transaction, *touched);
                }
                if (!transaction.consensus_intent().has_value()) {
                    ++position;
                    continue;
                }
                const auto envelope = intent_from_transaction(transaction);
                if (!envelope.has_value()) {
                    return std::unexpected(envelope.error());
                }
                // A failed contract request, a transfer beyond the balance or a request the mining state refused
                // uses its nonce, so its sender can continue.
                const bool refused = transaction.type() == TransactionType::TransferRejected;
                const bool failed  = is_rejection(transaction.type());
                result.emplace_back(envelope.value(),
                                    IntentReceipt {
                                        .intent_hash = hash_intent(envelope.value().intent),
                                        .status      = failed ? IntentStatus::Rejected : IntentStatus::Finalized,
                                        .consensus_height = proposal.header.height,
                                        .dag_section      = section,
                                        .position         = position,
                                        .error            = refused ? ConsensusError::InsufficientFunds
                                                            : transaction.type() == TransactionType::MiningRejected
                                                                ? ConsensusError::InvalidProof
                                                            : failed ? ConsensusError::InvalidIntent
                                                                     : ConsensusError::NotReady,
                                    });
                ++position;
            }
        }
        return result;
    }

    // All of them at once: with one per try each provider delayed the first blocks of an epoch by 40 to 80 ms
    void ConsensusService::set_aside_mining_requests(const std::map<std::string, ConsensusError>& requests) {
        const auto  now     = std::chrono::steady_clock::now();
        std::size_t waiting = 0;
        for (const auto& [request, error] : requests) {
            // A new epoch starts again from its last final block, under the certified blocks that admitted a
            // proof: every provider's proof came before its window and was refused for good. It waits a little
            if (!refused_requests_.contains(request)
                && mining_request_waits(waiting_mining_requests_, request, error, now)) {
                deferred_contract_intents_.insert_or_assign(request, now + std::chrono::seconds(1));
                ++waiting;
                continue;
            }
            // A refused request goes in the next batch as refused and uses its nonce, so the next requests of its
            // sender do not wait for it to expire; one refused before that passes now goes in as it is
            if (refused_requests_.erase(request) == 0) {
                if (refused_requests_.size() > MaximumRefusedRequests)
                    refused_requests_.clear();
                refused_requests_.insert(request);
            }
            eInfo("[Shadow] The mining state refused request {}: {}", request, std::to_underlying(error));
        }
        if (waiting != 0) {
            eDebug("[Shadow] The mining state takes {} requests not yet", waiting);
        }
        if (intent_batch_task_) {
            intent_batch_task_->schedule_earlier(std::chrono::milliseconds(25));
        }
    }

    // A batch that this leader can neither build nor prove names no culprit, and every leader holds the same
    // requests: the network made no more heights, so the request never expired. Half of them wait each time, until
    // one is left alone. A lasting failure refuses it here; for a missing dependency it waits longer each time
    void ConsensusService::set_aside_failing_requests(const std::vector<std::string>& requests,
                                                      ConsensusError                  error) {
        const bool own_failure = error == ConsensusError::InvalidRoot || error == ConsensusError::InvalidIntent
                                 || error == ConsensusError::InvalidProof || error == ConsensusError::InvalidNonce
                                 || error == ConsensusError::InvalidSignature
                                 || error == ConsensusError::DataTooLarge;
        if (requests.empty() || catching_up() || (!own_failure && error != ConsensusError::DataUnavailable))
            return;
        const auto now = std::chrono::steady_clock::now();
        if (requests.size() > 1) {
            for (std::size_t index = requests.size() / 2; index < requests.size(); ++index)
                deferred_contract_intents_.insert_or_assign(requests[index], now + std::chrono::seconds(3));
        } else if (own_failure && intent_store_ && intent_store_->reject(requests, error).has_value()) {
            eWarning("[Shadow] Request {} stops every batch with it ({}): refused",
                     requests.front(),
                     std::to_underlying(error));
            intent_pool_.erase(requests);
            failing_requests_.erase(requests.front());
        } else {
            if (failing_requests_.size() > MaximumRefusedRequests)
                failing_requests_.clear();
            const auto waits = std::min(++failing_requests_[requests.front()], 6U);
            deferred_contract_intents_.insert_or_assign(requests.front(),
                                                        now + std::chrono::seconds(10U << waits));
            eInfo("[Shadow] Request {} waits for what it depends on", requests.front());
        }
        if (intent_batch_task_)
            intent_batch_task_->schedule_earlier(std::chrono::milliseconds(25));
    }

    bool ConsensusService::evict_unprovable_intents(const Proposal& proposal, const SectionBatchData& batch) {
        const auto ancestors = staged_ancestors_for(proposal);
        if (!ancestors.has_value()) {
            // A broken ancestor chain is a consensus problem; blaming intents for it
            // would evict valid work.
            return true;
        }
        std::vector<Transaction> refused;
        const auto               unprovable =
            node_.dag()->unprovable_batch_transactions(batch, ancestors.value(), &refused);
        // An expired request leaves its mark here: the set is cleared when it gets large
        if (refused_requests_.size() > MaximumRefusedRequests)
            refused_requests_.clear();
        // A transfer beyond the balance goes in the batch as refused: it uses its nonce on every node, and the
        // sender learns it from finality
        for (const auto& transaction : refused) {
            const auto envelope = intent_from_transaction(transaction);
            if (envelope.has_value())
                refused_requests_.insert(hash_intent(envelope.value().intent));
        }
        bool                     rebuild = !refused.empty();
        std::vector<std::string> rejected;
        rejected.reserve(unprovable.size());
        for (const auto& transaction : unprovable) {
            if (!transaction.consensus_intent().has_value()) {
                continue;
            }
            const auto envelope = intent_from_transaction(transaction);
            if (!envelope.has_value()) {
                continue;
            }
            // The balance covers a transfer refused before, so it goes in as it is
            if (transaction.type() == TransactionType::TransferRejected) {
                rebuild = refused_requests_.erase(hash_intent(envelope.value().intent)) > 0 || rebuild;
                continue;
            }
            rejected.push_back(hash_intent(envelope.value().intent));
        }
        if (rejected.empty()) {
            if (!rebuild)
                return false;
            pending_checkpoints_.erase(proposal.batch.last_section);
            pending_batches_.erase(proposal.batch.last_section);
            eInfo("[Shadow] {} transfers beyond the balance go in as refused; batch for section {} will be rebuilt",
                  refused.size(),
                  proposal.batch.last_section);
            queue_next_checkpoint();
            return true;
        }
        if (!intent_store_) {
            eCritical("[Shadow] Cannot persist rejection receipts because the intent store is unavailable");
            halt_voting();
            return true;
        }
        const auto stored = intent_store_->reject(rejected, ConsensusError::InvalidIntent);
        if (!stored.has_value()) {
            eCritical("[Shadow] Could not persist rejection receipts for {} intents: {}",
                      rejected.size(),
                      std::to_underlying(stored.error()));
            halt_voting();
            return true;
        }
        intent_pool_.erase(rejected);
        // The staged batch would keep re-proposing the same rejected intents; drop it
        // so the next queue_next_checkpoint materializes a fresh one without them.
        pending_checkpoints_.erase(proposal.batch.last_section);
        pending_batches_.erase(proposal.batch.last_section);
        eWarning("[Shadow] Evicted {} unprovable intents; batch for section {} will be rebuilt",
                 rejected.size(),
                 proposal.batch.last_section);
        queue_next_checkpoint();
        return true;
    }

    std::expected<void, ConsensusError> ConsensusService::admit_batch_intents(const Proposal&         proposal,
                                                                              const SectionBatchData& batch) {
        WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
        const auto finalized = finalized_intents(proposal, batch);
        if (!finalized.has_value()) {
            return std::unexpected(finalized.error());
        }
        std::size_t                       system_records = 0;
        std::set<TransactionType>         record_types;
        for (const auto& [_, bytes] : batch.sections) {
            const auto section = Json::deserialize<Section>(bytes);
            if (!section.has_value())
                return std::unexpected(ConsensusError::InvalidIntent);
            for (const auto& transaction : section.value().transactions) {
                if (!is_system_record(transaction.type()))
                    continue;
                ++system_records;
                if (!record_types.insert(transaction.type()).second || !verify_mining_transaction(transaction))
                    return std::unexpected(ConsensusError::InvalidProof);
            }
        }
        if (proposal.header.height >= consensus_->configuration().activation_height
            && finalized.value().size() + system_records != proposal.batch.transaction_hashes.size()) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        auto nonces = staged_nonces_for(proposal.parent_certificate, proposal.batch.first_section);
        if (!nonces.has_value())
            return std::unexpected(nonces.error());
        // Every request carries the time of the parent block; the engine checks the batch's copy of it.
        std::vector<Transaction> transactions;
        for (const auto& [_, bytes] : batch.sections) {
            auto section = Json::deserialize<Section>(bytes);
            if (!section.has_value())
                return std::unexpected(ConsensusError::InvalidIntent);
            for (const auto& transaction : section.value().transactions) {
                if (transaction.consensus_intent().has_value()
                    && transaction.timestamp() != proposal.batch.parent_time)
                    return std::unexpected(ConsensusError::InvalidProposalTime);
                transactions.push_back(transaction);
            }
        }
        const auto next_nonces = advance_nonces(std::move(nonces.value()), transactions);
        if (!next_nonces.has_value())
            return std::unexpected(next_nonces.error());
        for (const auto& [envelope, _] : finalized.value()) {
            if (envelope.intent.operation == IntentOperation::EpochChange)
                return std::unexpected(ConsensusError::InvalidIntent);
            if (envelope.intent.network_id != consensus_->engine().validators().document().network_id)
                return std::unexpected(ConsensusError::InvalidNetwork);
            if (proposal.header.height < envelope.intent.valid_after_height
                || proposal.header.height > envelope.intent.expires_after_height)
                return std::unexpected(ConsensusError::IntentExpired);
            const auto maximum_metadata = is_contract_operation(envelope.intent.operation)
                                              ? MaximumContractMetadataBytes
                                              : IntentPoolLimits {}.maximum_metadata_bytes;
            if (envelope.metadata.size() > maximum_metadata)
                return std::unexpected(ConsensusError::DataTooLarge);
            const auto actor = node_.actor_index()->read_actor(envelope.intent.sender, ActorGetType::NoRequest);
            if (!actor.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            if (!verify_intent(envelope, Utils::to_base64(actor.value().key().public_key())))
                return std::unexpected(ConsensusError::InvalidIntent);
        }
        if (!belongs_to_ledger(proposal) && !finalized.value().empty()) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        return {};
    }

    std::expected<ValidatorSet, ConsensusError> ConsensusService::after_next_validators(
        const Proposal& last) const {
        const auto& start = consensus_->start();
        const auto& next        = consensus_->next_validators();
        const auto initialized = initialize_mining_state();
        if (!initialized.has_value()) {
            return std::unexpected(initialized.error());
        }
        if (finalized_mining_.value().header_hash != hash_header(last.header)) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        auto rotation = derive_safe_epoch_rotation(
            start, consensus_->engine().validators().document(), next, last, finalized_mining_.value().state);
        if (!rotation.has_value())
            return std::unexpected(rotation.error());
        if (rotation.value().carried)
            eWarning("[Shadow] Epoch {} carries {} stake-backed participants from epoch {}",
                     next.epoch + 1,
                     rotation.value().validators.validators.size(),
                     next.epoch);
        if (rotation.value().validators.rules_version > next.rules_version)
            eWarning("[Shadow] Epoch {} moves to consensus rules {}",
                     next.epoch + 1,
                     rotation.value().validators.rules_version);
        return std::move(rotation.value().validators);
#else
        const auto& state = finalized_mining_.value().state;
        auto        set =
            derive_next_participants(start, consensus_->engine().validators().document(), next, last, state);
        if (!set.has_value())
            return set;
        // The last block's own state is final now. When the stake state gives nobody, the participants
        // stay, so that the network does not stop.
        if (stake_participants(state, next.epoch + 1, last.header.logical_time).empty())
            eWarning(
                "[Shadow] The stake state gives no participant for epoch {} (bootstrap epochs {}, no proven "
                "storage): the {} participants of epoch {} stay, and stake entries and exits do not change them",
                next.epoch + 1,
                state.stake.bootstrap_epochs,
                next.validators.size(),
                next.epoch);
        // The accounts of this epoch say which rules their nodes know; the epoch after the next one can move up
        if (set.value().rules_version > next.rules_version)
            eWarning("[Shadow] Epoch {} moves to consensus rules {}: two thirds of the weight know them{}",
                     next.epoch + 1,
                     set.value().rules_version,
                     set.value().rules_version > RulesVersion ? "; this build does not, update the node" : "");
        return set;
#endif
    }

    bool ConsensusService::rules_known_locked() const {
        if (!consensus_)
            return true;
        const auto rules = consensus_->engine().validators().document().rules_version;
        if (rules <= RulesVersion)
            return true;
        eCritical("[Shadow] Epoch {} runs consensus rules {} and this build knows {}: it follows without voting "
                  "until the node is updated",
                  consensus_->engine().validators().document().epoch,
                  rules,
                  RulesVersion);
        return false;
    }

    std::uint32_t ConsensusService::epoch_rules_version() const {
        std::lock_guard lock(mutex_);
        return consensus_ ? consensus_->engine().validators().document().rules_version : 1;
    }

    std::expected<bool, ConsensusError> ConsensusService::start_due_epoch() {
        const auto& safety = consensus_->engine().safety_state();
        if (safety.finalized_height == 0) {
            return false;
        }
        const auto proofs = consensus_->engine().finality_proofs_after(safety.finalized_height - 1, 1);
        if (!proofs.has_value()) {
            return std::unexpected(proofs.error());
        }
        if (proofs.value().size() != 1) {
            return false;
        }
        const auto& last = proofs.value().front().finalized_proposal;
        if (last.header.last_height != last.header.height
            || last.header.epoch != consensus_->engine().validators().document().epoch) {
            return false;
        }
        auto after_next = after_next_validators(last);
        // Heights become final in groups: the last block of the epoch can be final before its own mining state is
        // installed, which halted three of four participants for good at the end of epoch 1. Its checkpoint retries
        if (!after_next.has_value() && after_next.error() == ConsensusError::DataUnavailable) {
            return false;
        }
        if (!after_next.has_value()) {
            return std::unexpected(after_next.error());
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        return consensus_->start_next_epoch(std::move(after_next.value()), &finalized_mining_.value().state);
#else
        return consensus_->start_next_epoch(std::move(after_next.value()));
#endif
    }

    std::expected<bool, ConsensusError> ConsensusService::advance_epoch() {
        const auto started = start_due_epoch();
        if (!started.has_value()) {
            request_epoch_repair();
            halt_voting();
            eCritical("[Shadow] The next epoch could not start: error {}; voting halted",
                      std::to_underlying(started.error()));
            return std::unexpected(started.error());
        }
        if (!started.value()) {
            return false;
        }
        if (consensus_->engine().identity().has_value()) {
            const auto* local =
                consensus_->engine().validators().find(consensus_->engine().identity().value().validator_id);
            if (local == nullptr || local->node_identifier != node_.node_identifier()) {
                return std::unexpected(ConsensusError::InvalidValidator);
            }
        }
        authenticator_  = std::make_unique<PeerAuthenticator>(consensus_->engine().validators(),
                                                             consensus_->engine().identity());
        request_challenges_.clear();
        // The new authenticator knows no peer: a node without a pacemaker dropped every batch until it reconnected
        for (const auto& identifier :
             node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY)) {
            challenge_peer(identifier, false);
        }
        voting_enabled_ = consensus_->engine().identity().has_value() && rules_known_locked();
        voting_paused_  = false;
        latest_proposal_.reset();
        latest_certificate_.reset();
        latest_timeout_certificate_.reset();
        observed_timeouts_.clear();
        pending_checkpoints_.clear();
        pending_batches_.clear();
        pending_proposals_.clear();
        orphan_batches_.clear();
        reset_timeout();
        eInfo("[Shadow] Started epoch {} at height {} with {} participants",
              consensus_->engine().validators().document().epoch,
              consensus_->engine().genesis_certificate().height + 1,
              consensus_->engine().validators().active().size());
        keep_base_state();
        return true;
    }

} // namespace ExtraChain::Consensus
