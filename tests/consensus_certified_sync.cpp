#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "consensus_cluster.h"
#include "open_consensus_support.h"
#include "core/extrachain_node.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "utils/db_connector.h"

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService& service, std::unique_ptr<ShadowConsensus> shadow) {
            service.consensus_ = std::move(shadow);
            // Final blocks commit their requests, as after an activation.
            service.intent_store_ = std::make_unique<IntentStore>(service.directory_ / "intent-pool.sqlite");
            TEST_REQUIRE(service.intent_store_->open().has_value());
        }
        static auto respond(ConsensusService& service, const ShadowSyncRequest& request) {
            std::lock_guard lock(service.mutex_);
            return service.make_sync_response(request);
        }
        // Keeps a batch that came before its parent.
        static void keep(ConsensusService& service, const Proposal& proposal, const SectionBatchData& batch) {
            std::lock_guard lock(service.mutex_);
            service.pending_proposals_.insert_or_assign(batch.header_hash, proposal);
            service.keep_orphan_batch(batch, "peer");
        }
        static void receive(ConsensusService& service, const ShadowSyncResponse& response) {
            service.receive_sync_response(response, "peer");
        }
        // The peer of the last sync request, as when the node asked it
        static std::string& sync_peer(ConsensusService& service) {
            return service.last_sync_peer_;
        }
        static void recent_sync_request(ConsensusService& service, const std::string& peer) {
            service.last_sync_peer_    = peer;
            service.last_sync_request_ = std::chrono::steady_clock::now();
        }
        static void retry_after(ConsensusService& service, std::chrono::seconds elapsed) {
            const auto sent             = std::chrono::steady_clock::now() - elapsed;
            service.stalled_sync_since_ = sent;
            service.last_sync_request_  = sent;
            service.retry_stalled_sync();
        }
        // A candidate and its batch arrive from a validator
        static void candidate(ConsensusService& service, const Proposal& proposal, const SectionBatchData& batch) {
            std::lock_guard lock(service.mutex_);
            service.pending_proposals_.insert_or_assign(batch.header_hash, proposal);
            service.accept_batch_data(batch, "peer");
        }
        static bool certify(ConsensusService& service, const QuorumCertificate& certificate) {
            std::lock_guard lock(service.mutex_);
            return service.apply_certificate(certificate);
        }
        static bool certify(ConsensusService& service, const TimeoutCertificate& certificate) {
            std::lock_guard lock(service.mutex_);
            return service.apply_timeout_certificate(certificate);
        }
        static bool deferred(ConsensusService& service, const std::string& header_hash) {
            std::lock_guard lock(service.mutex_);
            return service.deferred_batches_.contains(header_hash);
        }
        // A later block names the batch
        static void need(ConsensusService& service, const std::string& header_hash) {
            std::lock_guard lock(service.mutex_);
            service.request_ancestor_batch(header_hash, "peer");
        }
    };
} // namespace ExtraChain::Consensus
using namespace ConsensusCluster;

namespace {
    struct SyncCommittee {
        StartDocumentV1                         start_document;
        std::vector<OpenConsensus::Participant> members;
        ValidatorSetView                        validators;
        EpochBootstrapV1                        bootstrap;

        const StartDocumentV1& start() const {
            return start_document;
        }
        const ValidatorSet& document() const {
            return validators.document();
        }
        const ValidatorSetView& view() const {
            return validators;
        }
        std::size_t size() const {
            return members.size();
        }
        std::size_t leader(std::uint64_t view_number) const {
            return OpenConsensus::leader(validators, members, view_number);
        }
        std::unique_ptr<ConsensusEngine> engine(std::size_t index, const std::filesystem::path& database) const {
            auto engine = std::make_unique<ConsensusEngine>(validators,
                                                            members.at(index).identity(),
                                                            std::make_unique<SafetyStore>(database),
                                                            ConsensusEngine::ProposalValidator { },
                                                            bootstrap);
            TEST_REQUIRE(engine->initialize().has_value());
            return engine;
        }
    };

    SyncCommittee sync_committee(std::string boundary, std::uint64_t epoch_duration = 1ULL << 50) {
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        constexpr auto Participants = 7;
        constexpr auto Sortition =
            SortitionParameters { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 };
#else
        constexpr auto Participants = 4;
        const auto     Sortition    = OpenConsensus::full_seats(Participants);
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        constexpr auto StakeUnits = NativeCoinUnits;
#else
        constexpr std::uint64_t StakeUnits = 1;
#endif
        const MasterSeed  master { };
        Actor<KeyPrivate> network;
        network.generate_from_seed(master, "1-0-network", ActorType::Service);
        std::vector<OpenConsensus::Participant> members;
        for (auto index = 0; index < Participants; ++index) {
            const auto name = std::to_string(index);
            members.push_back(
                OpenConsensus::make_participant(network.id(), "1-0-" + name, "node-" + name, StakeUnits));
        }
        auto start = OpenConsensus::make_start(network.id(), members, ShadowSectionInterval, std::move(boundary));
        start.sortition                 = Sortition;
        start.stake.minimum_stake_units = StakeUnits;
        start.stake.epoch_duration_ms   = epoch_duration;
        const auto sets                 = start_validator_sets(start);
        TEST_REQUIRE(sets.has_value());
        const auto bootstrap  = make_start_bootstrap(start, sets.value().first);
        auto       validators = ValidatorSetView::create(sets.value().first);
        TEST_REQUIRE(validators.has_value());
        return { std::move(start), std::move(members), std::move(validators.value()), bootstrap };
    }

    class SyncSocket final : public SocketService {
    public:
        SyncSocket(PeerContext& context, const std::string& identifier)
            : SocketService(context) {
            identifier_ = identifier;
            peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
            activated_.store(true);
            mode_ = SocketMode::Full;
        }

        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "sync-test";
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
        void send_message(std::span<const std::uint8_t> bytes, Priority) override {
            TEST_REQUIRE(bytes.size() >= crypto_sign_BYTES);
            const auto body = MessagePack::deserialize<MessageBody>(
                std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size() - crypto_sign_BYTES));
            TEST_REQUIRE(body.has_value());
            if (body.value().message_type == MessageType::ConsensusSyncRequest) {
                requests.push_back(MessagePack::deserialize<ShadowSyncRequest>(body.value().data).value());
            }
        }

        std::vector<ShadowSyncRequest> requests;
    };

    void check_epoch_sync(ExtraChain::Core::ExtraChainNode& node, const std::filesystem::path& directory) {
        auto& dag = *node.dag();
        const auto committee = sync_committee(dag.read_control(SectionId(0)).value().control, 1);
        const auto start = committee.start();
        const auto path  = directory / "epoch-sync";
        TEST_REQUIRE(ShadowConsensus::write_start_document(path, start).has_value());
        auto target = ShadowConsensus::load(path, start.network_id);
        TEST_REQUIRE(target.has_value());
        ConsensusService service(node, path);
        ConsensusStateTestFixture::attach(service, std::move(target.value()));

        Directory                                     stores("epoch-sync-validators");
        std::vector<std::unique_ptr<ConsensusEngine>> validators;
        for (std::size_t index = 0; index < committee.size(); ++index) {
            validators.push_back(committee.engine(index, stores.file(std::to_string(index))));
        }
        OpenConsensus::MiningTrack mining(start);
        const auto                 next_set_hash = hash_validator_set(start_validator_sets(start).value().second);
        std::optional<Proposal>    parent;
        SectionBatchData           previous_batch;
        SectionBatchData           closing_batch;
        for (std::uint64_t height = 1; height <= 3; ++height) {
            auto&      leader = *validators[committee.leader(height)];
            const auto first  = SectionId((height - 1) * ShadowSectionInterval + 1);
            const auto last   = SectionId(height * ShadowSectionInterval);
            const auto built  = parent.has_value()
                                    ? dag.build_shadow_intent_batch(first,
                                                                   last,
                                                                   parent.value().header.logical_time,
                                                                    {},
                                                                   MaximumShadowBatchBytes,
                                                                    {},
                                                                   previous_batch.sections.back().second,
                                                                   parent.value().header.section_root)
                                    : dag.build_shadow_batch(first, last, {});
            TEST_REQUIRE(built.has_value());
            StateCommitmentV2 state {
                .network_id = start.network_id,
                .epoch      = 1,
                .height     = height,
                .previous_state_commitment =
                    parent.has_value() ? parent.value().header.state_commitment : std::string {},
                .section_root            = dag.shadow_batch_section_root(built.value()).value(),
                .account_state_root      = "accounts",
                .contract_state_root     = "contracts",
                .token_registry_root     = "tokens",
                .mining_state_root       = mining.root_after(built.value(), !parent.has_value()),
                .validator_set_hash      = committee.view().hash(),
                .next_validator_set_hash = next_set_hash,
            };
            const auto proposal = leader.make_proposal(built.value().manifest, state);
            TEST_REQUIRE(proposal.has_value());
            const SectionBatchData batch { .header_hash = hash_header(proposal.value().header),
                                           .manifest    = proposal.value().batch,
                                           .sections    = built.value().sections };
            if (height == 1) {
                TEST_REQUIRE_EQ(proposal.value().header.last_height, height);
                closing_batch = batch;
            }
            std::optional<QuorumCertificate> certificate;
            for (auto& engine : validators) {
                store_block(*engine, proposal.value(), batch);
                const auto vote = engine->accept_proposal(proposal.value());
                TEST_REQUIRE(vote.has_value());
                const auto accepted = leader.accept_vote(vote.value());
                TEST_REQUIRE(accepted.has_value());
                if (accepted.value().certificate.has_value()) {
                    certificate = accepted.value().certificate;
                }
            }
            for (auto& engine : validators) {
                TEST_REQUIRE(engine->accept_certificate(certificate.value()).has_value());
            }
            parent         = proposal.value();
            previous_batch = batch;
        }
        const auto proofs = validators.front()->finality_proofs_after(0, MaximumShadowSyncProofs);
        TEST_REQUIRE(proofs.has_value() && proofs.value().size() == 1);
        const ShadowSyncResponse response { .network_id = start.network_id,
                                            .epoch      = 1,
                                            .proofs     = proofs.value(),
                                            .batches    = { closing_batch } };
        auto                     source    = std::make_shared<SyncSocket>(*node.network(), "peer");
        const auto               validator = committee.members.front().record.node_identifier;
        auto                     other     = std::make_shared<SyncSocket>(*node.network(), validator);
        {
            auto connections = *node.network()->connections();
            connections->insert(source);
            connections->insert(other);
        }
        // The outstanding request went to a different peer. A closing proof alone can switch the epoch.
        ConsensusStateTestFixture::recent_sync_request(service, other->identifier());
        auto invalid = response;
        invalid.proofs.front().decision_certificate.signatures.front().front() ^= 1;
        ConsensusStateTestFixture::receive(service, invalid);
        TEST_REQUIRE(source->requests.empty());
        TEST_REQUIRE(!ConsensusStateTestFixture::respond(service,
                                                         ShadowSyncRequest { .network_id       = start.network_id,
                                                                             .epoch            = 2,
                                                                             .finalized_height = 1 })
                          .has_value());
        ConsensusStateTestFixture::receive(service, response);
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(1));
        TEST_REQUIRE_EQ(source->requests.front().epoch, std::uint64_t(2));
        TEST_REQUIRE_EQ(source->requests.front().finalized_height, std::uint64_t(1));
        ConsensusStateTestFixture::receive(service, response);
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(1));
        TEST_REQUIRE(other->requests.empty());

        service.retry_stalled_sync();
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(7));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(1));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(0));
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(8));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(1));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(1));
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(7));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(1));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(1));
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(8));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(2));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(1));
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(15));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(2));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(1));
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(16));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(2));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(2));
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(29));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(2));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(2));
        ConsensusStateTestFixture::retry_after(service, std::chrono::seconds(30));
        TEST_REQUIRE_EQ(source->requests.size(), std::size_t(3));
        TEST_REQUIRE_EQ(other->requests.size(), std::size_t(2));
        TEST_REQUIRE_EQ(source->requests.back().epoch, std::uint64_t(2));
        TEST_REQUIRE_EQ(source->requests.back().finalized_height, std::uint64_t(1));
        {
            auto connections = *node.network()->connections();
            connections->erase(source);
            connections->erase(other);
        }
    }
} // namespace

// A node that lost certified blocks above the last final one must get them from a sync response. It
// cannot vote for their children without them, and the blocks cannot become final without its vote.
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-certified-sync-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->dag()->set_mode(DagMode::Full);
    // A node installs final batches into the accounts of its profile.
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    node->account_controller()->create_profile("certified-sync-profile", ActorType::User, owner);
    // The boundary of the start document is the DAG control of section 0, as on a node at its activation.
    node->dag()->set_current_section(SectionId(0));
    TEST_REQUIRE(node->dag()->cache().write_cached_balances({}, SectionId(0)));
    TEST_REQUIRE(node->dag()->generate_hash_from_section(SectionId(0), Force::None, Force::None).has_value());
    const auto boundary = node->dag()->read_control(SectionId(0));
    TEST_REQUIRE(boundary.has_value());
    {
        const auto      committee = sync_committee(boundary.value().control);
        const auto      load = [&](const std::string& name) {
            TEST_REQUIRE(ShadowConsensus::write_start_document(directory / name, committee.start()).has_value());
            auto shadow = ShadowConsensus::load(directory / name, committee.document().network_id);
            TEST_REQUIRE(shadow.has_value());
            return std::move(shadow.value());
        };
        Directory                                     stores("certified-sync");
        std::vector<std::unique_ptr<ConsensusEngine>> validators;
        for (std::size_t index = 0; index < committee.size(); ++index)
            validators.push_back(committee.engine(index, stores.file(std::to_string(index))));

        auto  source_shadow = load("source");
        auto& source        = source_shadow->engine();
        for (std::uint64_t view = 1; view <= 4; ++view) {
            auto&      leader = *validators[committee.leader(view)];
            const auto made   = propose(leader, "A");
            TEST_REQUIRE(made.has_value());
            std::optional<QuorumCertificate> certificate;
            for (auto& engine : validators) {
                store_block(*engine, made.value().first, made.value().second);
                const auto vote = engine->accept_proposal(made.value().first);
                TEST_REQUIRE(vote.has_value());
                const auto accepted = leader.accept_vote(vote.value());
                TEST_REQUIRE(accepted.has_value());
                if (accepted.value().certificate.has_value())
                    certificate = accepted.value().certificate;
            }
            for (auto& engine : validators)
                TEST_REQUIRE(engine->accept_certificate(certificate.value()).has_value());
            store_block(source, made.value().first, made.value().second);
            TEST_REQUIRE(source.accept_certificate(certificate.value()).has_value());
        }
        TEST_REQUIRE_EQ(source.safety_state().finalized_height, std::uint64_t(2));
        const auto tip = source.safety_state().highest_certificate.value();

        ConsensusService source_service(*node, directory / "source");
        ConsensusStateTestFixture::attach(source_service, std::move(source_shadow));
        const ShadowSyncRequest request { .network_id       = committee.document().network_id,
                                          .epoch            = 1,
                                          .finalized_height = 2 };
        const auto              response = ConsensusStateTestFixture::respond(source_service, request);
        TEST_REQUIRE(response.has_value() && response.value().proofs.empty());
        TEST_REQUIRE_EQ(response.value().certified.size(), std::size_t(2));
        TEST_REQUIRE_EQ(response.value().certified.front().header.height, std::uint64_t(3));
        TEST_REQUIRE(hash_certificate(response.value().certified_tip.value()) == hash_certificate(tip));

        // The target has the same final blocks, but it lost the blocks above them.
        auto       target_shadow = load("target");
        auto&      target        = target_shadow->engine();
        const auto proofs        = validators.front()->finality_proofs_after(0, 8);
        TEST_REQUIRE(proofs.has_value() && proofs.value().size() == 2);
        ShadowSyncResponse from_start { .network_id    = request.network_id,
                                        .epoch         = 1,
                                        .certified     = { proofs.value()[0].finalized_proposal,
                                                           proofs.value()[1].finalized_proposal },
                                        .certified_tip = response.value().certified.front().parent_certificate };
        from_start.certified.insert(from_start.certified.end(),
                                    response.value().certified.begin(),
                                    response.value().certified.end());
        from_start.certified_tip = tip;

        ConsensusService target_service(*node, directory / "target");
        ConsensusStateTestFixture::attach(target_service, std::move(target_shadow));
        const auto target_height = [&] {
            return target.safety_state().highest_certificate.value().height;
        };
        // A gap above the final height, a wrong link, or a wrong certificate adds nothing.
        ConsensusStateTestFixture::receive(target_service, response.value());
        TEST_REQUIRE_EQ(target_height(), std::uint64_t(0));
        auto changed                                  = from_start;
        changed.certified.front().header.section_root = "changed";
        ConsensusStateTestFixture::receive(target_service, changed);
        TEST_REQUIRE_EQ(target_height(), std::uint64_t(0));
        changed = from_start;
        changed.certified.resize(1);
        changed.certified_tip = from_start.certified[1].parent_certificate;
        changed.certified_tip.value().signatures.front()[0] ^= 1;
        ConsensusStateTestFixture::receive(target_service, changed);
        TEST_REQUIRE_EQ(target_height(), std::uint64_t(0));

        ConsensusStateTestFixture::receive(target_service, from_start);
        TEST_REQUIRE_EQ(target_height(), tip.height);
        TEST_REQUIRE_EQ(target.safety_state().locked_view, tip.view - 1);
        TEST_REQUIRE_EQ(target.safety_state().current_view, tip.view + 1);
        // The blocks are final only after their batches arrive.
        TEST_REQUIRE_EQ(target.safety_state().finalized_height, std::uint64_t(0));
        source_service.deactivate();
        target_service.deactivate();
    }
    {
        // After a gap in the views, one certificate makes several blocks final. A node can already have
        // the batch of one of them, so this block is final before its own proof in the reply. The node
        // must skip this proof and use the later ones. It stopped here, and it lost the rest.
        const auto                                    committee = sync_committee(boundary.value().control);
        Directory                                     stores("final-sync");
        OpenConsensus::MiningTrack                    mining(committee.start());
        std::vector<std::unique_ptr<ConsensusEngine>> validators;
        for (std::size_t index = 0; index < committee.size(); ++index)
            validators.push_back(committee.engine(index, stores.file(std::to_string(index))));
        // Follows the committee, and later loses the batches of its final blocks
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory / "lost", committee.start()).has_value());
        auto lost = ShadowConsensus::load(directory / "lost", committee.document().network_id);
        TEST_REQUIRE(lost.has_value());
        std::vector<SectionBatchData> batches;
        const auto                    add_block = [&] {
            auto&      leader = *validators[committee.leader(validators.front()->safety_state().current_view)];
            const auto parent = leader.safety_state().highest_certificate.value();
            const auto known =
                parent.phase == Phase::Genesis ? std::nullopt : leader.proposal_for(parent.header_hash);
            const auto built =
                known.has_value()
                                       ? node->dag()->build_shadow_intent_batch(SectionId(known.value().batch.last_section + 1),
                                                             SectionId(known.value().batch.last_section
                                                                       + ShadowSectionInterval),
                                                             known.value().header.logical_time,
                                                                                {},
                                                             MaximumShadowBatchBytes,
                                                                                {},
                                                             batches.back().sections.back().second,
                                                             known.value().header.section_root)
                                       : node->dag()->build_shadow_batch(SectionId(1), SectionId(ShadowSectionInterval), {});
            TEST_REQUIRE(built.has_value());
            StateCommitmentV2 state {
                                   .network_id = committee.document().network_id,
                                   .epoch      = 1,
                                   .height     = parent.height + 1,
                                   .previous_state_commitment =
                    known.has_value() ? known.value().header.state_commitment : std::string {},
                                   .section_root = node->dag()->shadow_batch_section_root(built.value()).value(),
                                   .account_state_root  = "accounts",
                                   .contract_state_root = "contracts",
                                   .token_registry_root = "tokens",
                                   .validator_set_hash  = committee.view().hash(),
            };
            state.mining_state_root = mining.root_after(built.value(), !known.has_value());
            const auto proposal     = leader.make_proposal(built.value().manifest, state);
            TEST_REQUIRE(proposal.has_value());
            batches.push_back({ .header_hash = hash_header(proposal.value().header),
                                                   .manifest    = proposal.value().batch,
                                                   .sections    = built.value().sections });
            std::optional<QuorumCertificate> certificate;
            for (auto& engine : validators) {
                store_block(*engine, proposal.value(), batches.back());
                const auto vote = engine->accept_proposal(proposal.value());
                TEST_REQUIRE(vote.has_value());
                const auto accepted = leader.accept_vote(vote.value());
                TEST_REQUIRE(accepted.has_value());
                if (accepted.value().certificate.has_value())
                    certificate = accepted.value().certificate;
            }
            for (auto& engine : validators)
                TEST_REQUIRE(engine->accept_certificate(certificate.value()).has_value());
            store_block(lost.value()->engine(), proposal.value(), batches.back());
            TEST_REQUIRE(lost.value()->engine().accept_certificate(certificate.value()).has_value());
        };
        add_block();
        std::optional<TimeoutCertificate> timeout;
        for (auto& engine : validators) {
            const auto accepted = validators.front()->accept_timeout_vote(engine->make_timeout_vote().value());
            TEST_REQUIRE(accepted.has_value());
            if (accepted.value().has_value())
                timeout = accepted.value();
        }
        for (auto& engine : validators)
            TEST_REQUIRE(engine->accept_timeout_certificate(timeout.value()).has_value());
        TEST_REQUIRE(lost.value()->engine().accept_timeout_certificate(timeout.value()).has_value());
        for (int count = 0; count < 5; ++count)
            add_block();

        const auto proofs = validators.front()->finality_proofs_after(0, 8);
        TEST_REQUIRE(proofs.has_value() && proofs.value().size() == 4);
        // One certificate makes blocks 1 and 2 final.
        TEST_REQUIRE_EQ(proofs.value()[0].descendants.size(), std::size_t(3));
        TEST_REQUIRE(hash_certificate(proofs.value()[0].decision_certificate)
                     == hash_certificate(proofs.value()[1].decision_certificate));

        enum class Arrival {
            BatchFirst,
            BatchThenTimeout,
            CertificateFirst
        };
        const auto  network           = committee.document().network_id;
        const auto& first             = proofs.value()[0].finalized_proposal;
        const auto& first_batch       = batches[0];
        const auto& first_certificate = proofs.value()[0].descendants.front().parent_certificate;
        TEST_REQUIRE_EQ(first_certificate.header_hash, first_batch.header_hash);
        TEST_REQUIRE_EQ(timeout.value().highest_certificate.header_hash, first_batch.header_hash);
        const auto check_observer = [&](const std::filesystem::path& path, Arrival order) {
            TEST_REQUIRE(ShadowConsensus::write_start_document(path, committee.start()).has_value());
            {
                auto observing = ShadowConsensus::load(path, network);
                TEST_REQUIRE(observing.has_value());
                auto& engine = observing.value()->engine();
                TEST_REQUIRE(!engine.identity().has_value());
                TEST_REQUIRE(engine.observe_proposal(first).has_value());
                ConsensusService observer(*node, path);
                ConsensusStateTestFixture::attach(observer, std::move(observing.value()));
                SafetyStore on_disk(path / "safety-epoch-1.sqlite");
                TEST_REQUIRE(on_disk.open_past().has_value());

                if (order == Arrival::CertificateFirst) {
                    TEST_REQUIRE(ConsensusStateTestFixture::certify(observer, first_certificate));
                    TEST_REQUIRE(!engine.has_batch(first_batch.header_hash));
                }
                ConsensusStateTestFixture::candidate(observer, first, first_batch);
                TEST_REQUIRE(engine.has_batch(first_batch.header_hash));
                if (order != Arrival::CertificateFirst) {
                    TEST_REQUIRE(!on_disk.has_batch(first_batch.header_hash).value());
                    const auto accepted = order == Arrival::BatchThenTimeout
                                              ? ConsensusStateTestFixture::certify(observer, timeout.value())
                                              : ConsensusStateTestFixture::certify(observer, first_certificate);
                    TEST_REQUIRE(accepted);
                }
                TEST_REQUIRE_EQ(engine.safety_state().finalized_height, std::uint64_t(0));
                TEST_REQUIRE(on_disk.has_batch(first_batch.header_hash).value());
                observer.deactivate();
            }
            auto reopened = ShadowConsensus::load(path, network);
            TEST_REQUIRE(reopened.has_value());
            const auto& engine = reopened.value()->engine();
            TEST_REQUIRE_EQ(engine.safety_state().finalized_height, std::uint64_t(0));
            TEST_REQUIRE_EQ(engine.safety_state().highest_certificate.value().header_hash,
                            first_batch.header_hash);
            const auto restored = engine.batch_for(first_batch.header_hash);
            TEST_REQUIRE(restored.has_value());
            TEST_REQUIRE_EQ(restored.value().sections, first_batch.sections);
        };
        check_observer(directory / "observer-batch-first", Arrival::BatchFirst);
        check_observer(directory / "observer-timeout-certificate", Arrival::BatchThenTimeout);
        check_observer(directory / "observer-certificate-first", Arrival::CertificateFirst);

        const auto behind_path = directory / "behind";
        TEST_REQUIRE(ShadowConsensus::write_start_document(behind_path, committee.start()).has_value());
        auto shadow = ShadowConsensus::load(behind_path, network);
        TEST_REQUIRE(shadow.has_value());
        auto& behind = shadow.value()->engine();
        TEST_REQUIRE_EQ(behind.safety_state().highest_certificate.value().height, std::uint64_t(0));
        TEST_REQUIRE(!behind.has_batch(first_batch.header_hash));
        store_block(behind, proofs.value()[1].finalized_proposal, batches[1]);
        const auto held = validators.front()->proposal_for(batches[4].header_hash).value();
        TEST_REQUIRE(behind.observe_certified_proposal(held).has_value());
        ConsensusService service(*node, behind_path);
        ConsensusStateTestFixture::attach(service, std::move(shadow.value()));
        ConsensusStateTestFixture::keep(service, held, batches[4]);
        ShadowSyncResponse response { .network_id = committee.document().network_id,
                                      .epoch      = 1,
                                      .proofs     = proofs.value(),
                                      .batches    = { batches.begin(), batches.begin() + 4 } };
        // A node cannot check a final block again, because its requests are already used. This batch
        // has the same effect: the check of it always fails.
        response.batches[1].sections.front().second += "x";
        ConsensusStateTestFixture::receive(service, response);
        TEST_REQUIRE_EQ(behind.safety_state().finalized_height, std::uint64_t(4));
        // The parent of the kept batch came in the reply, so no other request is necessary.
        TEST_REQUIRE(behind.has_batch(batches[4].header_hash));

        // An answer without the next height and without a tip: the peer has later heights it could not serve.
        // The next peer is asked at once, as many times as there are peers, instead of after a minute
        const ShadowSyncResponse empty { .network_id = committee.document().network_id, .epoch = 1 };
        for (std::size_t answer = 0; answer < 4; ++answer) {
            ConsensusStateTestFixture::sync_peer(service) = "peer";
            ConsensusStateTestFixture::receive(service, empty);
            TEST_REQUIRE(ConsensusStateTestFixture::sync_peer(service) != "peer");
        }
        ConsensusStateTestFixture::sync_peer(service) = "peer";
        ConsensusStateTestFixture::receive(service, empty);
        TEST_REQUIRE(ConsensusStateTestFixture::sync_peer(service) == "peer");
        // With a tip the peer has nothing later: the node is at the top, and nobody else is asked
        auto at_top          = empty;
        at_top.certified_tip = proofs.value().back().decision_certificate;
        ConsensusStateTestFixture::receive(service, at_top);
        TEST_REQUIRE(ConsensusStateTestFixture::sync_peer(service) == "peer");
        service.deactivate();

        auto caught_up = ShadowConsensus::load(behind_path, network);
        TEST_REQUIRE(caught_up.has_value());
        TEST_REQUIRE_EQ(caught_up.value()->engine().safety_state().finalized_height, std::uint64_t(4));
        for (std::size_t index = 0; index < 4; ++index) {
            const auto recovered = caught_up.value()->engine().batch_for(batches[index].header_hash);
            TEST_REQUIRE(recovered.has_value());
            TEST_REQUIRE_EQ(recovered.value().sections, batches[index].sections);
        }

        // A node whose own proposal lost a height finalized the winner without its batch. Its sync answer stopped
        // before that height, and the phone that asked waited a minute: the DAG and the signed proposal serve it
        TEST_REQUIRE_EQ(lost.value()->engine().safety_state().finalized_height, std::uint64_t(4));
        lost.value().reset();
        {
            DbConnector database(directory / "lost" / "safety-epoch-1.sqlite");
            TEST_REQUIRE(database.open(false));
            TEST_REQUIRE(database.query("DELETE FROM consensus_batches"));
            TEST_REQUIRE(database.query("DELETE FROM consensus_batch_manifests"));
        }
        auto reloaded = ShadowConsensus::load(directory / "lost", committee.document().network_id);
        TEST_REQUIRE(reloaded.has_value());
        TEST_REQUIRE(!reloaded.value()->engine().has_batch(batches[0].header_hash));
        ConsensusService lost_service(*node, directory / "lost");
        ConsensusStateTestFixture::attach(lost_service, std::move(reloaded.value()));
        const auto served = ConsensusStateTestFixture::respond(
            lost_service,
            ShadowSyncRequest { .network_id = committee.document().network_id, .epoch = 1, .finalized_height = 0 });
        TEST_REQUIRE(served.has_value());
        TEST_REQUIRE_EQ(served.value().proofs.size(), std::size_t(4));
        for (std::size_t index = 0; index < 4; ++index) {
            TEST_REQUIRE(served.value().batches[index].header_hash == batches[index].header_hash);
            TEST_REQUIRE(served.value().batches[index].sections == batches[index].sections);
        }
        lost_service.deactivate();

        // An observer of an application checks a candidate batch once a certificate or a later block names it: a
        // phone checked three candidates a height and applied one
        {
            TEST_REQUIRE(
                ShadowConsensus::write_start_document(directory / "observer", committee.start()).has_value());
            auto watching = ShadowConsensus::load(directory / "observer", committee.document().network_id);
            TEST_REQUIRE(watching.has_value() && !watching.value()->engine().identity().has_value());
            ConsensusService observer(*node, directory / "observer");
            ConsensusStateTestFixture::attach(observer, std::move(watching.value()));
            observer.set_deferred_candidates(true);
            const auto candidate = validators.front()->proposal_for(batches[5].header_hash);
            TEST_REQUIRE(candidate.has_value());
            ConsensusStateTestFixture::candidate(observer, candidate.value(), batches[5]);
            TEST_REQUIRE(ConsensusStateTestFixture::deferred(observer, batches[5].header_hash));
            ConsensusStateTestFixture::need(observer, batches[5].header_hash);
            TEST_REQUIRE(!ConsensusStateTestFixture::deferred(observer, batches[5].header_hash));
            // Switched off, the batches it holds are checked at once, and the next ones are not held
            const auto other = validators.front()->proposal_for(batches[4].header_hash);
            TEST_REQUIRE(other.has_value());
            ConsensusStateTestFixture::candidate(observer, other.value(), batches[4]);
            TEST_REQUIRE(ConsensusStateTestFixture::deferred(observer, batches[4].header_hash));
            observer.set_deferred_candidates(false);
            TEST_REQUIRE(!ConsensusStateTestFixture::deferred(observer, batches[4].header_hash));
            ConsensusStateTestFixture::candidate(observer, candidate.value(), batches[5]);
            TEST_REQUIRE(!ConsensusStateTestFixture::deferred(observer, batches[5].header_hash));
            observer.deactivate();
        }
    }
    node->cleanUp();
    node.reset();
    const auto epoch_directory = directory / "epoch-node";
    TEST_REQUIRE(std::filesystem::create_directory(epoch_directory));
    std::filesystem::current_path(epoch_directory);
    node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->dag()->set_mode(DagMode::Full);
    node->account_controller()->create_profile("epoch-sync-profile", ActorType::User, owner);
    node->dag()->set_current_section(SectionId(0));
    TEST_REQUIRE(node->dag()->cache().write_cached_balances({}, SectionId(0)));
    TEST_REQUIRE(node->dag()->generate_hash_from_section(SectionId(0), Force::None, Force::None).has_value());
    check_epoch_sync(*node, epoch_directory);
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
}
