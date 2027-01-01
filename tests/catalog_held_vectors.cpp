#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "chain/actor.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "dfs/dfs_utils.h"
#include "dfs/dirs_manager.h"
#include "dfs/load_manager.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "network/responder.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

namespace {
    using Dfs::Packets::CatalogDigestRequest;
    using Dfs::Packets::HeldVector;

    struct Capture final : ResponseSender {
        std::mutex                                       mutex;
        std::condition_variable                          ready;
        std::vector<std::pair<MessageType, std::string>> sent;

        std::string send_response(const std::string &data,
                                  MessageType        type,
                                  SendMode,
                                  MessageStatus,
                                  const Responder &) override {
            std::lock_guard lock(mutex);
            sent.emplace_back(type, data);
            ready.notify_all();
            return "captured";
        }

        std::pair<MessageType, std::string> take() {
            std::unique_lock lock(mutex);
            TEST_REQUIRE(ready.wait_for(lock, std::chrono::seconds(20), [&] {
                return !sent.empty();
            }));
            TEST_REQUIRE_EQ(sent.size(), std::size_t(1));
            return std::exchange(sent, {}).front();
        }
    };

    class PeerSocket final : public SocketService {
    public:
        PeerSocket(PeerContext &context, std::string identifier, bool current, DfsMode theirs, DfsMode told)
            : SocketService(context) {
            identifier_ = std::move(identifier);
            peer_meta_.capabilities.insert(std::string(DFS_CATALOG_ROOT_CAPABILITY));
            if (current) {
                peer_meta_.capabilities.insert(std::string(DFS_HELD_VECTORS_CAPABILITY));
            }
            peer_meta_.dfs_mode = theirs;
            set_told_dfs_mode(told);
            activated_.store(true);
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "held-vectors-test";
        }
        Network::Protocol protocol() const override {
            return Network::Protocol::WebSocket;
        }
        std::uint16_t port() const override {
            return 0;
        }
        std::uint16_t server_port() const override {
            return 0;
        }
        void flush() override {
        }
        void send_message(std::span<const std::uint8_t>, Priority) override {
        }
    };
} // namespace

// A phone does not keep the vectors of other people, and the digests of the catalog counted their contents: with
// each such vector in the network the phone and the node sent each other every row of its owner twice a minute
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-held-vectors-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0, RuntimeProfile::MobileLight);
    node->process();
    node->account_controller()->create_profile("held-vectors", ActorType::User, owner);
    node->dfs()->set_mode(DfsMode::Light);
    auto &dirs = node->dfs_service()->dirs_manager();

    auto collection_template = Dfs::CollectionTemplate::create("held");
    TEST_REQUIRE(collection_template.has_value());
    const auto stored_template = node->dfs()->store_template(owner.id(),
                                                             collection_template.value().use_id().add_fields(
                                                                 { Dfs::Field::String("payload").not_null() }));
    TEST_REQUIRE(stored_template.has_value());
    const auto vector =
        node->dfs()->store_vector(owner.id(), owner.id(), "held", owner.id(), stored_template->file_id);
    TEST_REQUIRE(vector.has_value());
    const Dfs::FileLink link { .owner_id = owner.id(), .file_id = vector->file_id };
    const auto          add = [&](const std::string &id) {
        DbRow row;
        row["id"]      = id;
        row["payload"] = "text";
        TEST_REQUIRE(node->dfs()->add_vector_row(link.owner_id, link.file_id, row));
    };
    add("first");

    Capture    capture;
    const auto target = [&](const std::string &peer, const std::string &message = {}) {
        Responder responder(&capture);
        responder.add_identifier(peer);
        if (!message.empty()) {
            responder.set_message_id(message);
        }
        return responder;
    };
    int        peers   = 0;
    const auto connect = [&](bool current, DfsMode theirs, DfsMode told) {
        const auto identifier  = "peer-" + std::to_string(++peers);
        auto       connections = *node->network()->connections();
        connections->insert(std::make_shared<PeerSocket>(*node->network(), identifier, current, theirs, told));
        return identifier;
    };
    const auto root = [&](bool current, DfsMode theirs, DfsMode told) {
        TEST_REQUIRE(!dirs.request_catalog_digest({}, target(connect(current, theirs, told))).empty());
        const auto [type, data] = capture.take();
        TEST_REQUIRE(type == MessageType::DfsSyncDigest);
        return MessagePack::deserialize<CatalogDigestRequest>(data).value().root;
    };

    // Another row in the vector: only the comparison of two nodes that keep everything sees it
    const auto light_before  = root(true, DfsMode::Full, DfsMode::Light);
    const auto served_before = root(true, DfsMode::Light, DfsMode::Full);
    const auto full_before   = root(true, DfsMode::Full, DfsMode::Full);
    const auto old_before    = root(false, DfsMode::Full, DfsMode::Light);
    TEST_REQUIRE(light_before == served_before && full_before == old_before && light_before != full_before);
    const auto held_before = dirs.held_vectors("peer", true);
    add("second");
    TEST_REQUIRE(root(true, DfsMode::Full, DfsMode::Light) == light_before);
    TEST_REQUIRE(root(true, DfsMode::Light, DfsMode::Full) == light_before);
    TEST_REQUIRE(root(true, DfsMode::Full, DfsMode::Full) != full_before);
    TEST_REQUIRE(root(false, DfsMode::Full, DfsMode::Light) != old_before);

    // A device that has the row of the vector and not the vector: the same digest
    DirsManager::CatalogDigests with, without;
    dirs.catalog_digests({ owner.id() }, true, &with);
    const auto path = Dfs::Path::file_path(link.owner_id, link.file_id).value().native();
    std::filesystem::rename(path, path.string() + ".away");
    const auto contents = dirs.catalog_digests({ owner.id() }, true, &without);
    TEST_REQUIRE(dirs.held_vectors("peer", true).empty());
    std::filesystem::rename(path.string() + ".away", path);
    TEST_REQUIRE(with.size() == 1 && without.size() == 1 && with.front().digest == without.front().digest);
    TEST_REQUIRE(contents.front().digest == without.front().digest);

    // The vectors that this device holds go by name, and their contents are compared there
    const auto held = dirs.held_vectors("peer", true);
    TEST_REQUIRE(held.size() == 1 && held.front().link == link && held_before.size() == 1);
    TEST_REQUIRE(held.front().hash != held_before.front().hash);
    // More vectors than go in a round: each peer hears of all of them, whatever the others heard
    for (int index = 0; index < 40; ++index) {
        TEST_REQUIRE(node->dfs()
                         ->store_vector(owner.id(),
                                        owner.id(),
                                        "more " + std::to_string(index),
                                        owner.id(),
                                        stored_template->file_id)
                         .has_value());
    }
    std::map<std::string, std::set<Dfs::FileLink>> heard;
    for (int round = 0; round < 9; ++round) {
        const auto peer  = "peer " + std::to_string(round % 3);
        const auto named = dirs.held_vectors(peer, false);
        TEST_REQUIRE(!named.empty() && named.size() <= 16);
        for (const auto &one : named) {
            heard[peer].insert(one.link);
        }
    }
    for (const auto &[peer, links] : heard) {
        TEST_REQUIRE_EQ(links.size(), std::size_t(41));
    }
    TEST_REQUIRE(dirs.sync_held_vectors(connect(true, DfsMode::Full, DfsMode::Light), true));
    TEST_REQUIRE(!dirs.sync_held_vectors(connect(false, DfsMode::Full, DfsMode::Light), true));
    TEST_REQUIRE(!dirs.sync_held_vectors("nobody", true));
    node->dfs()->set_mode(DfsMode::Full);
    TEST_REQUIRE(!dirs.sync_held_vectors(connect(true, DfsMode::Light, DfsMode::Full), true));

    const auto ask = [&](const std::vector<HeldVector> &vectors) {
        dirs.network_request_held_vectors(MessagePack::serialize(vectors), target("asking-peer"));
        const auto [type, data] = capture.take();
        TEST_REQUIRE(type == MessageType::DfsHeldVectors);
        return MessagePack::deserialize<std::vector<HeldVector>>(data).value();
    };
    TEST_REQUIRE(ask(held).empty());
    TEST_REQUIRE_EQ(node->dfs()->download_manager().active_downloads_size(), std::size_t(0));
    const Dfs::FileLink unknown { .owner_id = owner.id(), .file_id = Utils::generate_random_hex(64) };
    // An answer to no question of ours, a broken hash: neither asks for anything
    dirs.network_response_held_vectors(MessagePack::serialize(held_before), target("asking-peer", "no question"));
    dirs.network_request_held_vectors(MessagePack::serialize(std::vector { HeldVector { link, "short" } }),
                                      target("asking-peer"));
    TEST_REQUIRE(ask({ { unknown, std::string(64, 'a') } }).empty());
    TEST_REQUIRE_EQ(node->dfs()->download_manager().active_downloads_size(), std::size_t(0));

    // The peer has another content: it learns ours, and this node takes theirs
    const auto differing = ask(held_before);
    TEST_REQUIRE(differing.size() == 1 && differing.front().link == link);
    TEST_REQUIRE(differing.front().hash == held.front().hash);
    TEST_REQUIRE_EQ(node->dfs()->download_manager().active_downloads_size(), std::size_t(1));

    // The answer to this node's own list does the same, once
    const auto question = dirs.request_held_vectors(held, target("answering-peer"));
    TEST_REQUIRE(!question.empty() && capture.take().first == MessageType::DfsHeldVectors);
    TEST_REQUIRE(dirs.request_held_vectors(held, target("answering-peer")).empty());
    dirs.network_response_held_vectors(MessagePack::serialize(held_before), target("answering-peer", question));
    for (int attempt = 0; attempt < 100 && capture.sent.empty(); ++attempt) {
        if (!dirs.request_held_vectors(held, target("answering-peer")).empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    TEST_REQUIRE(capture.take().first == MessageType::DfsHeldVectors);

    // Light mode takes what it lacks of a vector of another account, but only when it holds a copy
    Actor<KeyPrivate> other;
    other.create(ActorType::User);
    const Dfs::FileLink foreign { .owner_id = other.id(), .file_id = link.file_id };
    const auto          copy = Dfs::Path::file_path(foreign.owner_id, foreign.file_id).value().native();
    std::filesystem::create_directories(copy.parent_path());
    std::filesystem::copy_file(path, copy);
    const auto database = node->dfs()->get_db_instance();
    auto       row =
        database->select(fmt::format("SELECT * FROM ActorsFiles WHERE file_id = '{}'", link.file_id)).front();
    row["owner_id"] = other.id().to_string();
    TEST_REQUIRE(database->insert("ActorsFiles", row));
    node->dfs()->set_mode(DfsMode::Light);
    const auto before = node->dfs()->download_manager().active_downloads_size();
    TEST_REQUIRE(ask({ { foreign, std::string(64, 'a') } }).size() == 1);
    TEST_REQUIRE_EQ(node->dfs()->download_manager().active_downloads_size(), before + 1);
    row["file_id"] = unknown.file_id;
    TEST_REQUIRE(database->insert("ActorsFiles", row));
    TEST_REQUIRE(ask({ { { other.id(), unknown.file_id }, std::string(64, 'a') } }).empty());
    TEST_REQUIRE_EQ(node->dfs()->download_manager().active_downloads_size(), before + 1);

    {
        auto connections = *node->network()->connections();
        connections->clear();
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("HELD VECTORS: pass\n");
    return 0;
}
