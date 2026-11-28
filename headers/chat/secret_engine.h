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

#include "chat/secret_payload.h"

#include <functional>
#include <memory>
#include <optional>

namespace SecretChat {

// A chat is named by the identity key of the other side
using ChatId = Key32;

// How envelopes leave the device. The engine hands over a mailbox id and the wire bytes of one
// message; getting them to the network is the job of whoever implements this.
class Transport {
public:
    virtual ~Transport()                                            = default;
    virtual void send(const MailboxId &id, const Bytes &wire) = 0;
    // The same with the chat the envelope belongs to, for a transport that routes by person
    virtual void send_to(const ChatId &chat, const MailboxId &id, const Bytes &wire) {
        (void)chat;
        send(id, wire);
    }
};

struct Event {
    enum class Kind {
        NewChat,    // a first message from a new person (or from one who started over) arrived; Message follows
        Message,    // text arrived
        Delivered,  // the other side has the message: one tick
        Read,       // the other side has read it: two ticks
        Reaction,   // a reaction to a message was set or taken back
        PeerOnline, // the other side said it is here
        Failed,     // out of attempts, still queued and sent again when the other side shows up
        GaveUp,     // still not delivered after EngineConfig::give_up_ms: taken out of the queue
        PeerAway,   // probing only: the other side stopped answering; what waits goes out once it is back
    };

    Kind          kind = Kind::Message;
    ChatId        chat {};
    MessageId     mid {};      // Message, Delivered, Read, Failed, GaveUp, Reaction (the id of the reaction)
    MessageId     target {};   // Reaction: the message reacted to
    MessageId     reply_to {}; // Message
    std::string   text;        // Message
    std::string   topic;       // Message: where the sender wrote it
    std::uint32_t ttl_s = 0;   // Message: seconds until both sides delete it, 0: kept
    std::string   emoji;       // Reaction
    bool          removed = false;
    // NewChat: someone not written to yet; stays a request until accept_chat or a reply
    bool          request = false;
    // NewChat: the signed prekey the first message was sent to
    Key32         prekey {};
    // NewChat: the first message answered an invitation and carried this proof (see
    // sign_invite_answer); whoever invited checks it before taking the chat
    std::optional<Signature> proof;
    std::uint64_t sent_at = 0;
};

struct EngineConfig {
    IdentityKeys              identity;
    // Signed prekeys others may start a session with; the newest published, older ones kept
    // until their first messages stop arriving
    std::vector<SignedPreKey> prekeys;
    Transport                *transport = nullptr;
    std::function<void(const Event &)>                on_event;
    // Called after every change of a chat; the blob is all that is needed to restore it. Nothing
    // made with the new state is sent before this returns true: a state that is sent from but not
    // kept would, after a restart, encrypt the next message as one already sent.
    std::function<bool(const ChatId &, const Bytes &)> save_chat;
    // State of the engine itself (first messages already seen); restore it with restore_state
    std::function<bool(const Bytes &)> save_state;
    // Asked before a chat someone else starts is taken, with the NewChat event it would bring
    // (chat, prekey, proof). False drops the first message unanswered and unremembered, so it is
    // looked at again if it comes again. Unset: every start is taken. Called from inside the
    // engine: it must not call back into it.
    std::function<bool(const Event &)> admit_chat;

    // Pauses before each further attempt; the last one repeats
    std::vector<std::uint64_t> retry_ms { 10'000, 60'000, 300'000 };
    std::uint32_t              max_attempts      = 8;
    // After the attempts are used up the message is reported as failed, and it is still tried
    // this often until it gets through, the chat is removed or give_up_ms passes
    std::uint64_t              failed_retry_ms   = 900'000;
    std::uint64_t              give_up_ms        = 7ull * 24 * 3600 * 1000;
    // Messages one chat may have waiting for the other side
    std::size_t                max_queue         = 500;
    // How many waiting messages go out at once when the other side shows up; the rest follow
    std::size_t                flush_batch       = 32;
    // Chats started by others that are not answered or accepted yet; first messages beyond are dropped
    std::size_t                max_requests      = 20;
    // A first message older than this, or dated this far ahead, is not opened: a recorded one
    // replayed later must not bring back a chat
    std::uint64_t              max_initial_age_ms  = 3ull * 24 * 3600 * 1000;
    std::uint64_t              max_clock_ahead_ms  = 24ull * 3600 * 1000;
    // Tell each contact that this device is online whenever it connects, as long as something was
    // sent or read in that chat within presence_window_ms
    bool          announce_presence  = true;
    std::uint64_t presence_window_ms = 30ull * 24 * 3600 * 1000;
    // Online delivery: once a message runs out of attempts the other side counts as away. Then
    // nothing waiting is sent again message by message; one probe goes out at these pauses (the
    // last one repeats) and the queue follows, a batch at a time, when the other side answers.
    bool                       probe_when_away = false;
    std::vector<std::uint64_t> probe_ms { 5'000, 15'000, 30'000, 60'000, 120'000, 300'000 };
};

// The whole logic of secret chats above one session: start and answer chats, queue what could
// not be delivered, acknowledge, resend, react. No network, no clock and no storage of its own:
// time comes in as arguments (milliseconds), envelopes as calls, everything else goes out
// through the configured callbacks. Not thread safe: call it from one thread.
//
// Time is the wall clock: it dates every payload, which the other side compares with its own. A
// clock that goes back does not hold anything up: nothing is planned further ahead than the
// longest pause, so a plan beyond that is taken as due.
class Engine {
public:
    explicit Engine(EngineConfig config);
    ~Engine();
    Engine(const Engine &)            = delete;
    Engine &operator=(const Engine &) = delete;

    // Starts a session with the owner of a bundle. A chat with the same person already here is
    // replaced, and what still waited in it goes on in the new session with the same ids. With a
    // proof (taking an invitation) the first message carries it instead of a text, and
    // `first_text` must be empty.
    std::expected<ChatId, Error>    start_chat(const PreKeyBundle &peer, std::string first_text, std::uint64_t now,
                                               MessageId *first_mid = nullptr,
                                               const std::optional<Signature> &proof = std::nullopt);
    // `mid`: the id the message is known by from the moment the caller made it; a new one when it
    // is zero. An id this chat sent or queued already is refused (DuplicateId).
    std::expected<MessageId, Error> send_text(const ChatId &chat, std::string text, std::uint64_t now,
                                              const MessageId &reply_to = {}, std::uint32_t ttl_s = 0,
                                              std::string topic = {}, const MessageId &mid = {});
    std::expected<MessageId, Error> send_reaction(const ChatId &chat, const MessageId &target, std::string emoji,
                                                  bool remove, std::uint64_t now);
    std::expected<void, Error>      send_read(const ChatId &chat, std::vector<MessageId> mids, std::uint64_t now);
    // A chat someone else started stops being a request (sending in it does the same)
    std::expected<void, Error>      accept_chat(const ChatId &chat);
    bool                            is_request(const ChatId &chat) const;
    // Takes a message that is still waiting out of the queue, so it never reaches the other side.
    // False when it is not waiting any more (delivered, given up, or never queued here).
    bool                            cancel(const ChatId &chat, const MessageId &mid);
    // Probing only: try to reach the other side now instead of at the next probe
    std::expected<void, Error>      retry(const ChatId &chat, std::uint64_t now);
    bool                            is_away(const ChatId &chat) const;
    // Something from the other side was read in the current session
    bool                            is_answered(const ChatId &chat) const;
    // The latest time the other side put on anything read from it in the current session (its
    // clock, milliseconds); 0 when nothing was read or there is no such chat
    std::uint64_t                   last_heard(const ChatId &chat) const;
    // Moves what still waits in one chat into another (the same person under a new identity key):
    // sealed again in the other session with the same ids; nothing else of the old session goes
    // along. Returns how many moved; what does not fit the queue is reported as given up.
    std::size_t                     move_queue(const ChatId &from, const ChatId &to, std::uint64_t now);

    // A signed prekey for one start, such as an invitation; the published ones come with the config
    void add_prekey(const SignedPreKey &prekey);
    void remove_prekey(const Key32 &public_key);

    // An envelope arrived from the network under the given mailbox id
    void on_envelope(const MailboxId &id, std::span<const std::uint8_t> envelope, std::uint64_t now);
    // The device connected to the network
    void on_connected(std::uint64_t now);
    // A few seconds after connecting: what went out at that moment may have been lost while the
    // connection was still being set up. Hellos not acknowledged yet go again (the same bytes) and
    // chats of others who are away are probed; nothing new is sealed for an acknowledged hello.
    void announce_again(std::uint64_t now);
    // Call about once a second: resends what is due
    void tick(std::uint64_t now);

    // A chat saved with messages that had failed comes back away (probing) and is probed at once
    std::expected<void, Error> restore_chat(std::span<const std::uint8_t> blob);
    std::expected<void, Error> restore_state(std::span<const std::uint8_t> blob);
    void                       remove_chat(const ChatId &chat);

    std::vector<ChatId>        chats() const;
    std::optional<std::string> safety_number(const ChatId &chat) const;
    std::optional<std::vector<std::string>> safety_emoji(const ChatId &chat) const;

    struct Pending {
        MessageId     mid {};
        std::uint32_t attempts = 0;
        bool          failed   = false;
    };
    std::vector<Pending> pending(const ChatId &chat) const;
    // What still waits in a chat for the other side, as it was written (oldest first, with its
    // ids), leaving out a first message that only opened the session: for carrying it elsewhere,
    // such as into a new session when a person starts over
    std::vector<Payload> queued_payloads(const ChatId &chat) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SecretChat
