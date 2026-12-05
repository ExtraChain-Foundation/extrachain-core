#include "consensus/consensus_types.h"
#include "test_support.h"

using namespace ExtraChain::Consensus;

// The first block after the legacy history must continue the root this node computed for its last section
int main() {
    TestSupport::Runner tests;
    constexpr std::uint64_t activation = 380420;
    const std::string       root(64, 'a');
    SectionBatchManifest    first;
    first.first_section         = activation - ShadowSectionInterval + 1;
    first.last_section          = activation;
    first.previous_section_root = root;

    tests.run("the first block continues the history this node holds", [&] {
        TEST_REQUIRE(continues_legacy_history(first, activation, root));
    });
    tests.run("a history other than the one the validators built on is refused", [&] {
        TEST_REQUIRE(!continues_legacy_history(first, activation, std::string(64, 'b')));
        TEST_REQUIRE(!continues_legacy_history(first, activation, std::nullopt));
    });
    tests.run("later blocks are tied by their certificates, not here", [&] {
        auto later          = first;
        later.first_section = activation + 1;
        later.last_section  = activation + ShadowSectionInterval;
        TEST_REQUIRE(continues_legacy_history(later, activation, std::string(64, 'b')));
    });
    tests.run("a network whose legacy history is the genesis section alone has nothing to tie", [&] {
        SectionBatchManifest genesis;
        genesis.first_section = 0;
        genesis.last_section  = ShadowSectionInterval - 1;
        TEST_REQUIRE(continues_legacy_history(genesis, 0, std::nullopt));
        SectionBatchManifest after_genesis;
        after_genesis.first_section = 1;
        after_genesis.last_section  = ShadowSectionInterval;
        TEST_REQUIRE(continues_legacy_history(after_genesis, ShadowSectionInterval, std::nullopt));
    });
    return tests.result();
}
