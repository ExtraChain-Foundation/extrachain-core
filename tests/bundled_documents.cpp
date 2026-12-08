#include "chain/actor.h"
#include "consensus/bundled_documents.h"
#include "consensus/consensus_protocol.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

#include <array>
#include <filesystem>
#include <string>

using namespace ExtraChain::Consensus;

namespace {
    ActorId new_network() {
        Actor<KeyPrivate> actor;
        actor.create(ActorType::User);
        return actor.id();
    }

    std::span<const unsigned char> bytes(const std::string& text) {
        return { reinterpret_cast<const unsigned char*>(text.data()), text.size() };
    }

    std::string read(const std::filesystem::path& path) {
        const auto content = FileIo::read_all(path);
        return content.has_value() ? content.value() : std::string();
    }

    void write(const std::filesystem::path& path, const std::string& content) {
        std::filesystem::create_directories(path.parent_path());
        TEST_REQUIRE(FileIo::write_atomic(path, content).has_value());
    }
} // namespace

// A console started on an empty profile refused every pack after the Shadow activation: only the app put the
// committee documents in place, and a validator must keep its own whatever the build carries
int main() {
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-bundled-documents-" + Utils::generate_random_hex(8));
    const auto directory = home / "consensus";
    const auto previous  = home / "consensus.prev";

    const auto  network = new_network();
    const auto  other   = new_network();
    std::string anchor  = MessagePack::serialize(TrustAnchorV1 { .network_id = network });
    std::string older =
        MessagePack::serialize(TrustAnchorV1 { .network_id = network, .minimum_recovery_delay_ms = 1 });
    std::string       foreign    = MessagePack::serialize(TrustAnchorV1 { .network_id = other });
    const std::string validators = "validators of this build";
    const std::array  documents { BundledDocument { "validator-set.msgpack", bytes(validators) },
                                 BundledDocument { "trust-anchor.msgpack", bytes(anchor) } };

    // An empty profile gets them before the node knows its network, and again changes nothing
    TEST_REQUIRE(apply_bundled_documents(directory, ActorId(), documents) == BundledDocumentsAction::Install);
    TEST_REQUIRE_EQ(read(directory / "trust-anchor.msgpack"), anchor);
    TEST_REQUIRE_EQ(read(directory / "validator-set.msgpack"), validators);
    TEST_REQUIRE(apply_bundled_documents(directory, network, documents) == BundledDocumentsAction::Keep);

    // An older committee of the same network gives way, its state with it
    std::filesystem::remove_all(directory);
    write(directory / "trust-anchor.msgpack", older);
    write(directory / "light-client.msgpack", "state of the older committee");
    bool released = false;
    TEST_REQUIRE(apply_bundled_documents(directory,
                                         ActorId(),
                                         documents,
                                         [&] {
                                             released = true;
                                         })
                 == BundledDocumentsAction::Replace);
    TEST_REQUIRE(released);
    TEST_REQUIRE_EQ(read(directory / "trust-anchor.msgpack"), anchor);
    TEST_REQUIRE(!std::filesystem::exists(directory / "light-client.msgpack"));
    TEST_REQUIRE_EQ(read(previous / "trust-anchor.msgpack"), older);

    // A validator keeps its documents, whatever committee they name
    std::filesystem::remove_all(directory);
    write(directory / "trust-anchor.msgpack", older);
    write(directory / "identity.msgpack", "validator key");
    TEST_REQUIRE(apply_bundled_documents(directory, network, documents) == BundledDocumentsAction::Keep);
    TEST_REQUIRE_EQ(read(directory / "trust-anchor.msgpack"), older);

    // So does a profile of another network, and one whose documents do not decode
    std::filesystem::remove_all(directory);
    write(directory / "trust-anchor.msgpack", foreign);
    TEST_REQUIRE(apply_bundled_documents(directory, ActorId(), documents) == BundledDocumentsAction::Keep);
    TEST_REQUIRE(apply_bundled_documents(directory, other, documents) == BundledDocumentsAction::Keep);
    TEST_REQUIRE_EQ(read(directory / "trust-anchor.msgpack"), foreign);
    std::filesystem::remove_all(directory);
    write(directory / "validator-set.msgpack", "not a validator set");
    TEST_REQUIRE(apply_bundled_documents(directory, ActorId(), documents) == BundledDocumentsAction::Keep);

    // Documents of this build installed before the node learned it belongs to another network leave again
    std::filesystem::remove_all(directory);
    TEST_REQUIRE(apply_bundled_documents(directory, ActorId(), documents) == BundledDocumentsAction::Install);
    TEST_REQUIRE(apply_bundled_documents(directory, other, documents) == BundledDocumentsAction::Remove);
    TEST_REQUIRE(!std::filesystem::exists(directory / "trust-anchor.msgpack"));

    // A build without documents touches nothing
    TEST_REQUIRE(apply_bundled_documents(directory, network, {}) == BundledDocumentsAction::Keep);

    std::filesystem::remove_all(home);
    return 0;
}
