// Tagged Custom messages reach only the application that claimed the tag, and an anonymous
// broadcast is verified by the key it carries without naming the device or profile behind it.

#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "chain/actor.h"
#include "chain/actor_index.h"
#include "core/byte_array.h"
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
        Peer(PeerContext &context, std::string identifier)
            : SocketService(context) {
            identifier_ = std::move(identifier);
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

    MessageBody body_of(const std::string &blob) {
        auto body = MessagePack::deserialize<MessageBody>(
            std::string_view(blob.data(), blob.size() - crypto_sign_BYTES));
        TEST_REQUIRE(body.has_value());
        return body.value();
    }

    CustomMessage custom_of(const MessageBody &body) {
        WireFormat::Scope scope(WireFormat::wire());
        auto              custom = MessagePack::deserialize<CustomMessage>(body.data);
        TEST_REQUIRE(custom.has_value());
        return custom.value();
    }

    // The older form of the struct, as nodes without tags read it.
    struct UntaggedCustomMessage {
        ActorId     owner;
        std::string data;
        MSGPACK_DEFINE(owner, data)
    };

    struct Home {
        std::filesystem::path original  = std::filesystem::current_path();
        std::filesystem::path directory = std::filesystem::temp_directory_path()
                                          / ("extrachain-custom-app-" + Utils::generate_random_hex(8));
        Home() {
            std::filesystem::create_directories(directory / "a");
            std::filesystem::create_directories(directory / "b");
        }
        ~Home() {
            std::error_code ignored;
            std::filesystem::current_path(original, ignored);
            std::filesystem::remove_all(directory, ignored);
        }
    };
} // namespace

int main() {
    Home home;
    // Older nodes keep reading the two fields they know, and an untagged message has no tag.
    {
        WireFormat::Scope   scope(WireFormat::wire());
        const CustomMessage tagged { .owner = ActorId(), .data = "x", .app = "a/1", .sender_key = "k" };
        const auto          older = MessagePack::deserialize<UntaggedCustomMessage>(MessagePack::serialize(tagged));
        TEST_REQUIRE(older.has_value() && older.value().data == "x");
        const auto newer =
            MessagePack::deserialize<CustomMessage>(MessagePack::serialize(UntaggedCustomMessage { ActorId(), "y" }));
        TEST_REQUIRE(newer.has_value() && newer.value().data == "y" && newer.value().app.empty()
                     && newer.value().sender_key.empty());
    }

    // Node A sends anonymous broadcasts; its connected peer captures them.
    std::vector<std::string> anonymous;
    std::string              a_node_identifier;
    ActorId                  a_system_id;
    ActorId                  a_profile_id;
    {
        std::filesystem::current_path(home.directory / "a");
        Actor<KeyPrivate> owner;
        owner.create(ActorType::User);
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        node->account_controller()->create_profile("custom-app-a", ActorType::User, owner);
        a_node_identifier = node->node_identifier();
        a_system_id       = node->account_controller()->system_actor().id();
        a_profile_id      = owner.id();
        auto peer         = std::make_shared<Peer>(*node->network(), std::string(64, 'c'));
        node->network()->connections()->insert(peer);

        CustomMessage too_large { .owner = ActorId(), .data = std::string(MaxTaggedCustomBytes + 1, 'x'), .app = "t/1" };
        TEST_REQUIRE(node->network()->send_anonymous_broadcast(too_large).empty());
        TEST_REQUIRE(node->network()->send_anonymous_broadcast(CustomMessage { .data = "untagged" }).empty());
        for (int index = 0; index < 4; ++index) {
            const auto id = node->network()->send_anonymous_broadcast(
                CustomMessage { .owner = ActorId(), .data = "secret-" + std::to_string(index), .app = "t/1" });
            TEST_REQUIRE(!id.empty());
        }
        anonymous = peer->take();
        TEST_REQUIRE_EQ(anonymous.size(), std::size_t(4));
        node->network()->connections()->erase(peer);
        peer.reset();
        node->cleanUp();
        node.reset();
    }

    // Nothing in the envelope names node A, and every message has its own sender.
    std::set<std::string> senders;
    for (const auto &blob : anonymous) {
        const auto body   = body_of(blob);
        const auto custom = custom_of(body);
        TEST_REQUIRE(body.init_sender_id != a_system_id && body.init_sender_id != a_profile_id);
        TEST_REQUIRE(body.sender_id != a_system_id && body.sender_id != a_profile_id);
        TEST_REQUIRE(body.init_sender_identifier != a_node_identifier);
        TEST_REQUIRE(!body.nodes_identifiers_to_ignore.contains(a_node_identifier));
        TEST_REQUIRE(!body.nodes_identifiers_to_ignore_later.contains(a_node_identifier));
        TEST_REQUIRE_EQ(custom.sender_key.size(), std::size_t(crypto_sign_PUBLICKEYBYTES));
        senders.insert(body.init_sender_id.to_string());
    }
    TEST_REQUIRE_EQ(senders.size(), anonymous.size());

    // Node B receives them from one peer and relays to another.
    std::filesystem::current_path(home.directory / "b");
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->account_controller()->create_profile("custom-app-b", ActorType::User, owner);
    auto from = std::make_shared<Peer>(*node->network(), std::string(64, 'd'));
    auto next = std::make_shared<Peer>(*node->network(), std::string(64, 'e'));
    node->network()->connections()->insert(from);
    node->network()->connections()->insert(next);

    std::vector<std::string> delivered;
    auto                     connection = node->network()->custom_message_event().subscribe(
        [&delivered](const NetworkPackageStorage &, const CustomMessage &custom) {
            delivered.push_back(custom.data);
        });
    const auto receive = [&](const std::string &blob) {
        node->network()->message_received(blob, "127.0.0.1", from->identifier());
    };
    const auto relayed = [&] {
        std::size_t count = 0;
        for (const auto &blob : next->take()) {
            if (body_of(blob).message_type == MessageType::Custom)
                ++count;
        }
        return count;
    };

    // A tag nobody claimed here is passed on and never delivered.
    receive(anonymous[0]);
    TEST_REQUIRE(delivered.empty());
    TEST_REQUIRE_EQ(relayed(), std::size_t(1));

    // A claimed tag is delivered; relayed only when the claim says so.
    node->network()->register_custom_app("t/1", false);
    receive(anonymous[1]);
    TEST_REQUIRE_EQ(delivered.size(), std::size_t(1));
    TEST_REQUIRE_EQ(delivered.back(), std::string("secret-1"));
    TEST_REQUIRE_EQ(relayed(), std::size_t(0));
    node->network()->register_custom_app("t/1", true);
    receive(anonymous[2]);
    TEST_REQUIRE_EQ(delivered.size(), std::size_t(2));
    TEST_REQUIRE_EQ(relayed(), std::size_t(1));

    // The same message again is a duplicate.
    receive(anonymous[2]);
    TEST_REQUIRE_EQ(delivered.size(), std::size_t(2));

    // A changed payload breaks the signature of the carried key.
    {
        auto body   = body_of(anonymous[3]);
        auto custom = custom_of(body);
        custom.data = "forged";
        {
            WireFormat::Scope scope(WireFormat::wire());
            body.data = MessagePack::serialize(custom);
        }
        receive(body.serialize() + anonymous[3].substr(anonymous[3].size() - crypto_sign_BYTES));
        TEST_REQUIRE_EQ(delivered.size(), std::size_t(2));
    }

    // A carried key that the sender id does not come from is refused, signature or not.
    const auto sign_with = [](const KeyPrivate &key, MessageBody body) {
        const auto signature = key.sign(ByteArray(body.calculate_hash()).toBytes());
        TEST_REQUIRE(signature.has_value());
        return body.serialize() + ByteArray(signature.value()).toString();
    };
    const auto custom_body = [](const CustomMessage &custom, const ActorId &sender) {
        WireFormat::Scope scope(WireFormat::wire());
        return make_init_message(MessagePack::serialize(custom),
                                 SendMode::Broadcast,
                                 MessageType::Custom,
                                 MessageStatus::NoStatus,
                                 sender,
                                 std::string(),
                                 Utils::generate_random_hex(32));
    };
    {
        Actor<KeyPrivate> stranger;
        stranger.create(ActorType::User);
        Actor<KeyPrivate> other;
        other.create(ActorType::User);
        // Signed by the key it carries, but naming someone else as the sender: an impersonation
        const auto key = ByteArray(other.key().public_key()).toString();
        receive(sign_with(other.key(),
                          custom_body(CustomMessage { .data = "mismatch", .app = "t/1", .sender_key = key },
                                      stranger.id())));
        // Its own key with its own id passes, as any throwaway sender does.
        const auto own = ByteArray(stranger.key().public_key()).toString();
        receive(sign_with(stranger.key(),
                          custom_body(CustomMessage { .data = "own-key", .app = "t/1", .sender_key = own },
                                      stranger.id())));
        TEST_REQUIRE_EQ(delivered.size(), std::size_t(3));
        TEST_REQUIRE_EQ(delivered.back(), std::string("own-key"));
        // A carried key never lifts the size limit, nor works without a tag.
        receive(sign_with(stranger.key(),
                          custom_body(CustomMessage { .data = std::string(MaxTaggedCustomBytes + 1, 'x'),
                                                      .app        = "t/1",
                                                      .sender_key = own },
                                      stranger.id())));
        receive(sign_with(stranger.key(),
                          custom_body(CustomMessage { .data = "untagged", .sender_key = own }, stranger.id())));
        TEST_REQUIRE_EQ(delivered.size(), std::size_t(3));
    }

    // A known actor's tagged message over the limit is dropped, not delivered or relayed.
    {
        Actor<KeyPrivate> known;
        known.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->save_actor(known.to_public()).has_value());
        relayed();
        receive(sign_with(known.key(),
                          custom_body(CustomMessage { .data = std::string(MaxTaggedCustomBytes + 1, 'x'), .app = "t/1" },
                                      known.id())));
        TEST_REQUIRE_EQ(delivered.size(), std::size_t(3));
        TEST_REQUIRE_EQ(relayed(), std::size_t(0));
        receive(sign_with(known.key(), custom_body(CustomMessage { .data = "known", .app = "t/1" }, known.id())));
        TEST_REQUIRE_EQ(delivered.size(), std::size_t(4));
    }

    connection.disconnect();
    node->network()->connections()->erase(from);
    node->network()->connections()->erase(next);
    from.reset();
    next.reset();
    node->cleanUp();
    node.reset();
    std::printf("custom app tags and anonymous broadcast: PASS\n");
    return 0;
}
