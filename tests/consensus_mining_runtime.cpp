#include "open_consensus_support.h"
#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "consensus/proof_history.h"
#include "consensus/relay_transport.h"
#include "core/extrachain_node.h"
#include "managers/data_mining_manager.h"
#include "managers/account_controller.h"
#include "dfs/dfs_service.h"
#include <thread>
#include "test_support.h"
#include "dag_admission_fixture.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"
#include "utils/db_connector.h"
#include "network/network_service.h"
#include "network/isocket_service.h"
#include "network/responder.h"

#include <filesystem>
#include <memory>

namespace ExtraChain::Consensus {
    // Private service functions need the service lock. The mining worker uses the same data in its thread.
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService&                service,
                           std::unique_ptr<ShadowConsensus> shadow,
                           std::optional<AppliedCheckpoint> applied = std::nullopt) {
            service.consensus_     = std::move(shadow);
            service.authenticator_ = std::make_unique<PeerAuthenticator>(service.consensus_->engine().validators(),
                                                                         service.consensus_->engine().identity());
            service.applied_checkpoint_ = applied;
            service.intent_store_       = std::make_unique<IntentStore>(service.directory_ / "intent-pool.sqlite");
            TEST_REQUIRE(service.intent_store_->open().has_value());
            service.committed_nonces_ = service.intent_store_->load_committed_nonces().value();
        }
        static void require_stale_vote_ignored(ConsensusService& service, const std::string& hash) {
            const auto proofs = service.consensus_->engine().finality_proofs_after(0, 1);
            TEST_REQUIRE(proofs.has_value() && proofs.value().size() == 1);
            const auto proposal = proofs.value().front().finalized_proposal;
            TEST_REQUIRE_EQ(hash_header(proposal.header), hash);
            TEST_REQUIRE(service.consensus_->engine().batch_for(hash).has_value());
            const auto voting       = service.voting_enabled_;
            service.voting_enabled_ = true;
            service.pending_proposals_.insert_or_assign(hash, proposal);
            service.vote_for_proposal(proposal, "stale-peer");
            TEST_REQUIRE(service.voting_enabled_ && !service.voting_paused_);
            TEST_REQUIRE(!service.pending_proposals_.contains(hash));
            service.voting_enabled_ = voting;
        }
        static void receive_voting_batch(ConsensusService&       service,
                                         const SectionBatchData& batch,
                                         const std::string&      peer) {
            const auto voting       = service.voting_enabled_;
            service.voting_enabled_ = true;
            service.receive_batch_data(SectionBatchBody { batch.header_hash, batch.manifest, batch.sections, {} },
                                       peer);
            service.voting_enabled_ = voting;
        }
        // The sender has no connection to this node. Only its relayed message proves who it is.
        static void receive_relayed_batch(ConsensusService&       service,
                                          const SectionBatchData& batch,
                                          const ValidatorRecord&  sender) {
            std::lock_guard lock(service.mutex_);
            TEST_REQUIRE(!service.authenticated_sender(sender.node_identifier).has_value());
            service.relay_context_ =
                ConsensusService::RelayContext { sender.validator_id, sender.node_identifier, {} };
            receive_voting_batch(service, batch, sender.node_identifier);
            service.relay_context_.reset();
        }
        static void receive_observer_proposal(ConsensusService&       service,
                                              const Proposal&         proposal,
                                              const ValidatorSetView& validators,
                                              const KeyPrivate&       key,
                                              const std::string&      peer) {
            TEST_REQUIRE(!service.voting_enabled_);
            if (!service.authenticator_)
                service.authenticator_ = std::make_unique<PeerAuthenticator>(validators, std::nullopt);
            authenticate(service, validators, key, peer);
            service.receive_proposal(proposal, peer);
            TEST_REQUIRE(service.pending_proposals_.contains(hash_header(proposal.header)));
        }
        static void require_pending_retention(ConsensusService& service) {
            TEST_REQUIRE(!service.voting_enabled_);
            TEST_REQUIRE(service.applied_checkpoint_.has_value());
            const auto certificate = service.consensus_->engine().safety_state().highest_certificate.value();
            const auto pending     = service.pending_proposals_.size();
            auto       invalid     = certificate;
            invalid.signatures.front().front() = '?';
            TEST_REQUIRE(!service.apply_certificate(invalid));
            TEST_REQUIRE_EQ(service.pending_proposals_.size(), pending);
            TEST_REQUIRE(service.apply_certificate(certificate));
            if (service.pending_proposals_.size() != 2)
                std::fprintf(stderr,
                             "Observer retains %zu proposals after applied height %llu\n",
                             service.pending_proposals_.size(),
                             static_cast<unsigned long long>(service.applied_checkpoint_.value().height));
            TEST_REQUIRE_EQ(service.pending_proposals_.size(), std::size_t(2));
            for (const auto& [hash, proposal] : service.pending_proposals_)
                TEST_REQUIRE(proposal.header.height > service.applied_checkpoint_.value().height);
        }
        static auto stage(ConsensusService& service, const SectionBatchData& batch) {
            return service.consensus_->engine().stage_batch(batch);
        }
        static auto project(ConsensusService&        service,
                            const SectionBatchData&  batch,
                            const QuorumCertificate& parent) {
            std::lock_guard lock(service.mutex_);
            return service.project_mining_state(batch, parent);
        }
        static std::expected<MiningState, ConsensusError> parent(ConsensusService&        service,
                                                                 const QuorumCertificate& parent) {
            std::lock_guard lock(service.mutex_);
            const auto      state = service.mining_state_for(parent);
            if (!state.has_value())
                return std::unexpected(state.error());
            return *state.value();
        }
        static void require_commitment_errors(ConsensusService& service, const Proposal& proposal) {
            std::lock_guard lock(service.mutex_);
            auto            projected = std::exchange(service.projected_mining_, {});
            auto            kept      = std::exchange(service.kept_states_, {});
            auto&           section   = service.finalized_mining_.value().state.section;
            ++section;
            const auto bad_parent = service.validate_proposal(proposal);
            --section;
            const auto bad_root       = service.validate_proposal(proposal);
            service.projected_mining_ = std::move(projected);
            service.kept_states_      = std::move(kept);
            TEST_REQUIRE(!bad_parent.has_value() && bad_parent.error() == ConsensusError::InvalidParent);
            TEST_REQUIRE(!bad_root.has_value() && bad_root.error() == ConsensusError::InvalidRoot);
        }
        static bool kept_states_bounded(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            return service.staged_mining_.size() <= 8 && service.projected_mining_.size() <= 8;
        }
        // After a block is stored, only the states above it are kept.
        static bool kept_states_new(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            const auto      newer = [&](const auto& entry) {
                return entry.second->state.section > service.finalized_mining_.value().state.section;
            };
            return std::ranges::all_of(service.staged_mining_, newer)
                   && std::ranges::all_of(service.projected_mining_, newer);
        }
        static auto settlement(ConsensusService&        service,
                               const MiningState&       state,
                               const QuorumCertificate& parent,
                               std::uint64_t            section) {
            std::lock_guard lock(service.mutex_);
            return service.next_mining_settlement(state, parent, section);
        }
        // Mirrors apply_finalized_checkpoint: project and check the signed root, then persist.
        static std::expected<void, ConsensusError> persist(ConsensusService&       service,
                                                           const FinalityProof&    proof,
                                                           const SectionBatchData& batch) {
            std::lock_guard lock(service.mutex_);
            const auto initialized = service.initialize_mining_state();
            if (!initialized.has_value())
                return std::unexpected(initialized.error());
            const auto& proposal = proof.finalized_proposal;
            if (service.finalized_mining_.value().header_hash == hash_header(proposal.header))
                return service.persist_mining_state(proof, service.finalized_mining_.value().state);
            auto state = service.project_mining_state(batch, proposal.parent_certificate);
            if (!state.has_value())
                return std::unexpected(state.error());
            if (state.value()->root != proposal.state.mining_state_root)
                return std::unexpected(ConsensusError::InvalidRoot);
            return service.persist_mining_state(proof, state.value()->state);
        }
        static ConsensusEngine& engine_of(ConsensusService& service) {
            return service.consensus_->engine();
        }
        // A seat of the validator set for this node, or none: some answers come from validators only
        static void seat(ConsensusService& service, std::optional<ValidatorIdentity> identity) {
            service.consensus_->engine().identity_ = std::move(identity);
        }
        static auto finalized_batch(ConsensusService& service, const Proposal& proposal) {
            return service.finalized_batch(proposal);
        }
        static bool apply_timeout(ConsensusService& service, const TimeoutCertificate& certificate) {
            std::lock_guard lock(service.mutex_);
            return service.apply_timeout_certificate(certificate);
        }
        static std::uint64_t current_view(ConsensusService& service) {
            return service.consensus_->engine().safety_state().current_view;
        }
        static void resend_missed(ConsensusService& service, std::chrono::steady_clock::time_point now) {
            std::lock_guard lock(service.mutex_);
            service.resend_missed_view_ends(now);
        }
        static auto next_nonce(ConsensusService& service, const ActorId& sender) {
            std::lock_guard lock(service.mutex_);
            return service.next_local_nonce(sender);
        }
        static std::uint64_t certified_nonce(ConsensusService& service, const ActorId& sender) {
            std::lock_guard lock(service.mutex_);
            const auto frontier = service.local_nonce_frontier();
            TEST_REQUIRE(frontier.has_value());
            const auto found = frontier.value().find(sender);
            return found == frontier.value().end() ? 0 : found->second;
        }
        static void require_missing_batch_request(ConsensusService& service, const std::string& hash) {
            service.queue_next_checkpoint();
            TEST_REQUIRE(service.pending_proposals_.contains(hash));
            TEST_REQUIRE(service.ancestor_requests_.contains(hash));
            const auto first = service.ancestor_requests_.at(hash);
            service.queue_next_checkpoint();
            TEST_REQUIRE(service.ancestor_requests_.at(hash).sent == first.sent);
            service.ancestor_requests_.at(hash).sent -= std::chrono::seconds(3);
            service.queue_next_checkpoint();
            TEST_REQUIRE(service.ancestor_requests_.at(hash).peer != first.peer);
        }
        static void request_ancestor(ConsensusService& service, const std::string& hash, const std::string& peer) {
            service.request_ancestor_batch(hash, peer);
        }
        static bool holds_batch(ConsensusService& service, const std::string& hash) {
            return service.consensus_->engine().has_batch(hash);
        }
        static bool holds_orphan(ConsensusService& service, const std::string& hash) {
            return service.orphan_batches_.contains(hash);
        }
        static std::optional<std::string> ancestor_peer(ConsensusService& service, const std::string& hash) {
            const auto request = service.ancestor_requests_.find(hash);
            return request == service.ancestor_requests_.end() ? std::nullopt
                                                               : std::optional<std::string>(request->second.peer);
        }
        static void forget_ancestor_request(ConsensusService& service, const std::string& hash) {
            service.ancestor_requests_.erase(hash);
        }
        static void age_ancestor_request(ConsensusService& service, const std::string& hash) {
            service.ancestor_requests_.at(hash).sent -= std::chrono::seconds(3);
        }
        static auto highest(ConsensusService& service) {
            return service.consensus_->engine().safety_state().highest_certificate.value();
        }
        static auto certified_parent(ConsensusService& service) {
            return service.consensus_->engine()
                .proposal_for(highest(service).header_hash)
                .value()
                .parent_certificate;
        }
        static void authenticate(ConsensusService&       service,
                                 const ValidatorSetView& validators,
                                 const KeyPrivate&       key,
                                 const std::string&      peer) {
            PeerAuthenticator responder(validators, ValidatorIdentity { validator_id_for(key.public_key()), key });
            const auto        challenge = service.authenticator_->create_challenge("runtime-test", peer).value();
            const auto        response  = responder.answer_challenge(challenge, peer).value();
            TEST_REQUIRE(service.authenticator_->verify_response(response, peer).has_value());
        }
        static ShadowSyncResponse first_page(ConsensusService& service) {
            auto&              engine = service.consensus_->engine();
            ShadowSyncResponse response { .network_id = engine.validators().document().network_id,
                                          .epoch      = engine.validators().document().epoch };
            response.proofs = engine.finality_proofs_after(0, MaximumShadowSyncProofs).value();
            for (const auto& proof : response.proofs)
                response.batches.push_back(service.finalized_batch(proof.finalized_proposal).value());
            return response;
        }
        static void connect(ConsensusService& service, const std::string& peer) {
            service.peer_connected(peer);
        }
        static void answer(ConsensusService&       service,
                           const ValidatorSetView& validators,
                           const KeyPrivate&       key,
                           const std::string&      peer) {
            PeerAuthenticator responder(validators, ValidatorIdentity { validator_id_for(key.public_key()), key });
            const auto        challenge = service.authenticator_->create_challenge("runtime-test", peer).value();
            service.receive_authentication(responder.answer_challenge(challenge, peer).value(), peer);
        }
        static void reset_sync_timer(ConsensusService& service) {
            service.last_sync_request_ = { };
        }
        static void note_recent_sync(ConsensusService& service, std::uint64_t height) {
            std::lock_guard lock(service.mutex_);
            const auto now             = std::chrono::steady_clock::now();
            service.last_sync_height_  = height;
            service.last_sync_request_ = now - std::chrono::milliseconds(500);
            service.catching_up_since_  = now;
        }
        static void expire_batch(ConsensusService& service, const std::vector<std::string>& hashes) {
            // The mining worker can fill a nonce gap between two separate removals.
            std::lock_guard lock(service.mutex_);
            TEST_REQUIRE(service.intent_store_->expire(hashes).has_value());
            service.intent_pool_.erase(hashes);
        }
        static void expire(ConsensusService& service, const std::string& hash) {
            expire_batch(service, { hash });
        }
        // A request that the pool took before the state changed
        static void pool(ConsensusService& service, const IntentEnvelope& envelope, std::string_view public_key) {
            std::lock_guard lock(service.mutex_);
            TEST_REQUIRE(service.intent_pool_
                             .submit(envelope,
                                     public_key,
                                     service.committed_nonces_[envelope.intent.sender],
                                     service.intent_height())
                             .has_value());
            TEST_REQUIRE(service.intent_store_->put(envelope).has_value());
        }
        // The batch that this leader builds holds the first request as refused, and the second one of the sender
        // waits for the next block
        static bool refuses_first_only(ConsensusService&  service,
                                       const std::string& first,
                                       const std::string& second) {
            std::lock_guard   lock(service.mutex_);
            WireFormat::Scope canonical(WireFormat::Mode::Canonical);
            for (int attempt = 0; attempt < 4; ++attempt) {
                service.queue_next_checkpoint();
                bool held_first  = false;
                bool held_second = false;
                for (const auto& [_, batch] : service.pending_batches_) {
                    for (const auto& [section, bytes] : batch.sections) {
                        const auto decoded = Json::deserialize<Section>(bytes);
                        if (!decoded.has_value())
                            continue;
                        for (const auto& transaction : decoded.value().transactions) {
                            held_first |= transaction.type() == TransactionType::MiningRejected
                                          && transaction.request_hash() == first;
                            held_second |= transaction.consensus_intent().has_value()
                                           && transaction.request_hash() == second;
                        }
                    }
                }
                if (held_first)
                    return !held_second;
            }
            return false;
        }
        static auto ready(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            return service.has_unfinalized_intents() ? std::vector<IntentEnvelope> { }
                                                     : service.ready_intents(64, 8 * 1024 * 1024);
        }
        static auto admit(ConsensusService& service, const Proposal& proposal, const SectionBatchData& batch) {
            std::lock_guard lock(service.mutex_);
            return service.admit_batch_intents(proposal, batch);
        }
        static auto apply(ConsensusService& service, const FinalityProof& proof) {
            std::lock_guard lock(service.mutex_);
            return service.apply_finality_proof(proof);
        }
        static bool announce(ConsensusService& service, const QuorumCertificate& certificate) {
            std::lock_guard lock(service.mutex_);
            return service.apply_certificate(certificate, true);
        }
        static void forget(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            service.finalized_mining_.reset();
            service.staged_mining_.clear();
            service.projected_mining_.clear();
        }
        static void write_snapshot(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            TEST_REQUIRE(FileIo::write_atomic(service.directory_ / "mining-state-v2.msgpack",
                                              MessagePack::serialize(service.finalized_mining_.value()))
                             .has_value());
        }
        static bool snapshot_current(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            return FileIo::read_all(service.directory_ / "mining-state-v2.msgpack").value()
                   == MessagePack::serialize(service.finalized_mining_.value());
        }
        static std::string finalized_root(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            TEST_REQUIRE(service.initialize_mining_state().has_value());
            return mining_state_root(service.finalized_mining_.value().state);
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

class RecoverySocket final : public SocketService {
public:
    RecoverySocket(PeerContext& context, std::string identifier)
        : SocketService(context) {
        identifier_ = std::move(identifier);
        peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
        peer_meta_.capabilities.insert(std::string(SHADOW_RELAY_CAPABILITY));
        activated_.store(true);
        mode_ = SocketMode::Full;
    }
    bool is_active() const override {
        return activated_.load();
    }
    std::string protocol_string() const override {
        return "recovery-test";
    }
    Network::Protocol protocol() const override {
        return Network::Protocol::WebSocket;
    }
    std::uint16_t port() const override {
        return 0;
    }
    std::uint16_t server_port() const override {
        return 0;
    }
    void flush() override {
    }
    std::atomic<unsigned>      certificates { 0 }, syncs { 0 }, timeout_certificates { 0 };
    std::atomic<std::uint64_t> certified_height { 0 }, sync_height { 0 };
    void                       send_message(std::span<const std::uint8_t> bytes, Priority) override {
        TEST_REQUIRE(bytes.size() >= crypto_sign_BYTES);
        const auto body = MessagePack::deserialize<MessageBody>(
            std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size() - crypto_sign_BYTES));
        TEST_REQUIRE(body.has_value());
        auto type = body.value().message_type;
        auto data = body.value().data;
        // A validator sends through the relay: the message inside counts the same
        if (type == MessageType::ConsensusRelay) {
            const auto envelope = MessagePack::deserialize<RelayEnvelope>(data);
            TEST_REQUIRE(envelope.has_value());
            type = envelope.value().type;
            data = envelope.value().payload;
        }
        if (type == MessageType::ConsensusCertificate) {
            const auto value = MessagePack::deserialize<QuorumCertificate>(data);
            TEST_REQUIRE(value.has_value());
            certified_height.store(value.value().height);
            ++certificates;
        }
        if (type == MessageType::ConsensusTimeoutCertificate) {
            ++timeout_certificates;
        }
        if (type == MessageType::ConsensusSyncRequest) {
            const auto value = MessagePack::deserialize<ShadowSyncRequest>(data);
            TEST_REQUIRE(value.has_value());
            sync_height.store(value.value().finalized_height);
            ++syncs;
        }
    }
};

class BatchReply final : public ResponseSender {
public:
    std::string send_response(const std::string& payload,
                              MessageType        type,
                              SendMode           mode,
                              MessageStatus      status,
                              const Responder&) override {
        TEST_REQUIRE(type == MessageType::ConsensusBatchData && mode == SendMode::Focused
                     && status == MessageStatus::Response);
        batch = MessagePack::deserialize<ExtraChain::Consensus::SectionBatchData>(payload).value();
        ++responses;
        return {};
    }
    ExtraChain::Consensus::SectionBatchData batch;
    std::size_t                             responses = 0;
};

int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-mining-runtime-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->dag()->set_mode(DagMode::Full);
    // Fixed test identities keep the signed hash-order fixture repeatable.
    const auto fixture_actor = [](const std::string& label, ActorType type) {
        KeyPrivate key;
        key.generate_seed(MasterSeed { }, label);
        Actor<KeyPrivate> actor;
        actor.set_type(type);
        actor.set_secret_key(key.secret_key(), key.public_key());
        actor.set_id(ActorId::create(Utils::calculate_hash(ByteArray(key.public_key()).toString(),
                                                           Utils::HashAlgorithm::Blake3)
                                         .substr(0, ActorId::SIZE))
                         .value());
        return actor;
    };
    auto network  = fixture_actor("mining-runtime-network", ActorType::Service);
    auto provider = fixture_actor("mining-runtime-provider", ActorType::User);
    node->account_controller()->create_profile("mining-runtime-profile", ActorType::User, provider);
    TEST_REQUIRE(node->account_controller()->system_actor().id() == provider.id());
    TEST_REQUIRE(node->actor_index()->exists(provider.id()));
    TEST_REQUIRE(node->actor_index()->store_new_actor(network.to_public()).has_value());
    std::vector<OpenConsensus::Participant> participants;
    std::vector<KeyPrivate>                 keys;
    for (std::size_t index = 0; index < 7; ++index) {
        participants.push_back(OpenConsensus::random_participant(network.id(), "mining-" + std::to_string(index)));
        keys.push_back(participants.back().key);
    }
    // The first block covers sections 1 to 20 after the root of the section before them. One-millisecond
    // epochs over block times equal to the height keep this chain's schedule in sections: epoch 2 starts at
    // height 3.
    auto start = OpenConsensus::make_start(network.id(), participants, 20, std::string(64, 'a'));
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
    start.sortition.expected_seats = 7'500;
    start.sortition.quorum_seats   = 5'049;
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    for (auto& member : start.participants)
        member.weight *= NativeCoinUnits;
#endif
    start.mining_policy = MiningEmissionPolicy { 2, { { 1, 10 } }, 1, 1 };
    OpenConsensus::install("consensus", start);
    const auto sets            = start_validator_sets(start).value();
    const auto view            = ValidatorSetView::create(sets.first).value();
    const auto next_set_hash   = hash_validator_set(sets.second);
    const auto signed_timeout  = [&](TimeoutVote vote) {
        const auto& signer = OpenConsensus::participant_of(participants, vote.validator_id);
        return OpenConsensus::signed_timeout_vote(view, signer, std::move(vote));
    };
    // A timeout certificate of the given participants, in the order of the set.
    const auto timeout_certificate = [&](TimeoutCertificate certificate, const std::function<bool(std::size_t)>& signs) {
        certificate.signer_bitmap.assign((view.active().size() + 7) / 8, 0);
        for (std::size_t index = 0; index < view.active().size(); ++index) {
            if (!signs(index))
                continue;
            const auto vote = signed_timeout(TimeoutVote { .network_id          = certificate.network_id,
                                                           .epoch               = certificate.epoch,
                                                           .view                = certificate.view,
                                                           .highest_certificate = certificate.highest_certificate,
                                                           .validator_id        = view.active()[index].validator_id });
            certificate.highest_views.push_back(certificate.highest_certificate.view);
            certificate.signer_bitmap[index / 8] |= static_cast<std::uint8_t>(1U << (index % 8));
            certificate.signatures.push_back(vote.signature);
            certificate.sortition_proofs.push_back(vote.sortition_proof);
            certificate.seats.push_back(vote.seats);
        }
        return certificate;
    };
    auto shadow = ShadowConsensus::load("consensus", network.id());
    TEST_REQUIRE(shadow.has_value());
    auto* engine  = &shadow.value()->engine();
    auto& service = *node->consensus();
    ConsensusStateTestFixture::attach(service, std::move(shadow.value()));
    {
        Transaction reward;
        reward.set_type(TransactionType::Reward);
        reward.set_sender(provider.id());
        reward.set_receiver(provider.id());
        reward.set_amount(BigNumberFloat(4));
        for (const auto section : { 19, 20, 21 }) {
            reward.set_section(SectionId(section));
            TEST_REQUIRE(reward.sign(provider));
            for (const auto repair : { false, true })
                TEST_REQUIRE_EQ(DagAdmissionTestFixture::history(*node->dag(), reward, repair), section < 20);
        }
    }
    auto                                      parent             = engine->genesis_certificate();
    std::string                               prior_section_root = std::string(64, 'a');
    std::string                               prior_state;
    std::map<std::uint64_t, SectionBatchData> batches;
    std::optional<Transaction>                paid;
    ProofHistory                              proof_history;
    const auto                                proof_samples = configured_proof_samples(1);
    const auto reader = [](std::uint64_t) -> std::expected<std::string, ConsensusError> {
        return "bytes";
    };
    const auto dataset    = commit_storage_dataset(5, reader).value();
    const auto dataset_id = storage_dataset_id(network.id(), dataset).value();
    const auto request    = [&](IntentOperation operation,
                                const auto&     value,
                                std::uint64_t   nonce,
                                std::uint64_t   section,
                                std::uint64_t   height) {
        IntentEnvelope envelope;
        envelope.metadata = Utils::to_base64(MessagePack::serialize(value));
        envelope.intent   = make_intent(TransactionIntentV2 { .network_id           = network.id(),
                                                              .sender               = provider.id(),
                                                              .receiver             = network.id(),
                                                              .amount               = "0",
                                                              .operation            = operation,
                                                              .account_nonce        = nonce,
                                                              .expires_after_height = 1000 },
                                        envelope.metadata,
                                        provider)
                                .value();
        return materialize_intent(envelope, section, height, { }).value();
    };
    node->data_mining_manager()->set_enabled(true);
    const auto local_file_id = Utils::calculate_hash("mining-runtime-file");
    const auto local_path    = Dfs::Path::file_path(provider.id(), local_file_id).value();
    std::filesystem::create_directories(local_path.native().parent_path());
    TEST_REQUIRE(FileIo::write_atomic(local_path.native(), "bytes").has_value());
    Dfs::DirRow file_row { .actor_id = provider.id(),
                           .owner_id = provider.id(),
                           .file_id  = local_file_id,
                           .hash     = Utils::calculate_hash("bytes"),
                           .name     = "mining-runtime.bin",
                           .size     = 5,
                           .type     = Dfs::FileType::File,
                           .state    = Dfs::FileState::Ready };
    node->dfs()->notify_stored(provider.id(), file_row);
    auto alias_row        = file_row;
    alias_row.file_id     = Utils::calculate_hash("mining-runtime-alias");
    const auto alias_path = Dfs::Path::file_path(provider.id(), alias_row.file_id).value();
    TEST_REQUIRE(FileIo::write_atomic(alias_path.native(), "bytes").has_value());
    node->dfs()->notify_stored(provider.id(), alias_row);
    {
        const auto withdrawal   = request(IntentOperation::StorageUnregister, dataset_id, 2, 21, 2);
        auto       registration = request(IntentOperation::StorageRegister, dataset, 1, 21, 2);
        // Force hash order to oppose nonce order, keeping the same section and logical time.
        for (std::uint64_t expiry = 1001; !(withdrawal < registration) && expiry < 1129; ++expiry) {
            auto envelope                        = intent_from_transaction(registration).value();
            envelope.intent.expires_after_height = expiry;
            envelope.intent = make_intent(envelope.intent, envelope.metadata, provider).value();
            registration    = materialize_intent(envelope, 21, 2, { }).value();
        }
        TEST_REQUIRE(withdrawal < registration);
        Section          value { .id = SectionId(21), .transactions = { withdrawal, registration } };
        SectionBatchData ordered;
        ordered.manifest.first_section = ordered.manifest.last_section = 21;
        ordered.sections.emplace_back(21, Json::serialize(value));
        const auto replayed =
            replay_mining_batch(configure_mining_state(network.id(), 20, start.mining_policy).value(),
                                start.mining_policy,
                                ordered,
                                { },
                                LightClientVerifier::bootstrap(start).value());
        TEST_REQUIRE(replayed.has_value() && replayed.value().registrations.empty());
    }
    for (std::uint64_t height = 1; height <= 13; ++height) {
        const auto               first = (height - 1) * ShadowSectionInterval + 1;
        std::vector<Transaction> transactions;
        if (height == 7) {
            node->data_mining_manager()->set_enabled(false);
            // Loss of the derived index and one alias must not withdraw a dataset with another valid copy.
            TEST_REQUIRE(std::filesystem::remove(local_path.native()));
            for (const auto& index : std::filesystem::directory_iterator("consensus/mining-index"))
                TEST_REQUIRE(std::filesystem::remove(index.path()));
            node->dfs()->notify_local_removed(provider.id(), file_row.file_id);
        }
        if (height == 8)
            node->data_mining_manager()->set_enabled(true);
        node->data_mining_manager()->consensus_progress();
        auto ready = ConsensusStateTestFixture::ready(service);
        if (height == 2 || height == 8) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (ready.empty() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                node->data_mining_manager()->consensus_progress();
                ready = ConsensusStateTestFixture::ready(service);
            }
            TEST_REQUIRE_EQ(ready.size(), std::size_t(1));
            TEST_REQUIRE(ready.front().intent.operation
                         == (height == 2 ? IntentOperation::StorageRegister : IntentOperation::StorageProof));
        }
        if (height == 8) {
            TEST_REQUIRE_EQ(ready.front().intent.valid_after_height, std::uint64_t(7));
            TEST_REQUIRE_EQ(ready.front().intent.expires_after_height, std::uint64_t(8));
            IntentPool proof_pool;
            TEST_REQUIRE(
                proof_pool.submit(ready.front(), Utils::to_base64(provider.key().public_key()), 1, 8).has_value());
            TEST_REQUIRE(proof_pool.ready({ { provider.id(), 1 } }, 9, 10, 1024 * 1024).empty());
        }
        for (const auto& envelope : ready)
            transactions.push_back(materialize_intent(envelope, first, height - 1, { }).value());
        const auto parent_state = ConsensusStateTestFixture::parent(service, parent);
        TEST_REQUIRE(parent_state.has_value());
        const auto settlement =
            ConsensusStateTestFixture::settlement(service, parent_state.value(), parent, first);
        TEST_REQUIRE(settlement.has_value());
        if (height == 11) {
            TEST_REQUIRE(settlement.value().has_value());
            paid = settlement.value();
            TEST_REQUIRE(service.verify_mining_transaction(paid.value()));
            const auto previous         = Json::serialize(Section { .id = SectionId(first - 1) });
            const auto build_settlement = [&](std::uint64_t limit, const std::vector<IntentEnvelope>& intents) {
                return node->dag()->build_shadow_intent_batch(SectionId(first),
                                                              SectionId(first + ShadowSectionInterval - 1),
                                                              height - 1,
                                                              intents,
                                                              limit,
                                                              { },
                                                              previous,
                                                              prior_section_root,
                                                              std::vector<Transaction> { paid.value() });
            };
            const auto payment_batch = build_settlement(MaximumShadowBatchBytes, { });
            TEST_REQUIRE(payment_batch.has_value());
            TEST_REQUIRE_EQ(payment_batch.value().manifest.transaction_hashes.size(), std::size_t(1));
            const auto extra =
                intent_from_transaction(request(IntentOperation::StorageUnregister, dataset_id, 3, first, height));
            TEST_REQUIRE(extra.has_value());
            const auto exact_payment =
                build_settlement(payment_batch.value().manifest.payload_bytes, { extra.value() });
            TEST_REQUIRE(exact_payment.has_value());
            TEST_REQUIRE_EQ(exact_payment.value().sections, payment_batch.value().sections);
            const auto oversized_payment = build_settlement(payment_batch.value().manifest.payload_bytes - 1, { });
            TEST_REQUIRE(!oversized_payment.has_value());
            TEST_REQUIRE_EQ(oversized_payment.error(), ConsensusError::DataTooLarge);
            transactions.push_back(paid.value());
        } else {
            TEST_REQUIRE(!settlement.value().has_value());
        }
        SectionBatchData batch;
        batch.manifest.first_section         = first;
        batch.manifest.last_section          = first + ShadowSectionInterval - 1;
        batch.manifest.previous_section_root = prior_section_root;
        batch.manifest.parent_time           = height - 1;
        std::vector<std::string> proof_leaves;
        for (auto section = first; section <= batch.manifest.last_section; ++section) {
            Section value { .id = SectionId(section) };
            if (section == first)
                value.transactions.insert(transactions.begin(), transactions.end());
            for (const auto& transaction : value.transactions) {
                batch.manifest.transaction_hashes.push_back(consensus_transaction_hash(transaction));
                if (proof_samples != 0) {
                    if (auto leaf = storage_proof_leaf(transaction); leaf.has_value())
                        proof_leaves.push_back(std::move(leaf.value()));
                }
            }
            auto bytes = Json::serialize(value);
            batch.manifest.payload_bytes += bytes.size();
            batch.sections.emplace_back(section, std::move(bytes));
        }
        batch.manifest.transaction_root = calculate_transaction_root(batch.manifest.transaction_hashes);
        batch.manifest.data_root        = calculate_data_root(batch.sections);
        const auto projected            = ConsensusStateTestFixture::project(service, batch, parent);
        TEST_REQUIRE(projected.has_value());
        TEST_REQUIRE_EQ(projected.value()->state.minted_units, height < 11 ? 0 : 10);
        TEST_REQUIRE_EQ(projected.value()->root, mining_state_root(projected.value()->state));
        // All checks of one batch share its state. Other sections or another parent do not get it.
        TEST_REQUIRE(ConsensusStateTestFixture::project(service, batch, parent).value() == projected.value());
        auto changed_batch                    = batch;
        changed_batch.sections.front().second = "invalid";
        const auto changed                    = ConsensusStateTestFixture::project(service, changed_batch, parent);
        TEST_REQUIRE(!changed.has_value() || changed.value() != projected.value());
        if (parent.phase != Phase::Genesis) {
            auto other_parent        = parent;
            other_parent.header_hash = std::string(64, '0');
            TEST_REQUIRE(!ConsensusStateTestFixture::project(service, batch, other_parent).has_value());
        }
        // Different manifests give different keys, so this makes more states than the limit.
        for (std::uint64_t number = 1; number <= 9; ++number) {
            auto variant = batch;
            variant.manifest.payload_bytes += number;
            TEST_REQUIRE(ConsensusStateTestFixture::project(service, variant, parent).has_value());
        }
        TEST_REQUIRE(ConsensusStateTestFixture::kept_states_bounded(service));
        if (proof_samples != 0)
            proof_history = extend_proof_history(proof_history, proof_samples, proof_leaves).value();
        const auto        root = node->dag()->shadow_batch_section_root(batch).value();
        StateCommitmentV2 state { .network_id                = network.id(),
                                  .epoch                     = 1,
                                  .height                    = height,
                                  .previous_state_commitment = prior_state,
                                  .section_root              = root,
                                  .account_state_root        = std::string(64, 'b'),
                                  .contract_state_root       = std::string(64, 'c'),
                                  .token_registry_root       = std::string(64, 'd'),
                                  .mining_state_root         = projected.value()->root,
                                  .validator_set_hash        = view.hash(),
                                  .next_validator_set_hash   = next_set_hash,
                                  .proof_history             = proof_history };
        Proposal          proposal { .header             = { .network_id              = network.id(),
                                                             .epoch                   = 1,
                                                             .height                  = height,
                                                             .view                    = height,
                                                             .dag_section             = batch.manifest.last_section,
                                                             .parent_certificate_hash = hash_certificate(parent),
                                                             .section_root            = root,
                                                             .transaction_root        = batch.manifest.transaction_root,
                                                             .batch_root              = hash_batch_manifest(batch.manifest),
                                                             .validator_set_hash      = view.hash(),
                                                             .state_commitment        = hash_state_commitment(state),
                                                             .logical_time            = height },
                                     .state              = state,
                                     .batch              = batch.manifest,
                                     .parent_certificate = parent,
                                     .proposer_id        = OpenConsensus::leader_id(view, participants, height) };
        proposal.sortition_proof = OpenConsensus::proposal_proof(view, participants, proposal.proposer_id, height);
        const auto* signer       = &OpenConsensus::key_of(participants, proposal.proposer_id);
        proposal.signature       = sign_payload(*signer, proposal_signing_payload(proposal)).value();
        batch.header_hash  = hash_header(proposal.header);
        TEST_REQUIRE(node->dag()->validate_shadow_batch(proposal, batch, MaximumShadowBatchBytes).has_value());
        if (height == 2) {
            auto skipped                 = ready.front();
            skipped.intent.account_nonce = 2;
            skipped.intent               = make_intent(skipped.intent, skipped.metadata, provider).value();
            auto    invalid_batch        = batch;
            Section invalid { .id = SectionId(first) };
            invalid.transactions.insert(materialize_intent(skipped, first, height - 1, { }).value());
            invalid_batch.sections.front().second = Json::serialize(invalid);
            const auto rejected = ConsensusStateTestFixture::admit(service, proposal, invalid_batch);
            TEST_REQUIRE(!rejected.has_value() && rejected.error() == ConsensusError::InvalidNonce);
            // A request must carry its batch's time, not another one the leader picked.
            auto    late_batch = batch;
            Section late { .id = SectionId(first) };
            late.transactions.insert(materialize_intent(ready.front(), first, height, { }).value());
            late_batch.sections.front().second = Json::serialize(late);
            const auto late_rejected = ConsensusStateTestFixture::admit(service, proposal, late_batch);
            TEST_REQUIRE(!late_rejected.has_value() && late_rejected.error() == ConsensusError::InvalidProposalTime);
            TEST_REQUIRE(!service.intent_receipt(hash_intent(skipped.intent)).value().has_value());
        }
        {
            WireFormat::Scope legacy(WireFormat::Mode::Legacy);
            TEST_REQUIRE(ConsensusStateTestFixture::admit(service, proposal, batch).has_value());
            if (paid.has_value()) {
                TEST_REQUIRE(service.verify_mining_transaction(paid.value()));
                TEST_REQUIRE_EQ(paid.value().calculate_hash(), paid.value().hash());
            }
        }
        TEST_REQUIRE(engine->observe_proposal(proposal).has_value());
        TEST_REQUIRE(engine->stage_batch(batch).has_value());
        if (height == 1) {
            ConsensusStateTestFixture::require_commitment_errors(service, proposal);
        }
        ConsensusStateTestFixture::receive_observer_proposal(service,
                                                             proposal,
                                                             view,
                                                             *signer,
                                                             view.find(proposal.proposer_id)->node_identifier);
        const auto certificate = OpenConsensus::certify(view,
                                                        participants,
                                                        Vote { .network_id  = network.id(),
                                                               .epoch       = 1,
                                                               .height      = height,
                                                               .view        = height,
                                                               .header_hash = batch.header_hash },
                                                        5);
        if (height == 13) {
            auto ordered_socket = std::make_shared<RecoverySocket>(*node->network(), "ordered-peer");
            {
                auto connections = *node->network()->connections();
                connections->insert(ordered_socket);
            }
            bool observed              = false;
            auto subscription          = service.finalized_event().subscribe([&](const FinalizedCheckpoint&) {
                observed = true;
                TEST_REQUIRE_EQ(ordered_socket->certified_height.load(), certificate.height);
            });
            auto invalid               = certificate;
            invalid.signatures.front() = "invalid";
            TEST_REQUIRE(!ConsensusStateTestFixture::announce(service, invalid));
            TEST_REQUIRE_EQ(ordered_socket->certificates.load(), 0U);
            TEST_REQUIRE(!observed);
            TEST_REQUIRE(ConsensusStateTestFixture::announce(service, certificate));
            TEST_REQUIRE(observed);
            {
                auto connections = *node->network()->connections();
                connections->erase(ordered_socket);
            }
        } else {
            TEST_REQUIRE(engine->accept_certificate(certificate).has_value());
        }
        const std::uint64_t certified_nonce = height >= 8 ? 2 : (height >= 2 ? 1 : 0);
        TEST_REQUIRE_EQ(ConsensusStateTestFixture::certified_nonce(service, provider.id()), certified_nonce);
        if (height == 2) {
            // A certified nonce must remain reserved even when its pending copy is gone.
            ConsensusStateTestFixture::expire(service, hash_intent(ready.front().intent));
            TEST_REQUIRE_EQ(ConsensusStateTestFixture::next_nonce(service, provider.id()).value(), 2);
            std::vector<std::string> queued_requests;
            for (std::size_t index = 0; index < 64; ++index) {
                const StorageDataset extra { .bytes = 1,
                                             .root =
                                                 Utils::calculate_hash("background-" + std::to_string(index)) };
                const auto           accepted =
                    service.submit_mining_request(IntentOperation::StorageRegister,
                                                  Utils::to_base64(MessagePack::serialize(extra)),
                                                  provider);
                if (accepted.has_value())
                    queued_requests.push_back(accepted.value());
                else
                    TEST_REQUIRE(accepted.error() == ConsensusError::PoolFull);
            }
            TEST_REQUIRE(!queued_requests.empty());
            // The account has no coins yet, and the pool takes no transfer beyond the balance
            const TransactionIntentV2 foreground { .network_id           = network.id(),
                                                   .sender               = provider.id(),
                                                   .receiver             = provider.id(),
                                                   .amount               = "0",
                                                   .operation            = IntentOperation::Cancel,
                                                   .expires_after_height = 999 };
            for (std::size_t index = 0; index < 48; ++index) {
                const auto accepted = service.submit_local_intent(foreground, "", provider);
                TEST_REQUIRE(accepted.has_value());
                queued_requests.push_back(accepted.value());
            }
            ConsensusStateTestFixture::expire_batch(service, queued_requests);
            TEST_REQUIRE_EQ(ConsensusStateTestFixture::next_nonce(service, provider.id()).value(), 2);
            const StorageDataset resumed_dataset { .bytes = 1, .root = Utils::calculate_hash("resumed-mining") };
            const auto           resumed =
                service.submit_mining_request(IntentOperation::StorageRegister,
                                              Utils::to_base64(MessagePack::serialize(resumed_dataset)),
                                              provider);
            TEST_REQUIRE(resumed.has_value());
            ConsensusStateTestFixture::expire(service, resumed.value());
            std::vector<std::string> window_requests;
            for (std::uint64_t nonce = 2; nonce <= 64; ++nonce) {
                const auto request = make_intent(TransactionIntentV2 { .network_id    = network.id(),
                                                                       .sender        = provider.id(),
                                                                       .receiver      = provider.id(),
                                                                       .amount        = "0",
                                                                       .operation     = IntentOperation::Cancel,
                                                                       .account_nonce = nonce,
                                                                       .expires_after_height = 1000 },
                                                 "",
                                                 provider);
                TEST_REQUIRE(request.has_value());
                const auto accepted = service.submit_intent({ request.value(), "" });
                TEST_REQUIRE(accepted.has_value());
                window_requests.push_back(accepted.value());
            }
            const auto full_window = ConsensusStateTestFixture::next_nonce(service, provider.id());
            TEST_REQUIRE(!full_window.has_value() && full_window.error() == ConsensusError::PoolFull);
            const auto blocked_mining =
                service.submit_mining_request(IntentOperation::StorageUnregister,
                                              Utils::to_base64(MessagePack::serialize(dataset_id)),
                                              provider);
            TEST_REQUIRE(!blocked_mining.has_value() && blocked_mining.error() == ConsensusError::PoolFull);
            ConsensusStateTestFixture::expire_batch(service, window_requests);
        }
        batches.emplace(height, batch);
        if (height == 9) {
            const auto historical = engine->proposal_for(batches.at(8).header_hash).value();
            TEST_REQUIRE(ConsensusStateTestFixture::admit(service, historical, batches.at(8)).has_value());
            auto expired_batch = batches.at(8);
            auto section       = Json::deserialize<Section>(expired_batch.sections.front().second).value();
            TEST_REQUIRE(section.transactions.size() == 1);
            auto envelope                        = intent_from_transaction(*section.transactions.begin()).value();
            envelope.intent.valid_after_height   = 0;
            envelope.intent.expires_after_height = historical.header.height - 1;
            envelope.intent      = make_intent(envelope.intent, envelope.metadata, provider).value();
            section.transactions = {
                materialize_intent(envelope, expired_batch.sections.front().first, historical.header.height - 1, { })
                    .value()
            };
            expired_batch.sections.front().second = Json::serialize(section);
            const auto rejected = ConsensusStateTestFixture::admit(service, historical, expired_batch);
            TEST_REQUIRE(!rejected.has_value() && rejected.error() == ConsensusError::IntentExpired);
        }
        if (height >= 3) {
            const auto proof =
                engine->finality_proof_for_section((height - 2) * ShadowSectionInterval).value().value();
            TEST_REQUIRE(ConsensusStateTestFixture::persist(service, proof, batches.at(height - 2)).has_value());
            TEST_REQUIRE(ConsensusStateTestFixture::persist(service, proof, batches.at(height - 2)).has_value());
            if (height == 5) {
                // Heights without a payout do not rewrite the snapshot; store this one to damage it.
                ConsensusStateTestFixture::write_snapshot(service);
                const auto saved = FileIo::read_all("consensus/mining-state-v2.msgpack").value();
                auto decoded = msgpack::unpack(saved.data(), saved.size());
                auto& epochs = decoded.get().via.array.ptr[1].via.array.ptr[6];
                TEST_REQUIRE(epochs.type == msgpack::type::MAP && epochs.via.map.size > 0);
                auto& epoch = epochs.via.map.ptr[0].val;
                TEST_REQUIRE(epoch.type == msgpack::type::ARRAY && epoch.via.array.size == 12);
                epoch.via.array.size = 11;
                const auto incompatible = MessagePack::serialize(decoded.get());
                TEST_REQUIRE(FileIo::write_atomic("consensus/mining-state-v2.msgpack", incompatible).has_value());
                ConsensusStateTestFixture::forget(service);
                const auto restored = ConsensusStateTestFixture::persist(service, proof, batches.at(height - 2));
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
                TEST_REQUIRE(restored.has_value());
                TEST_REQUIRE_EQ(ConsensusStateTestFixture::finalized_root(service),
                                proof.finalized_proposal.state.mining_state_root);
                TEST_REQUIRE_EQ(FileIo::read_all("consensus/mining-state-v2.msgpack.stale").value(), incompatible);
#else
                TEST_REQUIRE(!restored.has_value() && restored.error() == ConsensusError::StorageFailure);
                TEST_REQUIRE_EQ(FileIo::read_all("consensus/mining-state-v2.msgpack").value(), incompatible);
#endif
                TEST_REQUIRE(FileIo::write_atomic("consensus/mining-state-v2.msgpack", saved).has_value());
            }
            // Restore the snapshot before the applied marker advances: interrupted commit is idempotent.
            ConsensusStateTestFixture::forget(service);
            TEST_REQUIRE(ConsensusStateTestFixture::persist(service, proof, batches.at(height - 2)).has_value());
            TEST_REQUIRE(ConsensusStateTestFixture::kept_states_new(service));
            if (height != 13) {
                const auto applied = ConsensusStateTestFixture::apply(service, proof);
                if (!applied.has_value())
                    std::fprintf(stderr,
                                 "apply height %llu failed: %u\n",
                                 static_cast<unsigned long long>(proof.finalized_proposal.header.height),
                                 static_cast<unsigned>(applied.error()));
                TEST_REQUIRE(applied.has_value());
            }
            TEST_REQUIRE(!ConsensusStateTestFixture::apply(service, proof).has_value());
            TEST_REQUIRE_EQ(ConsensusStateTestFixture::certified_nonce(service, provider.id()), certified_nonce);
            if (height == 7) {
                // The snapshot of height 4 stays on disk; a restart replays height 5 from the DAG.
                TEST_REQUIRE(!ConsensusStateTestFixture::snapshot_current(service));
                const auto root = ConsensusStateTestFixture::finalized_root(service);
                ConsensusStateTestFixture::forget(service);
                TEST_REQUIRE_EQ(ConsensusStateTestFixture::finalized_root(service), root);
                TEST_REQUIRE(ConsensusStateTestFixture::snapshot_current(service));
            }
        }
        parent             = certificate;
        prior_state        = proposal.header.state_commitment;
        prior_section_root = root;
    }
    ConsensusStateTestFixture::require_pending_retention(service);
    TEST_REQUIRE(paid.has_value());
    Balances balances;
    node->dag()->cache().process_transaction(paid.value(), balances);
    TEST_REQUIRE(balances.at({ provider.id(), ActorId { } }) == BigNumberFloat::create("0.0000001").value());
    const auto before = ConsensusStateTestFixture::parent(service, parent).value();
    TEST_REQUIRE_EQ(before.minted_units, 10);
    const auto credited = node->dag()->calculate_actors_balance({ provider.id() }, SectionId(220));
    TEST_REQUIRE(credited.at({ provider.id(), ActorId { } }) == BigNumberFloat::create("0.0000001").value());
    const auto rewound = node->dag()->calculate_actors_balance({ provider.id() }, SectionId(200));
    const auto old     = rewound.find({ provider.id(), ActorId { } });
    TEST_REQUIRE(old == rewound.end() || old->second == 0);
    TEST_REQUIRE(std::filesystem::remove("consensus/mining-state-v2.msgpack"));
    ConsensusStateTestFixture::forget(service);
    TEST_REQUIRE_EQ(mining_state_root(ConsensusStateTestFixture::parent(service, parent).value()),
                    mining_state_root(before));
    const auto saved = FileIo::read_all("consensus/mining-state-v2.msgpack").value();
    TEST_REQUIRE(FileIo::write_atomic("consensus/mining-state-v2.msgpack", "corrupt").has_value());
    ConsensusStateTestFixture::forget(service);
    const auto restored = ConsensusStateTestFixture::parent(service, parent);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    TEST_REQUIRE(restored.has_value());
    TEST_REQUIRE_EQ(mining_state_root(restored.value()), mining_state_root(before));
    TEST_REQUIRE_EQ(FileIo::read_all("consensus/mining-state-v2.msgpack.stale").value(), std::string("corrupt"));
#else
    TEST_REQUIRE(!restored.has_value() && restored.error() == ConsensusError::StorageFailure);
    TEST_REQUIRE_EQ(FileIo::read_all("consensus/mining-state-v2.msgpack").value(), std::string("corrupt"));
#endif
    {
        // A whole snapshot this node holds no finality for is rebuilt from the history, as a missing one is
        auto       decoded = msgpack::unpack(saved.data(), saved.size());
        const auto hash    = decoded.get().via.array.ptr[0].as<std::string>();
        auto       foreign = saved;
        const auto at      = foreign.find(hash);
        TEST_REQUIRE(!hash.empty() && at != std::string::npos);
        foreign.replace(at, hash.size(), std::string(hash.size(), 'f'));
        TEST_REQUIRE(FileIo::write_atomic("consensus/mining-state-v2.msgpack", foreign).has_value());
        ConsensusStateTestFixture::forget(service);
        TEST_REQUIRE_EQ(mining_state_root(ConsensusStateTestFixture::parent(service, parent).value()),
                        mining_state_root(before));
        TEST_REQUIRE_EQ(FileIo::read_all("consensus/mining-state-v2.msgpack.stale").value(), foreign);
    }
    TEST_REQUIRE(FileIo::write_atomic("consensus/mining-state-v2.msgpack", saved).has_value());
    TEST_REQUIRE_EQ(mining_state_root(ConsensusStateTestFixture::parent(service, parent).value()),
                    mining_state_root(before));
    const auto last_applied  = engine->finality_proof_for_section(220).value().value();
    const auto expected_root = mining_state_root(before);
    service.deactivate();
    const auto next_leader = OpenConsensus::leader_id(view, participants, 14);
    TEST_REQUIRE(ShadowConsensus::write_identity(
                     "consensus", OpenConsensus::participant_of(participants, next_leader).identity_document())
                     .has_value());
    auto restarted = ShadowConsensus::load("consensus", network.id());
    TEST_REQUIRE(restarted.has_value());
    ConsensusStateTestFixture::attach(service,
                                      std::move(restarted.value()),
                                      AppliedCheckpoint { last_applied.finalized_proposal.header.height,
                                                          hash_header(last_applied.finalized_proposal.header) });
    TEST_REQUIRE_EQ(mining_state_root(ConsensusStateTestFixture::parent(service, parent).value()), expected_root);
    ConsensusStateTestFixture::require_stale_vote_ignored(service, batches.at(1).header_hash);
    {
        // A pruned finalized batch is still served to a lagging peer, rebuilt from the DAG.
        auto&      archive = ConsensusStateTestFixture::engine_of(service);
        const auto proofs  = archive.finality_proofs_after(0, 2);
        TEST_REQUIRE(proofs.has_value() && proofs.value().size() == 2);
        const auto& oldest = proofs.value().front().finalized_proposal;
        const auto  header = hash_header(oldest.header);
        const auto  stored = archive.batch_for(header);
        TEST_REQUIRE(stored.has_value());
        TEST_REQUIRE(archive.has_batch(header));
        TEST_REQUIRE(!archive.has_batch(std::string(64, '0')));
        TEST_REQUIRE(archive.prune_stored_batches(oldest.header.height + 1).has_value());
        TEST_REQUIRE(!archive.batch_for(header).has_value());
        TEST_REQUIRE(!archive.has_batch(header));
        const auto observer_peer = "public-batch-observer";
        auto       observer      = std::make_shared<RecoverySocket>(*node->network(), observer_peer);
        {
            auto connections = *node->network()->connections();
            connections->insert(observer);
        }
        TEST_REQUIRE(service.active());
        const auto meta = node->network()->peer_meta_for(observer_peer);
        TEST_REQUIRE(meta.has_value() && meta.value().supports_shadow_consensus());
        TEST_REQUIRE_EQ(archive.validators().document().network_id, network.id());
        TEST_REQUIRE_EQ(archive.validators().document().epoch, 1U);
        const auto available = ConsensusStateTestFixture::finalized_batch(service, oldest);
        TEST_REQUIRE(available.has_value());
        BatchReply                reply;
        const SectionBatchRequest request { .network_id = network.id(), .epoch = 1, .header_hash = header };
        service.receive_batch_request(request, Responder(&reply), observer_peer);
        TEST_REQUIRE_EQ(reply.responses, 1U);
        TEST_REQUIRE_EQ(reply.batch.header_hash, header);
        TEST_REQUIRE_EQ(reply.batch.sections, stored.value().sections);
        auto wrong_network       = request;
        wrong_network.network_id = provider.id();
        service.receive_batch_request(wrong_network, Responder(&reply), observer_peer);
        TEST_REQUIRE_EQ(reply.responses, 1U);
        service.receive_batch_request(request, Responder(&reply), "unknown-peer");
        TEST_REQUIRE_EQ(reply.responses, 1U);
        {
            auto connections = *node->network()->connections();
            connections->erase(observer);
        }
        const auto rebuilt = ConsensusStateTestFixture::finalized_batch(service, oldest);
        TEST_REQUIRE(rebuilt.has_value());
        TEST_REQUIRE_EQ(hash_batch_manifest(rebuilt.value().manifest), oldest.header.batch_root);
        TEST_REQUIRE(MessagePack::serialize(rebuilt.value()) == MessagePack::serialize(stored.value()));
        TEST_REQUIRE(archive.batch_for(hash_header(proofs.value().back().finalized_proposal.header)).has_value());
    }
    // A repeated registration is signed and structurally valid, but the mining state refuses it: the pool does not
    // take it, so it costs the chain nothing and its nonce stays free
    const auto repeated_envelope =
        intent_from_transaction(request(IntentOperation::StorageRegister, dataset, 3, 261, 14)).value();
    TEST_REQUIRE(!service.submit_intent(repeated_envelope).has_value());
    TEST_REQUIRE(service.ready_intents(10, 1024 * 1024).empty());
    // One that the pool took before the state changed goes in its batch as refused and uses its nonce; the next one
    // of its sender waits for the next block
    const auto next_envelope =
        intent_from_transaction(request(IntentOperation::StorageRegister, dataset, 4, 261, 14)).value();
    const auto provider_key = Utils::to_base64(provider.key().public_key());
    ConsensusStateTestFixture::pool(service, repeated_envelope, provider_key);
    ConsensusStateTestFixture::pool(service, next_envelope, provider_key);
    TEST_REQUIRE(ConsensusStateTestFixture::refuses_first_only(service,
                                                               hash_intent(repeated_envelope.intent),
                                                               hash_intent(next_envelope.intent)));
    // The rest goes on without them
    ConsensusStateTestFixture::expire_batch(service,
                                            { hash_intent(repeated_envelope.intent),
                                              hash_intent(next_envelope.intent) });
    TEST_REQUIRE(service.ready_intents(10, 1024 * 1024).empty());
    TEST_REQUIRE(std::filesystem::remove(alias_path.native()));
    node->dfs()->notify_local_removed(provider.id(), alias_row.file_id);
    // The pass runs apart from consensus
    std::vector<IntentEnvelope> withdrawal;
    for (int attempt = 0; attempt < 500 && withdrawal.empty(); ++attempt) {
        node->data_mining_manager()->consensus_progress();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        withdrawal = service.ready_intents(10, 1024 * 1024);
    }
    TEST_REQUIRE(withdrawal.size() == 1
                 && withdrawal.front().intent.operation == IntentOperation::StorageUnregister);
    node->data_mining_manager()->set_enabled(false);
    // Local transfers share the account with pending proof work and must reserve distinct nonces.
    const auto local_transfer = TransactionIntentV2 { .network_id           = network.id(),
                                                      .sender               = provider.id(),
                                                      .receiver             = network.id(),
                                                      .amount               = "0.00000001",
                                                      .operation            = IntentOperation::Transfer,
                                                      .expires_after_height = 1000 };
    const auto transfer_a     = service.submit_local_intent(local_transfer, "local-a", provider);
    const auto transfer_b     = service.submit_local_intent(local_transfer, "local-b", provider);
    TEST_REQUIRE(transfer_a.has_value() && transfer_b.has_value() && transfer_a.value() != transfer_b.value());
    const auto local_ready = service.ready_intents(10, 1024 * 1024);
    TEST_REQUIRE_EQ(local_ready.size(), std::size_t(3));
    TEST_REQUIRE_EQ(local_ready[1].intent.account_nonce, local_ready[0].intent.account_nonce + 1);
    TEST_REQUIRE_EQ(local_ready[2].intent.account_nonce, local_ready[1].intent.account_nonce + 1);
    ConsensusStateTestFixture::expire(service, hash_intent(local_ready.front().intent));
    TEST_REQUIRE(service.ready_intents(10, 1024 * 1024).empty());
    TEST_REQUIRE(service.repair_local_nonce_gap(provider).value());
    TEST_REQUIRE(!service.repair_local_nonce_gap(provider).value());
    const auto repaired = service.ready_intents(10, 1024 * 1024);
    TEST_REQUIRE_EQ(repaired.size(), std::size_t(3));
    TEST_REQUIRE(repaired.front().intent.operation == IntentOperation::Cancel);
    TEST_REQUIRE_EQ(hash_intent(repaired[1].intent), transfer_a.value());
    TEST_REQUIRE_EQ(hash_intent(repaired[2].intent), transfer_b.value());
    const auto cancel   = materialize_intent(repaired.front(), 261, 14, { }).value();
    const auto frontier = SectionId(260);
    TEST_REQUIRE(node->dag()->prove_transaction(cancel, { }, nullptr, &frontier)
                 == TransactionProveError::NoError);
    const auto prior_balances = balances;
    node->dag()->cache().process_transaction(cancel, balances);
    TEST_REQUIRE(balances == prior_balances);
    auto unsigned_cancel = cancel;
    unsigned_cancel.set_consensus_intent("", { });
    unsigned_cancel.update_hash();
    TEST_REQUIRE(node->dag()->prove_transaction(unsigned_cancel, { }, nullptr, &frontier)
                 != TransactionProveError::NoError);
    TEST_REQUIRE_EQ(service.finalized_mining_state().value().minted_units, 10);
    service.deactivate();
    TEST_REQUIRE(std::filesystem::remove("consensus/identity.msgpack"));
    {
        DbConnector database("consensus/safety-epoch-1.sqlite");
        TEST_REQUIRE(database.open());
        TEST_REQUIRE(database.query("DELETE FROM consensus_batches WHERE height > 11"));
    }
    // An observer can persist certificates before their unfinalized batches arrive.
    const auto observer_restart = service.activate(network.id());
    TEST_REQUIRE(observer_restart.has_value() && observer_restart.value());
    TEST_REQUIRE(service.active() && !service.voting());
    TEST_REQUIRE_EQ(service.finalized_mining_state().value().minted_units, 10);
    const auto waiting_nonce = ConsensusStateTestFixture::next_nonce(service, provider.id());
    TEST_REQUIRE(!waiting_nonce.has_value() && waiting_nonce.error() == ConsensusError::DataUnavailable);
    const auto waiting_transfer = service.submit_local_intent(local_transfer, "after-batch-sync", provider);
    TEST_REQUIRE(!waiting_transfer.has_value() && waiting_transfer.error() == ConsensusError::DataUnavailable);
    TEST_REQUIRE(service.ready_intents(10, 1024 * 1024).empty());
    ConsensusStateTestFixture::require_missing_batch_request(service, batches.at(13).header_hash);
    TEST_REQUIRE(ConsensusStateTestFixture::stage(service, batches.at(13)).has_value());
    ConsensusStateTestFixture::require_missing_batch_request(service, batches.at(12).header_hash);
    {
        const auto recovery_peer = view.find(validator_id_for(keys[0].public_key()))->node_identifier;
        ConsensusStateTestFixture::authenticate(service, view, keys[0], recovery_peer);
        const auto& lost = batches.at(12);
        service.receive_batch_data(SectionBatchBody { lost.header_hash, lost.manifest, lost.sections, {} },
                                   recovery_peer);
    }
    TEST_REQUIRE_EQ(service.ready_intents(10, 1024 * 1024).size(), repaired.size());
    const auto restored_nonce = ConsensusStateTestFixture::next_nonce(service, provider.id());
    TEST_REQUIRE(restored_nonce.has_value());
    TEST_REQUIRE_EQ(restored_nonce.value(), repaired.back().intent.account_nonce + 1);
    const auto restored_pending = service.ready_intents(10, 1024 * 1024);
    TEST_REQUIRE_EQ(restored_pending.size(), repaired.size());
    for (std::size_t index = 0; index < repaired.size(); ++index)
        TEST_REQUIRE_EQ(hash_intent(restored_pending[index].intent), hash_intent(repaired[index].intent));
    const auto resumed_transfer = service.submit_local_intent(local_transfer, "after-batch-sync", provider);
    TEST_REQUIRE(resumed_transfer.has_value());
    const auto resumed_pending = service.ready_intents(10, 1024 * 1024);
    TEST_REQUIRE_EQ(resumed_pending.size(), repaired.size() + 1);
    TEST_REQUIRE_EQ(resumed_pending.back().intent.account_nonce, restored_nonce.value());
    TEST_REQUIRE_EQ(hash_intent(resumed_pending.back().intent), resumed_transfer.value());
    const auto tip     = ConsensusStateTestFixture::highest(service);
    const auto peer_id = validator_id_for(keys[0].public_key());
    const auto peer    = view.find(peer_id)->node_identifier;
    auto       socket  = std::make_shared<RecoverySocket>(*node->network(), peer);
    {
        auto connections = *node->network()->connections();
        connections->insert(socket);
    }
    ConsensusStateTestFixture::authenticate(service, view, keys[0], peer);
    TimeoutVote stale { .network_id          = network.id(),
                        .epoch               = 1,
                        .view                = tip.view,
                        .highest_certificate = ConsensusStateTestFixture::certified_parent(service),
                        .validator_id        = peer_id };
    stale = signed_timeout(stale);
    // A validator drops a certificate from an observer, so an observer leaves the answer to the validators
    service.receive_timeout_vote(stale, peer);
    TEST_REQUIRE_EQ(socket->certificates.load(), 0U);
    // The answers to a lagging validator, from a seat of the set that is not its own. A validator relays, and the
    // relay takes one copy of an envelope a millisecond: each answer waits for the next one
    const auto next_ms = [] {
        const auto start = Utils::current_date_ms();
        while (Utils::current_date_ms() == start) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    };
    ConsensusStateTestFixture::seat(service, participants[1].identity());
    next_ms();
    service.receive_timeout_vote(stale, peer);
    TEST_REQUIRE_EQ(socket->certificates.load(), 1U);
    TEST_REQUIRE_EQ(socket->certified_height.load(), tip.height);
    {
        // A validator that missed the timeout certificate of a view we left gets it back.
        // The certificate comes from other validators, as on the stand: this node holds none
        // of its votes, so the lagging vote cannot complete a quorum and re-form it here.
        std::uint64_t      seats    = 0;
        TimeoutCertificate received = timeout_certificate(
            TimeoutCertificate { .network_id          = network.id(),
                                 .epoch               = 1,
                                 .view                = tip.view + 1,
                                 .highest_certificate = tip },
            [&](std::size_t index) {
                if (view.active()[index].validator_id == peer_id || view.has_quorum(seats))
                    return false;
                seats += view.active()[index].weight;
                return true;
            });
        TEST_REQUIRE(ConsensusStateTestFixture::apply_timeout(service, received));
        TEST_REQUIRE_EQ(ConsensusStateTestFixture::current_view(service), tip.view + 2);
        TimeoutVote lagging { .network_id          = network.id(),
                              .epoch               = 1,
                              .view                = tip.view + 1,
                              .highest_certificate = tip,
                              .validator_id        = peer_id };
        lagging            = signed_timeout(lagging);
        const auto sent    = socket->timeout_certificates.load();
        next_ms();
        service.receive_timeout_vote(lagging, peer);
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), sent + 1);
        // A validator that goes quiet after that vote gets the certificate again from the timer,
        // once per view timeout (one failed view: 8 s + 1.25 s), and never while it may still vote.
        const auto voted = std::chrono::steady_clock::now();
        ConsensusStateTestFixture::resend_missed(service, voted + std::chrono::seconds(5));
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), sent + 1);
        next_ms();
        ConsensusStateTestFixture::resend_missed(service, voted + std::chrono::seconds(10));
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), sent + 2);
        ConsensusStateTestFixture::resend_missed(service, voted + std::chrono::seconds(15));
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), sent + 2);
        next_ms();
        ConsensusStateTestFixture::resend_missed(service, voted + std::chrono::seconds(20));
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), sent + 3);
        TimeoutVote current = lagging;
        current.view        = tip.view + 2;
        current             = signed_timeout(current);
        service.receive_timeout_vote(current, peer);
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), sent + 3);
        ConsensusStateTestFixture::resend_missed(service, voted + std::chrono::seconds(60));
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), sent + 3);
    }
    {
        // Two validators that answer a timeout certificate with another one would never stop.
        const auto old = timeout_certificate(
            TimeoutCertificate { .network_id = network.id(),
                                 .epoch      = 1,
                                 .view       = tip.view - 1,
                                 .highest_certificate =
                                     ConsensusStateTestFixture::engine_of(service).genesis_certificate() },
            [](std::size_t) { return true; });
        const auto certificates = socket->certificates.load();
        const auto timeouts     = socket->timeout_certificates.load();
        next_ms();
        service.receive_timeout_certificate(old, peer);
        TEST_REQUIRE_EQ(socket->certificates.load(), certificates + 1);
        TEST_REQUIRE_EQ(socket->timeout_certificates.load(), timeouts);
    }
    ConsensusStateTestFixture::seat(service, std::nullopt);
    const auto unknown = OpenConsensus::certify(view,
                                                participants,
                                                Vote { .network_id  = network.id(),
                                                       .epoch       = 1,
                                                       .height      = tip.height + 1,
                                                       .view        = tip.view + 1,
                                                       .header_hash = std::string(64, 'e') },
                                                5);
    // A timeout vote with a certificate of a block that this node does not have starts a sync.
    TimeoutVote future         = stale;
    future.view                = tip.view + 3;
    future.highest_certificate = unknown;
    future                     = signed_timeout(future);
    auto invalid               = future;
    invalid.signature[0]       = invalid.signature[0] == 'A' ? 'B' : 'A';
    ConsensusStateTestFixture::reset_sync_timer(service);
    service.receive_timeout_vote(invalid, peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), 0U);
    service.receive_timeout_vote(future, peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), 1U);
    TEST_REQUIRE_EQ(socket->sync_height.load(), tip.height - 2);
    auto invalid_certificate                       = unknown;
    invalid_certificate.signatures.front().front() = '?';
    ConsensusStateTestFixture::reset_sync_timer(service);
    service.receive_certificate(invalid_certificate, peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), 1U);
    service.receive_certificate(unknown, peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), 2U);
    TEST_REQUIRE_EQ(ConsensusStateTestFixture::highest(service).header_hash, tip.header_hash);
    {
        const auto sent = socket->syncs.load();
        ConsensusStateTestFixture::note_recent_sync(service, tip.height - 3);
        service.receive_certificate(unknown, peer);
        TEST_REQUIRE_EQ(socket->syncs.load(), sent);
        ConsensusStateTestFixture::seat(service, participants[1].identity());
        service.receive_certificate(invalid_certificate, peer);
        TEST_REQUIRE_EQ(socket->syncs.load(), sent);
        service.receive_certificate(unknown, peer);
        TEST_REQUIRE_EQ(socket->syncs.load(), sent + 1);
        TEST_REQUIRE_EQ(socket->sync_height.load(), tip.height - 2);
        ConsensusStateTestFixture::note_recent_sync(service, tip.height - 2);
        service.receive_certificate(unknown, peer);
        TEST_REQUIRE_EQ(socket->syncs.load(), sent + 1);
        ConsensusStateTestFixture::seat(service, std::nullopt);
    }
    TimeoutCertificate invalid_timeout { .network_id          = network.id(),
                                         .epoch               = 1,
                                         .view                = tip.view + 3,
                                         .highest_certificate = unknown };
    ConsensusStateTestFixture::reset_sync_timer(service);
    const auto before_invalid_timeout = socket->syncs.load();
    service.receive_timeout_certificate(invalid_timeout, peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), before_invalid_timeout);
    invalid_timeout.view          = tip.view;
    const auto before_invalid_tip = socket->certificates.load();
    service.receive_timeout_certificate(invalid_timeout, peer);
    TEST_REQUIRE_EQ(socket->certificates.load(), before_invalid_tip);
    const auto duplicate_page = ConsensusStateTestFixture::first_page(service);
    TEST_REQUIRE_EQ(duplicate_page.proofs.size(), MaximumShadowSyncProofs);
    const auto before_duplicate = socket->syncs.load();
    service.receive_sync_response(duplicate_page, peer);
    service.receive_sync_response(duplicate_page, peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), before_duplicate);
    // A node that is behind asks for the next page before it applies this one; a page it already has,
    // or a short one that ends the history, asks for nothing more.
    TEST_REQUIRE(pipelined_sync_height(duplicate_page, 0) == std::optional<std::uint64_t>(MaximumShadowSyncProofs));
    TEST_REQUIRE(!pipelined_sync_height(duplicate_page, 1).has_value());
    auto  closing_page = duplicate_page;
    auto& end          = closing_page.proofs.back().finalized_proposal.header;
    end.last_height    = end.height;
    TEST_REQUIRE(!pipelined_sync_height(closing_page, 0).has_value());
    auto short_page = duplicate_page;
    short_page.proofs.pop_back();
    TEST_REQUIRE(!pipelined_sync_height(short_page, 0).has_value());
    ConsensusStateTestFixture::reset_sync_timer(service);
    // An opening socket only challenges the peer: a request sent then reached a validator that did not know this
    // node yet. The answer to the challenge asks for sync, once however often it comes
    const auto before_connect = socket->syncs.load();
    for (unsigned i = 0; i < 16; ++i)
        ConsensusStateTestFixture::connect(service, peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), before_connect);
    for (unsigned i = 0; i < 16; ++i)
        ConsensusStateTestFixture::answer(service, view, keys[0], peer);
    TEST_REQUIRE_EQ(socket->syncs.load(), before_connect + 1);
    const auto other_peer   = view.find(validator_id_for(keys[1].public_key()))->node_identifier;
    auto       other_socket = std::make_shared<RecoverySocket>(*node->network(), other_peer);
    {
        auto connections = *node->network()->connections();
        connections->insert(other_socket);
    }
    ConsensusStateTestFixture::reset_sync_timer(service);
    const auto before_repair = socket->syncs.load();
    for (unsigned i = 0; i < 16; ++i)
        TEST_REQUIRE(!service.repair_section(std::numeric_limits<std::uint64_t>::max() - 1));
    TEST_REQUIRE_EQ(socket->syncs.load(), before_repair);
    TEST_REQUIRE_EQ(other_socket->syncs.load(), 1U);
    ConsensusStateTestFixture::reset_sync_timer(service);
    TEST_REQUIRE(!service.repair_section(std::numeric_limits<std::uint64_t>::max() - 1));
    TEST_REQUIRE_EQ(socket->syncs.load(), before_repair + 1);
    TEST_REQUIRE_EQ(other_socket->syncs.load(), 1U);
    {
        auto connections = *node->network()->connections();
        connections->erase(socket);
        connections->erase(other_socket);
    }
    service.deactivate();
    {
        DbConnector database("consensus/safety-epoch-1.sqlite");
        TEST_REQUIRE(database.open());
        TEST_REQUIRE(database.query("DELETE FROM consensus_batches WHERE height > 11"));
    }
    TEST_REQUIRE(service.activate(network.id()).value());
    TEST_REQUIRE(ConsensusStateTestFixture::stage(service, batches.at(13)).has_value());
    ConsensusStateTestFixture::require_missing_batch_request(service, batches.at(12).header_hash);
    ConsensusStateTestFixture::authenticate(service, view, keys[0], peer);
    ConsensusStateTestFixture::receive_voting_batch(service, batches.at(12), peer);
    {
        DbConnector database("consensus/safety-epoch-1.sqlite");
        TEST_REQUIRE(database.open());
        TEST_REQUIRE_EQ(database.select("SELECT hash FROM consensus_batches WHERE height = 12").size(),
                        std::size_t(1));
    }
    // A batch that arrives before its parent is kept and staged right after the parent. It was
    // dropped, so an observer behind by a few heights caught up one height per timeout round.
    // The request for a missing batch goes to a validator this node is connected to.
    service.deactivate();
    {
        DbConnector database("consensus/safety-epoch-1.sqlite");
        TEST_REQUIRE(database.open());
        TEST_REQUIRE(database.query("DELETE FROM consensus_batches WHERE height > 11"));
    }
    TEST_REQUIRE(service.activate(network.id()).value());
    {
        auto connections = *node->network()->connections();
        connections->insert(socket);
    }
    ConsensusStateTestFixture::authenticate(service, view, keys[0], peer);
    const auto& twelve   = batches.at(12).header_hash;
    const auto& thirteen = batches.at(13).header_hash;
    // The activation may have asked for it already, before the socket was connected.
    ConsensusStateTestFixture::forget_ancestor_request(service, twelve);
    ConsensusStateTestFixture::forget_ancestor_request(service, thirteen);
    ConsensusStateTestFixture::request_ancestor(service, thirteen, other_peer);
    TEST_REQUIRE(ConsensusStateTestFixture::ancestor_peer(service, thirteen) == std::optional<std::string>(peer));
    ConsensusStateTestFixture::age_ancestor_request(service, thirteen);
    ConsensusStateTestFixture::request_ancestor(service, thirteen, other_peer);
    TEST_REQUIRE(ConsensusStateTestFixture::ancestor_peer(service, thirteen) == std::optional<std::string>(peer));
    ConsensusStateTestFixture::receive_voting_batch(service, batches.at(13), peer);
    TEST_REQUIRE(!ConsensusStateTestFixture::holds_batch(service, thirteen));
    TEST_REQUIRE(ConsensusStateTestFixture::holds_orphan(service, thirteen));
    TEST_REQUIRE(ConsensusStateTestFixture::ancestor_peer(service, twelve) == std::optional<std::string>(peer));
    ConsensusStateTestFixture::receive_voting_batch(service, batches.at(12), peer);
    TEST_REQUIRE(ConsensusStateTestFixture::holds_batch(service, twelve));
    TEST_REQUIRE(ConsensusStateTestFixture::holds_batch(service, thirteen));
    TEST_REQUIRE(!ConsensusStateTestFixture::holds_orphan(service, thirteen));
    // The same is true for a batch from a validator without a connection to this node. Its relayed
    // message proved the sender only when it came. The kept batch was lost when it was tried again, so
    // the nodes at the end of a chain fell behind by seconds.
    service.deactivate();
    {
        DbConnector database("consensus/safety-epoch-1.sqlite");
        TEST_REQUIRE(database.open());
        TEST_REQUIRE(database.query("DELETE FROM consensus_batches WHERE height > 11"));
    }
    TEST_REQUIRE(service.activate(network.id()).value());
    ConsensusStateTestFixture::authenticate(service, view, keys[0], peer);
    ConsensusStateTestFixture::forget_ancestor_request(service, twelve);
    ConsensusStateTestFixture::forget_ancestor_request(service, thirteen);
    ConsensusStateTestFixture::request_ancestor(service, thirteen, peer);
    const auto& relayed_sender = *view.find(validator_id_for(keys[1].public_key()));
    ConsensusStateTestFixture::receive_relayed_batch(service, batches.at(13), relayed_sender);
    TEST_REQUIRE(ConsensusStateTestFixture::holds_orphan(service, thirteen));
    // A new try without the parent must keep the batch.
    ConsensusStateTestFixture::age_ancestor_request(service, thirteen);
    ConsensusStateTestFixture::request_ancestor(service, thirteen, peer);
    TEST_REQUIRE(ConsensusStateTestFixture::holds_orphan(service, thirteen));
    ConsensusStateTestFixture::receive_voting_batch(service, batches.at(12), peer);
    TEST_REQUIRE(ConsensusStateTestFixture::holds_batch(service, twelve));
    TEST_REQUIRE(ConsensusStateTestFixture::holds_batch(service, thirteen));
    TEST_REQUIRE(!ConsensusStateTestFixture::holds_orphan(service, thirteen));
    {
        auto connections = *node->network()->connections();
        connections->erase(socket);
    }
    for (const auto& envelope : service.ready_intents(64, 8 * 1024 * 1024))
        ConsensusStateTestFixture::expire(service, hash_intent(envelope.intent));
    node->data_mining_manager()->set_enabled(true);
    std::set<std::string> expected_roots;
    for (unsigned index = 0; index < 16; ++index) {
        const auto payload   = "mining-order-" + std::to_string(index);
        const auto committed = commit_storage_dataset(payload.size(), [&](std::uint64_t) {
            return std::expected<std::string, ConsensusError>(payload);
        });
        TEST_REQUIRE(committed.has_value());
        expected_roots.insert(committed.value().root);
        Dfs::DirRow row { .actor_id = provider.id(),
                          .owner_id = provider.id(),
                          .file_id  = fmt::format("{:064x}", index + 1),
                          .hash     = Utils::calculate_hash(payload),
                          .name     = "mining-order.bin",
                          .size     = payload.size(),
                          .type     = Dfs::FileType::File,
                          .state    = Dfs::FileState::Ready };
        const auto  path = Dfs::Path::file_path(provider.id(), row.file_id).value();
        TEST_REQUIRE(FileIo::write_atomic(path.native(), payload).has_value());
        node->dfs()->notify_stored(provider.id(), row);
    }
    std::set<std::string> requested_roots;
    const auto            progress_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (requested_roots != expected_roots && std::chrono::steady_clock::now() < progress_deadline) {
        node->data_mining_manager()->consensus_progress();
        for (const auto& envelope : service.ready_intents(64, 8 * 1024 * 1024)) {
            if (envelope.intent.operation != IntentOperation::StorageRegister)
                continue;
            const auto bytes = Utils::from_base64(envelope.metadata);
            TEST_REQUIRE(bytes.has_value());
            const auto registered = MessagePack::deserialize<StorageDataset>(bytes.value());
            TEST_REQUIRE(registered.has_value());
            if (expected_roots.contains(registered.value().root))
                requested_roots.insert(registered.value().root);
            ConsensusStateTestFixture::expire(service, hash_intent(envelope.intent));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_REQUIRE(requested_roots == expected_roots);
    node->data_mining_manager()->set_enabled(false);
    service.deactivate();
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
}
