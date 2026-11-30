// The secret chat service runs on its own strand of the node runtime: a signed-in profile starts
// its device, and an invitation leaves as an anonymous broadcast under the flood tag.

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "chain/actor.h"
#include "chain/actor_index.h"
#include "chat/secret_chat_service.h"
#include "chat/secret_flood.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/message_body.h"
#include "network/network_service.h"
#include "network/wire_format.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

namespace {
    class Peer final : public SocketService {
    public:
        explicit Peer(PeerContext &context)
            : SocketService(context) {
            identifier_ = std::string(64, 'f');
            activated_  = true;
            peer_meta_  = PeerMeta { };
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
            std::lock_guard lock(mutex_);
            sent_.emplace_back(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        }
        std::vector<std::string> take() {
            std::lock_guard lock(mutex_);
            return std::exchange(sent_, { });
        }

    private:
        std::mutex               mutex_;
        std::vector<std::string> sent_;
    };

    // Runs work on the service's strand and waits for its result
    template <typename Work>
    auto on_service(SecretChatService &service, Work work) {
        using Result = decltype(work());
        auto promise = std::make_shared<std::promise<Result>>();
        auto future  = promise->get_future();
        service.post([promise, work = std::move(work)]() mutable { promise->set_value(work()); });
        TEST_REQUIRE(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        return future.get();
    }
} // namespace

int main() {
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-secret-service-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    const auto original = std::filesystem::current_path();
    std::filesystem::current_path(home);
    {
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->process();
        node->account_controller()->create_profile(Utils::calculate_hash("secret-service"), ActorType::User);
        TEST_REQUIRE(node->account_controller()->chat_actor().has_value());
        const auto profile_ids = std::vector<ActorId> { node->account_controller()->system_actor().id(),
                                                        node->account_controller()->current_profile().main_id(),
                                                        node->account_controller()->chat_actor()->get().id() };

        auto peer = std::make_shared<Peer>(*node->network());
        node->network()->connections()->insert(peer);
        // The other side's chat_main is known here, so an invitation can be sealed for it
        Actor<KeyPrivate> other;
        other.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->save_actor(other.to_public()).has_value());

        auto *service = node->secret_chats();
        TEST_REQUIRE(service != nullptr);
        TEST_REQUIRE(!service->on_strand());
        TEST_REQUIRE(on_service(*service, [service] { return service->on_strand(); }));
        SecretChat::Key32 key {};
        randombytes_buf(key.data(), key.size());
        TEST_REQUIRE(on_service(*service, [service, key] { return service->start_client(key); }));
        const auto identity = on_service(*service, [service] { return service->identity_key(); });
        TEST_REQUIRE_EQ(identity.size(), std::size_t(64));

        peer->take();
        const auto mid = on_service(*service, [service, &other] {
            return service->send_to_peer(other.id().to_string(), "hello", 0, std::string());
        });
        TEST_REQUIRE(mid.has_value());
        const auto waiting =
            on_service(*service, [service, &other] { return service->waiting_for_peer(other.id().to_string()); });
        TEST_REQUIRE_EQ(waiting.size(), std::size_t(1));

        // The invitation leaves as an anonymous broadcast under the flood tag
        std::vector<CustomMessage> flood;
        const auto                 deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (flood.empty() && std::chrono::steady_clock::now() < deadline) {
            for (const auto &blob : peer->take()) {
                const auto body = MessagePack::deserialize<MessageBody>(
                    std::string_view(blob.data(), blob.size() - crypto_sign_BYTES));
                if (!body.has_value() || body.value().message_type != MessageType::Custom)
                    continue;
                for (const auto &id : profile_ids) {
                    TEST_REQUIRE(body.value().init_sender_id != id && body.value().sender_id != id);
                }
                TEST_REQUIRE(body.value().init_sender_identifier != node->node_identifier());
                WireFormat::Scope scope(WireFormat::wire());
                auto              custom = MessagePack::deserialize<CustomMessage>(body.value().data);
                TEST_REQUIRE(custom.has_value());
                flood.push_back(custom.value());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        TEST_REQUIRE(!flood.empty());
        TEST_REQUIRE_EQ(flood.front().app, std::string(SecretChat::CustomAppSecretFlood));
        TEST_REQUIRE_EQ(flood.front().sender_key.size(), std::size_t(crypto_sign_PUBLICKEYBYTES));
        TEST_REQUIRE(flood.front().data.size() <= MaxTaggedCustomBytes);

        // The node goes away with work still queued on the service's strand
        for (int index = 0; index < 50; ++index) {
            service->post([service] { static_cast<void>(service->client_running()); });
        }
        node->network()->connections()->erase(peer);
        peer.reset();
        node->cleanUp();
        TEST_REQUIRE(node->secret_chats() == nullptr);
        node.reset();
    }
    std::error_code ignored;
    std::filesystem::current_path(original, ignored);
    std::filesystem::remove_all(home, ignored);
    std::printf("secret chat service on the node runtime: PASS\n");
    return 0;
}
