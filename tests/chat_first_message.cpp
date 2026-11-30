// A dialogue's invite stays pending until the peer's signed Join is in the chat: a retry sends the
// stored invite file again instead of a new one, and a chat is written to only once it is Ready.

#include <chrono>
#include <filesystem>
#include <fstream>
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
        // The invite file is one crypto_box over the JSON, opened the way a core from before the stream file
        // cipher opens it: a peer that has not updated still gets the invite
        {
            const auto invite_path = Dfs::Path::file_path(peer_main.id(), dialogue->invite_file_id.value());
            TEST_REQUIRE(invite_path.has_value());
            const auto sealed = Utils::read_file_content(invite_path.value());
            TEST_REQUIRE(sealed.has_value());
            const auto sender =
                node->account_controller()->current_profile().get_actor(dialogue->my_per_chat_id.value());
            TEST_REQUIRE(sender.has_value());
            const auto opened = peer_main.key().decrypt(sealed.value(), sender->get().key().public_key());
            TEST_REQUIRE(opened.has_value());
            const auto read = Json::deserialize<Chat::ChatInvite>(opened.value());
            TEST_REQUIRE(read.has_value());
            TEST_REQUIRE(read->owner_id == dialogue->owner_id && read->file_id == dialogue->file_id);
            TEST_REQUIRE(read->sender_per_chat.id() == sender->get().id());
        }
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

        // An invite stored for this profile's chat_main with the stream file cipher, as any other actor
        // file is, is read back too: it is decrypted as a file
        auto vector = manager.create_chat();
        TEST_REQUIRE(vector.has_value() && vector->my_per_chat_id.has_value() && vector->chat_key.has_value());
        TEST_REQUIRE(!manager.get_chat(vector->owner_id, vector->file_id).has_value());
        auto sender_per_chat = node->account_controller()->current_profile().get_actor(vector->my_per_chat_id.value());
        TEST_REQUIRE(sender_per_chat.has_value());
        const auto sender_bind = peer_main.key().sign(ByteArray(sender_per_chat->get().key().public_key()).toBytes());
        TEST_REQUIRE(sender_bind.has_value());
        const Chat::ChatInvite invite {
            .owner_id            = vector->owner_id,
            .file_id             = vector->file_id,
            .chat_type           = Chat::ChatType::Dialogue,
            .chat_key            = vector->chat_key.value(),
            .sender_chat_main_id = peer_main.id(),
            .sender_per_chat     = sender_per_chat->get().to_public(),
            .bind_signature      = sender_bind.value(),
        };
        const auto my_chat_main = manager.my_chat_main_id();
        const auto stored       = node->dfs()->store_data_as_file(
            my_chat_main,
            sender_per_chat->get().id(),
            ByteArray(Json::serialize(invite)).toBytes(),
            CHAT_DAPP_INVITE_FOLDER,
            "Invite_first_message",
            Dfs::DataSecurity::Actor,
            Dfs::DataSecurityActor { .sender_id = sender_per_chat->get().id(), .receiver_id = my_chat_main });
        TEST_REQUIRE(stored.has_value());
        manager.on_file_added(my_chat_main, stored.value());
        TEST_REQUIRE(manager.get_chat(vector->owner_id, vector->file_id).has_value());

        // A client on an older core stored the invite as one plain crypto_box: it is read too
        auto legacy_vector = manager.create_chat();
        TEST_REQUIRE(legacy_vector.has_value() && legacy_vector->my_per_chat_id.has_value());
        auto legacy_sender = node->account_controller()->current_profile().get_actor(legacy_vector->my_per_chat_id.value());
        TEST_REQUIRE(legacy_sender.has_value());
        const auto legacy_bind = peer_main.key().sign(ByteArray(legacy_sender->get().key().public_key()).toBytes());
        const Chat::ChatInvite legacy_invite {
            .owner_id            = legacy_vector->owner_id,
            .file_id             = legacy_vector->file_id,
            .chat_type           = Chat::ChatType::Dialogue,
            .chat_key            = legacy_vector->chat_key.value(),
            .sender_chat_main_id = peer_main.id(),
            .sender_per_chat     = legacy_sender->get().to_public(),
            .bind_signature      = legacy_bind.value(),
        };
        const auto legacy_json   = ByteArray(Json::serialize(legacy_invite)).toBytes();
        const auto legacy_stored = node->dfs()->store_data_as_file(
            my_chat_main,
            legacy_sender->get().id(),
            legacy_json,
            CHAT_DAPP_INVITE_FOLDER,
            "Invite_legacy",
            Dfs::DataSecurity::Actor,
            Dfs::DataSecurityActor { .sender_id = legacy_sender->get().id(), .receiver_id = my_chat_main });
        TEST_REQUIRE(legacy_stored.has_value());
        const auto my_main_public = node->actor_index()->read_actor(my_chat_main);
        TEST_REQUIRE(my_main_public.has_value());
        const auto one_shot = legacy_sender->get().key().encrypt(legacy_json, my_main_public->key().public_key());
        TEST_REQUIRE(one_shot.has_value());
        const auto legacy_path = Dfs::Path::file_path(my_chat_main, legacy_stored->file_id);
        TEST_REQUIRE(legacy_path.has_value());
        {
            std::ofstream file(legacy_path->native(), std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char *>(one_shot->data()), static_cast<std::streamsize>(one_shot->size()));
        }
        manager.on_file_added(my_chat_main, legacy_stored.value());
        TEST_REQUIRE(manager.get_chat(legacy_vector->owner_id, legacy_vector->file_id).has_value());

        node->cleanUp();
        node.reset();
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
    std::printf("chat first message: PASS\n");
    return 0;
}
