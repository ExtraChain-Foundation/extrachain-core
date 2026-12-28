#include "consensus/shadow_consensus.h"
#include "consensus/validator_set.h"
#include "test_support.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

int main(int argc, char** argv) {
    TEST_REQUIRE(sodium_init() >= 0);
    TestSupport::Runner tests;
    tests.run("experimental network discovery without an installed start", [&] {
        TEST_REQUIRE(argc == 2);
        const auto directory = std::filesystem::current_path() / "absent-experimental-profile";
        TEST_REQUIRE(!std::filesystem::exists(directory));
        const auto network = ShadowConsensus::installed_network(directory);
        if (std::string_view(argv[1]).empty()) {
            TEST_REQUIRE(!network.has_value());
            return;
        }
        const auto bytes = FileIo::read_all(argv[1]);
        TEST_REQUIRE(bytes.has_value());
        const auto expected = MessagePack::deserialize<StartDocumentV1>(bytes.value());
        TEST_REQUIRE(expected.has_value());
        TEST_REQUIRE(verify_start_document(expected.value()));
        TEST_REQUIRE(network.has_value() && network.value() == expected->network_id);
        const auto start = ShadowConsensus::start_document(directory, network.value());
        TEST_REQUIRE(start.has_value());
        TEST_REQUIRE(hash_start_document(start.value()) == hash_start_document(expected.value()));
        TEST_REQUIRE(start_validator_sets(start.value()).has_value());
        TEST_REQUIRE(!builtin_start_document(ActorId {}).has_value());
    });
    return tests.result();
}
