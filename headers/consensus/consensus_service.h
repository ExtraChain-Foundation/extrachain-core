/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/signals2/connection.hpp>

#include "consensus/peer_authenticator.h"
#include "consensus/balance_snapshot.h"
#include "consensus/base_state.h"
#include "consensus/batch_body.h"
#include "consensus/mining_replay.h"
#include "consensus/relay_fetches.h"
#include "consensus/relay_transport.h"
#include "consensus/intent_store.h"
#include "consensus/shadow_consensus.h"
#include "consensus/state_root_cache.h"
#include "consensus/storage_checks.h"
#include "runtime/event.h"
#include "runtime/deadline_task.h"

class Responder;
enum class MessageType;
enum class MessageStatus;

namespace ExtraChain::Core {
    class ExtraChainNode;
}

namespace ExtraChain::Consensus {
    struct ThinEpochV1;
    struct ThinState;


    // A full page that continues our finalized height: the height to ask the next page from before
    // this one is applied, so the reply travels while the page is validated.
    EXTRACHAIN_EXPORT std::optional<std::uint64_t> pipelined_sync_height(const ShadowSyncResponse& response,
                                                                         std::uint64_t finalized_height);
    // How long after a view opens a vote still waits for a proposal of a lower rank that is still in validation
    EXTRACHAIN_EXPORT std::uint64_t lower_rank_wait_ms(std::uint64_t view_timeout_ms);
    // Whether a proposal rank beats another: a proposer without a seat has no rank and never wins
    EXTRACHAIN_EXPORT bool lower_rank(std::string_view rank, std::string_view other);
    // Whether the vote of another participant ends the window of this node's candidate: it is for the candidate,
    // and no lower rank seen in the view is waited for
    EXTRACHAIN_EXPORT bool vote_ends_window(std::string_view vote_header,
                                            std::string_view candidate_header,
                                            std::string_view candidate_rank,
                                            std::string_view lowest_seen_rank);
    // A mining request that the state of a leader refused with `error`: true while it waits instead of being refused
    EXTRACHAIN_EXPORT bool mining_request_waits(
        std::map<std::string, std::chrono::steady_clock::time_point>& first_refusals,
        const std::string&                                            request,
        ConsensusError                                                error,
        std::chrono::steady_clock::time_point                         now);

    class EXTRACHAIN_EXPORT ConsensusService {
        friend class ConsensusStateTestFixture;

    public:
        explicit ConsensusService(Core::ExtraChainNode& node, std::filesystem::path directory = "consensus");
        ~ConsensusService();

        ConsensusService(const ConsensusService&)            = delete;
        ConsensusService& operator=(const ConsensusService&) = delete;

        std::expected<bool, ConsensusError> activate(const ActorId& network_id);
        std::expected<void, ConsensusError> prepare_observer_bootstrap(const ActorId& network_id);
        void                                deactivate();
        // Before a planned stop: no new proposal, and the view of the last one ends here. The votes of a view go
        // to the author of its best block, and a node that left with them cost the network a timeout
        void leave();
        // While deactivated: a client whose DAG starts again from nothing drops the full state derived before,
        // its own and the one the light client wrote; the documents and the light state stay
        std::expected<void, ConsensusError> reset_full_state();
        // While deactivated: a client that left mining drops the full state; the light one does not read it
        std::expected<void, ConsensusError> drop_full_files();

        void receive_network_message(MessageType        type,
                                     MessageStatus      status,
                                     const std::string& serialized,
                                     const Responder&   responder,
                                     std::string_view   peer_identifier);

        [[nodiscard]] bool should_drop_duplicate_relay(std::string_view serialized) const;

        void receive_challenge(const AuthenticationChallenge& challenge, const Responder& responder);
        void receive_authentication(const AuthenticationResponse& response, std::string_view peer_identifier);
        void receive_proposal(const Proposal& proposal, std::string_view peer_identifier);
        void receive_vote(const Vote& vote, std::string_view peer_identifier);
        void receive_certificate(const QuorumCertificate& certificate, std::string_view peer_identifier);
        void receive_timeout_vote(const TimeoutVote& vote, std::string_view peer_identifier);
        void receive_timeout_certificate(const TimeoutCertificate& certificate, std::string_view peer_identifier);
        void receive_batch_request(const SectionBatchRequest& request,
                                   const Responder&           responder,
                                   std::string_view           peer_identifier);
        void remember_rejected_batch(const std::string& header_hash, std::uint64_t finalized);
        void receive_batch_data(SectionBatchBody body, std::string_view peer_identifier);
        void receive_sync_request(const ShadowSyncRequest& request,
                                  const Responder&         responder,
                                  std::string_view         peer_identifier);
        void receive_sync_response(const ShadowSyncResponse& response, std::string_view peer_identifier);
        void receive_bootstrap_request(const ShadowBootstrapRequest& request,
                                       const Responder&              responder,
                                       std::string_view              peer_identifier);
        // A new full node that begins with a signed state holds the sync of the chain until it is in
        [[nodiscard]] bool state_start_running();
        // Asks the next peer when the last one is silent
        void drive_state_start();
        void receive_base_state_request(const BaseStateRequest& request,
                                        const Responder&        responder,
                                        std::string_view        peer_identifier);
        void receive_base_state_chunk(BaseStateChunk chunk, std::string_view peer_identifier);
        void receive_intent(const IntentEnvelope& envelope, std::string_view peer_identifier = {});
        void receive_intent_offer(const std::vector<std::string>& hashes, std::string_view peer);
        void receive_intent_request(const std::vector<std::string>& hashes, std::string_view peer);
        void receive_storage_challenge(const PackedChallenge& challenge, const Responder& responder);
        void receive_storage_answer(const PackedAnswer& answer);

        std::expected<std::string, ConsensusError> submit_intent(const IntentEnvelope& envelope);
        // Allocate a nonce and sign under the submission lock, including concurrent local mining work.
        std::expected<std::string, ConsensusError> submit_local_intent(TransactionIntentV2      intent,
                                                                       std::string              metadata,
                                                                       const Actor<KeyPrivate>& sender);
        std::expected<IntentEnvelope, ConsensusError> submit_local_intent_envelope(
            TransactionIntentV2      intent,
            std::string              metadata,
            const Actor<KeyPrivate>& sender);
        // The key of a sender this device signs for, or nothing while its profile is not open
        using LocalSigner = std::function<std::optional<Actor<KeyPrivate>>(const ActorId&)>;
        // A transfer of this device whose nonce another device of the account took is signed again with a free
        // nonce; it fails for good only when the balance no longer covers it or its last height passes
        void replace_displaced_intents(const LocalSigner& signer);
        [[nodiscard]] std::vector<IntentEnvelope>  ready_intents(std::size_t maximum_count,
                                                                 std::size_t maximum_bytes) const;
        [[nodiscard]] std::expected<std::optional<IntentReceipt>, ConsensusError> intent_receipt(
            std::string_view intent_hash);
        std::expected<void, ConsensusError> finalize_intents(
            const std::vector<std::pair<IntentEnvelope, IntentReceipt>>& finalized,
            std::optional<AppliedCheckpoint>                             checkpoint = std::nullopt);

        // The changes after the height that the client holds, or the whole list
        std::expected<LightAnswer, ConsensusError> balance_snapshot(
            const LightSnapshotRequestV1& request = {}) const;
        // The balances of an answer with changes, on top of the ones held here. The next request asks for the
        // whole list when they do not fit
        std::expected<BalanceSnapshotV2, std::string> complete_light_answer(LightAnswer answer);
        std::expected<void, std::string>           accept_balance_snapshot(const BalanceSnapshotV2& snapshot);
        [[nodiscard]] LightSnapshotRequestV1 light_snapshot_request() const;
        [[nodiscard]] std::optional<std::uint64_t> verified_light_section() const;
        // A light client gets no balances pushed: whether it should ask for a snapshot now
        [[nodiscard]] bool light_refresh_due();
        // A snapshot came within the last minute
        [[nodiscard]] bool                   light_snapshot_recent() const;
        bool                                 watch_light_contract(const ActorId& contract);
        std::expected<Contracts::ContractRecord, Contracts::ContractFailure> light_contract(
            std::string_view contract_id) const;
        Contracts::ContractCatalogPage light_contracts(const Contracts::ContractCatalogFilter& filter) const;
        // The user looks at the contracts: for a minute the requests name the wallets that can own one
        void ask_light_contracts();

        [[nodiscard]] bool                                       native_mining_enabled() const;
        [[nodiscard]] std::expected<MiningState, ConsensusError> finalized_mining_state() const;
        // Preview the next section for local proof work; this does not commit state or issue coins.
        [[nodiscard]] std::expected<MiningState, ConsensusError> mining_work_state() const;
        std::expected<std::string, ConsensusError> submit_mining_request(IntentOperation          operation,
                                                                         std::string              metadata,
                                                                         const Actor<KeyPrivate>& provider);
        // Same, validated against a work state the caller already built under this
        // consensus progress. Building one per request replays the parent batch again.
        std::expected<std::string, ConsensusError> submit_mining_request(IntentOperation          operation,
                                                                         std::string              metadata,
                                                                         const Actor<KeyPrivate>& provider,
                                                                         const MiningState&       work);
        // Fill an unused local nonce before already signed pending requests. No asset effect.
        std::expected<bool, ConsensusError> repair_local_nonce_gap(const Actor<KeyPrivate>& sender);
        [[nodiscard]] bool verify_mining_transaction(const Transaction& transaction) const;
        // The epoch of the running committee, 0 before the activation
        [[nodiscard]] std::uint64_t epoch() const;
        [[nodiscard]] bool active() const noexcept;
        /**
         * @brief True while Finality documents are installed but the local DAG cannot start them yet.
         *
         * A node that stopped before the activation boundary receives the documents with its
         * update. Until it holds the legacy history up to the boundary it must not take later
         * sections without finality proofs or send legacy transactions.
         */
        [[nodiscard]] bool activation_pending() const noexcept;
        // A full node that has no genesis section yet cannot activate, but the installed documents already say
        // up to which section it may take history without proofs. Without that bound it took the whole chain
        void note_pending_activation();
        /** @brief The last legacy section that a pending activation needs, if one is pending. */
        [[nodiscard]] std::optional<std::uint64_t> pending_activation_boundary() const noexcept;
        /** @brief The first section that installed Finality documents govern, pending or active */
        [[nodiscard]] std::optional<std::uint64_t> activation_section() const noexcept;
        /**
         * @brief Send again the pending intents that this process submitted.
         *
         * A Full node sends an intent once. A send can be lost, for example while the node
         * still follows the committee after a start, and the intent then waits until it expires.
         */
        void               resend_local_intents();
        // Asks a validator again when the final height has not moved for a minute or final heights lack batches
        void               retry_stalled_sync();
        [[nodiscard]] bool waiting_for_start() const noexcept {
            return waiting_for_start_.load();
        }
        // Called on the node serial executor at login and on the sync timer.
        bool prepare_pinned_start();
        // An observer asks for and checks the batch of a candidate once a certificate or a later block names it: a
        // phone took about three candidates a height and applied one. On in the applications, off on nodes; empty
        // is that
        void set_deferred_candidates(std::optional<bool> enabled);
        [[nodiscard]] bool voting() const noexcept;
        [[nodiscard]] bool controls_section(std::uint64_t section) const;
        // No honest history ends above this section
        [[nodiscard]] std::optional<std::uint64_t> latest_possible_section() const;
        // The last final block is older than a moment: this node catches up
        [[nodiscard]] bool behind_network() const;
        [[nodiscard]] bool requires_intent_v2() const noexcept;
        bool               repair_section(std::uint64_t section);
        [[nodiscard]] std::expected<std::optional<TransactionInclusionProofV1>, ConsensusError>
                           transaction_inclusion_proof(std::string_view transaction_hash) const;
        [[nodiscard]] bool verify_transaction_inclusion_proof(const TransactionInclusionProofV1& proof) const;
        [[nodiscard]] ConsensusMetricsSnapshot                                       metrics() const noexcept;
        [[nodiscard]] Core::Event<const FinalizedCheckpoint&>&                       finalized_event() noexcept;
        [[nodiscard]] Core::Event<const ShadowBootstrapResponse&, std::string_view>& bootstrap_event() noexcept;

        // The system account of the node enters the participants with its own signed deposit. No
        // permission is necessary: each node checks the deposit by the stake rules. The first deposit
        // makes the vote and VRF keys of the node (consensus/identity.msgpack). The stake gives weight
        // from the epoch after the next one. The applications call these three.
        std::expected<std::string, ConsensusError> submit_stake_deposit(std::string amount);
        // The stake goes back to the account after the evidence period.
        std::expected<std::string, ConsensusError> submit_stake_exit();
        // The stake of the system account of this node in the final state, with its weight in the next
        // set. Nothing without a stake or before the consensus starts.
        [[nodiscard]] std::optional<StakeStatus> stake_status() const;
        // The consensus rules of the current epoch; above RulesVersion this build follows without voting and mining
        [[nodiscard]] std::uint32_t epoch_rules_version() const;

    private:
        struct RelayContext {
            std::string validator_id;
            std::string node_identifier;
            std::string request_id;
        };
        RelayTransport              relay_transport_;
        RelayFetches                relay_fetches_;
        std::optional<RelayContext> relay_context_;
        std::optional<std::string>  authenticated_sender(std::string_view identifier) const;
        void                        receive_relay(const RelayEnvelope& envelope, std::string_view peer_identifier);
        bool send_relay(MessageType type, MessageStatus status, std::string payload, std::string destination = {});
        void forward_relay(const RelayEnvelope& envelope, const RelayDelivery& delivery);
        void send_envelope(const RelayEnvelope& envelope, const std::vector<std::string>& peers);
        void receive_relay_offer(const RelayOffer& offer, std::string_view peer_identifier);
        void receive_relay_request(const std::vector<std::string>& ids, std::string_view peer_identifier);
        void request_offered_relays();
        void dispatch_message(MessageType        type,
                              MessageStatus      status,
                              const std::string& serialized,
                              const Responder&   responder,
                              std::string_view   peer_identifier);
        void                                peer_connected(const std::string& identifier);
        void                                challenge_peer(const std::string& identifier, bool reset_existing);
        void                                refresh_peer_authentication();
        void                                challenge_before_request(const std::string& identifier);
        void                                checkpoint_ready(std::uint64_t section);
        void                                queue_next_checkpoint();
        bool apply_certificate(const QuorumCertificate& certificate, bool announce = false);
        /// Applies a certificate that came inside another message, if it is new. Asks the peer for the
        /// block when this node does not have it.
        void learn_certificate(const QuorumCertificate& certificate, std::string_view peer_identifier);
        [[nodiscard]] std::optional<ShadowSyncResponse> make_sync_response(const ShadowSyncRequest& request) const;
        /// Adds the certified blocks above the last final one from a sync response.
        void learn_certified_blocks(const ShadowSyncResponse& response, std::string_view peer_identifier);
        std::expected<void, ConsensusError> apply_finality_proof(const FinalityProof& proof);
        std::expected<void, ConsensusError> reconcile_finalized_checkpoint();
        // Stages the batches of final heights this node lacks, checked against its own proofs, and replays them.
        void recover_missing_batches(const ShadowSyncResponse& response, std::string_view peer_identifier);
        bool                                apply_timeout_certificate(const TimeoutCertificate& certificate);
        void                                propose_checkpoint();
        void                                discard_stale_checkpoints(std::uint64_t next_section);
        void request_batch(const Proposal& proposal, std::string_view peer_identifier);
        void send_batch_request(const Proposal& proposal, const std::string& target, bool whole = false);
        // The block with the lowest rank of the view is still missing when the window closes: asks the next
        // validator
        void ask_again_for_lowest_batch();
        // The other validators this node is connected to, by their node identifiers
        [[nodiscard]] std::vector<std::string> connected_validators() const;
        /// Stop voting over a failure that may pass — a write that did not land, a
        /// checkpoint we could not apply yet. Unlike halt_voting() the pacemaker
        /// keeps running, so the node retries instead of needing a restart.
        void pause_voting(std::string_view reason);
        /// Apply one finalized checkpoint: reconcile it with the DAG in finality
        /// mode, publish it otherwise. Returns false when the checkpoint could not
        /// be applied and voting had to stop.
        bool apply_finalized_checkpoint(const FinalizedCheckpoint& checkpoint);
        /// Drive checkpoints that were deferred for missing data to completion.
        void catch_up_deferred_finalization();
        /// Request a missing ancestor from one validator, rotating peers on retry.
        void request_ancestor_batch(const std::string& header_hash, std::string_view peer_identifier);
        // An observer pulls each batch and certificate it misses: for it this is the normal path, not a fault
        [[nodiscard]] bool active_validator() const;
        // A kept batch can be tried again only here. Its sender was checked when the batch came, and a
        // relayed message proves its sender only then.
        void accept_batch_data(const SectionBatchData& batch,
                               std::string_view        peer_identifier,
                               bool                    needed = false);
        void keep_orphan_batch(const SectionBatchData& batch, std::string_view peer_identifier);
        void retry_orphan_children(const std::string& parent_hash);
        void request_sync_from(std::string_view             peer_identifier,
                               bool                         page_progress = false,
                               std::optional<std::uint64_t> after_height  = std::nullopt,
                               bool                         routine       = false);
        void vote_for_proposal(const Proposal& proposal, std::string_view peer_identifier);
        // Keeps the proposal while the window of its view is open, or votes at once after it.
        void offer_proposal(const Proposal& proposal, std::string_view peer_identifier);
        // Keeps the lowest rank of the view as the proposal arrives, before its batch is fetched and validated.
        void note_proposal_rank(const Proposal& proposal);
        void vote_for_candidate();
        // Why a view that others closed has no vote of this node: such votes were lost without a trace
        void note_missed_vote(std::uint64_t view) const;
        void vote_for_own_proposal(const Proposal& proposal);
        void timeout_elapsed();
        void reset_timeout();
        void arm_timeout(std::chrono::milliseconds delay);
        // Sends the certificates that ended the peer's view. Nothing else sends them again.
        void send_view_end(std::uint64_t view, const std::string& identifier);
        // Sends them to validators whose last timeout vote is for an earlier view and older than a whole
        // view timeout (see observed_timeouts_).
        void resend_missed_view_ends(std::chrono::steady_clock::time_point now);
        void halt_voting();
        void send_to_peer(const auto&        payload,
                          MessageType        message_type,
                          const std::string& identifier,
                          MessageStatus      status);
        void send_to_validators(const auto& payload, MessageType message_type);
        void send_to_validators(const auto& payload, MessageType message_type, MessageStatus status);
        [[nodiscard]] std::expected<void, ConsensusError> validate_proposal(
            const Proposal& proposal,
            std::string*    missing_ancestor = nullptr);
        [[nodiscard]] std::expected<StateCommitmentV2, ConsensusError> build_state_commitment(
            const SectionBatchData&  batch,
            std::string_view         section_root,
            std::uint64_t            height,
            const QuorumCertificate& parent) const;
        [[nodiscard]] std::expected<StateCommitmentV2, ConsensusError> compute_state_commitment(
            const SectionBatchData&  batch,
            std::string_view         section_root,
            std::uint64_t            height,
            const QuorumCertificate& parent) const;
        /// \p missing_ancestor, when given, receives the header hash of the first
        /// ancestor whose batch we simply do not hold yet. Absent data and corrupt
        /// data both break the walk, but only the former is worth another request.
        [[nodiscard]] std::expected<std::vector<Transaction>, ConsensusError> staged_ancestor_transactions(
            const QuorumCertificate&     parent,
            std::uint64_t                first_section,
            std::string*                 missing_ancestor = nullptr,
            std::optional<std::uint64_t> applied_height   = std::nullopt) const;
        /// The certified transactions that this node has not applied yet.
        [[nodiscard]] std::expected<std::vector<Transaction>, ConsensusError> unapplied_ancestor_transactions(
            const QuorumCertificate& parent,
            std::uint64_t            first_section,
            std::string*             missing_ancestor = nullptr) const;
        /// Ancestors as a set, ready for the DAG's balance proofs. An empty set means
        /// the parent is already canonical; a broken ancestor chain is an error, not
        /// an empty set, so a proposal is never accepted on a silently weaker check.
        [[nodiscard]] std::expected<std::set<Transaction>, ConsensusError> staged_ancestors_for(
            const Proposal& proposal,
            std::string*    missing_ancestor = nullptr) const;
        std::expected<std::map<ActorId, std::uint64_t>, ConsensusError> staged_nonces_for(
            const QuorumCertificate& parent,
            std::uint64_t            first_section,
            std::string*             missing_ancestor = nullptr) const;
        [[nodiscard]] std::expected<std::map<ActorId, std::uint64_t>, ConsensusError> local_nonce_frontier(
            std::string* missing_ancestor = nullptr) const;
        std::expected<void, ConsensusError>                                           restore_pending_intents();
        std::expected<void, ConsensusError> expire_pending_intents(const std::map<ActorId, std::uint64_t>& nonces);
        [[nodiscard]] std::expected<std::uint64_t, ConsensusError> next_local_nonce(const ActorId& sender);
        [[nodiscard]] bool                         has_unfinalized_intents() const;
        std::expected<std::string, ConsensusError> accept_intent(
            const IntentEnvelope&                   envelope,
            bool                                    broadcast,
            std::optional<IntentStore::LocalIntent> local = std::nullopt);
        // To every full peer but \p source, which sent it
        void               share_intent(const IntentEnvelope& envelope, std::string_view source = {});
        [[nodiscard]] bool holds_intent(const std::string& hash) const;
        void               request_intents(const std::vector<std::string>& hashes, const std::string& peer);
        void               retry_intent_fetches();
        void replace_displaced(const IntentStore::DisplacedIntent&       displaced,
                               const std::optional<Actor<KeyPrivate>>& signer);
        [[nodiscard]] std::expected<void, ConsensusError> admit_request(const IntentEnvelope& envelope) const;
        // What the transfers of a sender that are not final yet take from its balance of the token
        [[nodiscard]] BigNumberFloat                      pending_transfer_total(const ActorId&   sender,
                                                                                 const ActorId&   token,
                                                                                 std::string_view except_signature) const;
        // touched takes the balances that the transactions of the batch change
        [[nodiscard]] std::expected<std::vector<std::pair<IntentEnvelope, IntentReceipt>>, ConsensusError>
        finalized_intents(const Proposal&         proposal,
                          const SectionBatchData& batch,
                          AccountBalances*        touched = nullptr) const;
        [[nodiscard]] std::expected<void, ConsensusError> admit_batch_intents(const Proposal&         proposal,
                                                                              const SectionBatchData& batch);
        // Returns false when no request of the batch is to blame by itself
        bool evict_unprovable_intents(const Proposal& proposal, const SectionBatchData& batch);
        // Requests that the mining state refuses, with the error of each
        void set_aside_mining_requests(const std::map<std::string, ConsensusError>& requests);
        void set_aside_failing_requests(const std::vector<std::string>& requests, ConsensusError error);
        // The participants of the epoch after next, from the stake state of the last block of the epoch.
        // False, with the reason in the log, when the epoch runs rules newer than this build: the node then
        // follows without voting. Called with the service mutex held
        [[nodiscard]] bool rules_known_locked() const;
        [[nodiscard]] std::expected<ValidatorSet, ConsensusError> after_next_validators(
            const Proposal& last) const;
        // Starts the next epoch when the last block of the current one is final. True when it started.
        std::expected<bool, ConsensusError> start_due_epoch();
        // The same, and the node forgets the votes and blocks of the epoch that ended.
        std::expected<bool, ConsensusError> advance_epoch();
        [[nodiscard]] std::uint64_t         intent_height() const noexcept;

        // True when the page was the last one
        bool accept_light_history(const BootstrapHistoryPageV1& page, std::string_view peer_identifier);
        // Asks three peers at most every five seconds, or at once the one that sent a good page
        void request_light_history(std::string_view answered = {});
        // The final blocks of this epoch name other next participants than this node took: peers send the start
        // of the epoch again. Checked at most every five seconds.
        void request_epoch_repair();
        void repair_epoch_start(const BootstrapHistoryPageV1& page);
        std::expected<LightClientVerifier, ConsensusError> load_light_verifier() const;
        std::expected<void, ConsensusError>                activate_light(const ActorId& expected_network = {});
        std::expected<void, std::string> apply_light_snapshot(const BalanceSnapshotV2& snapshot, bool persist);

        // Storage checks: consensus_service_storage.cpp.
        struct StorageWork;
        void start_storage_work();
        void stop_storage_work();
        void storage_tick();
        void plan_storage_work(std::chrono::steady_clock::time_point steady, bool periodic, bool catching_up);
        void receive_storage_readiness(const PackedReadiness& notice,
                                       const ActorId&         authenticated_origin,
                                       std::string_view       peer_identifier);
        [[nodiscard]] std::optional<std::pair<ActorId, StakeEntry>> own_stake(const MiningState& state) const;
        std::expected<std::string, ConsensusError> submit_storage_request(IntentOperation operation,
                                                                          std::string     metadata);
        std::shared_ptr<Core::DeadlineTask>        storage_task_;

        struct MiningSnapshot {
            std::string header_hash;
            MiningState state;
            MSGPACK_DEFINE(header_hash, state)
        };
        // The state after a batch and its root. All checks of the same batch share it.
        struct MiningProjection {
            MiningState state;
            std::string root;
        };
        using SharedMiningState = std::shared_ptr<const MiningProjection>;
        std::expected<const LightClientVerifier*, ConsensusError> mining_verifier() const;
        std::expected<FinalityProof, ConsensusError>              mining_finality(std::uint64_t section) const;
        std::expected<void, ConsensusError>                       initialize_mining_state() const;
        std::expected<std::shared_ptr<const MiningState>, ConsensusError> mining_state_for(
            const QuorumCertificate& parent,
            std::size_t              depth = 0) const;
        // The finalized proposal's batch: stored, or rebuilt from the installed DAG after pruning. A proposal of a past
        // epoch comes from the store of that epoch.
        std::optional<SectionBatchData> finalized_batch(const Proposal& proposal, SafetyStore* past = nullptr) const;
        std::expected<SharedMiningState, ConsensusError> project_mining_state(const SectionBatchData&  batch,
                                                                              const QuorumCertificate& parent,
                                                                              std::size_t depth = 0) const;
        // Stores the state already projected for this proof and checked against its
        // signed mining_state_root; projecting it a second time replays the batch again.
        std::expected<void, ConsensusError> persist_mining_state(const FinalityProof& proof, MiningState state);
        std::expected<std::optional<Transaction>, ConsensusError> next_mining_settlement(
            const MiningState&       state,
            const QuorumCertificate& parent,
            std::uint64_t            first_section) const;
        /// See MiningFinalityReader. Only the last three blocks of the branch of `parent` count.
        std::expected<std::optional<FinalityProof>, ConsensusError> branch_finality(
            const QuorumCertificate& parent,
            std::uint64_t            section) const;
        mutable std::optional<LightClientVerifier> mining_verifier_;
        // The last state commitments with their inputs: the proposals of a height carry the same batch, and a node
        // built its state again for each of them and for its own, three to four times a height
        struct KeptStateCommitment {
            std::string       key;
            StateCommitmentV2 state;
        };
        mutable std::mutex                      kept_states_mutex_;
        mutable std::deque<KeptStateCommitment> kept_states_;
        mutable std::optional<MiningSnapshot>      finalized_mining_;
        // The section of the mining state on disk: a start replays from it, through the epochs after it
        mutable std::optional<std::uint64_t> saved_mining_section_;
        // Past epoch files, once an epoch: an app keeps the last two, a full node compacts the older ones
        void                                  tidy_past_epochs();
        std::uint64_t                         tidied_epoch_ = 0;
        // The files of the epochs before this one were compacted since the start of the node
        std::uint64_t                         tidied_before_ = 0;
        std::chrono::steady_clock::time_point next_tidy_ {};
        std::shared_ptr<std::atomic<bool>>    tidy_running_ = std::make_shared<std::atomic<bool>>(false);

        // The way of a new full node to a signed state: the starts of all epochs first, then the state of the last
        struct StateStart {
            StartDocumentV1                       document;
            std::string                           hash;
            StagedHistory                          history;
            std::uint64_t                         began_ms = 0;
            // The last epoch of a node that was away, zero for a new one
            std::uint64_t                         own_epoch = 0;
            std::chrono::steady_clock::time_point began;
            bool                                  history_done = false;
            BaseStateDownload                     download {};
            // The one that was asked last, empty when no answer is due
            std::string                           peer {};
            std::chrono::steady_clock::time_point asked {};
            // No answer is due between two parts of a state
            bool                                  waiting = false;
            // When this peer got its turn, and what it sent since
            std::chrono::steady_clock::time_point peer_since {};
            std::uint64_t                         peer_bytes = 0;
            // The size and the hash that peers named, and when they were asked. A false state that is larger than the true
            // one waits behind it, and a smaller one costs less than the true one
            std::map<std::string, std::pair<std::uint64_t, std::string>> offers {};
            std::set<std::string>                                        offer_asked {};
            std::chrono::steady_clock::time_point                        offers_since {};
            // After a failure of this computer
            std::chrono::steady_clock::time_point not_before {};
            // Peers that knew no later epoch, and peers that did not answer or had nothing
            std::set<std::string> confirmed {};
            std::set<std::string> refused {};
            // The peer that sent the last start of an epoch, and the ones whose answer was false: they stay out
            std::string           last_from {};
            std::set<std::string> banned {};
            std::set<std::string> wrong_states {};
            unsigned              silent = 0;
        };
        std::optional<StateStart>  state_start_;
        std::shared_ptr<Core::DeadlineTask> state_start_task_;
        bool                       state_start_over_ = false;
        // The states on the disk that peers may ask for, by epoch
        struct ServedState {
            std::uint64_t size = 0;
            std::string   hash;
        };
        std::mutex                           served_states_mutex_;
        std::map<std::uint64_t, ServedState> served_states_;
        void                                 index_base_states();
        // What the state after the last block of an epoch is made of
        struct EndedState {
            StartDocumentV1 document;
            EpochStartV1    before;
            EpochStartV1    start;
            AccountBalances balances;
            AccountNonces   nonces;
            MiningState     mining;
        };
        void                       keep_base_state();
        std::chrono::steady_clock::time_point far_look_ {};
        std::string                           far_look_peer_;
        void                                  look_far_ahead();
        // A peer proved that the network is many epochs ahead
        bool                                far_ahead_ = false;
        [[nodiscard]] std::filesystem::path unfinished_state_path() const;
        void                                leave_state_start(std::string_view reason);
        void                                schedule_state_turn(std::chrono::steady_clock::duration delay);
        void                                reopen_state_history();
        // The peer with the smallest offer. Nothing while the answers are on their way
        [[nodiscard]] std::optional<std::string> choose_offer(const std::vector<std::string>& peers);
        [[nodiscard]] BaseStateRequest           base_state_request(std::uint64_t offset) const;
        [[nodiscard]] bool                  state_peer_keeps_pace(std::size_t bytes);
        [[nodiscard]] bool                  check_downloaded_state(const std::string& hash);
        // After a state start: whether the node followed the live network already
        bool                                state_start_live_ = true;
        bool                                full_sync_page_   = false;
        void accept_far_look(const BootstrapHistoryPageV1& page, std::string_view peer_identifier);
        void                      store_base_state(EndedState& ended);
        [[nodiscard]] GenesisCheck genesis_check() const;
        void                       drop_old_history(std::uint64_t epoch);
        // The records that stay of the blocks that go, see thin_store.cpp
        [[nodiscard]] std::filesystem::path thin_folder() const;
        bool                                store_thin_record(const ThinEpochV1& record);
        bool                                thin_history_to(std::uint64_t until);
        void                                store_thin_state(std::uint64_t epoch, const ThinState& state);
        [[nodiscard]] std::optional<ThinState> stored_thin_state(std::uint64_t epoch) const;
        // The records of the epochs before a state start come from peers and are checked from the start of the network
        struct ThinFetch;
        std::mutex                          thin_fetch_mutex_;
        std::shared_ptr<ThinFetch>          thin_fetch_;
        std::map<std::string, ServedState>  served_records_;
        void                                fetch_thin_history();
        void                                begin_thin_history();
        void                                ask_thin_file();
        void                                take_thin_file(std::string bytes);
        bool                                take_thin_origin(const std::string& bytes);
        std::expected<void, ConsensusError> follow_thin_file(const std::string& bytes);
        void                                finish_thin_fetch();
        void                                stop_thin_fetch();
        // The requests of an old epoch by section, for the history that users see
        struct ThinSections {
            std::uint64_t                              first = 0;
            std::uint64_t                              last  = 0;
            std::map<SectionId, std::set<Transaction>> transactions;
        };
        std::mutex                                                   thin_sections_mutex_;
        std::map<std::uint64_t, std::shared_ptr<const ThinSections>> thin_sections_;
        std::shared_ptr<const ThinSections>                          thin_sections(std::uint64_t epoch);
        void                                                         read_history_from_records();
        void index_thin_records(std::uint64_t first, std::uint64_t until);
        // All records before the blocks of this node are here
        bool thin_complete_ = false;
        void                                refuse_thin_peer(std::string_view reason, bool lied);
        void receive_thin_chunk(BaseStateChunk chunk, std::string_view peer_identifier);
        void serve_history_file(const BaseStateRequest& request, BaseStateChunk& answer);
        void                       ask_for_state();
        void                       refuse_state_peer(std::string_view reason);
        // For the rest of this state start: its answer was false, not late
        void ban_state_peer(std::string_view reason);
        void accept_state_history(const BootstrapHistoryPageV1& page,
                                  std::string_view              peer_identifier,
                                  std::size_t                   bytes);
        [[nodiscard]] bool install_base_state(const CheckedBaseState& state);
        // By the header of a certified block. Its root is already checked.
        mutable std::map<std::string, SharedMiningState> staged_mining_;
        // Why local requests last built on the final state, when that was logged and how often it happened since
        mutable std::string                           work_state_gap_;
        mutable std::chrono::steady_clock::time_point work_state_gap_logged_ {};
        mutable std::uint64_t                         work_state_fallbacks_ = 0;
        // By the parent and the content of a batch. Its root is not checked yet.
        mutable std::map<std::string, SharedMiningState> projected_mining_;
        // The pacemaker used to leave no trace when it stopped producing timeout votes;
        // report each distinct failure once instead (see the view split in tracker #97).
        std::optional<std::pair<std::uint64_t, ConsensusError>>                  last_timeout_failure_;
        bool                                                                     reported_stopped_pacemaker_ = false;

        Core::ExtraChainNode&                                         node_;
        std::optional<LightClientVerifier>                            light_verifier_;
        std::optional<BalanceSnapshotV2>                              light_snapshot_;
        std::optional<std::chrono::steady_clock::time_point>          light_snapshot_received_;
        std::optional<std::chrono::steady_clock::time_point>          light_refresh_asked_;
        std::optional<std::chrono::steady_clock::time_point>          local_intent_sent_;
        std::set<ActorId>                                             watched_light_contracts_;
        std::optional<std::chrono::steady_clock::time_point>          light_contracts_asked_;
        // The changes of a peer did not fit the balances held here
        bool                                                          light_base_lost_ = false;
        mutable StateRootCache                                        account_root_ { "accounts" };
        mutable BalanceJournal                                        balance_journal_;
        std::filesystem::path                                         directory_;
        std::atomic_bool                                              waiting_for_start_ { false };
        std::string                                                   start_request_peer_;
        std::string                                                   start_request_id_;
        std::chrono::steady_clock::time_point                         start_retry_at_ {};
        std::chrono::steady_clock::time_point                         start_reply_at_ {};
        void                                                          receive_start_document(MessageType        type,
                                                                                             MessageStatus      status,
                                                                                             const std::string& serialized,
                                                                                             const Responder&   responder,
                                                                                             std::string_view   peer);
        std::unique_ptr<ShadowConsensus>                              consensus_;
        // Activation DAG section of installed Finality documents that are not active yet.
        std::optional<std::uint64_t>                                  pending_activation_section_;
        std::unique_ptr<IntentStore>                                  intent_store_;
        IntentPool                                                    intent_pool_;
        // Senders of intents submitted by this process; their pending intents are sent again.
        std::set<ActorId>                                             local_senders_;
        std::map<std::string, std::chrono::steady_clock::time_point>  deferred_contract_intents_;
        // The mining requests that the state of this leader did not take yet, by the time it first did not
        std::map<std::string, std::chrono::steady_clock::time_point>  waiting_mining_requests_;
        // The requests that this leader writes as refused: the balance or the mining state did not take them
        static constexpr std::size_t                                  MaximumRefusedRequests = 4096;
        struct AskedWork {
            std::chrono::steady_clock::time_point at;
            double                                left = 0;
        };
        std::map<std::string, AskedWork, std::less<>> asked_work_;
        AskedWork                                     all_asked_work_ { {}, 800.0 };
        [[nodiscard]] bool                            may_ask(std::string_view peer, unsigned cost);
        // By epoch, view and proposer: the views of each epoch start again
        std::map<std::tuple<std::uint64_t, std::uint64_t, std::string>, std::set<std::string>> proposals_of_view_;
        // How often a request waited alone because a batch with it could not be built
        std::map<std::string, unsigned>                               failing_requests_;
        std::set<std::string>                                         refused_requests_;
        // The requests that the pool refused lately: a copy sent again is refused at once, and the log counts them
        static constexpr std::size_t                                  MaximumRefusedAdmissions = 16384;
        static constexpr std::chrono::seconds                         RefusedAdmissionTime { 60 };
        using RefusedAdmission = std::pair<ConsensusError, std::chrono::steady_clock::time_point>;
        std::map<std::string, RefusedAdmission>                       refused_admissions_;
        std::size_t                                                   refused_admission_count_ = 0;
        std::chrono::steady_clock::time_point                         refused_admission_logged_ {};
        bool                                                          pending_intents_restored_ = false;
        std::map<ActorId, std::uint64_t>                              committed_nonces_;
        struct NonceFrontier {
            std::string                      certificate_hash;
            std::map<ActorId, std::uint64_t> nonces;
        };
        mutable std::optional<NonceFrontier>                          nonce_frontier_;
        // The last frontier that could be computed, kept across finalized heights for local requests.
        mutable std::map<ActorId, std::uint64_t>                      known_nonce_frontier_;
        std::optional<AppliedCheckpoint>                              applied_checkpoint_;
        // The applied height above which final heights lack their batches: a node that stopped with proofs but
        // without payloads failed to activate and, inactive, never asked for them
        std::optional<std::uint64_t>                                  missing_batches_after_;
        std::unique_ptr<PeerAuthenticator>                            authenticator_;
        std::optional<Proposal>                                       latest_proposal_;
        bool                                                          leaving_ = false;
        std::optional<QuorumCertificate>                              latest_certificate_;
        std::optional<TimeoutCertificate>                             latest_timeout_certificate_;
        // When the pacemaker last moved; proposal and vote timings are logged against it.
        std::chrono::steady_clock::time_point view_opened_ = std::chrono::steady_clock::now();
        /// Latest timeout vote seen from each validator. A validator that missed the certificate that
        /// ended its view and whose pacemaker then went quiet sends nothing to answer, so the
        /// certificate is resent to it from the timer instead (tracker #97).
        struct ObservedTimeout {
            std::uint64_t                                        view = 0;
            std::chrono::steady_clock::time_point                seen;
            std::optional<std::chrono::steady_clock::time_point> resent;
        };
        std::map<std::string, ObservedTimeout>                        observed_timeouts_;
        std::map<std::uint64_t, ShadowCheckpoint>                     pending_checkpoints_;
        std::map<std::uint64_t, SectionBatchData>                     pending_batches_;
        std::map<std::string, Proposal>                               pending_proposals_;
        /// Bodies with gaps this node could not fill, asked for whole: each once from a peer
        std::set<std::pair<std::string, std::string>> whole_batches_;
        /// Last time an ancestor batch was asked for, by header hash, and the last
        /// sync request: a lagging node used to re-ask on every reply it got.
        struct AncestorRequest {
            std::chrono::steady_clock::time_point sent;
            std::string                           peer;
        };
        std::map<std::string, AncestorRequest>                        ancestor_requests_;
        /// Last challenge sent before a request, by peer: a node without a pacemaker re-authenticates only here
        std::map<std::string, std::chrono::steady_clock::time_point> request_challenges_;
        /// Batches that arrived before their parent, by header hash. Dropping them left one
        /// level of a missing chain per view timeout: an observer took minutes to catch up.
        struct OrphanBatch {
            SectionBatchData                      batch;
            std::string                           peer;
            std::chrono::steady_clock::time_point received;
        };
        std::map<std::string, OrphanBatch>                            orphan_batches_;
        /// Candidate batches an observer has not checked yet, by header hash
        std::map<std::string, OrphanBatch> deferred_batches_;
        std::optional<bool>                deferred_candidates_;
        [[nodiscard]] bool                 defers_candidates() const;
        // A candidate of an observer that is not certified yet: its batch is neither asked for nor checked
        [[nodiscard]] bool defers_candidate(const Proposal& proposal) const;
        void keep_deferred_batch(const SectionBatchData& batch, std::string_view peer);
        // The deferred batch of a block that a certificate or a later block names, checked now
        bool check_deferred_batch(const std::string& header_hash);
        std::chrono::steady_clock::time_point                         last_sync_request_ {};
        std::uint64_t                                                 stalled_sync_height_ = 0;
        std::size_t                                                   stalled_sync_retries_ = 0;
        std::chrono::steady_clock::time_point stalled_sync_since_ = std::chrono::steady_clock::now();
        std::string                                                   last_sync_peer_;
        // A request that no connected peer or relay could take: asked again once a peer connects
        bool sync_unsent_ = false;
        // The activation of a validator: in the next minute what it misses is the catch-up of a start
        std::optional<std::chrono::steady_clock::time_point> catching_up_since_;
        // The last sync answer that moved finality by more than a height: a node that gets pages is behind
        std::optional<std::chrono::steady_clock::time_point> synced_page_;
        [[nodiscard]] bool                                   catching_up() const;
        // Sync answers without the next height, counted per finalized height: each asks the next peer at once
        static constexpr std::size_t                                  MaximumEmptySyncAnswers = 4;
        std::uint64_t                                                 empty_sync_height_      = 0;
        std::size_t                                                   empty_sync_answers_     = 0;
        std::chrono::steady_clock::time_point                         last_light_history_request_ { };
        std::chrono::steady_clock::time_point                         last_epoch_repair_check_ { };
        // The epoch whose start this node asks peers for, and the peer it asks first next time
        std::optional<std::uint64_t>                                  epoch_repair_;
        std::size_t                                                   epoch_repair_peer_ = 0;
        /// Batches that failed validation or admission, keyed by header hash, with
        /// the finalized height they failed at. Copies are dropped until it moves.
        std::map<std::string, std::uint64_t>                          rejected_batches_;
        std::shared_ptr<Core::DeadlineTask>                           timeout_task_;
        std::chrono::steady_clock::time_point                         timeout_due_ {};
        // Several participants can have a proposal seat in a view. A node collects the proposals of the
        // view for a short window and votes for the one with the lowest rank, so that the votes meet.
        struct ProposalCandidate {
            Proposal    proposal;
            std::string peer;
            std::string rank;
        };
        std::optional<ProposalCandidate>                              proposal_candidate_;
        // When the window of the candidate's view closes: a fired window of the view before waits for the lock
        std::chrono::steady_clock::time_point proposal_window_closes_ {};
        // Nodes validate the batches of a view in different orders: the vote waits for the lowest rank seen, so that
        // four proposers do not split the votes one each
        struct SeenRank {
            std::uint64_t view = 0;
            std::string   rank;
            std::string   proposer;
        };
        std::optional<SeenRank>                                       lowest_seen_rank_;
        struct LateBatch {
            std::string                           header_hash;
            std::set<std::string>                 asked;
            std::chrono::steady_clock::time_point asked_at {};
        };
        LateBatch                                                     late_batch_;
        std::shared_ptr<Core::DeadlineTask>                           proposal_window_task_;
        std::shared_ptr<Core::DeadlineTask>                           intent_batch_task_;
        // The large intents that a peer was asked for, and who else offered them
        struct IntentFetch {
            std::string                           peer;
            std::chrono::steady_clock::time_point sent;
            std::vector<std::string>              others;
        };
        std::map<std::string, IntentFetch>                            intent_fetches_;
        std::shared_ptr<Core::DeadlineTask>                           intent_fetch_task_;
        std::shared_ptr<Core::DeadlineTask>                           relay_fetch_task_;
        std::vector<boost::signals2::scoped_connection>               connections_;
        Core::Event<const FinalizedCheckpoint&>                       finalized_event_;
        Core::Event<const ShadowBootstrapResponse&, std::string_view> bootstrap_event_;
        bool                                                          voting_enabled_ = false;
        /// Set when voting stopped over a transient failure; cleared once the
        /// pacemaker manages to resume. Never set for a deliberate halt.
        bool voting_paused_ { false };
        /// Guards discard_stale_checkpoints against re-entering itself.
        bool                                                          rebuilding_checkpoints_ { false };
        mutable std::recursive_mutex                                  mutex_;
        // Last, so that its worker thread stops before the other members go.
        std::shared_ptr<StorageWork> storage_;
    };

} // namespace ExtraChain::Consensus
