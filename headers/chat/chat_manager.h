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

#pragma once

#include <extrachain_global.h>
#include <expected>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "chain/actor.h"
#include "chain/actor_id.h"
#include "chat/chat.h"
#include "chat/chat_folders.h"
#include "chat/chat_profile.h"
#include "chat/message.h"
#include "dfs/dfs_utils.h"
#include "dfs/dfs_vector.h"
#include "runtime/event.h"

static const std::string CHAT_DAPP_FOLDER        = ":DApp:Chat";
static const std::string CHAT_DAPP_INVITE_FOLDER = ":DApp:Chat:Invite";

static const std::string CHAT_MY_CHATS_INFO = "MyChatsInfo";
// Keep the legacy vector name for existing node bootstrap and stored data.
static const std::string CHAT_MY_CHATS      = "MyChats";
static const std::string CHAT_PROFILE       = "ChatProfile";
static const std::string CHAT_FOLDERS       = "ChatFolders";
static const std::string CHAT_SERVICE_ACTOR = "46710a2d823c23db9fc2ac01e0f84212a8128373";

namespace ExtraChain::Core {
    class ExtraChainNode;
    class DeadlineTask;
}

class EXTRACHAIN_EXPORT ChatManager {
public:
    using ChatEvent    = ExtraChain::Core::Event<const Chat::Chat &>;
    using MessageEvent = ExtraChain::Core::Event<const ActorId &, const std::string &, const Chat::Message &>;
    using MessageRemovedEvent = ExtraChain::Core::Event<const ActorId &, const std::string &, const std::string &>;

private:
    ExtraChain::Core::ExtraChainNode *node;
    ExtraChain::Core::Event<>         chats_loaded_event_;
    ChatEvent                         chat_added_event_;
    ChatEvent                         chat_updated_event_;
    MessageEvent                      message_added_event_;
    MessageRemovedEvent               message_removed_event_;

public:
    ChatManager(ExtraChain::Core::ExtraChainNode *node);

    [[nodiscard]] ExtraChain::Core::Event<> &chats_loaded_event() noexcept;
    [[nodiscard]] ChatEvent                 &chat_added_event() noexcept;
    [[nodiscard]] ChatEvent                 &chat_updated_event() noexcept;
    [[nodiscard]] MessageEvent              &message_added_event() noexcept;
    [[nodiscard]] MessageRemovedEvent       &message_removed_event() noexcept;

    void on_file_downloaded(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void on_vector_row_added(const ActorId &owner_id, const Dfs::DirRow &dir_row, const DbRow &row);
    void on_vector_row_removed(const ActorId &owner_id, const Dfs::DirRow &dir_row, const DbRow &row);
    // An invite row can arrive after the startup sync: it is parsed as soon as it is added
    void on_file_added(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    // A peer's chat_main or per-chat actor became known: pending and received invites are tried again
    void on_actor_saved(const ActorId &actor_id);
    // Back online: the chat list is read again and received invites are tried again
    void on_connection_changed(bool connected);
    // Stops the invite retry timers before the runtime stops
    void prepare_shutdown();

    void              set_mode(ChatMode mode);
    ChatMode          mode() const;
    bool              activated() const;
    // Ensures chat actor exists and scans pending invites. Idempotent.
    std::expected<void, ChatError> activate();

    std::expected<Chat::Chat, ChatError> create_chat(bool encryption = true);
    std::expected<Chat::Chat, ChatError> create_myself();
    // False while MyChats is known from the dirs but not downloaded: no chat may be created then
    bool my_chats_ready_for_write();
    std::expected<Chat::Chat, ChatError> create_dialogue(ActorId with);
    std::expected<Chat::Chat, ChatError> invite(const Chat::Chat &chat);

    ChatProfile &profile() { return profile_; }
    ChatFolders &folders() { return folders_; }

    ActorId my_chat_main_id();

    std::expected<Chat::Chat, ChatError> create_channel(const std::string &name = "");
    std::expected<Chat::Chat, ChatError> subscribe_channel(const ActorId &owner_id, const std::string &file_id);
    std::expected<std::vector<Chat::ChannelInfo>, ChatError> read_channels();
    std::optional<std::string>           get_channel_name(const Chat::Chat &chat);
    bool                                 set_channel_name(const Chat::Chat &chat, const std::string &name);

    std::expected<std::vector<Chat::Chat>, ChatError>    read_chats();
    // Last chat list produced by read_chats() (empty before the first read).
    std::vector<Chat::Chat>                              chats() const;
    std::expected<std::vector<Chat::Message>, ChatError> read_chat_messages(const ActorId     &owner_id,
                                                                            const std::string &file_id,
                                                                            bool               quick = false);
    std::expected<Chat::Message, ChatError> read_last_message(const ActorId &owner_id, const std::string &file_id);

    std::expected<Dfs::DirRow, ChatError> read_my_chats_row();

    std::expected<bool, ChatError> add_new_message(const ActorId       &owner_id,
                                                   const std::string   &file_id,
                                                   const Chat::Message &message);

    std::expected<bool, ChatError> add_new_message_text(const ActorId           &owner_id,
                                                        const std::string       &file_id,
                                                        const Chat::MessageText &message_text);
    // Refused with StorageUnavailable until the chat is Ready (see Chat::SyncState)
    std::expected<Chat::SendResult, ChatError> send_text_message(const ActorId           &owner_id,
                                                                 const std::string       &file_id,
                                                                 const Chat::MessageText &message_text);
    Chat::SyncState chat_sync_state(const ActorId &owner_id, const std::string &file_id);

    std::expected<bool, ChatError> add_new_message_created(const ActorId &owner_id, const std::string &file_id);

    std::expected<bool, ChatError> add_new_message_invite(const ActorId     &owner_id,
                                                          const std::string &file_id,
                                                          const ActorId     &actor);
    std::expected<bool, ChatError> add_new_message_joined(const ActorId     &owner_id,
                                                          const std::string &file_id,
                                                          const ActorId     &actor);
    std::expected<bool, ChatError> add_gif_message(const ActorId           &owner_id,
                                                   const std::string       &file_id,
                                                   const Chat::MessageText &message_text);

    std::expected<bool, ChatError> add_image_message(const ActorId           &owner_id,
                                                     const std::string       &file_id,
                                                     const Chat::MessageText &message_text);

    std::expected<bool, ChatError> add_video_message(const ActorId           &owner_id,
                                                     const std::string       &file_id,
                                                     const Chat::MessageText &message_text);

    std::expected<bool, ChatError> add_audio_message(const ActorId           &owner_id,
                                                     const std::string       &file_id,
                                                     const Chat::MessageText &message_text);

    std::expected<bool, ChatError> add_file_message(const ActorId           &owner_id,
                                                    const std::string       &file_id,
                                                    const Chat::MessageText &message_text);

    std::expected<bool, ChatError> edit_message(const ActorId     &owner_id,
                                                const std::string &file_id,
                                                const std::string &message_id,
                                                const std::string &new_text);

    std::expected<bool, ChatError> remove_message(const ActorId     &owner_id,
                                                  const std::string &file_id,
                                                  const std::string &message_id);

    std::expected<bool, ChatError> delete_for_me(const ActorId     &owner_id,
                                                  const std::string &file_id,
                                                  const std::string &message_id);

    std::optional<Chat::Chat> get_chat(const ActorId &owner_id, const std::string &file_id);

    void update_dfs_files();

private:
    // Chat vector + peer chat_main go into the DFS priority set so the download
    // queue keeps exactly our interests fresh (messages, profiles, avatars).
    void                                  mark_chat_priority(const Chat::Chat &chat);
    bool                                  publish_channel(const Chat::Chat &chat, const std::string &name);
    std::expected<Dfs::DirRow, Dfs::DfsError> channels_vector_row();
    std::expected<Dfs::DirRow, ChatError> create_mychats();
    std::expected<Chat::Chat, ChatError>  insert_chat_to_mychats(const Chat::Chat &chat);
    std::expected<Chat::Chat, ChatError>  update_chat_in_mychats(const Chat::Chat &chat);
    void                                  retry_pending_invites();
    void                                  schedule_pending_invite_retry();
    void                                  retry_received_invites();
    // Coalesces the invite retries for bursts of saved actors (a startup sync saves hundreds)
    void                                  schedule_invite_retries();
    bool                                  accept_peer_join(Chat::Chat &chat, const Chat::Message &message);
    bool                                  reconcile_peer_join(Chat::Chat &chat);
    bool                                  ensure_chat_join(Chat::Chat &chat);
    bool                                  parse_invite(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    ActorId                               current_chat_actor_id();
    std::expected<std::reference_wrapper<const Actor<KeyPrivate>>, ChatError> current_chat_actor();

    void                    cache_chat(const Chat::Chat &chat);
    mutable std::mutex      cache_mutex_;
    std::vector<Chat::Chat> chats_;
    // Chat owner-actors already sent a targeted dirs-sync this session (see read_chats):
    // without it, chat vectors have no dir_row after a from-scratch import.
    std::set<ActorId>       dirs_refreshed_actors_;
    // When each pending invite (by chat id) was last sent again
    std::mutex                                       invite_retry_mutex_;
    std::unordered_map<std::string, std::int64_t>    pending_invite_retry_ms_;
    std::shared_ptr<ExtraChain::Core::DeadlineTask>  pending_invite_timer_;
    std::shared_ptr<ExtraChain::Core::DeadlineTask>  invite_retries_timer_;
    std::atomic_bool                                 invite_retries_scheduled_ { false };
    std::atomic_int64_t                              reconnect_recovery_last_ms_ { 0 };
    std::atomic<ChatMode>   mode_      = ChatMode::Enabled;
    std::atomic_bool        activated_ = false;
    Dfs::DirRow             my_chats_row_;
    ChatProfile             profile_ { this };
    ChatFolders             folders_ { this };

    friend class ChatFolders;
    friend class ChatProfile;
};
