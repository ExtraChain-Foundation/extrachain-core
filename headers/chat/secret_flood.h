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
#include "chat/secret_route.h"

#include <functional>
#include <memory>
#include <string_view>

// Online secret chats delivered by broadcast, for a network whose nodes do not route them yet.
//
// Every envelope and every invitation goes to the whole network as a tagged Custom message, and
// each device keeps what it can open: an envelope under a mailbox id its engine watches, an
// invitation that opens with its chat_main key. Nodes keep nothing. The price: every device gets
// every envelope (framed to a few fixed sizes), and every network message names the profile that sent it, so
// the network sees who is in a secret chat and when, though not with whom from the message itself.
// Messages are few: the engine probes an away contact with one envelope instead of resending.
namespace SecretChat {

// Older nodes do not know the tag and pass the message on, as newer ones do for this tag
inline constexpr std::string_view CustomAppSecretFlood = "secret-chat/flood-1";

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
    // A sealed invitation arrived; whether it is for this device is for the receiver to find out
    std::function<void(std::span<const std::uint8_t> sealed)> on_invite;
    EngineConfig engine = online_engine_config();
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
    void on_message(std::span<const std::uint8_t> data, std::uint64_t now);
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
