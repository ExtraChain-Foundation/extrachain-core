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

#include <QObject>
#include <QTimer>

#include <extrachain_global.h>

#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "chat/secret_flood.h"
#include "chat/secret_invite.h"
#include "chat/secret_route.h"
#include "chat/secret_store.h"

class ExtraChainNode;
struct NetworkPackageStorage;
struct CustomMessage;

// What the secret chat device reports to the application. Ids are hex: `invite` names an
// invitation, `chat` a chat (the identity key of the other side), `peer` the chat_main id of the
// other side, `mid` a message.
struct SecretChatNotice {
    enum class Kind {
        InviteReceived, // someone invites us: accept_invite or decline_invite
        InviteExpired,  // our invitation got no answer in time
        ChatStarted,    // a chat is open: we took an invitation or ours was taken
        Message,
        Delivered,
        Read,
        Failed,     // not delivered yet: the other side is away, the message waits for it
        GaveUp,     // still not delivered after a day: dropped
        PeerOnline, // the other side answers again
        PeerAway,   // the other side stopped answering
    };

    Kind          kind = Kind::Message;
    std::string   invite;
    std::string   peer;
    std::string   chat;
    std::string   mid;
    std::string   text;
    std::string   topic;     // Message: where the sender wrote it
    std::uint32_t ttl_s = 0; // Message: seconds until it is deleted, 0: kept
    std::uint64_t sent_at = 0;
};

// Secret chats on the network.
//
// A signed-in profile runs one device whose chats live in memory only and reach the other side
// only while both are online. A chat starts with an invitation to the other side's chat_main,
// delivered by broadcast like every envelope (see secret_flood.h). A full node also runs a router
// for devices that use one (secret_route.h); no device does yet.
//
// Not thread safe: call it on the thread of this object; notices come on the same thread.
class EXTRACHAIN_EXPORT SecretChatService : public QObject {
    Q_OBJECT

public:
    explicit SecretChatService(ExtraChainNode *node);
    ~SecretChatService() override;

    // The device of the signed-in profile; its identity comes from the profile seed. With a key of
    // this device the chats and their history are kept on disk under it (see SecretStore) and come
    // back after a restart; without one everything lives in memory only.
    bool start_client(std::optional<SecretChat::Key32> storage_key = std::nullopt);
    void stop_client();
    // Removes everything kept on disk for the signed-in profile (logout, wipe)
    void wipe_storage();
    bool client_running() const;

    void set_notice_handler(std::function<void(const SecretChatNotice &)> handler);

    // Invites the owner of a chat_main actor; returns the invitation id. It is sent again at growing
    // pauses until it is taken or expires.
    std::expected<std::string, SecretChat::Error> invite(const std::string &peer_chat_main);
    void                                          cancel_invite(const std::string &invite);
    std::expected<std::string, SecretChat::Error> accept_invite(const std::string &invite);
    void                                          decline_invite(const std::string &invite);

    std::expected<std::string, SecretChat::Error> send_text(const std::string &chat, const std::string &text,
                                                            std::uint32_t ttl_s = 0, const std::string &topic = {});
    // Look for the other side now instead of at the next probe
    std::expected<void, SecretChat::Error> retry(const std::string &chat);
    // A message that has not reached the other side yet never will: taken out of the queue
    bool                                   cancel(const std::string &chat, const std::string &mid);
    // Messages of a chat still waiting for the other side (hex ids, as send_text gave them)
    std::vector<std::string>               waiting(const std::string &chat) const;
    void                                   end_chat(const std::string &chat);
    // History of a chat as the application shapes it, kept with the chat when there is a store
    bool                                   put_history(const std::string &chat, const SecretChat::Bytes &data);
    std::optional<SecretChat::Bytes>       history(const std::string &chat) const;

    std::vector<std::string>   chats() const;
    std::string                peer_of(const std::string &chat) const;
    bool                       is_away(const std::string &chat) const;
    std::optional<std::string> safety_number(const std::string &chat) const;

    bool                    router_running() const;
    SecretChat::RouterStats router_stats() const;

    static std::string                      to_hex(std::span<const std::uint8_t> bytes);
    static std::optional<SecretChat::Bytes> from_hex(const std::string &hex);

private:
    struct OutgoingInvite {
        std::string              peer;
        SecretChat::SignedPreKey prekey;
        std::uint64_t            created   = 0;
        std::uint64_t            next_send = 0;
        std::uint32_t            sends     = 0;
    };

    void on_custom(const std::string &connection, const std::string &app, const std::string &data);
    void on_socket(const std::string &ip, const std::string &connection);
    void on_timer();
    void on_event(const SecretChat::Event &event);
    void on_invite(std::span<const std::uint8_t> sealed);
    bool send_invite(OutgoingInvite &invite, std::uint64_t now);
    void drop_invites_with(const std::string &peer);
    void save_peers() const;
    std::filesystem::path store_dir() const;
    void send_route(const std::string &connection, const SecretChat::Bytes &data);
    void broadcast(const SecretChat::Bytes &data);
    void deliver_local(const SecretChat::Bytes &data);
    void notify(SecretChatNotice notice) const;
    void log_abuse(const std::string &connection, std::string_view what);
    std::optional<SecretChat::ChatId> chat_id(const std::string &chat) const;
    static std::uint64_t now_ms();

    ExtraChainNode                                   *node_;
    QTimer                                            timer_;
    std::unique_ptr<SecretChat::Router>               router_;
    std::unique_ptr<SecretChat::FloodClient>          client_;
    std::unique_ptr<SecretChat::SecretStore>          store_;
    SecretChat::IdentityKeys                          identity_ {};
    std::map<std::string, OutgoingInvite>             outgoing_;
    std::map<std::string, SecretChat::Invite>         incoming_;
    std::set<std::string>                             seen_invites_;
    std::map<std::string, std::string>                peers_;
    std::map<std::string, std::uint64_t>              abuse_logged_;
    std::map<std::string, std::uint64_t>              key_requests_;
    std::function<void(const SecretChatNotice &)>     notice_handler_;
};
