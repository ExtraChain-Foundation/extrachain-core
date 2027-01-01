#include "chain/actor_index.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/db_connector.h"
#include "utils/exc_utils.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <thread>

#include <boost/asio/post.hpp>

namespace {
    using namespace std::chrono_literals;

    class Asker final : public SocketService {
    public:
        explicit Asker(ExtraChain::Core::ExtraChainNode &node)
            : SocketService(*node.network())
            , node_(node) {
            identifier_ = std::string(64, 'a');
            activated_  = true;
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "test";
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
        void send_message(std::span<const std::uint8_t> bytes, Priority) override {
            if (bytes.size() <= crypto_sign_BYTES)
                return;
            const auto body = MessagePack::deserialize<MessageBody>(
                std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size() - crypto_sign_BYTES));
            if (!body.has_value() || body.value().message_type != MessageType::DfsFileState
                || body.value().status != MessageStatus::Response)
                return;
            const auto state = MessagePack::deserialize<Dfs::Packets::FileState>(body.value().data);
            TEST_REQUIRE(state.has_value());
            on_message_thread_ += node_.on_serial_executor() ? 1 : 0;
            std::lock_guard lock(mutex_);
            answers_[state.value().file_id] = state.value().state;
            ++count_;
        }
        std::size_t count() {
            std::lock_guard lock(mutex_);
            return count_;
        }
        Dfs::FileState answer(const std::string &file_id) {
            std::lock_guard lock(mutex_);
            return answers_.at(file_id);
        }
        std::atomic_int on_message_thread_ = 0;

    private:
        ExtraChain::Core::ExtraChainNode     &node_;
        std::mutex                            mutex_;
        std::map<std::string, Dfs::FileState> answers_;
        std::size_t                           count_ = 0;
    };

    // The type of a bound value comes from the schema that SQLite keeps, not from a PRAGMA for each row
    void check_column_types() {
        DbConnector database("columns.sqlite");
        TEST_REQUIRE(database.open());
        TEST_REQUIRE(database.query("CREATE TABLE Items (id INTEGER PRIMARY KEY, name TEXT NOT NULL, data BLOB)"));
        TEST_REQUIRE_EQ(database.column_type("Items", "id").value(), std::string("INTEGER"));
        TEST_REQUIRE_EQ(database.column_type("Items", "name").value(), std::string("TEXT"));
        TEST_REQUIRE(!database.column_type("Items", "size").has_value());
        TEST_REQUIRE(!database.column_type("Nothing", "id").has_value());
        TEST_REQUIRE(!database.insert("Items", { { "id", "1" }, { "size", "2" } }));
        // A column that another connection adds later
        DbConnector other("columns.sqlite");
        TEST_REQUIRE(other.open());
        TEST_REQUIRE(other.query("ALTER TABLE Items ADD COLUMN size INTEGER"));
        TEST_REQUIRE_EQ(database.column_type("Items", "size").value(), std::string("INTEGER"));
        TEST_REQUIRE(database.insert("Items", { { "id", "1" }, { "name", "a" }, { "size", "2" } }));
        TEST_REQUIRE(!database.insert("Items", { { "id", "2" }, { "name", "a" }, { "size", "many" } }));
        TEST_REQUIRE_EQ(database.select("SELECT size FROM Items WHERE id = @id", "Items", { { "id", "1" } })
                            .at(0)
                            .at("size"),
                        std::string("2"));
    }
} // namespace

// A new client with all files asked each validator about its two thousand files at once. The answers were made on
// the thread of the consensus, the first one about a file reads the whole of it: all validators stood for a second
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("exc-states-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    check_column_types();
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    node->account_controller()->create_profile("states", ActorType::User, owner);
    node->dfs()->set_mode(DfsMode::Full);
    {
        std::ofstream file("content.bin", std::ios::binary);
        const auto    block = Utils::generate_random_hex(1024 * 1024);
        for (int index = 0; index < 24; ++index)
            file << index << block;
    }
    const auto stored = node->dfs()->store_file(owner.id(),
                                                owner.id(),
                                                (directory / "content.bin").string(),
                                                "",
                                                "content.bin",
                                                Dfs::DataSecurity::Public);
    TEST_REQUIRE(stored.has_value());
    auto asker = std::make_shared<Asker>(*node);
    node->network()->connections()->insert(asker);
    Responder responder(node->network());
    responder.add_identifier(asker->identifier());

    constexpr std::size_t    Unknown = 2000;
    std::vector<std::string> unknown;
    for (std::size_t index = 0; index < Unknown; ++index)
        unknown.push_back(Utils::generate_random_hex(64));
    std::promise<std::chrono::microseconds> taken;
    boost::asio::post(node->serial_executor(), [&] {
        const auto start = std::chrono::steady_clock::now();
        node->dfs()->network_request_file_state(owner.id(), stored->file_id, responder);
        for (const auto &file_id : unknown)
            node->dfs()->network_request_file_state(owner.id(), file_id, responder);
        taken.set_value(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start));
    });
    const auto held  = taken.get_future().get();
    const auto start = std::chrono::steady_clock::now();
    while (asker->count() < Unknown + 1 && std::chrono::steady_clock::now() - start < 60s)
        std::this_thread::sleep_for(5ms);
    std::printf("the message thread was held for %lld us, the answers took %lld ms\n",
                static_cast<long long>(held.count()),
                static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                        .count()));
    TEST_REQUIRE_EQ(asker->count(), Unknown + 1);
    TEST_REQUIRE_EQ(asker->on_message_thread_.load(), 0);
    TEST_REQUIRE(asker->answer(stored->file_id) == Dfs::FileState::Ready);
    TEST_REQUIRE(asker->answer(unknown.front()) == Dfs::FileState::Unknown);
    // The queue starts again after it was empty
    node->dfs()->network_request_file_state(owner.id(), stored->file_id, responder);
    const auto again = std::chrono::steady_clock::now();
    while (asker->count() < Unknown + 2 && std::chrono::steady_clock::now() - again < 10s)
        std::this_thread::sleep_for(5ms);
    TEST_REQUIRE_EQ(asker->count(), Unknown + 2);
    // A long read holds the catalog: the messages of peers about files wait for it, the message thread does not
    std::atomic_bool reading       = false;
    std::atomic_bool read          = false;
    std::atomic_int  taken_of_peer = 0;
    std::thread      reader([&] {
        reading = true;
        TEST_REQUIRE(
            !node->dfs()
                 ->get_db_instance()
                 ->select("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000000) "
                               "SELECT count(*) FROM n")
                 .empty());
        read = true;
    });
    while (!reading)
        std::this_thread::yield();
    std::this_thread::sleep_for(20ms);
    std::promise<std::pair<std::chrono::milliseconds, bool>> passed;
    boost::asio::post(node->serial_executor(), [&] {
        const auto began = std::chrono::steady_clock::now();
        for (int index = 0; index < 100; ++index)
            node->dfs()->post_from_peer(responder, [&] {
                node->dfs()->network_response_file_state({ .owner_id = owner.id(),
                                                           .file_id  = stored->file_id,
                                                           .state    = Dfs::FileState::Ready },
                                                         responder);
                ++taken_of_peer;
            });
        passed.set_value(
            { std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began),
              read.load() });
    });
    const auto [held_by_peers, after_read] = passed.get_future().get();
    TEST_REQUIRE(!after_read && held_by_peers < 50ms);
    reader.join();
    const auto waited = std::chrono::steady_clock::now();
    while (taken_of_peer < 100 && std::chrono::steady_clock::now() - waited < 10s)
        std::this_thread::sleep_for(5ms);
    TEST_REQUIRE_EQ(taken_of_peer.load(), 100);
    node->cleanUp();
    asker.reset();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
}
