#include "consensus/builtin_start_documents.h"
#include "consensus/consensus_service.h"
#include "consensus/shadow_consensus.h"
#include "consensus/validator_set.h"
#include "consensus_cluster.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "network/network_runtime.h"
#include "network/wire_format.h"
#include "test_support.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

#include <cstdlib>

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

namespace {
    static_assert(Builtin::test_network_start.empty());
    static_assert(Builtin::main_network_start.empty());
    static_assert(Builtin::experimental_start.empty());

    template <typename T>
    void require_error(const std::expected<T, ConsensusError>& result, ConsensusError error) {
        TEST_REQUIRE(!result.has_value());
        TEST_REQUIRE_EQ(result.error(), error);
    }

    class FileRequestCapture final : public ResponseSender {
    public:
        std::string send_response(const std::string& data, MessageType type, SendMode,
                                  MessageStatus status, const Responder&) override {
            TEST_REQUIRE_EQ(type, MessageType::DagFileSections);
            TEST_REQUIRE_EQ(status, MessageStatus::Request);
            const auto decoded = MessagePack::deserialize<SectionRange>(data);
            TEST_REQUIRE(decoded.has_value());
            requests.push_back(decoded.value());
            return {};
        }

        std::vector<SectionRange> requests;
    };

    StartDocumentV1 different_start(StartDocumentV1 start) {
        start.seed.front() = start.seed.front() == 'a' ? 'b' : 'a';
        return start;
    }
} // namespace

int main() {
    const auto* fixture = std::getenv("EXTRACHAIN_PINNED_START_FIXTURE");
    if (fixture == nullptr || *fixture == '\0') {
        std::puts("Set EXTRACHAIN_PINNED_START_FIXTURE to the pinned network's start document");
        return 77;
    }

    TEST_REQUIRE(sodium_init() >= 0);
    const auto bytes = FileIo::read_all(fixture);
    TEST_REQUIRE(bytes.has_value());
    auto hash_file = std::filesystem::path(fixture);
    hash_file.replace_extension(".hash");
    auto fixture_hash = FileIo::read_all(hash_file);
    TEST_REQUIRE(fixture_hash.has_value());
    if (fixture_hash.value().ends_with('\n'))
        fixture_hash.value().pop_back();
    if (fixture_hash.value().ends_with('\r'))
        fixture_hash.value().pop_back();
    TEST_REQUIRE_EQ(pinned_start_hash().size(), std::size_t(64));
    TEST_REQUIRE_EQ(pinned_start_hash(), fixture_hash.value());
    const auto accepted = verify_pinned_start(bytes.value(), ActorId {});
    TEST_REQUIRE(accepted.has_value());
    const auto& start       = accepted.value();
    const auto& network     = start.network_id;
    const auto  other       = different_start(start);
    const auto  other_bytes = MessagePack::serialize(other);
    TEST_REQUIRE(verify_start_document(other));
    TEST_REQUIRE(hash_start_document(other) != pinned_start_hash());

    TestSupport::Runner tests;
    tests.run("verify only the canonical pinned start and the expected network", [&] {
        TEST_REQUIRE_EQ(hash_start_document(start), pinned_start_hash());
        TEST_REQUIRE_EQ(MessagePack::serialize(start), bytes.value());
        TEST_REQUIRE(verify_pinned_start(bytes.value(), network).has_value());
        auto other_id            = network.to_string();
        other_id.front()         = other_id.front() == 'a' ? 'b' : 'a';
        const auto wrong_network = ActorId::create(other_id).value();
        require_error(verify_pinned_start(bytes.value(), wrong_network), ConsensusError::InvalidNetwork);
        require_error(verify_pinned_start(other_bytes, network), ConsensusError::InvalidRoot);
        require_error(verify_pinned_start(bytes.value() + '\0', network), ConsensusError::InvalidProtocol);
        require_error(verify_pinned_start({}, network), ConsensusError::InvalidProtocol);
        require_error(verify_pinned_start(std::string(24 * 1024 * 1024 + 1, '\0'), network),
                      ConsensusError::DataTooLarge);
    });
    tests.run("install the pinned start and reopen the same voting profile", [&] {
        const ConsensusCluster::Directory stores("pinned-start");
        const auto                        directory = stores.file("profile");
        const auto                        installed = directory / "start.msgpack";
        const auto                        marker    = directory / "start-document.hash";
        TEST_REQUIRE(!builtin_start_document(network).has_value());
        TEST_REQUIRE(!ShadowConsensus::start_document(directory, network).has_value());
        require_error(ShadowConsensus::installed_network(directory), ConsensusError::StorageUnavailable);
        TEST_REQUIRE(!std::filesystem::exists(directory));

        require_error(ShadowConsensus::write_start_document(directory, other), ConsensusError::InvalidRoot);
        TEST_REQUIRE(!std::filesystem::exists(directory));
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, start).has_value());
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, start).has_value());
        TEST_REQUIRE_EQ(FileIo::read_all(installed).value(), bytes.value());
        TEST_REQUIRE_EQ(ShadowConsensus::installed_network(directory).value(), network);
        TEST_REQUIRE_EQ(hash_start_document(ShadowConsensus::start_document(directory, network).value()),
                        pinned_start_hash());

        const auto first = start_validator_sets(start).value().first;
        for (auto count = 0; count < 2; ++count) {
            const auto opened = ShadowConsensus::load(directory, network);
            TEST_REQUIRE(opened.has_value());
            TEST_REQUIRE_EQ(hash_start_document(opened.value()->start()), pinned_start_hash());
            TEST_REQUIRE_EQ(opened.value()->engine().validators().hash(), hash_validator_set(first));
            TEST_REQUIRE_EQ(FileIo::read_all(marker).value(), pinned_start_hash());
            TEST_REQUIRE(std::filesystem::exists(directory / "safety-epoch-1.sqlite"));
        }
    });
    tests.run("keep the pinned file sync boundary when engine initialization fails", [&] {
        const auto original = std::filesystem::current_path();
        const ConsensusCluster::Directory stores("pinned-start-pending-boundary");
        std::filesystem::current_path(stores.file("profile").parent_path());
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->network_runtime().stop();
        node->process();
        const auto boundary = start.activation_dag_section - ShadowSectionInterval;

        TEST_REQUIRE(ShadowConsensus::write_start_document("consensus", start).has_value());
        TEST_REQUIRE(FileIo::write_atomic("consensus/identity.msgpack", "broken identity").has_value());
        TEST_REQUIRE(node->consensus()->prepare_pinned_start());
        TEST_REQUIRE(!node->consensus()->waiting_for_start());
        TEST_REQUIRE_EQ(node->network_id(), network);
        TEST_REQUIRE_EQ(node->consensus()->pending_activation_boundary(), std::optional { boundary });

        const auto activation = node->consensus()->activate(network);
        TEST_REQUIRE(!activation.has_value());
        TEST_REQUIRE(!node->consensus()->active());
        node->consensus()->note_pending_activation();
        TEST_REQUIRE_EQ(node->consensus()->pending_activation_boundary(), std::optional { boundary });

        FileRequestCapture capture;
        Responder responder(&capture);
        responder.add_identifier("test-peer");
        const auto last = SectionId(boundary);
        const auto past = last + SectionId(1);
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::update_file_sync_target(*node->dag(), last, past), last);
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::update_file_sync_target(*node->dag(), past, past), last);
        DagAdmissionTestFixture::request_file_sections(*node->dag(), last, past, responder);
        TEST_REQUIRE_EQ(capture.requests.size(), std::size_t(1));
        const auto encoded = WireFormat::wire() == WireFormat::Mode::Legacy ? last.to_hex_string() : last.to_string();
        TEST_REQUIRE_EQ(capture.requests.front().last, encoded);
        DagAdmissionTestFixture::request_file_sections(*node->dag(), past, past, responder);
        TEST_REQUIRE_EQ(capture.requests.size(), std::size_t(1));

        node->cleanUp();
        std::filesystem::current_path(original);
    });
    tests.run("refuse a different installed document without replacing it", [&] {
        const ConsensusCluster::Directory stores("pinned-start-foreign-document");
        const auto                        directory = stores.file("profile");
        const auto                        installed = directory / "start.msgpack";
        std::filesystem::create_directories(directory);
        TEST_REQUIRE(FileIo::write_atomic(installed, other_bytes).has_value());

        TEST_REQUIRE(!ShadowConsensus::start_document(directory, network).has_value());
        require_error(ShadowConsensus::installed_network(directory), ConsensusError::InvalidRoot);
        require_error(ShadowConsensus::load(directory, network), ConsensusError::InvalidRoot);
        require_error(ShadowConsensus::write_start_document(directory, start), ConsensusError::InvalidRoot);
        TEST_REQUIRE_EQ(FileIo::read_all(installed).value(), other_bytes);
        TEST_REQUIRE(!std::filesystem::exists(directory / "start-document.hash"));
        TEST_REQUIRE(!std::filesystem::exists(directory / "safety-epoch-1.sqlite"));
    });
    tests.run("preserve a profile with a mismatching start marker", [&] {
        const ConsensusCluster::Directory stores("pinned-start-foreign-marker");
        const auto                        directory = stores.file("profile");
        const auto                        marker    = directory / "start-document.hash";
        const auto                        sentinel  = directory / "profile-data";
        const auto                        old_hash  = hash_start_document(other);
        TEST_REQUIRE(ShadowConsensus::write_start_document(directory, start).has_value());
        TEST_REQUIRE(FileIo::write_atomic(marker, old_hash).has_value());
        TEST_REQUIRE(FileIo::write_atomic(sentinel, "existing profile").has_value());

        require_error(ShadowConsensus::installed_network(directory), ConsensusError::InvalidEpoch);
        require_error(ShadowConsensus::load(directory, network), ConsensusError::InvalidEpoch);
        require_error(ShadowConsensus::write_start_document(directory, start), ConsensusError::InvalidEpoch);
        TEST_REQUIRE_EQ(FileIo::read_all(marker).value(), old_hash);
        TEST_REQUIRE_EQ(FileIo::read_all(sentinel).value(), "existing profile");
        TEST_REQUIRE(!std::filesystem::exists(directory / "safety-epoch-1.sqlite"));
        TEST_REQUIRE_EQ(std::distance(std::filesystem::directory_iterator(directory),
                                      std::filesystem::directory_iterator()),
                        3);
    });
    tests.run("preserve a markerless profile with mismatching epoch history", [&] {
        const ConsensusCluster::Directory stores("pinned-start-foreign-history");
        const auto                        directory    = stores.file("profile");
        const auto                        installed    = directory / "start.msgpack";
        const auto                        history_path = directory / "epoch-history.msgpack";
        const auto [first, second]                     = start_validator_sets(other).value();
        const std::vector<EpochStartV1> history { EpochStartV1 { .validators      = first,
                                                                 .next_validators = second,
                                                                 .bootstrap =
                                                                     make_start_bootstrap(other, first) } };
        const auto                      history_bytes = MessagePack::serialize(history);
        std::filesystem::create_directories(directory);
        TEST_REQUIRE(FileIo::write_atomic(history_path, history_bytes).has_value());
        require_error(ShadowConsensus::write_start_document(directory, start), ConsensusError::InvalidEpoch);
        TEST_REQUIRE(!std::filesystem::exists(installed));

        TEST_REQUIRE(FileIo::write_atomic(installed, bytes.value()).has_value());
        require_error(ShadowConsensus::installed_network(directory), ConsensusError::InvalidEpoch);
        require_error(ShadowConsensus::load(directory, network), ConsensusError::InvalidEpoch);
        TEST_REQUIRE_EQ(FileIo::read_all(history_path).value(), history_bytes);
        TEST_REQUIRE_EQ(FileIo::read_all(installed).value(), bytes.value());
        TEST_REQUIRE(!std::filesystem::exists(directory / "start-document.hash"));
        TEST_REQUIRE(!std::filesystem::exists(directory / "safety-epoch-1.sqlite"));
    });
    return tests.result();
}
