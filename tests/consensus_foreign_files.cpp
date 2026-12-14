#include "consensus/safety_store.h"
#include "consensus/shadow_consensus.h"
#include "consensus_cluster.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

#include <sodium.h>

using namespace ConsensusCluster;

namespace {
    std::size_t set_aside_folders(const std::filesystem::path& directory) {
        std::size_t count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            if (entry.is_directory() && entry.path().filename().string().starts_with("set-aside-protocol-8-"))
                ++count;
        return count;
    }

    std::expected<std::unique_ptr<ShadowConsensus>, ConsensusError> load(const std::filesystem::path& directory,
                                                                         const ActorId&               network) {
        return ShadowConsensus::load(directory, network, [](const Proposal&) -> std::expected<void, ConsensusError> {
            return {};
        });
    }
} // namespace

// A node updated in place keeps the consensus folder of protocol 8. Its files have the same names as the
// files of protocol 9, and the start stopped on them until an operator emptied the folder.
int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    TestSupport::Runner tests;

    tests.run("The files of protocol 8 are set aside and the start goes on", [] {
        Committee  committee(std::vector<std::uint64_t>(4, 1));
        Directory  stores("foreign-files");
        const auto directory = stores.file("consensus");
        const auto network   = committee.document().network_id;
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, committee.start()).has_value());
        {
            SafetyStore old(directory / "safety-epoch-1.sqlite");
            TEST_REQUIRE(old.open().has_value());
            TEST_REQUIRE(old.persist_state(SafetyState { .protocol_version = 8, .network_id = network, .epoch = 1 })
                             .has_value());
        }
        auto identity             = ShadowConsensus::make_identity();
        identity.protocol_version = 8;
        TEST_REQUIRE(FileIo::write_atomic(directory / "identity.msgpack", MessagePack::serialize(identity)).has_value());
        std::filesystem::permissions(directory / "identity.msgpack", std::filesystem::perms::owner_read
                                                                         | std::filesystem::perms::owner_write);

        const auto loaded = load(directory, network);
        TEST_REQUIRE(loaded.has_value());
        TEST_REQUIRE_EQ(set_aside_folders(directory), std::size_t(1));
        TEST_REQUIRE(!std::filesystem::exists(directory / "identity.msgpack"));
        TEST_REQUIRE(std::filesystem::exists(directory / "start.msgpack"));
        TEST_REQUIRE(!loaded.value()->identity().has_value());
    });

    tests.run("The files of this network stay", [] {
        Committee  committee(std::vector<std::uint64_t>(4, 1));
        Directory  stores("own-files");
        const auto directory = stores.file("consensus");
        const auto network   = committee.document().network_id;
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, committee.start()).has_value());
        TEST_REQUIRE(ShadowConsensus::write_identity(directory, ShadowConsensus::make_identity()).has_value());
        {
            const auto first = load(directory, network);
            TEST_REQUIRE(first.has_value());
            TEST_REQUIRE(first.value()->identity().has_value());
        }
        const auto again = load(directory, network);
        TEST_REQUIRE(again.has_value());
        TEST_REQUIRE_EQ(set_aside_folders(directory), std::size_t(0));
        TEST_REQUIRE(std::filesystem::exists(directory / "identity.msgpack"));
        TEST_REQUIRE(std::filesystem::exists(directory / "safety-epoch-1.sqlite"));
    });

    tests.run("A new start document of the network sets aside the old chain and keeps the keys", [] {
        Committee  committee(std::vector<std::uint64_t>(4, 1));
        Directory  stores("old-chain");
        const auto directory = stores.file("consensus");
        const auto network   = committee.document().network_id;
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, committee.start()).has_value());
        TEST_REQUIRE(ShadowConsensus::write_identity(directory, ShadowConsensus::make_identity()).has_value());
        TEST_REQUIRE(load(directory, network).has_value());
        TEST_REQUIRE(std::filesystem::exists(directory / "safety-epoch-1.sqlite"));

        // A continuation after a stop: the same network, another start document.
        auto next = committee.start();
        next.seed = std::string(64, 'c');
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, next).has_value());
        const auto loaded = load(directory, network);
        TEST_REQUIRE(loaded.has_value());
        std::size_t old_chains = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            if (entry.is_directory() && entry.path().filename().string().starts_with("set-aside-start-")) {
                ++old_chains;
                TEST_REQUIRE(std::filesystem::exists(entry.path() / "safety-epoch-1.sqlite"));
            }
        TEST_REQUIRE_EQ(old_chains, std::size_t(1));
        TEST_REQUIRE(std::filesystem::exists(directory / "identity.msgpack"));
        TEST_REQUIRE_EQ(FileIo::read_all(directory / "start-document.hash").value(), hash_start_document(next));

        // The next start of the same document changes nothing.
        TEST_REQUIRE(load(directory, network).has_value());
        old_chains = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            old_chains += entry.is_directory() && entry.path().filename().string().starts_with("set-aside-start-");
        TEST_REQUIRE_EQ(old_chains, std::size_t(1));
    });

    tests.run("An old chain is set aside by its epoch history, also under a hash file of the new document", [] {
        Committee  committee(std::vector<std::uint64_t>(4, 1));
        Directory  stores("old-chain-no-hash");
        const auto directory = stores.file("consensus");
        const auto network   = committee.document().network_id;
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, committee.start()).has_value());
        TEST_REQUIRE(ShadowConsensus::write_identity(directory, ShadowConsensus::make_identity()).has_value());
        TEST_REQUIRE(load(directory, network).has_value());
        // A phone that had the old chain, with its first epoch, before the hash file existed
        const auto sets = start_validator_sets(committee.start());
        TEST_REQUIRE(sets.has_value());
        const std::vector<EpochStartV1> history { EpochStartV1 {
            .validators      = sets.value().first,
            .next_validators = sets.value().second,
            .bootstrap       = make_start_bootstrap(committee.start(), sets.value().first) } };
        TEST_REQUIRE(FileIo::write_atomic(directory / "epoch-history.msgpack", MessagePack::serialize(history))
                         .has_value());
        std::filesystem::remove(directory / "start-document.hash");

        auto next = committee.start();
        next.seed = std::string(64, 'd');
        // A build that wrote the hash of the new document over the old chain
        TEST_REQUIRE(FileIo::write_atomic(directory / "start-document.hash", hash_start_document(next)).has_value());
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, next).has_value());
        const auto loaded = load(directory, network);
        TEST_REQUIRE(loaded.has_value());
        std::size_t old_chains = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            if (entry.is_directory() && entry.path().filename().string().starts_with("set-aside-start-")) {
                ++old_chains;
                TEST_REQUIRE(std::filesystem::exists(entry.path() / "epoch-history.msgpack"));
            }
        TEST_REQUIRE_EQ(old_chains, std::size_t(1));
        TEST_REQUIRE(std::filesystem::exists(directory / "identity.msgpack"));
        TEST_REQUIRE_EQ(FileIo::read_all(directory / "start-document.hash").value(), hash_start_document(next));
    });

    tests.run("A folder of a build without the hash file keeps a chain of its own document", [] {
        Committee  committee(std::vector<std::uint64_t>(4, 1));
        Directory  stores("own-chain-no-hash");
        const auto directory = stores.file("consensus");
        const auto network   = committee.document().network_id;
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, committee.start()).has_value());
        TEST_REQUIRE(ShadowConsensus::write_identity(directory, ShadowConsensus::make_identity()).has_value());
        TEST_REQUIRE(load(directory, network).has_value());
        std::filesystem::remove(directory / "start-document.hash");
        TEST_REQUIRE(load(directory, network).has_value());
        TEST_REQUIRE_EQ(set_aside_folders(directory), std::size_t(0));
        TEST_REQUIRE(std::filesystem::exists(directory / "safety-epoch-1.sqlite"));
    });

    return tests.result();
}
