// Downloads that go wrong. Usage: extrachain-dfs-downloads <case>
#include "chain/actor_index.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "dfs/load_manager.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "test_support.h"

#include <boost/asio/post.hpp>
#include <fstream>
#include <functional>

using namespace std::chrono_literals;

class LoadManagerTestAccess {
public:
    static bool vectors_hold_files(LoadManager& manager) {
        return manager.compute_vectors_waiting();
    }

    static std::optional<std::chrono::seconds> waits(LoadManager& manager, const Dfs::FileLink& link) {
        for (auto* pool : { &manager.m_active_downloads_priority, &manager.m_active_downloads }) {
            auto       locked = **pool;
            const auto item   = locked->find(link);
            if (item != locked->end()) {
                return std::chrono::duration_cast<std::chrono::seconds>(item->second.cooldown_until
                                                                        - std::chrono::system_clock::now());
            }
        }
        return std::nullopt;
    }

    static void cool_down(LoadManager& manager, const Dfs::FileLink& link, std::chrono::seconds wait = 1h) {
        for (auto* pool : { &manager.m_active_downloads_priority, &manager.m_active_downloads }) {
            auto       locked = **pool;
            const auto item   = locked->find(link);
            if (item != locked->end()) {
                item->second.cooldown_until = std::chrono::system_clock::now() + wait;
            }
        }
    }
};

namespace {
    constexpr std::uint64_t Fragment = Dfs::Basic::FRAGMENT_SIZE;

    // A peer that has the file, and gives it late or wrong
    class Peer final : public SocketService {
    public:
        Peer(ExtraChain::Core::ExtraChainNode& node, char name)
            : SocketService(*node.network())
            , node_(node) {
            identifier_ = std::string(64, name);
            activated_  = true;
        }

        std::string               content;
        std::chrono::milliseconds delay { 0 };
        std::atomic_uint          requests { 0 };
        std::atomic_uint          fragments { 0 };
        std::atomic_bool          refuses { false };

        std::string protocol_string() const override {
            return "test";
        }
        Network::Protocol protocol() const override {
            return Network::Protocol::WebSocket;
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::uint16_t port() const override {
            return 0;
        }
        std::uint16_t server_port() const override {
            return 0;
        }
        void flush() override {
        }

        void send_message(std::span<const std::uint8_t> data, Priority) override {
            const auto message = MessagePack::deserialize<MessageBody>(
                std::string(reinterpret_cast<const char*>(data.data()), data.size() - 64));
            if (!message.has_value() || message.value().message_type != MessageType::DfsFileRequest) {
                return;
            }
            const auto request = MessagePack::deserialize<Dfs::FileLinkFragment>(message.value().data);
            TEST_REQUIRE(request.has_value());
            requests.fetch_add(1);
            if (refuses) {
                boost::asio::post(node_.serial_executor(), [this, self = shared_from_this(), link = request.value().file_link] {
                    Responder responder;
                    responder.add_identifier(identifier_);
                    node_.dfs()->network_response_file_state({ .owner_id = link.owner_id,
                                                               .file_id  = link.file_id,
                                                               .state    = Dfs::FileState::Known },
                                                             responder);
                });
                return;
            }
            // One after another, as over one connection
            std::lock_guard lock(mutex_);
            for (const auto number : request.value().fragment_numbers) {
                busy_until_ = std::max(busy_until_, std::chrono::steady_clock::now()) + delay;
                deliveries_.emplace_back([this,
                                          at   = busy_until_,
                                          link = request.value().file_link,
                                          id   = message.value().message_id,
                                          number](std::stop_token stop) {
                    while (std::chrono::steady_clock::now() < at) {
                        if (stop.stop_requested()) {
                            return;
                        }
                        std::this_thread::sleep_for(2ms);
                    }
                    fragments.fetch_add(1);
                    const auto offset = (number - 1) * Fragment;
                    const auto bytes  = content.substr(offset, Fragment);
                    node_.dfs()
                        ->download_manager()
                        .file_fragment_achieved({ .owner_id              = link.owner_id,
                                                  .file_id               = link.file_id,
                                                  .data                  = bytes,
                                                  .offset                = offset,
                                                  .current_size          = bytes.size(),
                                                  .fragment_number       = number,
                                                  .full_amount_fragments = 1 + (content.size() - 1) / Fragment },
                                                identifier_,
                                                id);
                });
            }
        }

        void finish() {
            std::vector<std::jthread> deliveries;
            {
                std::lock_guard lock(mutex_);
                deliveries.swap(deliveries_);
            }
        }

    private:
        ExtraChain::Core::ExtraChainNode&     node_;
        std::mutex                            mutex_;
        std::chrono::steady_clock::time_point busy_until_ {};
        std::vector<std::jthread>             deliveries_;
    };

    struct Stand {
        std::filesystem::path                             original = std::filesystem::current_path();
        std::filesystem::path                             folder;
        std::unique_ptr<ExtraChain::Core::ExtraChainNode> node;
        Actor<KeyPrivate>                                 owner;
        std::vector<std::shared_ptr<Peer>>                peers;

        Stand() {
            folder =
                std::filesystem::temp_directory_path() / ("extrachain-downloads-" + Utils::generate_random_hex(8));
            std::filesystem::create_directories(folder);
            std::filesystem::current_path(folder);
            node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
            node->process();
            owner.create(ActorType::User);
            node->account_controller()->create_profile("downloads", ActorType::User, owner);
            node->dfs()->set_mode(DfsMode::Full);
        }

        ~Stand() {
            for (const auto& peer : peers) {
                node->network()->connections()->erase(peer);
                peer->finish();
            }
            node->cleanUp();
            node.reset();
            std::filesystem::current_path(original);
            std::error_code error;
            std::filesystem::remove_all(folder, error);
        }

        std::shared_ptr<Peer> peer(char name, std::string content, std::chrono::milliseconds delay = 0ms) {
            auto result     = std::make_shared<Peer>(*node, name);
            result->content = std::move(content);
            result->delay   = delay;
            node->network()->connections()->insert(result);
            peers.push_back(result);
            return result;
        }

        Dfs::DirRow row(char id, const std::string& content, Dfs::FileType type = Dfs::FileType::File) {
            Dfs::DirRow result;
            result.owner_id = result.actor_id = owner.id();
            result.file_id                    = std::string(64, id);
            result.name                       = std::string("file-") + id;
            result.size                       = content.size();
            result.last_modified              = 500;
            result.state                      = Dfs::FileState::Known;
            result.type                       = type;
            std::ofstream("content.tmp", std::ios::binary) << content;
            result.hash =
                Utils::calculate_hash_file(FsPath::create(std::filesystem::path("content.tmp")).value()).value();
            auto stored = Utils::to_dbrow(result);
            stored.erase("prev_file_id");
            TEST_REQUIRE(
                node->dfs()->get_db_instance()->insert(Dfs::Tables::DirsFile::TableNameActorsFiles, stored));
            return result;
        }

        void load(const Dfs::DirRow& row, const std::string& source = {}) {
            node->dfs()->download_manager().add_to_queue(owner.id(), row, source);
        }

        Dfs::FileState state(const Dfs::DirRow& row) const {
            return Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->get_db_instance(),
                                                                  owner.id(),
                                                                  row.file_id)
                .value()
                .state;
        }
    };

    template <typename Predicate>
    bool within(std::chrono::seconds limit, Predicate predicate) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!predicate() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        return predicate();
    }

    std::string content(std::size_t fragments, char fill) {
        return std::string(fragments * Fragment - 17, fill);
    }

    // Two seconds a fragment: the later ones of each request come long after their places in the window are free
    void slow_peer() {
        Stand      stand;
        const auto file = content(6, 'x');
        const auto peer = stand.peer('a', file, 2s);
        const auto row  = stand.row('1', file);
        stand.load(row, peer->identifier());
        TEST_REQUIRE(within(40s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
        std::cout << "slow peer sent " << peer->fragments << " fragments for 6" << std::endl;
        TEST_REQUIRE(peer->fragments <= 9);
    }

    // The first peer gives another file: the second one is asked, and the first no more
    void wrong_content() {
        Stand      stand;
        const auto file = content(3, 'x');
        const auto bad  = stand.peer('a', content(3, 'y'));
        const auto good = stand.peer('b', file);
        const auto row  = stand.row('1', file);
        stand.load(row, bad->identifier());
        stand.node->dfs()->download_manager().add_node_identifier({ stand.owner.id(), row.file_id },
                                                                  good->identifier());
        TEST_REQUIRE(within(10s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
        TEST_REQUIRE(bad->fragments <= 3);
    }

    // Nobody has the right file: it is not loaded over and over
    void only_wrong_content() {
        Stand      stand;
        const auto file = content(3, 'x');
        const auto bad  = stand.peer('a', content(3, 'y'));
        const auto row  = stand.row('1', file);
        stand.load(row, bad->identifier());
        std::this_thread::sleep_for(5s);
        std::cout << "a peer with a wrong file sent " << bad->fragments << " fragments" << std::endl;
        TEST_REQUIRE(bad->fragments <= 3);
        TEST_REQUIRE(
            LoadManagerTestAccess::waits(stand.node->dfs()->download_manager(), { stand.owner.id(), row.file_id })
                .value()
            > 10s);
    }

    // The node starts again in the middle of a file
    void restart() {
        Stand      stand;
        const auto file = content(100, 'x');
        const auto peer = stand.peer('a', file, 20ms);
        const auto row  = stand.row('1', file);
        stand.load(row, peer->identifier());
        TEST_REQUIRE(within(20s, [&] {
            return peer->fragments >= 60;
        }));
        stand.node->network()->connections()->erase(peer);
        peer->finish();
        stand.peers.clear();
        stand.node->cleanUp();
        stand.node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        stand.node->process();
        TEST_REQUIRE(stand.node->login("downloads").has_value());
        stand.node->dfs()->set_mode(DfsMode::Full);
        const auto other = stand.peer('b', file);
        stand.load(row, other->identifier());
        TEST_REQUIRE(within(20s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
        std::cout << other->fragments << " of 100 fragments came after the restart" << std::endl;
        TEST_REQUIRE(other->fragments <= 70);
        auto parts = std::filesystem::path(Dfs::Path::filePath(stand.owner.id(), row.file_id));
        parts += ".parts";
        TEST_REQUIRE(!std::filesystem::exists(parts));
    }

    // The peer that brought the row has no content, another connected one has
    void holder_elsewhere() {
        Stand      stand;
        const auto file  = content(1, 'x');
        const auto light = stand.peer('a', {});
        const auto full  = stand.peer('b', file);
        const auto row   = stand.row('1', file);
        light->refuses   = true;
        stand.load(row, light->identifier());
        TEST_REQUIRE(within(5s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
    }

    // Its holder told of the file before the row came
    void early_holder() {
        Stand      stand;
        const auto file  = content(1, 'x');
        const auto light = stand.peer('a', {});
        const auto full  = stand.peer('b', file);
        light->refuses   = true;
        Responder responder;
        responder.add_identifier(full->identifier());
        stand.node->dfs()->network_response_file_state({ .owner_id = stand.owner.id(),
                                                         .file_id  = std::string(64, '1'),
                                                         .state    = Dfs::FileState::Ready },
                                                       responder);
        const auto row = stand.row('1', file);
        stand.load(row, light->identifier());
        TEST_REQUIRE(within(5s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
        TEST_REQUIRE_EQ(light->requests.load(), 0U);
    }

    void refused_write() {
        Stand      stand;
        const auto file = content(3, 'x');
        const auto peer = stand.peer('a', file);
        const auto row  = stand.row('1', file);
        // A file stands where the folder of the owner has to be
        std::ofstream(std::filesystem::path(Dfs::Path::filePath(stand.owner.id(), row.file_id)).parent_path())
            << "x";
        stand.load(row, peer->identifier());
        std::this_thread::sleep_for(4s);
        std::cout << "a disk that takes nothing was given " << peer->fragments << " fragments" << std::endl;
        TEST_REQUIRE(peer->fragments <= 6);
        TEST_REQUIRE(stand.state(row) == Dfs::FileState::Known);
    }

    // A byte of a stored copy changed on the disk
    void damaged_copy() {
        TEST_REQUIRE(::setenv("EXC_DFS_RECONCILE_S", "1", 1) == 0);
        Stand      stand;
        const auto file = content(2, 'x');
        const auto peer = stand.peer('a', file);
        const auto row  = stand.row('1', file);
        stand.load(row, peer->identifier());
        TEST_REQUIRE(within(10s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
        // The rounds begin with the first sync
        stand.node->dfs()->sync(peer->identifier());
        const auto path = std::filesystem::path(Dfs::Path::filePath(stand.owner.id(), row.file_id));
        {
            std::fstream damage(path, std::ios::in | std::ios::out | std::ios::binary);
            damage.seekp(1000);
            damage << 'y';
        }
        TEST_REQUIRE(within(30s, [&] {
            return stand.state(row) == Dfs::FileState::Ready
                   && Utils::calculate_hash_file(FsPath::create(path).value()).value_or("") == row.hash;
        }));
        TEST_REQUIRE_EQ(peer->fragments.load(), 4U);
    }

    // The payload of a file that a light node took once is gone from the disk
    void lost_copy() {
        Stand stand;
        // Another account: its files are not ours to keep
        stand.owner.create(ActorType::User);
        const auto file = content(2, 'l');
        const auto peer = stand.peer('a', file);
        const auto row  = stand.row('1', file);
        stand.load(row, peer->identifier());
        TEST_REQUIRE(within(10s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
        stand.node->dfs()->set_mode(DfsMode::Light);
        const auto path = std::filesystem::path(Dfs::Path::filePath(stand.owner.id(), row.file_id));
        TEST_REQUIRE(std::filesystem::remove(path));
        stand.node->dfs()->sync(peer->identifier());
        TEST_REQUIRE_MESSAGE(within(10s,
                                    [&] {
                                        return stand.state(row) == Dfs::FileState::Known;
                                    }),
                             "a file that is not here and is not pulled must not look held");
        TEST_REQUIRE(!std::filesystem::exists(path));
        // Someone opens it
        stand.node->dfs()->request_file(stand.owner.id(), row.file_id);
        TEST_REQUIRE(within(10s, [&] {
            return stand.state(row) == Dfs::FileState::Ready && std::filesystem::exists(path);
        }));
    }

    // A light node lost the queue with a file that the app keeps by its link
    void wanted_link() {
        Stand stand;
        stand.owner.create(ActorType::User);
        const auto file = content(2, 'w');
        const auto peer = stand.peer('a', file);
        const auto row  = stand.row('1', file);
        stand.node->dfs()->set_mode(DfsMode::Light);
        stand.node->dfs()->add_priority_file_link({ stand.owner.id(), row.file_id });
        stand.node->dfs()->sync(peer->identifier());
        TEST_REQUIRE(within(10s, [&] {
            return stand.state(row) == Dfs::FileState::Ready;
        }));
    }

    void absent_vectors() {
        Stand      stand;
        auto&      manager = stand.node->dfs()->download_manager();
        const auto vector  = stand.row('2', "rows", Dfs::FileType::Vector);
        stand.load(vector);
        // The manager may have asked in vain already and put the vector off by itself
        TEST_REQUIRE(within(10s, [&] {
            LoadManagerTestAccess::cool_down(manager, { stand.owner.id(), vector.file_id }, 0s);
            return LoadManagerTestAccess::vectors_hold_files(manager);
        }));
        LoadManagerTestAccess::cool_down(manager, { stand.owner.id(), vector.file_id });
        TEST_REQUIRE(!LoadManagerTestAccess::vectors_hold_files(manager));
    }
} // namespace

int main(int argc, char* argv[]) {
    const std::map<std::string, std::function<void()>, std::less<>> all {
        { "slow-peer", slow_peer },
        { "wrong-content", wrong_content },
        { "only-wrong-content", only_wrong_content },
        { "refused-write", refused_write },
        { "restart", restart },
        { "holder-elsewhere", holder_elsewhere },
        { "early-holder", early_holder },
        { "absent-vectors", absent_vectors },
        { "damaged-copy", damaged_copy },
        { "lost-copy", lost_copy },
        { "wanted-link", wanted_link },
    };
    TEST_REQUIRE_EQ(argc, 2);
    TEST_REQUIRE(all.contains(std::string_view(argv[1])));
    all.find(std::string_view(argv[1]))->second();
    std::cout << argv[1] << " PASSED" << std::endl;
    return 0;
}
