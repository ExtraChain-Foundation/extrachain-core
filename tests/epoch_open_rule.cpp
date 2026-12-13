#include "consensus/consensus_types.h"
#include "test_support.h"

using namespace ExtraChain::Consensus;

// A leader makes the first block of an epoch also without requests. Measured on the stand: without it, seven
// idle nodes without a mining policy stopped for four hours at the start of epoch 2
int main() {
    TestSupport::Runner tests;
    tests.run("a later epoch opens without requests", [&] {
        TEST_REQUIRE(opens_without_requests(Phase::Genesis, false, 2));
        TEST_REQUIRE(opens_without_requests(Phase::Genesis, false, 5));
    });
    tests.run("the first block of a chain without a mining policy waits for a request", [&] {
        TEST_REQUIRE(!opens_without_requests(Phase::Genesis, false, 1));
    });
    tests.run("a mining policy opens each epoch", [&] {
        TEST_REQUIRE(opens_without_requests(Phase::Genesis, true, 1));
        TEST_REQUIRE(opens_without_requests(Phase::Genesis, true, 3));
    });
    tests.run("a block after the first one waits for a request", [&] {
        TEST_REQUIRE(!opens_without_requests(Phase::Prepare, false, 2));
        TEST_REQUIRE(!opens_without_requests(Phase::Timeout, true, 2));
    });
    return tests.result();
}
