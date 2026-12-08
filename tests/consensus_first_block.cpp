#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "consensus_cluster.h"
#include "core/extrachain_node.h"

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService& service, std::unique_ptr<ShadowConsensus> shadow) {
            service.consensus_ = std::move(shadow);
        }
        static auto validate(ConsensusService& service, const Proposal& proposal) {
            std::lock_guard lock(service.mutex_);
            return service.validate_proposal(proposal);
        }
        static auto first_state(ConsensusService&       service,
                                const SectionBatchData& batch,
                                const std::string&      root) {
            std::lock_guard lock(service.mutex_);
            return service.build_state_commitment(batch,
                                                  root,
                                                  1,
                                                  service.consensus_->engine().genesis_certificate());
        }
    };
} // namespace ExtraChain::Consensus
using namespace ConsensusCluster;

// With mining, the first block of an idle network has no requests. Each node can build such a block from
// its own DAG before it gets the batch. The engine checks a new proposal before it keeps it, so this
// check must not need the kept proposal.
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-first-block-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->dag()->set_mode(DagMode::Full);
    // The boundary of the start document is the DAG control of section 0, as on a node at its activation.
    node->dag()->set_current_section(SectionId(0));
    TEST_REQUIRE(node->dag()->cache().write_cached_balances({}, SectionId(0)));
    TEST_REQUIRE(node->dag()->generate_hash_from_section(SectionId(0), Force::None, Force::None).has_value());
    const auto boundary = node->dag()->read_control(SectionId(0));
    TEST_REQUIRE(boundary.has_value());
    {
        Committee committee(std::vector<std::uint64_t>(4, 1));
        committee.set_boundary_root(boundary.value().control);
        Directory       stores("first-block");
        auto&           service = *node->consensus();
        TEST_REQUIRE(
            ShadowConsensus::write_start_document(directory / "observer", committee.start()).has_value());
        auto shadow = ShadowConsensus::load(directory / "observer",
                                            committee.document().network_id,
                                            [&service](const Proposal& proposal) {
                                                return ConsensusStateTestFixture::validate(service, proposal);
                                            });
        TEST_REQUIRE(shadow.has_value());
        auto& engine = shadow.value()->engine();
        ConsensusStateTestFixture::attach(service, std::move(shadow.value()));

        const auto batch = node->dag()->build_shadow_batch(SectionId(1), SectionId(ShadowSectionInterval), {});
        TEST_REQUIRE(batch.has_value() && batch.value().manifest.transaction_hashes.empty());
        const auto root = node->dag()->shadow_batch_section_root(batch.value());
        TEST_REQUIRE(root.has_value());
        const auto state = ConsensusStateTestFixture::first_state(service, batch.value(), root.value());
        TEST_REQUIRE(state.has_value());
        const auto leader   = committee.engine(committee.leader(1), stores.file("leader"));
        const auto proposal = leader->make_proposal(batch.value().manifest, state.value());
        TEST_REQUIRE(proposal.has_value());

        const auto hash = hash_header(proposal.value().header);
        TEST_REQUIRE(engine.observe_proposal(proposal.value()).has_value());
        // The service checks the kept proposal again, and this stores the batch for the vote.
        TEST_REQUIRE(ConsensusStateTestFixture::validate(service, proposal.value()).has_value());
        TEST_REQUIRE(engine.has_batch(hash));
        ConsensusStateTestFixture::attach(service, nullptr);
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
