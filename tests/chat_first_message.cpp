// A dialogue's invite stays pending until the peer's signed Join is in the chat: a retry sends the
// stored invite file again instead of a new one, and a chat is written to only once it is Ready.

#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>

#include "chain/actor_index.h"
#include "chat/chat_manager.h"
#include "core/byte_array.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "managers/account_controller.h"
#include "test_support.h"

namespace {
    // on_connection_changed takes one reconnect per half second
    void reconnect(ChatManager &manager) {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        manager.on_connection_changed(true);
    }

    std::size_t invite_files(ExtraChain::Core::ExtraChainNode &node, const ActorId &peer) {
        auto rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(node.dfs()->get_db_instance(), peer);
        if (!rows.has_value()) {
            return 0;
        }
        std::size_t count = 0;
        for (const auto &row : rows.value()) {
            if (row.folder == CHAT_DAPP_INVITE_FOLDER && row.state != Dfs::FileState::Removed) {
                ++count;
            }
        }
        return count;
    }
} // namespace

int main() {
    const auto original = std::filesystem::current_path();
    const auto home     = std::filesystem::temp_directory_path()
                          / ("extrachain-chat-first-message-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);
    {
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        TEST_REQUIRE(node->create_new_network("first", "message"));
        TEST_REQUIRE(node->create_chat_templates());
        auto &manager = *node->chat_manager();
        TEST_REQUIRE(manager.activate().has_value());

        // The peer's chat_main is known here; its private key stays with the test
        Actor<KeyPrivate> peer_main;
        peer_main.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->save_actor(peer_main.to_public()).has_value());

        auto dialogue = manager.create_dialogue(peer_main.id());
        TEST_REQUIRE(dialogue.has_value());
        // Storing the invite is not delivery: it stays pending, and the file it went out in is kept
        TEST_REQUIRE(dialogue->invite_pending);
        TEST_REQUIRE(dialogue->invite_file_id.has_value());
        TEST_REQUIRE_EQ(invite_files(*node, peer_main.id()), std::size_t(1));
        // The sender's own chat is usable at once
        TEST_REQUIRE(manager.chat_sync_state(dialogue->owner_id, dialogue->file_id) == Chat::SyncState::Ready);
        const auto sent = manager.send_text_message(dialogue->owner_id, dialogue->file_id, { .text = "hello" });
        TEST_REQUIRE(sent.has_value() && sent->stored);
        TEST_REQUIRE_EQ(sent->message_id.size(), std::size_t(32));

        // No such chat: not Ready, nothing is written
        TEST_REQUIRE(manager.chat_sync_state(dialogue->owner_id, "missing") == Chat::SyncState::Error);
        const auto refused = manager.send_text_message(dialogue->owner_id, "missing", { .text = "lost" });
        TEST_REQUIRE(!refused.has_value() && refused.error() == ChatError::StorageUnavailable);

        // Back online: the pending invite goes out again as the same stored file
        reconnect(manager);
        auto again = manager.get_chat(dialogue->owner_id, dialogue->file_id);
        TEST_REQUIRE(again.has_value() && again->invite_pending);
        TEST_REQUIRE(again->invite_file_id == dialogue->invite_file_id);
        TEST_REQUIRE_EQ(invite_files(*node, peer_main.id()), std::size_t(1));

        // The peer writes its signed Join: the invite is no longer pending
        auto peer_per_chat = node->account_controller()->create_actor(ActorId(), "first-message-peer", ActorType::User);
        TEST_REQUIRE(!peer_per_chat.empty());
        const auto bind = peer_main.key().sign(ByteArray(peer_per_chat.key().public_key()).toBytes());
        TEST_REQUIRE(bind.has_value());
        const Chat::MessageJoinData join { .per_chat = peer_per_chat.to_public(), .bind_signature = bind.value() };
        const Chat::Message         join_message {
                    .id      = "peer-join",
                    .actor   = peer_per_chat.id(),
                    .message = Chat::MessageData { .type = Chat::MessageType::Join, .data = Json::serialize(join) },
        };
        TEST_REQUIRE(node->dfs()->add_vector_row(dialogue->owner_id,
                                                 dialogue->file_id,
                                                 join_message,
                                                 peer_per_chat.id(),
                                                 Dfs::DataSecurityKey { .key = dialogue->chat_key.value() },
                                                 true));
        reconnect(manager);
        auto joined = manager.get_chat(dialogue->owner_id, dialogue->file_id);
        TEST_REQUIRE(joined.has_value() && !joined->invite_pending);
        TEST_REQUIRE(!joined->invite_file_id.has_value());
        TEST_REQUIRE(joined->peer_per_chat.has_value() && joined->peer_per_chat->id() == peer_per_chat.id());

        // A Join signed by anyone but the peer's chat_main is not taken
        Actor<KeyPrivate> stranger;
        stranger.create(ActorType::User);
        auto other = manager.create_dialogue(stranger.id());
        TEST_REQUIRE(other.has_value() && other->invite_pending);
        TEST_REQUIRE(node->actor_index()->save_actor(stranger.to_public()).has_value());
        const auto forged_bind = peer_main.key().sign(ByteArray(peer_per_chat.key().public_key()).toBytes());
        const Chat::MessageJoinData forged { .per_chat = peer_per_chat.to_public(), .bind_signature = forged_bind.value() };
        const Chat::Message         forged_message {
                    .id      = "forged-join",
                    .actor   = peer_per_chat.id(),
                    .message = Chat::MessageData { .type = Chat::MessageType::Join, .data = Json::serialize(forged) },
        };
        TEST_REQUIRE(node->dfs()->add_vector_row(other->owner_id,
                                                 other->file_id,
                                                 forged_message,
                                                 peer_per_chat.id(),
                                                 Dfs::DataSecurityKey { .key = other->chat_key.value() },
                                                 true));
        reconnect(manager);
        auto still = manager.get_chat(other->owner_id, other->file_id);
        TEST_REQUIRE(still.has_value() && still->invite_pending);

        node->cleanUp();
        node.reset();
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
    std::printf("chat first message: PASS\n");
    return 0;
}
