#include "consensus/shadow_consensus.h"
#include "consensus/validator_set.h"
#include "consensus_cluster.h"
#include "test_support.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

int main(int argc, char** argv) {
    if (!pinned_start_hash().empty())
        return 77;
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
    tests.run("reject repeated bindings and preserve the local voting history on a start mismatch", [&] {
        using namespace OpenConsensus;
        const auto               network = ActorId::create("a123456789abcdef0123456789abcdef01234567").value();
        std::vector<Participant> members;
        for (int i = 0; i < 11; ++i) {
            const auto label = "binding-" + std::to_string(i);
            members.push_back(make_participant(network, label, label, NativeCoinUnits));
        }
        auto start      = make_start(network, members);
        start.sortition = { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 };
        TEST_REQUIRE(verify_start_document(start));
        auto duplicate                = start;
        duplicate.participants.back() = make_participant(network, "other", "binding-0", NativeCoinUnits).record;
        TEST_REQUIRE(!verify_start_document(duplicate));
        const auto& member            = members.back();
        duplicate.participants.back() = make_validator_record(network,
                                                              member.actor,
                                                              member.key,
                                                              members.front().vrf.public_key,
                                                              member.record.node_identifier)
                                            .value();
        duplicate.participants.back().weight = NativeCoinUnits;
        TEST_REQUIRE(!verify_start_document(duplicate));

        ConsensusCluster::Directory stores("start-mismatch");
        const auto                  directory = stores.file("consensus");
        const auto                  marker    = directory / "start-document.hash";
        const auto                  load      = [&] {
            return ShadowConsensus::load(directory,
                                         network,
                                         [](const Proposal&) -> std::expected<void, ConsensusError> {
                                             return {};
                                         });
        };
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, start).has_value());
        TEST_REQUIRE(ShadowConsensus::write_identity(directory, ShadowConsensus::make_identity()).has_value());
        TEST_REQUIRE(load().has_value());
        auto other = start;
        other.seed = std::string(64, 'b');
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, other).has_value());
        TEST_REQUIRE(!load().has_value());
        TEST_REQUIRE(FileIo::read_all(marker).value() == hash_start_document(start));
        TEST_REQUIRE(std::filesystem::exists(directory / "safety-epoch-1.sqlite"));

        const ContinuationV1 final_state { .previous_start_document_hash = hash_start_document(start),
                                           .previous_final_header_hash   = std::string(64, 'a'),
                                           .state = MessagePack::serialize(start_mining_state(start).value()) };
        std::vector<ActorId> actors;
        for (const auto& participant : start.participants)
            actors.push_back(participant.actor_id);
        const auto next = make_continuation_start(start,
                                                  final_state,
                                                  actors,
                                                  2 * ShadowSectionInterval,
                                                  std::string(64, 'd'),
                                                  10'000,
                                                  other.seed);
        TEST_REQUIRE(next.has_value());
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, next.value()).has_value());
        TEST_REQUIRE(!load().has_value());
        auto stale                       = final_state;
        stale.previous_final_header_hash = std::string(64, 'e');
        TEST_REQUIRE(FileIo::write_atomic(directory / FinalStateFile, MessagePack::serialize(stale)).has_value());
        TEST_REQUIRE(!load().has_value());
        TEST_REQUIRE(FileIo::read_all(marker).value() == hash_start_document(start));
        stale = final_state;
        stale.nonces.emplace(actors.front(), 3);
        TEST_REQUIRE(FileIo::write_atomic(directory / FinalStateFile, MessagePack::serialize(stale)).has_value());
        TEST_REQUIRE(!load().has_value());
        TEST_REQUIRE(FileIo::read_all(marker).value() == hash_start_document(start));
        TEST_REQUIRE(
            FileIo::write_atomic(directory / FinalStateFile, MessagePack::serialize(final_state)).has_value());
        TEST_REQUIRE(load().has_value());
        TEST_REQUIRE(FileIo::read_all(marker).value() == hash_start_document(next.value()));
        TEST_REQUIRE(load().has_value());
    });
    return tests.result();
}
