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
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "chat/secret_flood.h"
#include "chat/secret_invite.h"
#include "chat/secret_store.h"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/strand.hpp>
#include <boost/signals2/connection.hpp>

namespace ExtraChain::Core {
    class ExtraChainNode;
    class PeriodicTask;
} // namespace ExtraChain::Core
struct NetworkPackageStorage;
struct CustomMessage;

// What the secret chat device reports to the application. Ids are hex: `invite` names an
// invitation, `chat` a chat (the identity key of the other side), `peer` the chat_main id of the
// other side, `mid` a message. Every notice about a person carries `peer`.
struct SecretChatNotice {
    enum class Kind {
        InviteReceived, // someone invites us: accept_invite or decline_invite
        InviteExpired,  // an invitation got no answer in time, or a chat with that person opened
        ChatStarted,    // a chat is open: we took an invitation or ours was taken
        Message,        // kept in the inbox until clear_inbox
        Delivered,
        Read,
        Failed,     // not delivered yet (the other side is away, or our invitation got no answer):
                    // the message waits for it
        GaveUp,     // still not delivered after a day: dropped
        PeerOnline, // the other side answers again
        PeerAway,   // the other side stopped answering
        KeyChanged, // the other side's identity key changed: `chat` is the new chat, `text` the old one,
                    // which is gone; what waited in it went on in the new one with the same ids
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
// A signed-in profile runs one device. A chat starts with an invitation to the other side's
// chat_main, delivered by broadcast like every envelope (see secret_flood.h); the answer carries a
// signature by the invited chat_main, checked before the chat is taken.
//
// The application addresses a person by chat_main id (send_to_peer): a message gets its id at once
// and waits in a queue of that person until a chat is open, then goes into it with the same id.
// A message that arrives is kept in the inbox before it is acknowledged, so "delivered" never comes
// before the message is stored; the application moves it into its history and clears it.
//
// Not thread safe: call it through post(), which runs the work on the service's own strand of the
// node runtime; notices come on that strand too.
class EXTRACHAIN_EXPORT SecretChatService {
public:
    explicit SecretChatService(ExtraChain::Core::ExtraChainNode *node);
    ~SecretChatService();
    SecretChatService(const SecretChatService &)            = delete;
    SecretChatService &operator=(const SecretChatService &) = delete;

    // Runs work on the service's strand; dropped once the service is going away
    void post(std::function<void()> work);
    // Whether the caller already runs on the service's strand
    bool on_strand() const;

    // The device of the signed-in profile; its identity comes from the profile seed. With a key of
    // this device the chats, queues, inbox and histories are kept on disk under it (see SecretStore)
    // and come back after a restart; without one everything lives in memory only.
    bool start_client(std::optional<SecretChat::Key32> storage_key = std::nullopt);
    void stop_client();
    // Removes everything kept on disk for the signed-in profile (logout, wipe)
    void wipe_storage();
    bool client_running() const;

    void set_notice_handler(std::function<void(const SecretChatNotice &)> handler);

    // Invites the owner of a chat_main actor; returns the invitation id. It is sent again at growing
    // pauses until it is taken or expires (when the other side's key is not here yet, as soon as it is).
    std::expected<std::string, SecretChat::Error> invite(const std::string &peer_chat_main);
    void                                          cancel_invite(const std::string &invite);
    std::expected<std::string, SecretChat::Error> accept_invite(const std::string &invite);
    void                                          decline_invite(const std::string &invite);

    // A text for a person; returns its message id at once. With a chat open it goes into the chat;
    // otherwise it waits in that person's queue (at most 100), an invitation goes out unless one is
    // pending (or theirs is taken), and once the chat opens the queue follows in order with the same
    // ids. An invitation unanswered for a while reports the queued messages as Failed; they stay
    // queued, and the invitation keeps going out at the longest pause while anything waits.
    // `mid`: the id the caller gave the message (16 hex digits), used in the queue and in the chat;
    // a new one when empty. An id already queued for this person or used in the open chat is refused
    // (DuplicateId) and nothing is sent, so handing the same message over again is harmless.
    std::expected<std::string, SecretChat::Error> send_to_peer(const std::string &peer_chat_main, const std::string &text,
                                                               std::uint32_t ttl_s, const std::string &topic,
                                                               const std::string &mid = {});
    // A message that has not reached the other side yet never will (from either queue)
    bool                                          cancel_message(const std::string &peer_chat_main, const std::string &mid);
    // Ids of the messages for a person not delivered yet, in both queues
    std::vector<std::string>                      waiting_for_peer(const std::string &peer_chat_main) const;
    // Look for the person now: probe the open chat, or send the invitation again (a new one when
    // there is none), at the short pauses again as if it were new
    std::expected<void, SecretChat::Error>        retry_peer(const std::string &peer_chat_main);
    // Something of this person came in by another way just now (a fresh message in an ordinary
    // chat): they are online. What waits for them is tried at once instead of at the next probe or
    // resend of the invitation; at most once every PeerActiveEveryMs per person.
    void                                          peer_active(const std::string &peer_chat_main);
    // The person asked to start over: the open chat with them ends (its session and saved record;
    // their history stays), what still waited in it goes back to their queue as it was written,
    // with the same ids, and they are invited again (an invitation of theirs waiting is taken
    // instead). Without an open chat it only invites again.
    std::expected<void, SecretChat::Error>        restart_peer(const std::string &peer_chat_main);
    // Read receipts for messages of this person that were opened here (hex ids as in Message
    // notices); UnknownChat when no chat with them is open
    std::expected<void, SecretChat::Error>        mark_read(const std::string &peer_chat_main, const std::vector<std::string> &mids);
    // The open chat with a person, empty when there is none
    std::string                                   chat_of(const std::string &peer_chat_main) const;

    // Messages received and not yet taken by the application (Kind::Message, with peer and chat)
    std::vector<SecretChatNotice> inbox() const;
    void                          clear_inbox(const std::vector<std::string> &mids);

    // History of the conversation with a person as the application shapes it. Kept by person, not
    // by chat, so it outlives a chat that ends or is replaced after a key change.
    bool                                                   put_peer_history(const std::string &peer_chat_main,
                                                                            const SecretChat::Bytes &data);
    std::vector<std::pair<std::string, SecretChat::Bytes>> peer_histories() const;
    void                                                   remove_peer_history(const std::string &peer_chat_main);

    // By chat
    std::expected<std::string, SecretChat::Error> send_text(const std::string &chat, const std::string &text,
                                                            std::uint32_t ttl_s = 0, const std::string &topic = {});
    // Look for the other side now instead of at the next probe
    std::expected<void, SecretChat::Error> retry(const std::string &chat);
    // A message that has not reached the other side yet never will: taken out of the queue
    bool                                   cancel(const std::string &chat, const std::string &mid);
    // Messages of a chat still waiting for the other side (hex ids, as send_text gave them)
    std::vector<std::string>               waiting(const std::string &chat) const;
    // Ends a chat; the history of the person stays
    void                                   end_chat(const std::string &chat);

    std::vector<std::string>   chats() const;
    std::string                peer_of(const std::string &chat) const;
    bool                       is_away(const std::string &chat) const;
    std::optional<std::string> safety_number(const std::string &chat) const;
    std::optional<std::vector<std::string>> safety_emoji(const std::string &chat) const;
    // Our secret chat identity key (hex), the one a chat with us is named by on the other side: what
    // a QR code hands over in person so the other side can check it. Empty until the device runs.
    std::string identity_key() const;

    // Tests only (the application's test bridge): act as if no node were connected, so nothing goes
    // out or comes in; and a shorter life for our invitations (0: the usual 15 minutes)
    void set_test_offline(bool offline);
    void set_test_invite_lifetime(std::uint64_t ms);

    static std::string                      to_hex(std::span<const std::uint8_t> bytes);
    static std::optional<SecretChat::Bytes> from_hex(const std::string &hex);

private:
    // A message for a person with no chat open yet
    struct Queued {
        SecretChat::MessageId mid {};
        std::string           text;
        std::string           topic;
        std::uint32_t         ttl_s   = 0;
        std::uint64_t         created = 0;
        bool                  failed  = false; // reported as Failed already
    };

    void on_custom(const std::string &app, const std::string &data, const std::string &owner);
    void on_socket(const std::string &ip, const std::string &connection);
    void on_timer();
    void on_event(const SecretChat::Event &event);
    // Whether the invitation opened here (see FloodClientConfig::on_invite)
    bool on_invite(std::span<const std::uint8_t> sealed);
    bool admit_chat(const SecretChat::Event &event);
    void invitation_taken(const std::string &invite, const SecretChat::ChatId &chat);
    void chat_started(const std::string &peer, const std::string &chat, const std::string &invite);
    std::expected<void, SecretChat::Error> reach(const std::string &peer);
    void reach_waiting(std::uint64_t now);
    void drain_queue(const std::string &peer);
    void expire_queues(std::uint64_t now);
    void expire_outgoing(std::uint64_t now);
    // Tell the client the device is connected; when it was not, invite again whoever has messages
    // reported failed (connected_again)
    void connect_client(std::uint64_t now);
    void connected_again();
    bool send_invite(SecretChat::OutgoingInvite &invite, std::uint64_t now);
    void forget_invite(const std::string &invite);
    void drop_invites_with(const std::string &peer);
    bool valid_peer(const std::string &peer) const;
    void save_peers() const;
    void save_outgoing() const;
    void save_seen() const;
    void save_queue(const std::string &peer) const;
    void save_inbox() const;
    void run_deferred();
    std::filesystem::path store_dir() const;
    bool                  offline() const;
    std::uint64_t         invite_lifetime() const;
    void broadcast(const SecretChat::Bytes &data);
    void notify(SecretChatNotice notice) const;
    std::optional<SecretChat::ChatId> chat_id(const std::string &chat) const;
    static std::optional<SecretChat::MessageId> message_id(const std::string &mid);
    static std::uint64_t now_ms();

    // Work runs only while alive; the destructor waits for running work before it clears the flag
    struct Life {
        std::mutex mutex;
        bool       alive = true;
    };
    ExtraChain::Core::ExtraChainNode                     *node_;
    boost::asio::strand<boost::asio::any_io_executor>     strand_;
    std::shared_ptr<Life>                                 life_;
    std::shared_ptr<ExtraChain::Core::PeriodicTask>       timer_;
    std::vector<boost::signals2::scoped_connection>       connections_;
    std::unique_ptr<SecretChat::FloodClient>          client_;
    std::unique_ptr<SecretChat::SecretStore>          store_;
    SecretChat::IdentityKeys                          identity_ {};
    // Ours (kept in the store with their prekeys), others' waiting for an answer, those looked at
    SecretChat::InviteBook                            invites_;
    // chat hex to chat_main id of the other side
    std::map<std::string, std::string>                peers_;
    std::map<std::string, std::vector<Queued>>        queues_;
    std::vector<SecretChatNotice>                     inbox_;
    // Histories when there is no store
    std::map<std::string, SecretChat::Bytes>          histories_;
    std::map<std::string, std::uint64_t>              key_requests_;
    // When each person was last looked for because of peer_active
    std::map<std::string, std::uint64_t>              active_at_;
    // When people with messages waiting and no invitation are looked for again
    std::uint64_t                                     next_reach_ = 0;
    // After connecting: when what went out at that moment goes again (see connect_client)
    std::vector<std::uint64_t>                        settle_at_;
    // Work that calls into the engine, put off until the engine call that asked for it returned
    std::vector<std::function<void()>>                deferred_;
    std::function<void(const SecretChatNotice &)>     notice_handler_;
    bool                                              test_offline_          = false;
    std::uint64_t                                     test_invite_lifetime_ = 0;
};
