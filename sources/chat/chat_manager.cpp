/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include "chat/chat_manager.h"

#include "chat/chat.h"
#include "dfs/dfs_service.h"
#include "encryption/encryption_tools.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "chain/actor_index.h"
#include "managers/thoth_manager.h"
#include "runtime/deadline_task.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <set>

#include <sodium.h>

namespace {
bool is_valid_chat_link(const Chat::Chat& chat) {
    return !chat.owner_id.is_zero() && !chat.file_id.empty();
}

bool row_is_from_owner(const DbRow& row, const ActorId& owner) {
    const auto author = row.find("actor");
    return author != row.end() && author->second == owner.to_string();
}

constexpr std::int64_t PendingInviteRetryIntervalMs = 30'000;

std::int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Files in the DFS are encrypted as a stream (Cryptography::asymmetric_encrypt_file, "EXCSTRM2"), so an
// invite is read back with decrypt_file into a scratch file in the node's tmp folder. A client on an older
// core stored it as plain crypto_box blocks, one block for an invite this small: that one takes a
// one-shot decrypt.
std::optional<Bytes> decrypt_actor_file(const ActorId&           owner_id,
                                        const std::string&       file_id,
                                        const Bytes&             stored,
                                        const Actor<KeyPrivate>& recipient,
                                        const Actor<KeyPublic>&  sender) {
    static constexpr std::string_view StreamMagic = "EXCSTRM2";
    if (stored.size() < StreamMagic.size() || !std::equal(StreamMagic.begin(), StreamMagic.end(), stored.begin())) {
        auto legacy = recipient.key().decrypt(stored, sender.key().public_key());
        return legacy.has_value() ? std::optional<Bytes>(std::move(legacy).value()) : std::nullopt;
    }
    std::error_code error;
    std::filesystem::create_directories("tmp", error);
    const auto source = Dfs::Path::file_path(owner_id, file_id);
    const auto target = FsPath::create(std::filesystem::path("tmp") / ("invite-" + Utils::generate_random_hex(8)));
    if (!source.has_value() || !target.has_value()) {
        return std::nullopt;
    }
    std::optional<Bytes> content;
    const auto           decrypted = recipient.key().decrypt_file(source.value(), target.value(), sender.key().public_key());
    if (decrypted.has_value() && decrypted.value()) {
        auto bytes = Utils::read_file_content(target.value());
        if (bytes.has_value()) {
            content = std::move(bytes).value();
        }
    }
    std::filesystem::remove(target->native(), error);
    return content;
}

bool is_recipient(const Chat::Chat& chat) {
    return chat.my_per_chat_id.has_value() && chat.my_per_chat_id.value() != chat.owner_id;
}

bool same_chat_link(const Chat::Chat& lhs, const Chat::Chat& rhs) {
    return lhs.owner_id == rhs.owner_id && lhs.file_id == rhs.file_id;
}

// A message id is the primary key of its row in the chat vector: a second message with the
// same id replaces the first. Six hex characters (24 bits) collide with ~50% odds by ~5000
// messages in one chat, so new messages take 128 random bits from libsodium. Older short ids
// stay valid; ids past max_message_id_length are dropped on read.
std::string new_message_id() {
    std::array<unsigned char, 16> bytes {};
    randombytes_buf(bytes.data(), bytes.size());
    static constexpr char hex[] = "0123456789abcdef";
    std::string           id;
    id.reserve(bytes.size() * 2);
    for (auto b : bytes) {
        id += hex[b >> 4];
        id += hex[b & 0x0f];
    }
    return id;
}

// Our ids are 6 (old) or 32 (new) characters. Anything longer did not come from a client of ours,
// so such a row is skipped instead of reaching the UI; the same goes for a reply pointing at one.
constexpr std::size_t max_message_id_length = 300;

std::optional<Chat::Message> parse_message_row(DbRow row) {
    row.erase("sign");
    row.erase("status");
    auto message = Utils::from_dbrow<Chat::Message>(row);
    if (!message.has_value() || message->id.size() > max_message_id_length) {
        return std::nullopt;
    }
    if (message->message.reply_id.has_value() && message->message.reply_id->size() > max_message_id_length) {
        return std::nullopt;
    }
    return message.value();
}
} // namespace

ChatManager::ChatManager(ExtraChain::Core::ExtraChainNode* node)
    : node(node) {
    // Both run on the node's serial executor, where the DFS and network hooks run too
    pending_invite_timer_ = ExtraChain::Core::DeadlineTask::create(node->serial_executor(), [this] {
        if (activated_) {
            retry_pending_invites();
        }
    });
    invite_retries_timer_ = ExtraChain::Core::DeadlineTask::create(node->serial_executor(), [this] {
        invite_retries_scheduled_ = false;
        if (activated_) {
            retry_pending_invites();
            retry_received_invites();
        }
    });
}

void ChatManager::on_file_added(const ActorId& owner_id, const Dfs::DirRow& dir_row) {
    if (!activated_ || owner_id != current_chat_actor_id()) {
        return;
    }
    // Invite metadata can arrive after startup synchronization. Parse it at once;
    // parse_invite requests the content if only the row exists.
    parse_invite(owner_id, dir_row);
}

void ChatManager::on_actor_saved(const ActorId& actor_id) {
    if (!activated_) {
        return;
    }
    const auto chats = this->chats();
    {
        std::lock_guard lock(invite_retry_mutex_);
        for (const auto& chat : chats) {
            if (chat.invite_pending && chat.peer_chat_main_id == actor_id) {
                pending_invite_retry_ms_.erase(chat.id);
            }
        }
    }
    schedule_invite_retries();
}

void ChatManager::on_connection_changed(bool connected) {
    if (!connected || !activated_) {
        return;
    }
    const auto now      = steady_now_ms();
    const auto previous = reconnect_recovery_last_ms_.exchange(now);
    if (previous > 0 && now - previous < 500) {
        return;
    }
    {
        std::lock_guard lock(invite_retry_mutex_);
        pending_invite_retry_ms_.clear();
    }
    static_cast<void>(read_chats());
    retry_received_invites();
}

void ChatManager::prepare_shutdown() {
    if (pending_invite_timer_) {
        pending_invite_timer_->stop();
    }
    if (invite_retries_timer_) {
        invite_retries_timer_->stop();
    }
}

void ChatManager::on_file_downloaded(const ActorId& owner_id, const Dfs::DirRow& dir_row) {
    if (activated_ && owner_id == current_chat_actor_id()) {
        auto my_chats = read_my_chats_row();
        if (my_chats.has_value() && my_chats->file_id == dir_row.file_id) {
            chats_loaded_event_.publish();
        } else {
            parse_invite(owner_id, dir_row);
        }
    }

    for (auto& chat : this->chats()) {
        if ((chat.owner_id == owner_id || chat.chat.peer_id == owner_id) && chat.file_id == dir_row.file_id) {
            if (is_recipient(chat) && chat.sync_state.value_or(Chat::SyncState::Joining) != Chat::SyncState::Ready) {
                ensure_chat_join(chat);
            }
            chat_updated_event_.publish(chat);
        }
    }
}

void ChatManager::on_vector_row_added(const ActorId& owner_id, const Dfs::DirRow& dir_row, const DbRow& row) {
    const auto status = row.find("status");
    const auto id     = row.find("id");
    if (status == row.end() || id == row.end() || status->second != "1") {
        return;
    }

    for (auto& chat : this->chats()) {
        if ((chat.owner_id != owner_id && chat.chat.peer_id != owner_id) || chat.file_id != dir_row.file_id) {
            continue;
        }

        if (chat.chat.chat_type == Chat::ChatType::Channel && !row_is_from_owner(row, chat.owner_id)) {
            continue;
        }

        bool encryption = chat.chat_key.has_value();
        if (chat.chat.chat_type == Chat::ChatType::Channel) {
            encryption = false;
        }

        Dfs::DataSecurityData security;
        if (encryption) {
            security = Dfs::DataSecurityKey { .key = chat.chat_key.value() };
        }

        auto message_row = node->dfs()->read_vector_row(owner_id, dir_row.file_id, id->second, security);
        if (!message_row.has_value()
            || (chat.chat.chat_type == Chat::ChatType::Channel
                && !row_is_from_owner(message_row.value(), chat.owner_id))) {
            continue;
        }

        auto message = parse_message_row(message_row.value());
        if (!message.has_value()) {
            continue;
        }

        if ((chat.invite_pending || !chat.peer_per_chat.has_value()) && accept_peer_join(chat, message.value())) {
            if (!update_chat_in_mychats(chat).has_value()) {
                eWarning("[Chat] Failed to persist peer key for {}", chat.file_id);
            }
        }

        message_added_event_.publish(owner_id, dir_row.file_id, message.value());
    }
}

void ChatManager::on_vector_row_removed(const ActorId& owner_id, const Dfs::DirRow& dir_row, const DbRow& row) {
    const auto id = row.find("id");
    const auto status = row.find("status");
    if (id == row.end() || status == row.end() || status->second != "0") {
        return;
    }
    for (const auto& chat : this->chats()) {
        if ((chat.owner_id == owner_id || chat.chat.peer_id == owner_id) && chat.file_id == dir_row.file_id) {
            if (chat.chat.chat_type == Chat::ChatType::Channel && !row_is_from_owner(row, chat.owner_id)) {
                continue;
            }
            message_removed_event_.publish(owner_id, dir_row.file_id, id->second);
        }
    }
}

ExtraChain::Core::Event<>& ChatManager::chats_loaded_event() noexcept {
    return chats_loaded_event_;
}

ChatManager::ChatEvent& ChatManager::chat_added_event() noexcept {
    return chat_added_event_;
}

ChatManager::ChatEvent& ChatManager::chat_updated_event() noexcept {
    return chat_updated_event_;
}

ChatManager::MessageEvent& ChatManager::message_added_event() noexcept {
    return message_added_event_;
}

ChatManager::MessageRemovedEvent& ChatManager::message_removed_event() noexcept {
    return message_removed_event_;
}

void ChatManager::set_mode(ChatMode mode) {
    mode_ = mode;
}

ChatMode ChatManager::mode() const {
    return mode_;
}

bool ChatManager::activated() const {
    return activated_;
}

std::expected<void, ChatError> ChatManager::activate() {
    if (activated_) {
        return {};
    }
    if (mode_ != ChatMode::Enabled) {
        return std::unexpected(ChatError::Disabled);
    }

    auto actor = node->account_controller()->chat_actor();
    if (!actor.has_value()) {
        return std::unexpected(ChatError::NoChatActor);
    }

    auto chat_actor_id = actor->get().id();

    // Broadcast chat_main to actor_index if not yet known (first activation in network).
    if (!node->actor_index()->exists(chat_actor_id)) {
        auto stored = node->actor_index()->store_new_actor(actor->get().to_public());
        if (!stored.has_value()) {
            eWarning("[Chat] activate: failed to store chat_main {}", chat_actor_id);
        } else {
            eLog("[Chat] activate: broadcast chat_main {}", chat_actor_id);
        }
    }

    activated_ = true;

    // No eager profile row here: on a restored account the network's ChatProfile
    // arrives with the dirs sync later, and creating one now makes a duplicate.
    // set_name/set_bio/set_avatar create the row lazily when actually writing.

    retry_received_invites();

    return {};
}

ActorId ChatManager::current_chat_actor_id() {
    auto actor = current_chat_actor();
    if (!actor.has_value()) {
        return ActorId();
    }
    return actor->get().id();
}

ActorId ChatManager::my_chat_main_id() {
    return current_chat_actor_id();
}

std::expected<std::reference_wrapper<const Actor<KeyPrivate>>, ChatError> ChatManager::current_chat_actor() {
    auto actor = node->account_controller()->chat_actor();
    if (!actor.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }
    return actor.value();
}

std::expected<Chat::Chat, ChatError> ChatManager::create_chat(bool encryption) {
    KeyBytes   key           = Cryptography::keygen();
    const auto chat_actor_id = current_chat_actor_id();
    if (chat_actor_id.is_zero()) {
        return std::unexpected(ChatError::NoChatActor);
    }

    auto db_instance = node->dfs()->get_db_instance();

    // The network's own vectors (its id, the Chat template) arrive from the network after a sign-in or
    // an import. Until then this is a state to wait out, not a failure: the same error as for MyChats
    auto network_id = node->actor_index()->network_id();
    if (network_id.is_zero()) {
        return std::unexpected(ChatError::StorageUnavailable);
    }

    auto search_result =
        Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(db_instance,
                                                                          network_id,
                                                                          Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                                                                          "Chat");
    if (!search_result.has_value()) {
        return std::unexpected(ChatError::StorageUnavailable);
    }

    // Per-chat actor — derived from seed with chat_key as label, recoverable from seed phrase.
    auto chat_key_label = Utils::to_hex(ByteArray(key).toBytes());
    auto per_chat = node->account_controller()->create_actor(ActorId(), chat_key_label, ActorType::User);
    if (per_chat.empty()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto chat = Chat::Chat { .chat_key       = key,
                             .my_per_chat_id = per_chat.id() };

    auto schema =
        Dfs::Tables::DirsFile::ActorSpace::get_collection_template_file_id(network_id,
                                                                           search_result.value().file_id);
    if (!schema.has_value())
        return std::unexpected(ChatError::Unknown);
    schema.value().set_write_policy(encryption ? Dfs::VectorWritePolicy::ActorNamespace
                                               : Dfs::VectorWritePolicy::OwnerOnly);
    auto security_key = Dfs::DataSecurityKey { .key = chat.chat_key.value() };
    auto store_chat_res =
        encryption ? node->dfs()->store_vector(per_chat.id(),
                                               per_chat.id(),
                                               fmt::format("chat-{}",
                                                           node->dfs()->create_file_id_from("chat").substr(0, 10)),
                                               schema.value(),
                                               Dfs::DataSecurity::Key,
                                               security_key)
                   : node->dfs()->store_vector(per_chat.id(),
                                               per_chat.id(),
                                               fmt::format("channel-{}",
                                                           node->dfs()->create_file_id_from("chat").substr(0, 10)),
                                               schema.value(),
                                               Dfs::DataSecurity::Public);

    if (!store_chat_res.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    chat.owner_id = store_chat_res->actor_id;
    chat.file_id  = store_chat_res->file_id;

    return chat;
}

// The chat vector is created before the chat is entered into MyChats. When MyChats is known from the
// dirs but not downloaded yet, the entry cannot be written, and what was created before is left in
// the network with nothing pointing at it. So nothing is created until MyChats is on this device
bool ChatManager::my_chats_ready_for_write() {
    auto my_chats = this->read_my_chats_row();
    if (!my_chats.has_value()) {
        return true; // there is none yet: create_mychats makes it
    }
    if (node->dfs()->vector_on_device(my_chats->actor_id, my_chats->file_id)) {
        return true;
    }
    eWarning("[Chat] MyChats {} / {} is not on this device yet, asking for it and not creating the chat",
             my_chats->actor_id,
             my_chats->file_id);
    node->dfs()->request_file(my_chats->actor_id, my_chats->file_id);
    return false;
}

std::expected<Chat::Chat, ChatError> ChatManager::create_myself() {
    if (!my_chats_ready_for_write()) {
        return std::unexpected(ChatError::StorageUnavailable);
    }
    auto chat = create_chat();

    if (!chat.has_value()) {
        return std::unexpected(chat.error());
    }

    auto persisted = insert_chat_to_mychats(chat.value());
    if (!persisted.has_value()) {
        return std::unexpected(persisted.error());
    }

    auto created_message = add_new_message_created(persisted->owner_id, persisted->file_id);
    if (!created_message.has_value()) {
        eWarning("[Chat] Self chat was saved, but its Created message could not be stored");
    }
    return persisted;
}

std::expected<Chat::Chat, ChatError> ChatManager::create_dialogue(ActorId with) {
    if (with.is_zero()) {
        return std::unexpected(ChatError::InvalidPeer);
    }

    if (!my_chats_ready_for_write()) {
        return std::unexpected(ChatError::StorageUnavailable);
    }

    auto chat = create_chat();

    if (!chat.has_value()) {
        return std::unexpected(chat.error());
    }

    chat->chat.peer_id       = with;
    chat->peer_chat_main_id  = with;
    chat->invite_pending     = true;

    auto persisted = insert_chat_to_mychats(chat.value());
    if (!persisted.has_value()) {
        return std::unexpected(persisted.error());
    }

    auto created_message = add_new_message_created(persisted->owner_id, persisted->file_id);
    if (!created_message.has_value()) {
        eWarning("[Chat] Dialogue {} was saved, but its Created message could not be stored",
                 persisted->file_id);
    }

    auto invite_result = invite(persisted.value());
    if (invite_result.has_value()) {
        // Local storage is not delivery. Keep the invite pending until the
        // recipient writes a signed Join message to the chat vector.
        invite_result->invite_pending = true;
        auto update_result            = update_chat_in_mychats(invite_result.value());
        if (update_result.has_value()) {
            persisted = update_result;
        } else {
            eWarning("[Chat] Invite file for {} was stored, but its retry state could not be saved",
                     invite_result->file_id);
        }

        auto invite_message = add_new_message_invite(persisted->owner_id, persisted->file_id, with);
        if (!invite_message.has_value()) {
            eWarning("[Chat] Dialogue {} was saved, but its Invite message could not be stored",
                     persisted->file_id);
        }
    } else {
        eWarning("[Chat] Dialogue {} was saved locally; invite remains pending", persisted->file_id);
    }

    {
        std::lock_guard lock(invite_retry_mutex_);
        pending_invite_retry_ms_[persisted->id] = steady_now_ms();
    }
    schedule_pending_invite_retry();

    auto custom = ThothCustom { .ignored = { persisted->my_per_chat_id.value_or(current_chat_actor_id()) } };
    node->thoth_manager()->add_thoth_record(persisted->owner_id, persisted->file_id, Json::serialize(custom));

    return persisted;
}

std::expected<Chat::Chat, ChatError> ChatManager::invite(const Chat::Chat& chat) {
    auto chat_main_result = current_chat_actor();
    if (!chat_main_result.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }
    const auto& chat_main = chat_main_result->get();

    if (!chat.my_per_chat_id.has_value() || !chat.chat_key.has_value()
        || !chat.peer_chat_main_id.has_value()) {
        return chat;
    }

    auto per_chat_actor_result =
        node->account_controller()->current_profile().get_actor(chat.my_per_chat_id.value());
    if (!per_chat_actor_result.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }
    const auto& per_chat = per_chat_actor_result->get();

    auto updated_chat = chat;
    if (chat.invite_file_id.has_value()) {
        auto existing = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->get_db_instance(),
                                                                        chat.peer_chat_main_id.value(),
                                                                        chat.invite_file_id.value());
        if (existing.has_value() && existing->state == Dfs::FileState::Ready
            && node->dfs()->is_file_already_downloaded(existing->owner_id, existing->file_id, existing->hash)) {
            node->dfs()->broadcast_stored(existing->owner_id, existing.value());
            node->dfs()->download_manager().broadcast_file_exist(existing->owner_id, existing->file_id);
            return updated_chat;
        }
    }

    auto bind_data      = ByteArray(per_chat.key().public_key()).toBytes();
    auto bind_signature = chat_main.key().sign(bind_data);
    if (!bind_signature.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto invite = Chat::ChatInvite { .owner_id            = chat.owner_id,
                                     .file_id             = chat.file_id,
                                     .chat_type           = chat.chat.chat_type,
                                     .chat_key            = chat.chat_key.value(),
                                     .sender_chat_main_id = chat_main.id(),
                                     .sender_per_chat     = per_chat.to_public(),
                                     .bind_signature      = bind_signature.value() };

    auto json = Json::serialize(invite);
    // Privacy: sign/encrypt with per-chat actor so the replicated DirRow author is
    // anonymous, not chat_main. Sender chat_main stays inside the payload. TODO
    // (todo.md): use a throwaway invite-actor distinct from the chat vector owner.
    auto res =
        node->dfs()->store_data_as_file(chat.peer_chat_main_id.value(),
                                        per_chat.id(),
                                        ByteArray(json).toBytes(),
                                        CHAT_DAPP_INVITE_FOLDER,
                                        fmt::format("Invite_{}", Utils::generate_random_hex(8)),
                                        Dfs::DataSecurity::Actor,
                                        Dfs::DataSecurityActor { .sender_id   = per_chat.id(),
                                                                 .receiver_id = chat.peer_chat_main_id.value() });

    if (!res.has_value()) {
        eCritical("[ChatManager] Invite error: {}", res.error());
        return std::unexpected(ChatError::Unknown);
    }

    updated_chat.invite_file_id = res->file_id;
    return updated_chat;
}

std::expected<Chat::Chat, ChatError> ChatManager::create_channel(const std::string &name) {
    const auto chat_actor_id = current_chat_actor_id();
    if (chat_actor_id.is_zero()) {
        return std::unexpected(ChatError::NoChatActor);
    }

    auto db_instance = node->dfs()->get_db_instance();

    // Without the synced Channels vector the channel would never appear publicly.
    if (!channels_vector_row().has_value()) {
        return std::unexpected(ChatError::NoChannelsVector);
    }

    auto network_id = node->actor_index()->network_id();
    if (network_id.is_zero()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto search_result =
        Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(db_instance,
                                                                          network_id,
                                                                          Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                                                                          "Chat");
    if (!search_result.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto chat     = Chat::Chat {};
    chat.chat_key = Cryptography::keygen();

    // Per-channel actor — derived from seed with chat_key as label, used only for derivation.
    auto label    = Utils::to_hex(ByteArray(chat.chat_key.value()).toBytes());
    auto per_chat = node->account_controller()->create_actor(ActorId(), label, ActorType::User);
    if (per_chat.empty()) {
        return std::unexpected(ChatError::Unknown);
    }
    chat.my_per_chat_id = per_chat.id();

    auto channel_hash = node->dfs()->create_file_id_from(
        fmt::format("{}{}{}", name, Utils::current_date_ms(), per_chat.id().to_string())).substr(0, 10);
    auto channel_name = fmt::format("Channel-{}", channel_hash);

    auto schema =
        Dfs::Tables::DirsFile::ActorSpace::get_collection_template_file_id(network_id,
                                                                           search_result.value().file_id);
    if (!schema.has_value())
        return std::unexpected(ChatError::Unknown);
    schema.value().set_write_policy(Dfs::VectorWritePolicy::OwnerOnly);
    auto store_res = node->dfs()->store_vector(per_chat.id(),
                                               per_chat.id(),
                                               channel_name,
                                               schema.value(),
                                               Dfs::DataSecurity::Public);
    if (!store_res.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    chat.owner_id        = store_res->actor_id;
    chat.file_id         = store_res->file_id;
    chat.chat.chat_type  = Chat::ChatType::Channel;

    // Create metadata dictionary (public, same naming + "-meta")
    auto meta_name = fmt::format("{}-meta", channel_name);
    auto dict_res  = node->dfs()->store_dictionary(per_chat.id(), per_chat.id(), meta_name);
    if (dict_res.has_value() && !name.empty()) {
        node->dfs()->dictionary_set_value(per_chat.id(), dict_res->file_id, "name", name, per_chat.id());
    }

    // Publish to the public Channels vector so peers can discover and subscribe.
    if (!publish_channel(chat, name)) {
        eWarning("[Chat] Channel {} was not published to the public channels list", chat.file_id);
    }

    auto persisted = insert_chat_to_mychats(chat);
    if (!persisted.has_value()) {
        return std::unexpected(persisted.error());
    }
    chat = persisted.value();

    auto created_message = add_new_message_created(chat.owner_id, chat.file_id);
    if (!created_message.has_value()) {
        eWarning("[Chat] Channel {} was saved, but its Created message could not be stored", chat.file_id);
    }

    return chat;
}

std::expected<Dfs::DirRow, Dfs::DfsError> ChatManager::channels_vector_row() {
    return Dfs::Tables::DirsFile::ActorSpace::
        search_file_by_folder_and_name(node->dfs()->get_db_instance(),
                                       ActorId(CHAT_SERVICE_ACTOR),
                                       Dfs::Basic::TEMPLATE_VECTOR,
                                       ExtraChain::Core::ExtraChainNode::CHANNELS_VECTOR_NAME);
}

bool ChatManager::publish_channel(const Chat::Chat &chat, const std::string &name) {
    auto channels_row = channels_vector_row();
    if (!channels_row.has_value()) {
        return false;
    }

    auto signer_id = chat.my_per_chat_id.has_value() ? chat.my_per_chat_id.value() : current_chat_actor_id();
    return node->dfs()->add_vector_row(channels_row->owner_id,
                                       channels_row->file_id,
                                       { { "name", name },
                                         { "owner_id", chat.owner_id.to_string() },
                                         { "file_id", chat.file_id } },
                                       signer_id);
}

std::expected<std::vector<Chat::ChannelInfo>, ChatError> ChatManager::read_channels() {
    auto channels_row = channels_vector_row();
    if (!channels_row.has_value()) {
        return std::unexpected(ChatError::NoChannelsVector);
    }

    auto rows = node->dfs()->read_vector_rows(channels_row->owner_id, channels_row->file_id);
    if (!rows.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    std::vector<Chat::ChannelInfo> channels;
    for (auto &row : rows.value()) {
        // Only the channel owner may list it (signature already verified by DFS).
        const auto owner = row.find("owner_id");
        if (owner == row.end() || !row.contains("file_id")) {
            continue;
        }
        const auto owner_id = ActorId::create(owner->second);
        if (!owner_id.has_value() || owner_id.value().is_zero() || !row_is_from_owner(row, owner_id.value())) {
            continue;
        }
        channels.push_back(Chat::ChannelInfo { .owner_id = ActorId(row["owner_id"]),
                                               .file_id  = row["file_id"],
                                               .name     = row.count("name") ? row["name"] : "" });
    }

    return channels;
}

std::optional<std::string> ChatManager::get_channel_name(const Chat::Chat &chat) {
    auto db_instance   = node->dfs()->get_db_instance();
    auto channel_row   = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_instance, chat.owner_id, chat.file_id);
    if (!channel_row.has_value() || channel_row->name.empty()) {
        return std::nullopt;
    }

    auto meta_name = channel_row->name + "-meta";
    auto meta_row  = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_instance, chat.owner_id, meta_name, "name");
    if (!meta_row.has_value()) {
        return std::nullopt;
    }

    auto name = node->dfs()->read_dictionary(chat.owner_id, meta_row->file_id, "name");
    if (name.has_value() && !name->empty()) {
        return name;
    }

    // Meta dictionary known but unreadable (file incomplete/corrupt) — kick off a (throttled)
    // download; after fileLoaded the list re-reads the name itself (hook on "-meta" in MessengerController).
    node->dfs()->request_file(chat.owner_id, meta_row->file_id);

    // Temporary fallback until meta arrives: demo name from the Channels catalog
    // (snapshot taken when the channel was published).
    if (auto channels = read_channels(); channels.has_value()) {
        for (const auto& channel : channels.value()) {
            if (channel.owner_id == chat.owner_id && channel.file_id == chat.file_id && !channel.name.empty()) {
                return channel.name;
            }
        }
    }

    return name;
}

bool ChatManager::set_channel_name(const Chat::Chat &chat, const std::string &name) {
    auto db_instance   = node->dfs()->get_db_instance();
    auto channel_row   = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_instance, chat.owner_id, chat.file_id);
    if (!channel_row.has_value() || channel_row->name.empty()) {
        return false;
    }

    auto meta_name = channel_row->name + "-meta";
    auto meta_row  = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_instance, chat.owner_id, meta_name, "name");
    if (!meta_row.has_value()) {
        return false;
    }

    auto author_id = chat.my_per_chat_id.has_value() ? chat.my_per_chat_id.value() : current_chat_actor_id();
    return node->dfs()->dictionary_set_value(chat.owner_id, meta_row->file_id, "name", name, author_id);
}

std::expected<Chat::Chat, ChatError> ChatManager::subscribe_channel(const ActorId&     owner_id,
                                                                     const std::string& file_id) {
    auto chat      = Chat::Chat { .owner_id = owner_id,
                                  .file_id  = file_id,
                                  .chat     = Chat::ChatData { .chat_type = Chat::ChatType::Channel } };
    auto my_result = insert_chat_to_mychats(chat);
    if (!my_result.has_value()) {
        return std::unexpected(my_result.error());
    }

    node->dfs()->request_file(owner_id, file_id);

    auto custom = ThothCustom { .ignored = { current_chat_actor_id() } };
    node->thoth_manager()->add_thoth_record(chat.owner_id, chat.file_id, Json::serialize(custom));

    return my_result;
}

std::expected<std::vector<Chat::Chat>, ChatError> ChatManager::read_chats() {
    auto my_chats = this->read_my_chats_row();

    if (!my_chats.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto security_actor = Dfs::DataSecuritySelf { .my_actor = current_chat_actor_id() };
    auto rows = node->dfs()->read_dictionary_rows(my_chats->actor_id, my_chats->file_id, security_actor);
    if (!rows.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    std::vector<Chat::Chat> chats;
    chats.reserve(rows->size());
    std::set<std::pair<std::string, std::string>> seen_chat_links;

    for (const auto& [key, value] : rows.value()) {
        auto chat = Json::deserialize<Chat::Chat>(value);
        if (!chat.has_value()) {
            eWarning("[Chat] Skip undeserializable chat row: key={}, value={}", key, value);
            continue;
        }

        if (!is_valid_chat_link(chat.value())) {
            eWarning("[Chat] Skip invalid chat row: key={}, owner={}, file={}",
                     key,
                     chat->owner_id,
                     chat->file_id);
            continue;
        }

        auto chat_link = std::make_pair(chat->owner_id.to_string(), chat->file_id);
        if (!seen_chat_links.insert(chat_link).second) {
            eWarning("[Chat] Skip duplicate chat row: key={}, owner={}, file={}",
                     key,
                     chat->owner_id,
                     chat->file_id);
            continue;
        }

        // Restore per-chat keypair only if I am a participant who can sign in this chat.
        if (chat.value().my_per_chat_id.has_value() && chat.value().chat_key.has_value()) {
            auto label = Utils::to_hex(ByteArray(chat.value().chat_key.value()).toBytes());
            node->account_controller()->restore_actor(ActorId(), label, ActorType::User);
        }

        // Old senders could mark an invite as delivered immediately after local
        // storage. A missing peer binding means no signed Join was received.
        const bool sender = chat->my_per_chat_id.has_value() && chat->my_per_chat_id == chat->owner_id;
        if (sender && chat->peer_chat_main_id.has_value() && !chat->peer_per_chat.has_value()) {
            chat->invite_pending = true;
        }

        mark_chat_priority(chat.value());
        chats.push_back(std::move(chat).value());
    }

    {
        std::lock_guard lock(cache_mutex_);
        chats_ = std::move(chats);
    }

    retry_pending_invites();
    for (auto& chat : this->chats()) {
        if (is_recipient(chat) && chat.sync_state.value_or(Chat::SyncState::Joining) != Chat::SyncState::Ready) {
            ensure_chat_join(chat);
        }
    }
    node->thoth_manager()->reconcile_tokens_for_chats(this->chats());

    // From-scratch import: staged startup sync only pulls .dirs for network/priority/my
    // accounts — chat owner-actors (peers' per-chat actors) aren't included. Without their
    // dirs there's no chat vector dir_row (no download, no DfsVectorContent recovery —
    // "empty chats" until restart). Targeted dirs-sync for not-yet-requested actors;
    // refresh_actors returns false if there are no connections yet, retried on next read_chats.
    std::vector<ActorId> unsynced_owners;
    {
        std::lock_guard lock(cache_mutex_);
        for (const auto& chat : chats_) {
            if (!dirs_refreshed_actors_.contains(chat.owner_id)) {
                unsynced_owners.push_back(chat.owner_id);
            }
        }
    }
    if (!unsynced_owners.empty()) {
        eLog("[Chat] dirs refresh for {} chat owner actors", unsynced_owners.size());
        if (node->dfs()->refresh_actors(unsynced_owners)) {
            std::lock_guard lock(cache_mutex_);
            dirs_refreshed_actors_.insert(unsynced_owners.begin(), unsynced_owners.end());
        }
    }

    return this->chats();
}

std::expected<std::vector<Chat::Message>, ChatError> ChatManager::read_chat_messages(const ActorId&     owner_id,
                                                                                     const std::string& file_id,
                                                                                     bool               quick) {
    auto chat = this->get_chat(owner_id, file_id);
    if (!quick && !chat.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    bool encryption = !quick && chat.value().chat_key.has_value();
    if (!quick && chat.value().chat.chat_type.has_value()
        && chat.value().chat.chat_type == Chat::ChatType::Channel) {
        encryption = false;
    }

    Dfs::DataSecurityData security_key;
    if (encryption) {
        security_key = Dfs::DataSecurityKey { .key = chat.value().chat_key.value() };
    }

    auto db_rows = node->dfs()->read_vector_rows(owner_id,
                                                 file_id,
                                                 "where status = '1' ORDER by timestamp",
                                                 encryption ? security_key : Dfs::DataSecurityData());

    if (!db_rows.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    std::vector<Chat::Message> messages;
    messages.reserve(db_rows->size());

    const bool owner_only = !chat.has_value() || chat.value().chat.chat_type == Chat::ChatType::Channel;
    for (const auto& db_row : db_rows.value()) {
        if (owner_only && !row_is_from_owner(db_row, owner_id)) {
            continue;
        }
        auto message = parse_message_row(db_row);
        if (!message.has_value()) {
            continue;
        }
        messages.push_back(std::move(message).value());
    }

    return messages;
}

std::expected<Chat::Message, ChatError> ChatManager::read_last_message(const ActorId&     owner_id,
                                                                       const std::string& file_id) {
    auto chat = this->get_chat(owner_id, file_id);
    if (!chat.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    bool encryption = chat.value().chat_key.has_value();
    if (chat.value().chat.chat_type.has_value() && chat.value().chat.chat_type == Chat::ChatType::Channel) {
        encryption = false;
    }

    Dfs::DataSecurityData security_key;
    if (encryption) {
        security_key = Dfs::DataSecurityKey { .key = chat.value().chat_key.value() };
    }

    constexpr int batch_size = 10;
    Chat::Message best;
    std::uint64_t best_ts = 0;
    bool found_non_edited = false;

    // "Delete for me" hides the message only on the author's side (same rule as UI).
    auto my_id = chat.value().my_per_chat_id.has_value() ? chat.value().my_per_chat_id.value()
                                                         : current_chat_actor_id();

    for (int offset = 0; offset < 100; offset += batch_size) {
        const bool  owner_only = chat.value().chat.chat_type == Chat::ChatType::Channel;
        const auto  query      = fmt::format("where status = '1' {} ORDER by timestamp DESC LIMIT {} OFFSET {}",
                                             owner_only ? "AND actor = :actor" : "",
                                             batch_size,
                                             offset);
        const DbRow binds      = owner_only ? DbRow { { "actor", owner_id.to_string() } } : DbRow { };
        auto        db_rows    = node->dfs()->read_vector_rows(owner_id,
                                                               file_id,
                                                               query,
                                                               encryption ? security_key : Dfs::DataSecurityData(),
                                                               Dfs::FileType::Vector,
                                                               binds);
        if (!db_rows.has_value()) {
            break;
        }

        for (auto &db_row : db_rows.value()) {
            if (chat.value().chat.chat_type == Chat::ChatType::Channel && !row_is_from_owner(db_row, owner_id)) {
                continue;
            }
            auto message = parse_message_row(db_row);
            if (!message.has_value()) {
                continue;
            }

            if (message->message.deleted_for_me.value_or(false) && message->actor == my_id) {
                continue;
            }

            auto effective_ts = message->message.original_timestamp.value_or(message->timestamp);

            if (effective_ts >= best_ts) {
                best    = message.value();
                best_ts = effective_ts;
            }

            if (!message->message.original_timestamp.has_value()) {
                found_non_edited = true;
            }
        }

        if (found_non_edited) {
            break;
        }
    }

    if (best_ts > 0) {
        return best;
    }

    return std::unexpected(ChatError::Unknown);
}

std::expected<bool, ChatError> ChatManager::add_new_message(const ActorId&       owner_id,
                                                            const std::string&   file_id,
                                                            const Chat::Message& message) {
    auto chat = get_chat(owner_id, file_id);
    if (!chat.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto signer_id = chat.value().my_per_chat_id.has_value() ? chat.value().my_per_chat_id.value()
                                                              : current_chat_actor_id();

    bool encryption = chat.value().chat_key.has_value();
    if (chat.value().chat.chat_type.has_value() && chat.value().chat.chat_type == Chat::ChatType::Channel) {
        encryption = false;
        if (chat.value().owner_id != signer_id) {
            return std::unexpected(ChatError::Unknown);
        }
    }

    Dfs::DataSecurityData security_key;
    if (encryption) {
        security_key = Dfs::DataSecurityKey { .key = chat.value().chat_key.value() };
    }
    auto res = node->dfs()->add_vector_row(owner_id, file_id, message, signer_id, security_key, true);

    if (!res) {
        return std::unexpected(ChatError::Unknown);
    }

    // TODO: publish message_added_event_ locally so the sender sees its own message before sync.
    return res;
}

std::expected<bool, ChatError> ChatManager::add_new_message_text(const ActorId&           owner_id,
                                                                 const std::string&       file_id,
                                                                 const Chat::MessageText& message_text) {
    auto result = send_text_message(owner_id, file_id, message_text);
    if (!result.has_value()) {
        return std::unexpected(result.error());
    }
    return result->stored;
}

std::expected<Chat::SendResult, ChatError> ChatManager::send_text_message(const ActorId&           owner_id,
                                                                          const std::string&       file_id,
                                                                          const Chat::MessageText& message_text) {
    if (chat_sync_state(owner_id, file_id) != Chat::SyncState::Ready) {
        return std::unexpected(ChatError::StorageUnavailable);
    }

    auto text = Utils::trim(Utils::sanitize_text(message_text.text));
    if (text.empty()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto message_data = Chat::MessageData { .data = text, .reply_id = message_text.reply_id };
    message_data.type = Chat::MessageType::Text;
    auto message = Chat::Message { .id = new_message_id(), .message = message_data };
    auto stored  = add_new_message(owner_id, file_id, message);
    if (!stored.has_value()) {
        return std::unexpected(stored.error());
    }
    return Chat::SendResult { .message_id = message.id, .stored = stored.value() };
}

std::expected<bool, ChatError> ChatManager::add_new_message_created(const ActorId&     owner_id,
                                                                    const std::string& file_id) {
    // TODO: check size, only if size == 0

    auto message_data = Chat::MessageData { .type = Chat::MessageType::Created };
    auto message      = Chat::Message { .id = new_message_id(), .message = message_data };
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::add_new_message_invite(const ActorId&     owner_id,
                                                                   const std::string& file_id,
                                                                   const ActorId&     actor) {
    auto message_data = Chat::MessageData { .type = Chat::MessageType::Invite, .data = actor.to_string() };
    auto message      = Chat::Message { .id = new_message_id(), .message = message_data };
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::add_new_message_joined(const ActorId&     owner_id,
                                                                   const std::string& file_id,
                                                                   const ActorId&     actor) {
    auto message_data = Chat::MessageData { .type = Chat::MessageType::Join, .data = actor.to_string() };
    auto message      = Chat::Message { .id = new_message_id(), .message = message_data };
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::add_gif_message(const ActorId&           owner_id,
                                                            const std::string&       file_id,
                                                            const Chat::MessageText& message_text) {
    auto message_data = Chat::MessageData { .type = Chat::MessageType::Gif, .data = message_text.text };
    auto message = Chat::Message { .id = new_message_id(), .message = message_data };
    // TODO: with id exists check
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::add_image_message(const ActorId&           owner_id,
                                                              const std::string&       file_id,
                                                              const Chat::MessageText& message_text) {
    auto message_data = Chat::MessageData { .type = Chat::MessageType::Image, .data = message_text.text };
    auto message      = Chat::Message { .id = new_message_id(), .message = message_data };
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::add_video_message(const ActorId&           owner_id,
                                                              const std::string&       file_id,
                                                              const Chat::MessageText& message_text) {
    auto message_data = Chat::MessageData { .type = Chat::MessageType::Video, .data = message_text.text };
    auto message      = Chat::Message { .id = new_message_id(), .message = message_data };
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::add_audio_message(const ActorId&           owner_id,
                                                              const std::string&       file_id,
                                                              const Chat::MessageText& message_text) {
    auto message_data = Chat::MessageData { .type = Chat::MessageType::Audio, .data = message_text.text };
    auto message      = Chat::Message { .id = new_message_id(), .message = message_data };
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::add_file_message(const ActorId&           owner_id,
                                                             const std::string&       file_id,
                                                             const Chat::MessageText& message_text) {
    auto message_data = Chat::MessageData { .type = Chat::MessageType::File, .data = message_text.text };
    auto message      = Chat::Message { .id = new_message_id(), .message = message_data };
    return add_new_message(owner_id, file_id, message);
}

std::expected<bool, ChatError> ChatManager::edit_message(const ActorId&     owner_id,
                                                         const std::string& file_id,
                                                         const std::string& message_id,
                                                         const std::string& new_text) {
    auto text = Utils::trim(Utils::sanitize_text(new_text));

    auto chat = get_chat(owner_id, file_id);
    if (!chat.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    auto signer_id = chat.value().my_per_chat_id.has_value() ? chat.value().my_per_chat_id.value()
                                                              : current_chat_actor_id();

    bool encryption = chat.value().chat_key.has_value();
    if (chat.value().chat.chat_type.has_value() && chat.value().chat.chat_type == Chat::ChatType::Channel) {
        encryption = false;
        if (chat.value().owner_id != signer_id) {
            return std::unexpected(ChatError::Unknown);
        }
    }

    // Read original message to preserve its timestamp
    auto messages = read_chat_messages(owner_id, file_id);
    if (!messages.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    std::uint64_t original_timestamp = 0;
    Chat::MessageData original_data;
    bool found = false;
    for (const auto &msg : messages.value()) {
        if (msg.id == message_id) {
            original_timestamp = msg.timestamp;
            if (msg.message.original_timestamp.has_value()) {
                original_timestamp = msg.message.original_timestamp.value();
            }
            original_data = msg.message;
            found = true;
            break;
        }
    }

    if (!found) {
        return std::unexpected(ChatError::Unknown);
    }

    std::string new_data;
    auto msg_type = original_data.type.value_or(Chat::MessageType::Text);

    if (msg_type == Chat::MessageType::Text) {
        if (text.empty()) {
            return std::unexpected(ChatError::Unknown);
        }
        new_data = text;
    } else {
        // Media message — update caption in JSON, keep path/hash/etc
        auto original_json = boost::json::parse(original_data.data.value_or("{}"));
        if (original_json.is_object()) {
            original_json.as_object()["caption"] = text;
            new_data = boost::json::serialize(original_json);
        } else {
            new_data = text;
        }
    }

    auto message_data = Chat::MessageData { .type = msg_type, .data = new_data, .original_timestamp = original_timestamp };
    auto message      = Chat::Message { .id = message_id, .message = message_data };

    Dfs::DataSecurityData security_key;
    if (encryption) {
        security_key = Dfs::DataSecurityKey { .key = chat.value().chat_key.value() };
    }
    auto res = node->dfs()->update_vector_row(owner_id, file_id, message, signer_id, security_key);

    if (!res) {
        return std::unexpected(ChatError::Unknown);
    }

    return res;
}

std::expected<bool, ChatError> ChatManager::remove_message(const ActorId&     owner_id,
                                                           const std::string& file_id,
                                                           const std::string& message_id) {
    auto chat = get_chat(owner_id, file_id);
    ActorId signer_id;
    if (chat.has_value() && chat.value().my_per_chat_id.has_value()) {
        signer_id = chat.value().my_per_chat_id.value();
    } else {
        signer_id = current_chat_actor_id();
    }
    auto res = node->dfs()->remove_vector_row(owner_id, file_id, message_id, signer_id);

    if (!res) {
        return std::unexpected(ChatError::Unknown);
    }

    message_removed_event_.publish(owner_id, file_id, message_id);
    return res;
}

std::expected<bool, ChatError> ChatManager::delete_for_me(const ActorId&     owner_id,
                                                          const std::string& file_id,
                                                          const std::string& message_id) {
    auto chat = get_chat(owner_id, file_id);
    if (!chat.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    // Channels allow only full removal: posts are public, "hide for me" is moot.
    if (chat.value().chat.chat_type.has_value() && chat.value().chat.chat_type == Chat::ChatType::Channel) {
        return std::unexpected(ChatError::NotAllowed);
    }

    auto signer_id = chat.value().my_per_chat_id.has_value() ? chat.value().my_per_chat_id.value()
                                                              : current_chat_actor_id();

    auto messages = read_chat_messages(owner_id, file_id);
    if (!messages.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    Chat::Message original;
    bool          found = false;
    for (const auto& msg : messages.value()) {
        if (msg.id == message_id) {
            original = msg;
            found    = true;
            break;
        }
    }
    if (!found) {
        return std::unexpected(ChatError::Unknown);
    }

    if (original.actor != signer_id) {
        return std::unexpected(ChatError::Unknown);
    }

    bool encryption = chat.value().chat_key.has_value();
    if (chat.value().chat.chat_type.has_value() && chat.value().chat.chat_type == Chat::ChatType::Channel) {
        encryption = false;
    }

    Chat::MessageData updated_data    = original.message;
    updated_data.deleted_for_me       = true;

    Chat::Message updated { .id        = message_id,
                            .timestamp = original.timestamp,
                            .actor     = original.actor,
                            .message   = updated_data };

    Dfs::DataSecurityData security_key;
    if (encryption) {
        security_key = Dfs::DataSecurityKey { .key = chat.value().chat_key.value() };
    }
    auto res = node->dfs()->update_vector_row(owner_id, file_id, updated, signer_id, security_key);
    if (!res) {
        return std::unexpected(ChatError::Unknown);
    }
    return res;
}

std::expected<Dfs::DirRow, ChatError> ChatManager::create_mychats() {
    auto my_chats_result = this->read_my_chats_row();
    if (my_chats_result.has_value()) {
        return my_chats_result.value();
    }

    auto chat_actor_id  = current_chat_actor_id();
    auto security_actor = Dfs::DataSecuritySelf { .my_actor = chat_actor_id };

    auto store_chats_res = node->dfs()->store_dictionary(chat_actor_id,
                                                          chat_actor_id,
                                                          CHAT_MY_CHATS_INFO,
                                                          Dfs::DataSecurity::Self,
                                                          security_actor);

    if (!store_chats_res.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    return store_chats_res.value();
}

std::expected<Dfs::DirRow, ChatError> ChatManager::read_my_chats_row() {
    {
        std::lock_guard lock(cache_mutex_);
        if (!my_chats_row_.empty()) {
            return my_chats_row_;
        }
    }

    auto chat_actor_result = current_chat_actor();
    if (!chat_actor_result.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }
    const auto& chat_actor    = chat_actor_result->get();
    const auto  chat_actor_id = chat_actor.id();

    auto rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(node->dfs()->get_db_instance(), chat_actor_id);
    if (!rows.has_value()) {
        return std::unexpected(ChatError::Unknown);
    }

    for (const auto& row : rows.value()) { // TODO: need normal search (as function)
        if (row.folder != Dfs::Basic::TEMPLATE_DICTIONARY) {
            continue;
        }

        auto from_base64 = Utils::from_base64(row.name);
        if (!from_base64.has_value()) {
            continue;
        }

        auto name_result = chat_actor.key().decrypt_self(ByteArray(from_base64.value()).toBytes());
        if (!name_result.has_value()) {
            continue;
        }

        auto name = ByteArray(name_result.value()).toString();
        if (name == CHAT_MY_CHATS_INFO) {
            std::lock_guard lock(cache_mutex_);
            my_chats_row_ = row;
            break;
        }
    }

    std::lock_guard lock(cache_mutex_);
    if (my_chats_row_.empty()) {
        return std::unexpected(ChatError::Unknown);
    }

    return my_chats_row_;
}

std::expected<Chat::Chat, ChatError> ChatManager::insert_chat_to_mychats(const Chat::Chat& chat) {
    if (!is_valid_chat_link(chat)) {
        eWarning("[Chat] Refuse to insert invalid chat row: owner={}, file={}", chat.owner_id, chat.file_id);
        return std::unexpected(ChatError::PersistenceFailed);
    }

    if (const auto existing = get_chat(chat.owner_id, chat.file_id); existing.has_value()) {
        return existing.value();
    }

    auto my_chats = this->read_my_chats_row();
    if (!my_chats.has_value()) {
        auto my_chats_result = create_mychats();
        if (!my_chats_result.has_value()) {
            return std::unexpected(ChatError::StorageUnavailable);
        }
        my_chats = my_chats_result;
    }

    auto security_actor = Dfs::DataSecuritySelf { .my_actor = current_chat_actor_id() };
    auto rows = node->dfs()->read_dictionary_rows(my_chats->actor_id, my_chats->file_id, security_actor);
    if (rows.has_value()) {
        for (const auto& [key, value] : rows.value()) {
            auto existing = Json::deserialize<Chat::Chat>(value);
            if (existing.has_value() && is_valid_chat_link(existing.value())
                && same_chat_link(existing.value(), chat)) {
                cache_chat(existing.value());
                mark_chat_priority(existing.value());
                chat_added_event_.publish(existing.value());
                return existing.value();
            }
        }
    }

    auto chat_new = chat;
    chat_new.id   = Utils::generate_random_hex(6);

    auto chat_actor_id  = current_chat_actor_id();
    auto value          = Json::serialize(chat_new);
    auto res = node->dfs()->dictionary_set_value(chat_actor_id, my_chats->file_id, chat_new.id, value,
                                                  chat_actor_id, security_actor);

    if (!res) {
        return std::unexpected(ChatError::PersistenceFailed);
    }

    mark_chat_priority(chat_new);
    cache_chat(chat_new);
    chat_added_event_.publish(chat_new);

    return chat_new;
}

std::expected<Chat::Chat, ChatError> ChatManager::update_chat_in_mychats(const Chat::Chat& chat) {
    auto my_chats = this->read_my_chats_row();
    if (!my_chats.has_value()) {
        return std::unexpected(ChatError::StorageUnavailable);
    }

    if (chat.id.empty() || !is_valid_chat_link(chat)) {
        eWarning("[Chat] Refuse to update invalid chat row: id={}, owner={}, file={}",
                 chat.id,
                 chat.owner_id,
                 chat.file_id);
        return std::unexpected(ChatError::PersistenceFailed);
    }

    auto chat_actor_id  = current_chat_actor_id();
    auto security_actor = Dfs::DataSecuritySelf { .my_actor = chat_actor_id };
    auto value          = Json::serialize(chat);
    auto res = node->dfs()->dictionary_set_value(chat_actor_id, my_chats->file_id, chat.id, value,
                                                  chat_actor_id, security_actor);

    if (!res) {
        return std::unexpected(ChatError::PersistenceFailed);
    }

    cache_chat(chat);
    chat_updated_event_.publish(chat);
    return chat;
}

std::vector<Chat::Chat> ChatManager::chats() const {
    std::lock_guard lock(cache_mutex_);
    return chats_;
}

void ChatManager::cache_chat(const Chat::Chat& chat) {
    std::lock_guard lock(cache_mutex_);
    const auto      cached = std::ranges::find_if(chats_, [&chat](const auto& current) {
        return same_chat_link(current, chat);
    });
    if (cached != chats_.end()) {
        *cached = chat;
    } else {
        chats_.push_back(chat);
    }
}

void ChatManager::schedule_pending_invite_retry() {
    if (pending_invite_timer_) {
        pending_invite_timer_->schedule_earlier(std::chrono::milliseconds(PendingInviteRetryIntervalMs));
    }
}

void ChatManager::schedule_invite_retries() {
    // Not inline: every saved actor would re-read every invite row and pending chat from disk, and a
    // startup sync saves hundreds of actors (7700 parses of one missing invite in 5 s).
    if (!invite_retries_scheduled_.exchange(true) && invite_retries_timer_) {
        invite_retries_timer_->schedule_after(std::chrono::seconds(1));
    }
}

void ChatManager::retry_pending_invites() {
    const auto              now         = steady_now_ms();
    bool                    has_pending = false;
    std::vector<Chat::Chat> pending;
    for (auto& chat : this->chats()) {
        if (!chat.invite_pending || !chat.peer_chat_main_id.has_value()) {
            continue;
        }
        if (reconcile_peer_join(chat)) {
            update_chat_in_mychats(chat);
            continue;
        }
        has_pending = true;
        std::lock_guard lock(invite_retry_mutex_);
        const auto      last_retry = pending_invite_retry_ms_.find(chat.id);
        if (last_retry != pending_invite_retry_ms_.end() && now - last_retry->second < PendingInviteRetryIntervalMs) {
            continue;
        }
        pending_invite_retry_ms_[chat.id] = now;
        pending.push_back(chat);
    }

    for (auto& chat : pending) {
        auto invite_result = invite(chat);
        if (!invite_result.has_value()) {
            continue;
        }

        invite_result->invite_pending = true;
        if (invite_result->invite_file_id != chat.invite_file_id) {
            auto update_result = update_chat_in_mychats(invite_result.value());
            if (!update_result.has_value()) {
                eWarning("[Chat] Pending invite retry for {} could not be saved", chat.file_id);
            }
        }
    }

    if (has_pending) {
        schedule_pending_invite_retry();
    }
}

bool ChatManager::accept_peer_join(Chat::Chat& chat, const Chat::Message& message) {
    if (message.message.type != Chat::MessageType::Join || !message.message.data.has_value()
        || !chat.peer_chat_main_id.has_value()) {
        return false;
    }

    auto join = Json::deserialize<Chat::MessageJoinData>(message.message.data.value());
    if (!join.has_value() || message.actor != join->per_chat.id()) {
        return false;
    }

    auto peer_main = node->actor_index()->read_actor(chat.peer_chat_main_id.value());
    if (!peer_main.has_value()) {
        return false;
    }

    auto bind_data = ByteArray(join->per_chat.key().public_key()).toBytes();
    auto verify    = peer_main->key().verify(bind_data, join->bind_signature);
    if (!verify.has_value() || !verify.value()) {
        return false;
    }

    chat.peer_per_chat       = join->per_chat;
    chat.peer_bind_signature = join->bind_signature;
    chat.invite_pending      = false;
    chat.invite_file_id.reset();
    std::lock_guard lock(invite_retry_mutex_);
    pending_invite_retry_ms_.erase(chat.id);
    return true;
}

bool ChatManager::reconcile_peer_join(Chat::Chat& chat) {
    auto messages = read_chat_messages(chat.owner_id, chat.file_id, false);
    if (!messages.has_value()) {
        return false;
    }

    return std::any_of(messages->cbegin(), messages->cend(), [this, &chat](const auto& message) {
        return accept_peer_join(chat, message);
    });
}

void ChatManager::retry_received_invites() {
    if (!activated_) {
        return;
    }

    const auto chat_actor_id = current_chat_actor_id();
    if (chat_actor_id.is_zero()) {
        return;
    }
    auto dir_rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(node->dfs()->get_db_instance(), chat_actor_id);
    if (!dir_rows.has_value()) {
        return;
    }
    for (const auto& dir_row : dir_rows.value()) {
        parse_invite(chat_actor_id, dir_row);
    }
}

bool ChatManager::ensure_chat_join(Chat::Chat& chat) {
    if (!is_recipient(chat)) {
        chat.sync_state = Chat::SyncState::Ready;
        return true;
    }

    auto messages = read_chat_messages(chat.owner_id, chat.file_id, false);
    if (!messages.has_value()) {
        chat.sync_state = Chat::SyncState::LoadingHistory;
        node->dfs()->refresh_actors({ chat.owner_id });
        node->dfs()->request_file(chat.owner_id, chat.file_id);
        update_chat_in_mychats(chat);
        return false;
    }

    // One Join per member and chat: its id comes from the chat and the member, so a retry finds it
    const auto join_id =
        Utils::calculate_hash(chat.owner_id.to_string() + chat.file_id + chat.my_per_chat_id->to_string())
            .substr(0, 12);
    const auto existing = std::find_if(messages->cbegin(), messages->cend(), [&join_id](const auto& message) {
        return message.id == join_id;
    });
    if (existing == messages->cend()) {
        auto my_per_chat = node->account_controller()->current_profile().get_actor(chat.my_per_chat_id.value());
        auto chat_main   = current_chat_actor();
        if (!my_per_chat.has_value() || !chat_main.has_value()) {
            chat.sync_state = Chat::SyncState::Error;
            update_chat_in_mychats(chat);
            return false;
        }

        auto bind_data = ByteArray(my_per_chat->get().key().public_key()).toBytes();
        auto bind      = chat_main->get().key().sign(bind_data);
        if (!bind.has_value()) {
            chat.sync_state = Chat::SyncState::Error;
            update_chat_in_mychats(chat);
            return false;
        }

        Chat::MessageJoinData join_data { .per_chat = my_per_chat->get().to_public(), .bind_signature = bind.value() };
        auto message_data = Chat::MessageData { .type = Chat::MessageType::Join, .data = Json::serialize(join_data) };
        auto message = Chat::Message { .id = join_id, .actor = chat.my_per_chat_id.value(), .message = message_data };
        chat.sync_state = Chat::SyncState::Joining;
        auto result     = add_new_message(chat.owner_id, chat.file_id, message);
        if (!result.has_value() || !result.value()) {
            update_chat_in_mychats(chat);
            return false;
        }
    }

    chat.sync_state = Chat::SyncState::Ready;
    return update_chat_in_mychats(chat).has_value();
}

Chat::SyncState ChatManager::chat_sync_state(const ActorId& owner_id, const std::string& file_id) {
    auto chat = get_chat(owner_id, file_id);
    if (!chat.has_value()) {
        return Chat::SyncState::Error;
    }
    return chat->sync_state.value_or(Chat::SyncState::Ready);
}

void ChatManager::mark_chat_priority(const Chat::Chat& chat) {
    node->dfs()->add_priority_file_link({ chat.owner_id, chat.file_id });
    if (chat.peer_chat_main_id.has_value()) {
        node->dfs()->add_priority_actor(chat.peer_chat_main_id.value());
    }
}

std::optional<Chat::Chat> ChatManager::get_chat(const ActorId& owner_id, const std::string& file_id) {
    std::lock_guard lock(cache_mutex_);
    for (const auto& chat : chats_) {
        if (chat.owner_id == owner_id && chat.file_id == file_id) {
            return chat;
        }
    }

    return std::nullopt;
}

void ChatManager::update_dfs_files() {
    for (const auto& chat : this->chats()) {
        node->dfs()->request_file(chat.owner_id, chat.file_id);
    }
}

bool ChatManager::parse_invite(const ActorId& owner_id, const Dfs::DirRow& dir_row) {
    if (dir_row.folder != CHAT_DAPP_INVITE_FOLDER) {
        return false;
    }

    if (dir_row.state == Dfs::FileState::Removed) {
        return false;
    }

    if (!dir_row.encryption) {
        return false;
    }

    auto encrypted = Dfs::Tables::DirsFile::ActorSpace::get_file_content(owner_id, dir_row.file_id);
    if (!encrypted.has_value()) {
        // The caller may hold a stale row: a handled invite has its content removed and its row
        // cleared, and fetching it again from that old copy repeated every 30 s for every invite
        // ever received (the peer still has the file, so it came back and was handled again).
        auto current = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->get_db_instance(),
                                                                     owner_id,
                                                                     dir_row.file_id);
        if (!current.has_value() || current->folder != CHAT_DAPP_INVITE_FOLDER || current->hash.empty()) {
            return false;
        }
        eWarning("[Chat] parse_invite {}: no file content", dir_row.file_id);
        // The dir row is known but the file never arrived (interrupted first sync);
        // re-request it, `downloaded` will re-run parse_invite on arrival.
        node->dfs()->request_file(owner_id, dir_row.file_id);
        return false;
    }

    const auto& from_id  = dir_row.actor_id;
    auto recipient_result = this->node->account_controller()->current_profile().get_actor(owner_id);
    if (!recipient_result.has_value()) {
        eWarning("[Chat] parse_invite {}: recipient {} not in profile", dir_row.file_id, owner_id);
        return false;
    }
    const auto& recipient = recipient_result->get();

    auto from_actor_result = this->node->actor_index()->read_actor(from_id);
    if (!from_actor_result.has_value()) {
        eWarning("[Chat] parse_invite {}: sender {} not in actor index", dir_row.file_id, from_id);
        return false;
    }
    auto from_actor = from_actor_result.value();

    auto content = decrypt_actor_file(owner_id, dir_row.file_id, encrypted.value(), recipient, from_actor);
    if (!content.has_value()) {
        eWarning("[Chat] parse_invite {}: decrypt failed (from {})", dir_row.file_id, from_id);
        return false;
    }
    auto chat_invite = Json::deserialize<Chat::ChatInvite>(content.value());
    if (!chat_invite.has_value()) {
        eWarning("[Chat] parse_invite {}: deserialize failed", dir_row.file_id);
        return false;
    }

    // A retried invite must not create another derived per-chat actor. Check the
    // stable chat link before changing the local profile.
    if (get_chat(chat_invite->owner_id, chat_invite->file_id).has_value()) {
        this->node->dfs()->remove_stored_file(owner_id, dir_row.file_id);
        return true;
    }

    // Invite is signed by the sender's per-chat actor, so the DFS author must match
    // the per_chat claimed in the payload, not chat_main.
    if (dir_row.actor_id != chat_invite->sender_per_chat.id()) {
        eWarning("[Chat] parse_invite {}: author {} != payload per_chat {}",
                 dir_row.file_id,
                 dir_row.actor_id,
                 chat_invite->sender_per_chat.id());
        return false;
    }

    // Verify per_chat ↔ chat_main bind: signed by chat_main, resolved from actor index.
    auto sender_chat_main = this->node->actor_index()->read_actor(chat_invite->sender_chat_main_id);
    if (!sender_chat_main.has_value()) {
        eWarning("[Chat] parse_invite {}: sender chat_main {} not in actor index",
                 dir_row.file_id,
                 chat_invite->sender_chat_main_id);
        return false;
    }
    auto bind_data = ByteArray(chat_invite->sender_per_chat.key().public_key()).toBytes();
    auto verify    = sender_chat_main->key().verify(bind_data, chat_invite->bind_signature);
    if (!verify.has_value() || !verify.value()) {
        eWarning("[Chat] parse_invite {}: bind signature verify failed", dir_row.file_id);
        return false;
    }

    // Create my per_chat actor — derived from seed with chat_key as label.
    auto my_per_chat = node->account_controller()->create_actor(
        ActorId(), Utils::to_hex(ByteArray(chat_invite->chat_key).toBytes()), ActorType::User);
    if (my_per_chat.empty()) {
        eWarning("[Chat] parse_invite {}: create per_chat actor failed", dir_row.file_id);
        return false;
    }

    auto chat =
        Chat::Chat { .id                  = "",
                     .owner_id            = chat_invite->owner_id,
                     .file_id             = chat_invite->file_id,
                     .chat                = Chat::ChatData { .chat_type = chat_invite->chat_type,
                                                              .peer_id  = chat_invite->sender_chat_main_id },
                     .chat_key            = chat_invite->chat_key,
                     .my_per_chat_id      = my_per_chat.id(),
                     .peer_chat_main_id   = chat_invite->sender_chat_main_id,
                     .peer_per_chat       = chat_invite->sender_per_chat,
                     .peer_bind_signature = chat_invite->bind_signature,
                     .sync_state          = Chat::SyncState::LoadingHistory };

    // TODO: check if myself == myself? if i have ~ devices

    auto mychats_insert_result = this->insert_chat_to_mychats(chat);
    if (!mychats_insert_result.has_value()) {
        return false;
    }

    auto invite_removed = this->node->dfs()->remove_stored_file(owner_id, dir_row.file_id);
    if (!invite_removed.has_value()) {
        eWarning("[Chat] Failed to remove processed invite {}:{}", owner_id, dir_row.file_id);
    }

    // The history arrives first; then ensure_chat_join writes the Join that carries my per_chat key
    // and bind, so the sender learns who I am and stops sending the invite again.
    chat = mychats_insert_result.value();
    mark_chat_priority(chat);
    node->dfs()->refresh_actors({ chat.owner_id });
    node->dfs()->request_file(chat.owner_id, chat.file_id);
    ensure_chat_join(chat);

    auto custom = ThothCustom { .ignored = { chat.my_per_chat_id.value_or(current_chat_actor_id()) } };
    node->thoth_manager()->add_thoth_record(chat.owner_id, chat.file_id, Json::serialize(custom));

    return true;
}
