#include "chain/actor_index.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <filesystem>
#include <mutex>
#include <set>
#include <thread>

namespace {
    using namespace std::chrono_literals;

    class Listener final : public SocketService {
    public:
        explicit Listener(PeerContext &context)
            : SocketService(context) {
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
            if (body.has_value() && body.value().message_type == MessageType::Actor
                && body.value().status == MessageStatus::Request) {
                const auto      id = MessagePack::deserialize<std::string>(body.value().data);
                std::lock_guard lock(mutex_);
                asked_.insert(id.value_or(body.value().data));
            }
        }
        std::set<std::string> asked() {
            std::lock_guard lock(mutex_);
            return asked_;
        }

    private:
        std::mutex            mutex_;
        std::set<std::string> asked_;
    };
} // namespace

// A new phone knows none of the authors of a shared vector yet. It asked for one of them per try, gave up after
// the third, and the vector waited a minute: names and subscriptions came to a new user that late
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("exc-authors-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    node->account_controller()->create_profile("vector-authors", ActorType::User, owner);
    node->dfs()->set_mode(DfsMode::Full);
    auto created = Dfs::CollectionTemplate::create("authors");
    TEST_REQUIRE(created.has_value());
    auto       schema = created.value().use_id().add_fields({ Dfs::Field::String("payload").not_null() });
    const auto stored = node->dfs()->store_template(owner.id(), schema);
    const auto vector = node->dfs()->store_vector(owner.id(), owner.id(), "authors", owner.id(), stored->file_id);
    TEST_REQUIRE(stored.has_value() && vector.has_value());
    auto dfs_vector = node->dfs()->make_vector(owner.id(), vector->file_id).value().second;
    auto package    = dfs_vector.generate_content_package_empty().value();

    std::vector<Actor<KeyPrivate>> authors(5);
    std::set<std::string>          ids;
    for (std::size_t index = 0; index < authors.size(); ++index) {
        authors[index].create(ActorType::User);
        ids.insert(authors[index].id().to_string());
        // Two rows of each: an author is asked for once
        for (int copy = 0; copy < 2; ++copy) {
            DbRow      row { { "id", std::to_string(index) + "-" + std::to_string(copy) },
                             { "payload", "text" },
                             { "timestamp", std::to_string(Utils::current_date_ms()) },
                             { "status", "1" },
                             { "actor", authors[index].id().to_string() } };
            const auto sign = authors[index].key().sign(dfs_vector.calculate_hash(row).first);
            TEST_REQUIRE(sign.has_value());
            row["sign"] = ByteArray(sign.value()).toString();
            package.content.push_back(std::move(row));
        }
    }
    auto listener = std::make_shared<Listener>(*node->network());
    node->network()->connections()->insert(listener);
    TEST_REQUIRE(!node->actor_index()->is_prepare());
    TEST_REQUIRE(!dfs_vector.handle_package(package));
    TEST_REQUIRE(dfs_vector.waits_for_authors());
    const auto until = std::chrono::steady_clock::now() + 3s;
    while (listener->asked().size() < ids.size() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(10ms);
    TEST_REQUIRE(listener->asked() == ids);
    for (const auto &author : authors)
        TEST_REQUIRE(node->actor_index()->save_actor(author.to_public()).has_value());
    TEST_REQUIRE(dfs_vector.handle_package(package));
    TEST_REQUIRE(!dfs_vector.waits_for_authors());
    TEST_REQUIRE_EQ(node->dfs()->read_vector_rows(owner.id(), vector->file_id)->size(), std::size_t(10));
    // A forged row of a known author is refused as before
    package.content.front()["payload"] = "forged";
    TEST_REQUIRE(!dfs_vector.handle_package(package));
    TEST_REQUIRE(!dfs_vector.waits_for_authors());
    node->cleanUp();
    listener.reset();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
}
