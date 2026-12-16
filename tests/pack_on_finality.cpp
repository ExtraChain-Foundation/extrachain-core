#include <thread>

#include "chain/dag.h"
#include "consensus/consensus_protocol.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "test_support.h"

// Finality writes every live section of a validator and a phone. It never asked to pack, so a range was sealed
// only when a sync check ran: hours of sections at once, and a phone packed them at its next start
int main() {
    using namespace std::chrono_literals;
    const auto original = std::filesystem::current_path();
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-pack-on-finality-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);
    // The runtime keeps running: a pack is sealed on its storage pool
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    auto* dag = node->dag();
    dag->set_mode(DagMode::Full);

    // Empty sections with valid control hashes on every 20th one, one batch past the lag of the first range
    constexpr long long last = static_cast<long long>(Pack::SECTIONS_PER_PACK) + HOT_PACK_LAG + 20;
    std::string         last_control;
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        std::string       previous;
        for (long long id = 0; id <= last; ++id) {
            Section section { .id = SectionId(id) };
            if (id % 20 == 0) {
                std::string hashes;
                for (long long member = id == 0 ? 0 : id - 19; member <= id; ++member) {
                    hashes += Utils::calculate_hash(SectionId(member).to_string());
                }
                auto control = Utils::calculate_hash(hashes);
                if (id != 0) {
                    control = Utils::calculate_hash(previous + control);
                }
                previous        = control;
                section.control = control;
            }
            TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, section));
        }
        last_control = previous;
    }
    DagAdmissionTestFixture::start_chain_at_genesis(*dag);

    auto batch = dag->build_shadow_batch(SectionId(last - 19), SectionId(last), {});
    TEST_REQUIRE(batch.has_value());
    ExtraChain::Consensus::Proposal proposal {
        .header =
            ExtraChain::Consensus::ConsensusHeader {
                .dag_section      = static_cast<std::uint64_t>(last),
                .section_root     = last_control,
                .transaction_root = batch.value().manifest.transaction_root,
                .batch_root       = ExtraChain::Consensus::hash_batch_manifest(batch.value().manifest),
            },
        .batch = batch.value().manifest,
    };
    batch.value().header_hash = ExtraChain::Consensus::hash_header(proposal.header);
    // The batch arrives with finality: its sections are not stored yet
    for (long long id = last - 19; id <= last; ++id) {
        TEST_REQUIRE(DagAdmissionTestFixture::erase_hot_section(*dag, SectionId(id)));
    }

    const auto packed = SectionId(static_cast<long long>(Pack::SECTIONS_PER_PACK) - 1);
    TEST_REQUIRE(dag->last_packed_section() < packed);
    const auto installed = dag->install_shadow_batch(proposal, batch.value(), 16ULL * 1024ULL * 1024ULL);
    TEST_REQUIRE_MESSAGE(installed.has_value(),
                         installed.has_value() ? std::string {}
                                               : std::to_string(std::to_underlying(installed.error())));
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (dag->last_packed_section() < packed && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
    }
    TEST_REQUIRE_EQ(dag->last_packed_section(), packed);

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
}
