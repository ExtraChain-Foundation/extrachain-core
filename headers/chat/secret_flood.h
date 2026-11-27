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

#include "chat/secret_engine.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

// Online secret chats delivered by broadcast, for a network whose nodes do not route them yet.
//
// Every envelope and every invitation goes to the whole network as a tagged Custom message, and
// each device keeps what it can open: an envelope under a mailbox id its engine watches, an
// invitation that opens with its chat_main key. Nodes keep nothing. The price: every device gets
// every envelope (framed to a few fixed sizes). Messages go out under a throwaway sender
// (NetworkManager::send_anonymous_broadcast), so the network does not learn which profile sent
// one; only the first node sees the connection it came on and can time it.
// Messages are few: the engine probes an away contact with one envelope instead of resending.
namespace SecretChat {

// Largest flood message taken in: the largest first message (4096-byte step with its ML-KEM
// ciphertext) is about 5.4 KB framed
inline constexpr std::size_t MaxFloodMessage = 6144;

// Engine settings for online delivery. A message is tried for about six seconds; then the other
// side counts as away, everything waiting for it is reported as failed and one probe goes out at
// growing pauses up to five minutes. When the other side answers the queue follows a batch at a
// time. Messages are given up after a day.
EngineConfig online_engine_config();

// Older nodes do not know the tag and pass the message on, as newer ones do for this tag
inline constexpr std::string_view CustomAppSecretFlood = "secret-chat/flood-1";

// Every device tries to open every invitation it hears, one X25519 operation each, as it cannot
// tell which are for it before. Two limits, per minute:
// - attempts to open, whatever comes of them: a cheap cap on the work, generous enough not to be
//   what holds an invitation back (every invitation on the network is heard, about 8 per invitation
//   in its first 15 minutes);
// - invitations that open here (sealed to this device's chat_main), counted by sending profile
//   (`CustomMessage::owner`, random when the sender goes out anonymously) and in all. Only these
//   are charged, so invitations for others, or junk, cannot use up what is left for one's own.
// Beyond either an invitation is dropped unopened. It is sent again for 15 minutes, so one dropped
// in a burst gets through.
inline constexpr std::size_t MaxInviteOpensPerMinute      = 600;
inline constexpr std::size_t MaxInvitesPerSenderPerMinute = 10;
inline constexpr std::size_t MaxInvitesPerMinute          = 120;

// Counts events per key and in all within fixed windows
class RateLimiter {
public:
    RateLimiter(std::size_t per_key, std::size_t total, std::uint64_t window_ms = 60'000);
    // Whether one more is within both limits; counts it when it is
    bool allow(std::string_view key, std::uint64_t now);
    // The same in two steps, for an event that counts only once it turns out to matter
    bool has_room(std::string_view key, std::uint64_t now);
    void charge(std::string_view key, std::uint64_t now);

private:
    std::size_t                                per_key_;
    std::size_t                                total_;
    std::uint64_t                              window_ms_;
    std::uint64_t                              window_start_ = 0;
    std::size_t                                count_        = 0;
    std::map<std::string, std::size_t, std::less<>> counts_;
};

enum class FloodKind : std::uint8_t {
    Envelope = 1, // mailbox id, framed envelope
    Invite   = 2, // sealed invitation
};

struct FloodMessage {
    FloodKind kind = FloodKind::Envelope;
    MailboxId id {};
    Bytes     body;

    // Wrapped as one MessagePack binary value, like every secret chat payload (see custom_payload)
    Bytes                                     encode() const;
    static std::expected<FloodMessage, Error> decode(std::span<const std::uint8_t> data);
};

struct FloodClientConfig {
    IdentityKeys              identity;
    std::vector<SignedPreKey> prekeys;
    // Hands one message to the whole network
    std::function<void(const Bytes &data)> broadcast;
    std::function<void(const Event &)>     on_event;
    // A sealed invitation arrived; whether it is for this device is for the receiver to find out.
    // Returns whether it opened here (it was sealed to this device), whatever came of it after
    // that: only those count towards the limits on invitations.
    std::function<bool(std::span<const std::uint8_t> sealed)> on_invite;
    EngineConfig engine = online_engine_config();
    std::size_t  invite_opens       = MaxInviteOpensPerMinute;
    std::size_t  invites_per_sender = MaxInvitesPerSenderPerMinute;
    std::size_t  invites_total      = MaxInvitesPerMinute;
};

// Device side. Not thread safe: call it from one thread.
class FloodClient {
public:
    explicit FloodClient(FloodClientConfig config);
    ~FloodClient();
    FloodClient(const FloodClient &)            = delete;
    FloodClient &operator=(const FloodClient &) = delete;

    void on_connected(std::uint64_t now);
    void on_disconnected();
    // `sender`: the profile the network message came from (CustomMessage::owner), for the limits
    // on invitations
    void on_message(std::span<const std::uint8_t> data, std::uint64_t now, std::string_view sender = {});
    // Call about once a second
    void tick(std::uint64_t now);
    bool send_invite(std::span<const std::uint8_t> sealed);

    Engine      &engine();
    const Key32 &identity_key() const;
    bool         connected() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SecretChat
