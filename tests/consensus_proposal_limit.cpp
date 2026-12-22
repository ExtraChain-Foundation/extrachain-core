#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "core/extrachain_node.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <filesystem>
#include <memory>
#include <vector>

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService& service, std::unique_ptr<ShadowConsensus> shadow) {
            service.authenticator_ =
                std::make_unique<PeerAuthenticator>(shadow->engine().validators(), std::nullopt);
            service.consensus_ = std::move(shadow);
        }
        static auto build(ConsensusService&        service,
                          const SectionBatchData&  batch,
                          std::uint64_t            height,
                          const QuorumCertificate& parent) {
            return service.build_state_commitment(batch, "test-section-root", height, parent);
        }
        // The proposal comes over the relay from its proposer
        static void receive(ConsensusService& service, const Proposal& proposal) {
            std::lock_guard lock(service.mutex_);
            const auto*     proposer = service.consensus_->engine().validators().find(proposal.proposer_id);
            TEST_REQUIRE(proposer != nullptr);
            service.relay_context_ =
                ConsensusService::RelayContext { proposer->validator_id, proposer->node_identifier, {} };
            service.receive_proposal(proposal, proposer->node_identifier);
            service.relay_context_.reset();
        }
        static bool took(ConsensusService& service, const Proposal& proposal) {
            std::lock_guard lock(service.mutex_);
            return service.pending_proposals_.contains(hash_header(proposal.header));
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

// A node keeps two differing proposals of a proposer in a view. The views of each epoch start again, and the
// limit counted them together: from its third epoch a node dropped every honest proposal of the views it knew
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-proposal-limit-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->dag()->set_mode(DagMode::Full);
    Actor<KeyPrivate> network;
    network.create(ActorType::Service);
    std::vector<OpenConsensus::Participant> participants;
    for (std::size_t index = 0; index < 4; ++index)
        participants.push_back(OpenConsensus::random_participant(network.id(), "limit-" + std::to_string(index)));
    const auto start =
        OpenConsensus::make_start(network.id(), participants, ShadowSectionInterval, "test-section-root");

    SectionBatchData batch;
    batch.manifest.first_section         = 1;
    batch.manifest.last_section          = ShadowSectionInterval;
    batch.manifest.previous_section_root = "test-section-root";
    for (auto section = batch.manifest.first_section; section <= batch.manifest.last_section; ++section) {
        auto bytes = Json::serialize(Section { .id = SectionId(section) });
        batch.manifest.payload_bytes += bytes.size();
        batch.sections.emplace_back(section, std::move(bytes));
    }
    batch.manifest.transaction_root = calculate_transaction_root(batch.manifest.transaction_hashes);
    batch.manifest.data_root        = calculate_data_root(batch.sections);

    // The proposal that a participant makes for view 1
    const auto proposal_of = [&](std::size_t index) {
        const auto home = directory / ("proposer-" + std::to_string(index));
        OpenConsensus::install(home, start, &participants[index]);
        auto shadow = ShadowConsensus::load(home, network.id());
        TEST_REQUIRE(shadow.has_value());
        auto&            engine  = shadow.value()->engine();
        const auto       genesis = engine.genesis_certificate();
        ConsensusService service(*node, home);
        ConsensusStateTestFixture::attach(service, std::move(shadow.value()));
        const auto state = ConsensusStateTestFixture::build(service, batch, 1, genesis);
        TEST_REQUIRE(state.has_value());
        const auto proposal = engine.make_proposal(batch.manifest, state.value());
        TEST_REQUIRE(proposal.has_value());
        return proposal.value();
    };
    const auto first  = proposal_of(0);
    const auto second = proposal_of(1);

    const auto home = directory / "observer";
    OpenConsensus::install(home, start);
    auto shadow = ShadowConsensus::load(home, network.id());
    TEST_REQUIRE(shadow.has_value());
    ConsensusService service(*node, home);
    ConsensusStateTestFixture::attach(service, std::move(shadow.value()));

    // The same view of two other epochs
    for (const std::uint64_t epoch : { 7, 8 }) {
        auto other         = first;
        other.header.epoch = epoch;
        ConsensusStateTestFixture::receive(service, other);
    }
    ConsensusStateTestFixture::receive(service, first);
    const auto took_honest = ConsensusStateTestFixture::took(service, first);
    std::printf("the proposal of a view that two other epochs had: %s\n", took_honest ? "taken" : "dropped");

    // Two other blocks of the same view and epoch: the third one is over the limit
    for (const std::uint64_t later : { 1, 2 }) {
        auto other = second;
        other.header.logical_time += later;
        ConsensusStateTestFixture::receive(service, other);
    }
    ConsensusStateTestFixture::receive(service, second);
    const auto took_third = ConsensusStateTestFixture::took(service, second);
    std::printf("the third block of a proposer in one view: %s\n", took_third ? "taken" : "dropped");
    std::fflush(stdout);

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    TEST_REQUIRE(took_honest);
    TEST_REQUIRE(!took_third);
}
