#include "consensus/shadow_consensus.h"
#include "consensus/voting_guard.h"
#include "consensus_cluster.h"
#include "test_support.h"
#include "utils/file_io.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

namespace {
    namespace fs = std::filesystem;

    constexpr char GuardDirectoryVariable[] = "EXTRACHAIN_VOTING_GUARD_DIR";

    void set_guard_directory(const fs::path& directory) {
        fs::create_directories(directory);
#ifdef _WIN32
        TEST_REQUIRE(_putenv_s(GuardDirectoryVariable, directory.string().c_str()) == 0);
#else
        TEST_REQUIRE(::setenv(GuardDirectoryVariable, directory.c_str(), 1) == 0);
#endif
    }
} // namespace

int main() {
    if (!pinned_start_hash().empty())
        return 77;
    TEST_REQUIRE(sodium_init() >= 0);

    const auto        network = ActorId::create("a123456789abcdef0123456789abcdef01234567").value();
    const std::string validator(64, 'b');
    const std::string start_hash(64, 'c');

    TestSupport::Runner tests;
    tests.run("a guard blocks a duplicate, a different start and re-enrollment of the same identity", [&] {
        const ConsensusCluster::Directory nodes("voting-guard-enrollment");
        const ConsensusCluster::Directory guards("voting-guard-enrollment-external");
        set_guard_directory(guards.file("guards"));
        const auto node = nodes.file("node");
        fs::create_directories(node);

        auto guard = VotingGuard::open(node, network.to_string(), validator, start_hash);
        TEST_REQUIRE(guard);
        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, start_hash));
        TEST_REQUIRE(guard->advance());
        guard.reset();

        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, std::string(64, 'd')));
        const auto other_node = nodes.file("other-node");
        fs::create_directories(other_node);
        TEST_REQUIRE(!VotingGuard::open(other_node, network.to_string(), validator, start_hash));
        const auto other_guard =
            VotingGuard::open(other_node, network.to_string(), std::string(64, 'e'), start_hash);
        TEST_REQUIRE(other_guard && other_guard->advance());
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash));
    });

    tests.run("a guard refuses to replace missing external state", [&] {
        const ConsensusCluster::Directory nodes("voting-guard-missing");
        const ConsensusCluster::Directory guards("voting-guard-missing-external");
        const auto                        external = guards.file("guards");
        const auto                        node     = nodes.file("node");
        set_guard_directory(external);
        fs::create_directories(node);

        auto guard = VotingGuard::open(node, network.to_string(), validator, start_hash);
        TEST_REQUIRE(guard && guard->advance());
        guard.reset();

        const auto saved = guards.file("saved");
        fs::rename(external, saved);
        fs::create_directories(external);
        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, start_hash));
        fs::remove_all(external);
        fs::rename(saved, external);
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash));
    });

    tests.run("the guard requires separate storage and stops after a local write failure", [&] {
        const ConsensusCluster::Directory nodes("guard-path");
        const ConsensusCluster::Directory guards("guard-path-external");
        const auto                        node = nodes.file("node") / "consensus";
        fs::create_directories(node);
        set_guard_directory(node.parent_path() / "guards");
        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, start_hash));
        set_guard_directory(guards.file("guards"));
        auto guard = VotingGuard::open(node, network.to_string(), validator, start_hash);
        TEST_REQUIRE(guard && guard->advance());
        const auto marker = fs::directory_iterator(node)->path();
        const auto saved  = nodes.file("saved");
        fs::rename(marker, saved);
        TEST_REQUIRE(!guard->advance());
        fs::rename(saved, marker);
        TEST_REQUIRE(!guard->advance());
    });

    tests.run("resume an interrupted update once and reject its previous snapshot", [&] {
        const ConsensusCluster::Directory nodes("guard-interrupted");
        const ConsensusCluster::Directory guards("guard-interrupted-external");
        set_guard_directory(guards.file("guards"));
        const auto node = nodes.file("node");
        fs::create_directories(node);
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash));
        const auto marker = fs::directory_iterator(node)->path();
        const auto before = FileIo::read_all(marker).value();
        // Simulate process exit after the local rename and before the SQLite update.
        const auto pending = before.substr(65) + std::string(64, 'd') + "\n";
        TEST_REQUIRE(FileIo::write_private_atomic(marker, pending).has_value());
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash));
        TEST_REQUIRE(FileIo::write_private_atomic(marker, before).has_value());
        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, start_hash));
    });

    tests.run("the record goes on in a continuation of its start, and only for the latest folder", [&] {
        const ConsensusCluster::Directory nodes("guard-continuation");
        const ConsensusCluster::Directory guards("guard-continuation-external");
        set_guard_directory(guards.file("guards"));
        const auto node = nodes.file("node");
        fs::create_directories(node);
        const std::string next_start(64, 'd');
        const std::string last_start(64, 'e');
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash));
        const auto marker = fs::directory_iterator(node)->path();
        TEST_REQUIRE(VotingGuard::is_local_record(marker.filename().string()));
        TEST_REQUIRE(!VotingGuard::is_local_record("safety-epoch-1.sqlite"));
        const auto older = FileIo::read_all(marker).value();
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash)->advance());
        const auto latest = FileIo::read_all(marker).value();

        // Neither a start that continues another one nor an older folder takes the record
        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, next_start, last_start));
        TEST_REQUIRE(FileIo::write_private_atomic(marker, older).has_value());
        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, next_start, start_hash));
        TEST_REQUIRE(FileIo::write_private_atomic(marker, latest).has_value());
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, next_start, start_hash)->advance());
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, next_start, start_hash)->advance());
        // The old chain is over for this validator
        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, start_hash));
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, last_start, next_start));
    });

    tests.run("a first start that stopped before its commit starts over", [&] {
        const ConsensusCluster::Directory nodes("guard-first");
        const ConsensusCluster::Directory guards("guard-first-external");
        set_guard_directory(guards.file("guards"));
        const auto node = nodes.file("node");
        fs::create_directories(node);
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash));
        const auto marker   = fs::directory_iterator(node)->path();
        const auto external = fs::directory_iterator(guards.file("guards"))->path();
        // The local part is on the disk, the database has nothing yet
        fs::remove_all(guards.file("guards"));
        fs::create_directories(guards.file("guards"));
        TEST_REQUIRE(FileIo::write_atomic(external, "").has_value());
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash)->advance());
        // Nothing but the empty database
        fs::remove_all(guards.file("guards"));
        fs::create_directories(guards.file("guards"));
        TEST_REQUIRE(FileIo::write_atomic(external, "").has_value());
        fs::remove(marker);
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash)->advance());
        TEST_REQUIRE(VotingGuard::open(node, network.to_string(), validator, start_hash)->advance());
    });

    tests.run("a restart waits for the process that still holds the record", [&] {
        const ConsensusCluster::Directory nodes("guard-restart");
        const ConsensusCluster::Directory guards("guard-restart-external");
        set_guard_directory(guards.file("guards"));
        const auto node = nodes.file("node");
        fs::create_directories(node);
        auto leaving = VotingGuard::open(node, network.to_string(), validator, start_hash);
        TEST_REQUIRE(leaving);
        std::thread exit([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            leaving.reset();
        });
        const auto  next =
            VotingGuard::open(node, network.to_string(), validator, start_hash, {}, std::chrono::seconds(20));
        exit.join();
        TEST_REQUIRE(next && next->advance());
    });

    tests.run("a guard refuses an older copy of the complete node directory", [&] {
        const ConsensusCluster::Directory nodes("voting-guard-rollback");
        const ConsensusCluster::Directory guards("voting-guard-rollback-external");
        const auto                        node     = nodes.file("node");
        const auto                        snapshot = nodes.file("snapshot");
        set_guard_directory(guards.file("guards"));
        fs::create_directories(node);

        auto guard = VotingGuard::open(node, network.to_string(), validator, start_hash);
        TEST_REQUIRE(guard && guard->advance());
        guard.reset();
        fs::copy(node, snapshot, fs::copy_options::recursive);

        guard = VotingGuard::open(node, network.to_string(), validator, start_hash);
        TEST_REQUIRE(guard && guard->advance());
        guard.reset();
        fs::rename(node, nodes.file("latest"));
        fs::rename(snapshot, node);

        TEST_REQUIRE(!VotingGuard::open(node, network.to_string(), validator, start_hash));
    });

    tests.run("a restored validator follows its start as an observer and cannot sign a timeout", [&] {
        const ConsensusCluster::Directory nodes("voting-guard-shadow");
        const ConsensusCluster::Directory guards("voting-guard-shadow-external");
        const auto                        node     = nodes.file("node");
        const auto                        snapshot = nodes.file("snapshot");
        set_guard_directory(guards.file("guards"));

        std::vector<OpenConsensus::Participant> participants;
        for (int i = 0; i < 11; ++i) {
            const auto label = "voting-guard-" + std::to_string(i);
            participants.push_back(OpenConsensus::make_participant(network, label, label, NativeCoinUnits));
        }
        auto start      = OpenConsensus::make_start(network, participants);
        start.sortition = { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 };
        TEST_REQUIRE(verify_start_document(start));
        OpenConsensus::install(node, start, &participants.front());

        auto shadow = ShadowConsensus::load(node, network);
        TEST_REQUIRE(shadow.has_value() && shadow.value()->engine().identity().has_value());
        shadow.value().reset();
        fs::copy(node, snapshot, fs::copy_options::recursive);

        shadow = ShadowConsensus::load(node, network);
        TEST_REQUIRE(shadow.has_value() && shadow.value()->engine().identity().has_value());
        const auto vote = shadow.value()->make_timeout_vote();
        TEST_REQUIRE(vote.has_value() && vote.value().has_value());
        shadow.value().reset();
        fs::rename(node, nodes.file("latest"));
        fs::rename(snapshot, node);

        shadow = ShadowConsensus::load(node, network);
        TEST_REQUIRE(shadow.has_value() && !shadow.value()->engine().identity().has_value());
        TEST_REQUIRE_EQ(shadow.value()->engine().safety_state().epoch, 1);
        TEST_REQUIRE(!shadow.value()->make_timeout_vote().has_value());
        const auto proposal = shadow.value()->engine().make_proposal({ }, { });
        TEST_REQUIRE(!proposal.has_value() && proposal.error() == ConsensusError::NotReady);
        const auto rejected = shadow.value()->engine().accept_proposal({ });
        TEST_REQUIRE(!rejected.has_value() && rejected.error() == ConsensusError::NotValidator);
        shadow.value().reset();
        auto latest = ShadowConsensus::load(nodes.file("latest"), network);
        TEST_REQUIRE(latest.has_value() && latest.value()->engine().identity().has_value());
    });
    return tests.result();
}
