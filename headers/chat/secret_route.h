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
#include <set>
#include <string>

// Online delivery of secret chat envelopes through the node a device is connected to.
//
// A device subscribes to its person mailbox at the node and sends every envelope to that node
// only. The node hands an envelope to the connections subscribed to the addressed mailbox and
// keeps nothing: nobody subscribed means the envelope is dropped and the sender's engine reports
// it as not delivered. The mailbox inside a send is sealed to the routing key of the node that
// delivers it, so once a sender's node and a recipient's node differ, the first one cannot read
// the address. Specification: docs/SECRET_CHATS.md.
namespace SecretChat {

using PersonMailbox = std::array<std::uint8_t, 16>;

// Everyone who knows an identity key computes its mailbox, so answering needs no extra address
PersonMailbox person_mailbox(const Key32 &identity_key);

// Connection name a node uses for its own device when it routes for itself
inline constexpr std::string_view LocalConnection = "local";

// Largest route message on the wire: a send of the biggest envelope
// The largest first message (4096-byte step with its ML-KEM ciphertext) is about 5.4 KB framed
inline constexpr std::size_t MaxRouteMessage = 6144;

struct RouteKeys {
    Key32 public_key {};
    Key32 secret_key {};

    static RouteKeys generate();
};

enum class RouteKind : std::uint8_t {
    KeyRequest = 1, // device to node: which key do you route with
    Key        = 2, // node to device: node_key
    Subscribe  = 3, // device to node: node_key, identity, time_ms, signature
    Subscribed = 4, // node to device: identity, status
    Send       = 5, // device to node: node_key (zero: the receiving node), sealed_address, envelope
    Deliver    = 6, // node to device: envelope
};

enum class SubscribeStatus : std::uint8_t {
    Ok           = 0,
    BadSignature = 1,
    Stale        = 2,
    WrongNode    = 3,
    Limit        = 4,
};

// One route message. `envelope` is the per-message mailbox id followed by the framed envelope.
struct RouteMessage {
    RouteKind       kind = RouteKind::KeyRequest;
    Key32           node_key {};
    Key32           identity {};
    std::uint64_t   time_ms = 0;
    Signature       signature {};
    SubscribeStatus status = SubscribeStatus::Ok;
    Bytes           sealed_address;
    Bytes           envelope;

    // Wrapped as one MessagePack binary value, like every secret chat payload (see custom_payload)
    Bytes                                encode() const;
    static std::expected<RouteMessage, Error> decode(std::span<const std::uint8_t> data);

    static RouteMessage key_request();
    static RouteMessage key(const Key32 &node_key);
    static RouteMessage subscribe(const IdentityKeys &identity, const Key32 &node_key, std::uint64_t time_ms);
    static RouteMessage subscribed(const Key32 &identity, SubscribeStatus status);
    static std::expected<RouteMessage, Error> send(const Key32 &node_key, const PersonMailbox &to,
                                                   const MailboxId &id, std::span<const std::uint8_t> frame);
    static RouteMessage deliver(std::span<const std::uint8_t> envelope);
};

bool verify_subscription(const RouteMessage &subscribe);
std::expected<PersonMailbox, Error> open_address(const RouteKeys &keys, std::span<const std::uint8_t> sealed);

// Node side. Not thread safe: call it from one thread.
struct RouterConfig {
    RouteKeys keys;
    // Hands a route message to one connection
    std::function<void(const std::string &connection, const Bytes &data)> send;
    // A connection went over a limit or sent something malformed; for the log
    std::function<void(const std::string &connection, std::string_view what)> on_abuse;

    std::size_t   max_mailboxes_per_connection = 4;
    std::size_t   max_connections_per_mailbox  = 4;
    std::size_t   max_mailboxes                = 200'000;
    std::uint64_t max_clock_skew_ms            = 5 * 60'000;
    // Human pace: a burst of envelopes, then two a second on average
    double send_burst      = 40;
    double send_per_second = 2;
    // Key requests and subscriptions
    double control_burst      = 8;
    double control_per_second = 0.2;
};

struct RouterStats {
    std::uint64_t delivered     = 0;
    std::uint64_t no_subscriber = 0;
    std::uint64_t rate_limited  = 0;
    std::uint64_t refused       = 0;
    std::uint64_t malformed     = 0;
    std::size_t   mailboxes     = 0;
    std::size_t   connections   = 0;
};

class Router {
public:
    explicit Router(RouterConfig config);
    ~Router();
    Router(const Router &)            = delete;
    Router &operator=(const Router &) = delete;

    // A route message from a connection; messages meant for devices are ignored
    void on_message(const std::string &connection, std::span<const std::uint8_t> data, std::uint64_t now);
    void drop_connection(const std::string &connection);
    // Forgets connections that are gone
    void prune(const std::function<bool(const std::string &)> &alive);

    const Key32 &public_key() const;
    RouterStats  stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Engine settings for online delivery: nothing is kept on disk. A message is tried for about six
// seconds; then the other side counts as away, everything waiting for it is reported as failed and
// one probe goes out at growing pauses up to five minutes. When the other side answers the queue
// follows a batch at a time. Messages are given up after a day.
EngineConfig online_engine_config();

// Device side: an engine that delivers online only, through the node it is subscribed at.
// Not thread safe: call it from one thread.
struct ClientConfig {
    IdentityKeys              identity;
    std::vector<SignedPreKey> prekeys;
    // Hands a route message to one connection
    std::function<void(const std::string &connection, const Bytes &data)> send;
    std::function<void(const Event &)> on_event;
    // The node to send through changed; empty: none, envelopes wait for the engine's next attempt
    std::function<void(const std::string &connection)> on_route;
    // Timing and limits of the engine; identity, prekeys, transport and events come from above
    EngineConfig engine = online_engine_config();
};

class Client {
public:
    enum class Peer {
        Preferred, // the node to send through whenever it is subscribed
        Normal,    // a node to send through when no preferred one is
        Receive,   // subscribe only: this node delivers to us but we never send through it
    };

    explicit Client(ClientConfig config);
    ~Client();
    Client(const Client &)            = delete;
    Client &operator=(const Client &) = delete;

    void on_connected(const std::string &connection, Peer peer, std::uint64_t now);
    void on_disconnected(const std::string &connection, std::uint64_t now);
    // A route message from a connection; messages meant for nodes are ignored
    void on_message(const std::string &connection, std::span<const std::uint8_t> data, std::uint64_t now);
    // Call about once a second
    void tick(std::uint64_t now);

    Engine            &engine();
    PreKeyBundle       bundle() const;
    const Key32       &identity_key() const;
    std::string        route() const;
    std::vector<std::string> subscribed() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SecretChat
