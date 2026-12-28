#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "chain/actor.h"
#include "chain/actor_index.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "dfs/dfs_utils.h"
#include "dfs/dirs_manager.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "network/responder.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

namespace {
    using Dfs::Packets::CatalogDigest;
    using Dfs::Packets::CatalogDigestReply;
    using Dfs::Packets::CatalogDigestRequest;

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

        std::vector<std::pair<MessageType, std::string>> take(std::size_t count) {
            std::unique_lock lock(mutex);
            TEST_REQUIRE(ready.wait_for(lock, std::chrono::seconds(20), [&] {
                return sent.size() >= count;
            }));
            return std::exchange(sent, {});
        }
    };

    class PeerSocket final : public SocketService {
    public:
        PeerSocket(PeerContext &context, std::string identifier)
            : SocketService(context) {
            identifier_ = std::move(identifier);
            peer_meta_.capabilities.insert(std::string(DFS_CATALOG_ROOT_CAPABILITY));
            activated_.store(true);
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "catalog-root-test";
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

    std::size_t group_of(const ActorId &owner) {
        return std::stoul(owner.to_string().substr(0, 2), nullptr, 16);
    }
} // namespace

// Every client asked for the digests of the whole catalog each half a minute and sent its own, 74 KB for 900
// owners; the node read all rows and opened all vectors for each of them. Past 4096 owners the whole catalog went
// both ways every time. Equal catalogs now compare one hash, and the digests are shared
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-catalog-root-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    node->account_controller()->create_profile("catalog-root", ActorType::User, owner);
    node->dfs()->set_mode(DfsMode::Selective);
    Actor<KeyPrivate> deferred;
    deferred.create(ActorType::User);
    TEST_REQUIRE(!node->dfs()->refresh_actors({ deferred.id() }));
    auto      &dirs     = node->dfs_service()->dirs_manager();
    const auto database = dirs.get_db_instance();

    constexpr std::size_t Owners = Dfs::CatalogOwnerLimit + 1000;
    const auto            add    = [&](const ActorId &who, const std::string &name) {
        Dfs::DirRow row;
        row.actor_id          = who;
        row.owner_id          = who;
        row.file_id           = Utils::generate_random_hex(64);
        row.hash              = Utils::calculate_hash(name);
        row.name              = name;
        row.size              = 10;
        row.created           = 1;
        row.metadata_revision = 1;
        row.last_modified     = 1;
        row.type              = Dfs::FileType::File;
        row.state             = Dfs::FileState::Known;
        TEST_REQUIRE(database->insert("ActorsFiles", Utils::to_dbrow(row)));
    };
    TEST_REQUIRE(database->query("BEGIN IMMEDIATE"));
    for (std::size_t index = 0; index < Owners; ++index) {
        add(ActorId::create(Utils::generate_random_hex(40)).value(), "file " + std::to_string(index));
    }
    TEST_REQUIRE(database->query("COMMIT"));

    // One computation serves all until something changes
    const auto started = std::chrono::steady_clock::now();
    auto       digests = dirs.current_digests();
    const auto single  = std::chrono::steady_clock::now() - started;
    TEST_REQUIRE(digests->size() >= Owners);
    TEST_REQUIRE(dirs.current_digests() == digests);
    add(ActorId::create("ab" + Utils::generate_random_hex(38)).value(), "one more");
    TEST_REQUIRE(dirs.current_digests() != digests);
    digests = dirs.current_digests();

    Capture    capture;
    const auto target = [&](const std::string &peer, const std::string &message = {}) {
        Responder responder(&capture);
        responder.add_identifier(peer);
        if (!message.empty()) {
            responder.set_message_id(message);
        }
        return responder;
    };
    const auto ask = [&](const CatalogDigestRequest &request) {
        dirs.network_request_digest(request, target("asking-peer"));
        const auto replies = capture.take(1);
        TEST_REQUIRE(replies.front().first == MessageType::DfsSyncDigestReply);
        return MessagePack::deserialize<CatalogDigestReply>(replies.front().second).value();
    };

    // The request of this node to a peer that compares roots is short
    const auto peer = std::make_shared<PeerSocket>(*node->network(), "root-peer");
    {
        auto connections = *node->network()->connections();
        connections->insert(peer);
    }
    const auto answered   = std::make_shared<std::atomic_bool>(false);
    const auto request_id = dirs.request_catalog_digest({}, target("root-peer"), answered);
    TEST_REQUIRE(!request_id.empty());
    const auto asked = capture.take(1);
    TEST_REQUIRE(asked.front().first == MessageType::DfsSyncDigest);
    TEST_REQUIRE(asked.front().second.size() < 200);
    const auto request = MessagePack::deserialize<CatalogDigestRequest>(asked.front().second).value();
    TEST_REQUIRE(request.owners.empty() && request.root.size() == 64 && request.complete);

    // An equal catalog of any size: one empty reply, and no row travels
    const auto many = std::chrono::steady_clock::now();
    for (int client = 0; client < 200; ++client) {
        const auto reply = ask(request);
        TEST_REQUIRE(reply.groups.empty() && !reply.full_catalog && reply.mismatched.empty());
    }
    const auto spent = std::chrono::steady_clock::now() - many;
    const auto ms    = [](auto duration) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
    };
    std::printf("digests of %zu owners: %lld ms, 200 requests of clients: %lld ms\n",
                digests->size(),
                ms(single),
                ms(spent));
    TEST_REQUIRE(spent < 50 * single + std::chrono::seconds(2));

    // Another catalog: the hashes of the groups, then the digests of one group
    auto other      = request;
    other.root      = std::string(64, '0');
    const auto wide = ask(other);
    TEST_REQUIRE_EQ(wide.groups.size(), Dfs::CatalogGroups);
    TEST_REQUIRE(wide.mismatched.empty() && !wide.full_catalog);

    std::vector<CatalogDigest> group;
    for (const auto &digest : *digests) {
        if (group_of(digest.owner_id) == 0xab) {
            group.push_back(digest);
        }
    }
    TEST_REQUIRE(group.size() >= 3);
    const auto lacking = group.back();
    group.pop_back();
    const auto stranger  = ActorId::create("ab" + Utils::generate_random_hex(38)).value();
    group.front().digest = std::string(64, 'b');
    group.push_back({ .owner_id = stranger, .rows = 1, .digest = std::string(64, 'c') });
    dirs.network_request_digest({ .owners = group, .groups = { 0xab } }, target("asking-peer"));
    const auto answers = capture.take(2);
    const auto reply   = MessagePack::deserialize<CatalogDigestReply>(answers[0].second).value();
    TEST_REQUIRE_EQ(reply.mismatched.size(), 2U);
    TEST_REQUIRE(reply.mismatched[0].owner_id == group.front().owner_id
                 && reply.mismatched[1].owner_id == lacking.owner_id);
    TEST_REQUIRE(reply.unknown == std::vector<ActorId> { stranger });
    TEST_REQUIRE(answers[1].first == MessageType::DfsSyncDirRows);
    auto pulled = MessagePack::deserialize<Dfs::CatalogRowsRequest>(answers[1].second).value().owners;
    TEST_REQUIRE_EQ(pulled.size(), 2U);
    TEST_REQUIRE(std::ranges::find(pulled, stranger) != pulled.end());

    // This node narrows a difference down the same way
    auto theirs  = wide.groups;
    theirs[0xab] = std::string(16, '0');
    dirs.network_response_digest(MessagePack::serialize(CatalogDigestReply { .groups = theirs }),
                                 target("root-peer", request_id));
    const auto next = capture.take(1);
    TEST_REQUIRE(next.front().first == MessageType::DfsSyncDigest);
    const auto narrowed = MessagePack::deserialize<CatalogDigestRequest>(next.front().second).value();
    TEST_REQUIRE(narrowed.root.empty() && narrowed.groups == std::vector<std::uint16_t> { 0xab });
    TEST_REQUIRE_EQ(narrowed.owners.size(), group.size());
    TEST_REQUIRE(answered->load());

    const auto scoped_answered = std::make_shared<std::atomic_bool>(false);
    const auto scoped_id       = dirs.request_catalog_digest({ owner.id() }, target("root-peer"), scoped_answered);
    TEST_REQUIRE(!scoped_id.empty());
    TEST_REQUIRE(capture.take(1).front().first == MessageType::DfsSyncDigest);
    TEST_REQUIRE(!scoped_answered->load());
    dirs.network_response_digest(MessagePack::serialize(CatalogDigestReply {}), target("root-peer", scoped_id));
    dirs.network_request_digest(request, target("barrier-peer"));
    TEST_REQUIRE(capture.take(1).front().first == MessageType::DfsSyncDigestReply);
    TEST_REQUIRE(scoped_answered->load());

    // Requests that contradict themselves get no answer; the last one shows that nothing came before it
    dirs.network_request_digest({ .owners = group, .groups = { 0xac } }, target("asking-peer"));
    dirs.network_request_digest({ .groups = { 256 } }, target("asking-peer"));
    dirs.network_request_digest({ .owners = group, .root = std::string(64, '0') }, target("asking-peer"));
    dirs.network_request_digest({ .root = "short" }, target("asking-peer"));
    TEST_REQUIRE(ask(request).groups.empty());

    // A client of the version before sends three fields and reads three
    const auto legacy =
        MessagePack::serialize(Dfs::Packets::LegacyCatalogDigestRequest { .owners  = { group.front() },
                                                                          .allowed = { group.front().owner_id } });
    TEST_REQUIRE(!MessagePack::deserialize<CatalogDigestRequest>(legacy).has_value());
    TEST_REQUIRE(MessagePack::deserialize<Dfs::Packets::LegacyCatalogDigestReply>(MessagePack::serialize(reply))
                     .value()
                     .mismatched.size()
                 == 2);

    Actor<KeyPrivate> outside;
    outside.create(ActorType::User);
    const auto signed_row = [&](const Actor<KeyPrivate> &signer) {
        TEST_REQUIRE(node->actor_index()->save_actor(signer.to_public()).has_value());
        Dfs::DirRow row;
        row.actor_id          = signer.id();
        row.owner_id          = signer.id();
        row.file_id           = Utils::generate_random_hex(64);
        row.hash              = Utils::calculate_hash("selective");
        row.name              = "selective";
        row.size              = 9;
        row.created           = 1;
        row.metadata_revision = 1;
        row.last_modified     = 1;
        row.type              = Dfs::FileType::File;
        row.state             = Dfs::FileState::Known;
        row.sign              = signer.key().sign(row.calculate_hash(signer.id())).value();
        return row;
    };
    const auto           wanted   = signed_row(deferred);
    const auto           excluded = signed_row(outside);
    Dfs::CatalogRowsPage page { .rows = { wanted, excluded } };
    std::ranges::sort(page.rows, std::less<ActorId> {}, &Dfs::DirRow::owner_id);
    const auto page_answered = std::make_shared<std::atomic_bool>(false);
    const auto page_id       = dirs.request_catalog_rows({}, target("root-peer"), page_answered);
    TEST_REQUIRE(!page_id.empty());
    TEST_REQUIRE(capture.take(1).front().first == MessageType::DfsSyncDirRows);
    dirs.network_response_dir_rows(MessagePack::serialize(page), target("root-peer", page_id));
    dirs.network_request_digest(request, target("barrier-peer"));
    TEST_REQUIRE(capture.take(1).front().first == MessageType::DfsSyncDigestReply);
    TEST_REQUIRE(page_answered->load());
    using Dfs::Tables::DirsFile::ActorSpace::get_dir_row;
    TEST_REQUIRE(get_dir_row(database, wanted.owner_id, wanted.file_id).has_value());
    TEST_REQUIRE(!get_dir_row(database, excluded.owner_id, excluded.file_id).has_value());

    {
        auto connections = *node->network()->connections();
        connections->erase(peer);
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("CATALOG ROOT: pass\n");
    return 0;
}
