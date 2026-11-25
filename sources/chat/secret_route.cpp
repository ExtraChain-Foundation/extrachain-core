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

#include "chat/secret_route.h"
#include "secret_util.h"

#include <sodium.h>

#include <algorithm>
#include <mutex>

namespace SecretChat {

using namespace detail;

namespace {

constexpr std::uint8_t     RouteVersion = 1;
constexpr std::string_view PersonTag    = "sc/person/v1";
constexpr std::string_view SubscribeTag = "sc/sub/v1";
constexpr std::size_t      SealedSize   = crypto_box_SEALBYTES + sizeof(PersonMailbox);
// Per-message mailbox id and at least the length prefix of a frame
constexpr std::size_t      MinEnvelope  = sizeof(MailboxId) + 2;

void init_sodium() {
    static std::once_flag flag;
    std::call_once(flag, [] { (void)sodium_init(); });
}

bool is_zero(const Key32 &key) {
    return std::all_of(key.begin(), key.end(), [](std::uint8_t b) { return b == 0; });
}

Bytes subscription_message(const Key32 &node_key, const Key32 &identity, std::uint64_t time_ms) {
    Bytes msg(SubscribeTag.begin(), SubscribeTag.end());
    put_bytes(msg, node_key);
    put_bytes(msg, identity);
    put_u64(msg, time_ms);
    return msg;
}

} // namespace

PersonMailbox person_mailbox(const Key32 &identity_key) {
    init_sodium();
    Bytes input(PersonTag.begin(), PersonTag.end());
    put_bytes(input, identity_key);
    PersonMailbox out {};
    crypto_generichash(out.data(), out.size(), input.data(), input.size(), nullptr, 0);
    return out;
}

RouteKeys RouteKeys::generate() {
    init_sodium();
    RouteKeys keys;
    crypto_box_keypair(keys.public_key.data(), keys.secret_key.data());
    return keys;
}

Bytes RouteMessage::encode() const {
    Bytes out { RouteVersion, static_cast<std::uint8_t>(kind) };
    switch (kind) {
    case RouteKind::KeyRequest:
        break;
    case RouteKind::Key:
        put_bytes(out, node_key);
        break;
    case RouteKind::Subscribe:
        put_bytes(out, node_key);
        put_bytes(out, identity);
        put_u64(out, time_ms);
        put_bytes(out, signature);
        break;
    case RouteKind::Subscribed:
        put_bytes(out, identity);
        out.push_back(static_cast<std::uint8_t>(status));
        break;
    case RouteKind::Send:
        put_bytes(out, node_key);
        put_bytes(out, sealed_address);
        put_bytes(out, envelope);
        break;
    case RouteKind::Deliver:
        put_bytes(out, envelope);
        break;
    }
    return custom_payload(out);
}

std::expected<RouteMessage, Error> RouteMessage::decode(std::span<const std::uint8_t> data) {
    if (data.size() > MaxRouteMessage) {
        return std::unexpected(Error::TooLarge);
    }
    auto raw = open_custom_payload(data);
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    Reader       r(raw.value());
    std::uint8_t version = 0;
    std::uint8_t kind    = 0;
    if (!r.u8(version) || !r.u8(kind) || version != RouteVersion) {
        return std::unexpected(Error::BadFormat);
    }
    RouteMessage m;
    m.kind  = static_cast<RouteKind>(kind);
    bool ok = true;
    switch (m.kind) {
    case RouteKind::KeyRequest:
        break;
    case RouteKind::Key:
        ok = r.take(m.node_key);
        break;
    case RouteKind::Subscribe:
        ok = r.take(m.node_key) && r.take(m.identity) && r.u64(m.time_ms) && r.take(m.signature);
        break;
    case RouteKind::Subscribed: {
        std::uint8_t status = 0;
        ok = r.take(m.identity) && r.u8(status) && status <= static_cast<std::uint8_t>(SubscribeStatus::Limit);
        m.status = static_cast<SubscribeStatus>(status);
        break;
    }
    case RouteKind::Send:
        m.sealed_address.resize(SealedSize);
        ok = r.take(m.node_key) && r.take(m.sealed_address.data(), SealedSize) && r.remaining() >= MinEnvelope;
        if (ok) {
            const auto rest = r.rest();
            m.envelope.assign(rest.begin(), rest.end());
            r.take(m.envelope.data(), m.envelope.size());
        }
        break;
    case RouteKind::Deliver:
        ok = r.remaining() >= MinEnvelope;
        if (ok) {
            const auto rest = r.rest();
            m.envelope.assign(rest.begin(), rest.end());
            r.take(m.envelope.data(), m.envelope.size());
        }
        break;
    default:
        ok = false;
    }
    if (!ok || r.remaining() != 0) {
        return std::unexpected(Error::BadFormat);
    }
    return m;
}

RouteMessage RouteMessage::key_request() {
    return RouteMessage { .kind = RouteKind::KeyRequest };
}

RouteMessage RouteMessage::key(const Key32 &node_key) {
    return RouteMessage { .kind = RouteKind::Key, .node_key = node_key };
}

RouteMessage RouteMessage::subscribe(const IdentityKeys &identity, const Key32 &node_key, std::uint64_t time_ms) {
    init_sodium();
    RouteMessage m { .kind = RouteKind::Subscribe, .node_key = node_key, .identity = identity.public_key, .time_ms = time_ms };
    const auto msg = subscription_message(node_key, identity.public_key, time_ms);
    crypto_sign_detached(m.signature.data(), nullptr, msg.data(), msg.size(), identity.secret_key.data());
    return m;
}

RouteMessage RouteMessage::subscribed(const Key32 &identity, SubscribeStatus status) {
    return RouteMessage { .kind = RouteKind::Subscribed, .identity = identity, .status = status };
}

std::expected<RouteMessage, Error> RouteMessage::send(const Key32 &node_key, const PersonMailbox &to,
                                                      const MailboxId &id, std::span<const std::uint8_t> frame) {
    init_sodium();
    RouteMessage m { .kind = RouteKind::Send, .node_key = node_key };
    m.sealed_address.resize(SealedSize);
    if (crypto_box_seal(m.sealed_address.data(), to.data(), to.size(), node_key.data()) != 0) {
        return std::unexpected(Error::CryptoFailure);
    }
    m.envelope.reserve(id.size() + frame.size());
    put_bytes(m.envelope, id);
    put_bytes(m.envelope, frame);
    if (m.encode().size() > MaxRouteMessage) {
        return std::unexpected(Error::TooLarge);
    }
    return m;
}

RouteMessage RouteMessage::deliver(std::span<const std::uint8_t> envelope) {
    RouteMessage m { .kind = RouteKind::Deliver };
    m.envelope.assign(envelope.begin(), envelope.end());
    return m;
}

bool verify_subscription(const RouteMessage &subscribe) {
    init_sodium();
    if (subscribe.kind != RouteKind::Subscribe) {
        return false;
    }
    const auto msg = subscription_message(subscribe.node_key, subscribe.identity, subscribe.time_ms);
    return crypto_sign_verify_detached(subscribe.signature.data(), msg.data(), msg.size(), subscribe.identity.data()) == 0;
}

std::expected<PersonMailbox, Error> open_address(const RouteKeys &keys, std::span<const std::uint8_t> sealed) {
    init_sodium();
    PersonMailbox out {};
    if (sealed.size() != SealedSize
        || crypto_box_seal_open(out.data(), sealed.data(), sealed.size(), keys.public_key.data(), keys.secret_key.data())
            != 0) {
        return std::unexpected(Error::AuthFailed);
    }
    return out;
}

// Node side

namespace {

struct Bucket {
    double        tokens = -1;
    std::uint64_t last   = 0;

    bool take(double burst, double per_second, std::uint64_t now) {
        if (tokens < 0) {
            tokens = burst;
            last   = now;
        }
        if (now > last) {
            tokens = std::min(burst, tokens + per_second * static_cast<double>(now - last) / 1000.0);
            last   = now;
        }
        if (tokens < 1) {
            return false;
        }
        tokens -= 1;
        return true;
    }
};

} // namespace

struct Router::Impl {
    struct Connection {
        Bucket                  send;
        Bucket                  control;
        std::set<PersonMailbox> mailboxes;
    };

    RouterConfig                                        config;
    std::map<std::string, Connection>                   connections;
    std::map<PersonMailbox, std::vector<std::string>>   subscribers;
    RouterStats                                         stats;

    void reply(const std::string &connection, const RouteMessage &m) const {
        if (config.send) {
            config.send(connection, m.encode());
        }
    }

    void abuse(const std::string &connection, std::string_view what) const {
        if (config.on_abuse) {
            config.on_abuse(connection, what);
        }
    }

    SubscribeStatus subscribe(const std::string &connection, Connection &c, const RouteMessage &m, std::uint64_t now) {
        if (m.node_key != config.keys.public_key) {
            return SubscribeStatus::WrongNode;
        }
        const auto skew = m.time_ms > now ? m.time_ms - now : now - m.time_ms;
        if (skew > config.max_clock_skew_ms) {
            return SubscribeStatus::Stale;
        }
        if (!verify_subscription(m)) {
            return SubscribeStatus::BadSignature;
        }
        const auto mailbox = person_mailbox(m.identity);
        if (c.mailboxes.contains(mailbox)) {
            return SubscribeStatus::Ok;
        }
        auto it = subscribers.find(mailbox);
        if (c.mailboxes.size() >= config.max_mailboxes_per_connection
            || (it == subscribers.end() && subscribers.size() >= config.max_mailboxes)
            || (it != subscribers.end() && it->second.size() >= config.max_connections_per_mailbox)) {
            return SubscribeStatus::Limit;
        }
        subscribers[mailbox].push_back(connection);
        c.mailboxes.insert(mailbox);
        return SubscribeStatus::Ok;
    }

    void route(const std::string &connection, const RouteMessage &m) {
        if (!is_zero(m.node_key) && m.node_key != config.keys.public_key) {
            // Handing over to another node comes with more than one node to route through
            ++stats.refused;
            return;
        }
        const auto mailbox = open_address(config.keys, m.sealed_address);
        if (!mailbox.has_value()) {
            ++stats.malformed;
            abuse(connection, "unreadable address");
            return;
        }
        const auto it = subscribers.find(mailbox.value());
        if (it == subscribers.end()) {
            ++stats.no_subscriber;
            return;
        }
        const auto bytes = RouteMessage::deliver(m.envelope).encode();
        for (const auto &target : it->second) {
            if (config.send) {
                config.send(target, bytes);
            }
            ++stats.delivered;
        }
    }
};

Router::Router(RouterConfig config) : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
}

Router::~Router() = default;

void Router::on_message(const std::string &connection, std::span<const std::uint8_t> data, std::uint64_t now) {
    auto m = RouteMessage::decode(data);
    if (!m.has_value()) {
        ++impl_->stats.malformed;
        impl_->abuse(connection, m.error() == Error::TooLarge ? "too large" : "malformed");
        return;
    }
    const auto kind = m->kind;
    if (kind != RouteKind::KeyRequest && kind != RouteKind::Subscribe && kind != RouteKind::Send) {
        return;
    }
    auto       &c      = impl_->connections[connection];
    const auto &config = impl_->config;
    const bool  allowed = kind == RouteKind::Send ? c.send.take(config.send_burst, config.send_per_second, now)
                                                  : c.control.take(config.control_burst, config.control_per_second, now);
    if (!allowed) {
        ++impl_->stats.rate_limited;
        impl_->abuse(connection, "rate");
        return;
    }
    switch (kind) {
    case RouteKind::KeyRequest:
        impl_->reply(connection, RouteMessage::key(config.keys.public_key));
        break;
    case RouteKind::Subscribe: {
        const auto status = impl_->subscribe(connection, c, m.value(), now);
        if (status != SubscribeStatus::Ok) {
            ++impl_->stats.refused;
        }
        impl_->reply(connection, RouteMessage::subscribed(m->identity, status));
        break;
    }
    case RouteKind::Send:
        impl_->route(connection, m.value());
        break;
    default:
        break;
    }
}

void Router::drop_connection(const std::string &connection) {
    const auto it = impl_->connections.find(connection);
    if (it == impl_->connections.end()) {
        return;
    }
    for (const auto &mailbox : it->second.mailboxes) {
        auto sub = impl_->subscribers.find(mailbox);
        if (sub == impl_->subscribers.end()) {
            continue;
        }
        std::erase(sub->second, connection);
        if (sub->second.empty()) {
            impl_->subscribers.erase(sub);
        }
    }
    impl_->connections.erase(it);
}

void Router::prune(const std::function<bool(const std::string &)> &alive) {
    std::vector<std::string> gone;
    for (const auto &[name, c] : impl_->connections) {
        if (!alive(name)) {
            gone.push_back(name);
        }
    }
    for (const auto &name : gone) {
        drop_connection(name);
    }
}

const Key32 &Router::public_key() const {
    return impl_->config.keys.public_key;
}

RouterStats Router::stats() const {
    auto s        = impl_->stats;
    s.mailboxes   = impl_->subscribers.size();
    s.connections = impl_->connections.size();
    return s;
}

// Device side

EngineConfig online_engine_config() {
    EngineConfig c;
    // Tried at once and after 2 and 6 seconds; then the other side counts as away and is probed
    c.retry_ms        = { 2'000, 4'000, 6'000 };
    c.max_attempts    = 3;
    c.probe_when_away = true;
    c.probe_ms        = { 5'000, 15'000, 30'000, 60'000, 120'000, 300'000 };
    c.flush_batch     = 4;
    c.give_up_ms      = 24ull * 3600 * 1000;
    c.max_queue       = 100;
    c.save_chat       = [](const ChatId &, const Bytes &) { return true; };
    c.save_state      = [](const Bytes &) { return true; };
    return c;
}

struct Client::Impl : Transport {
    enum class State { AskingKey, Subscribing, Ready, Refused };

    struct Link {
        Peer          peer  = Peer::Normal;
        State         state = State::AskingKey;
        Key32         node_key {};
        std::uint64_t asked_at = 0;
        int           asks     = 0;
    };

    // A node that does not answer is asked this often, this many times
    static constexpr std::uint64_t AskEveryMs = 10'000;
    static constexpr int           MaxAsks    = 3;

    ClientConfig                config;
    std::map<std::string, Link> links;
    std::string                 route;
    std::unique_ptr<Engine>     engine;

    void send(const MailboxId &, const Bytes &) override {}

    void send_to(const ChatId &chat, const MailboxId &id, const Bytes &wire) override {
        const auto it = links.find(route);
        if (route.empty() || it == links.end() || it->second.state != State::Ready || !config.send) {
            return;
        }
        auto m = RouteMessage::send(it->second.node_key, person_mailbox(chat), id, wire);
        if (m.has_value()) {
            config.send(route, m->encode());
        }
    }

    void ask(const std::string &connection, Link &link, std::uint64_t now) {
        link.state    = State::AskingKey;
        link.asked_at = now;
        ++link.asks;
        if (config.send) {
            config.send(connection, RouteMessage::key_request().encode());
        }
    }

    static int rank(Peer peer) {
        return peer == Peer::Preferred ? 0 : peer == Peer::Normal ? 1 : 2;
    }

    // Picks the node to send through; a new one flushes what waits for it
    void choose(std::uint64_t now) {
        std::string best;
        int         best_rank = 2;
        for (const auto &[name, link] : links) {
            if (link.state == State::Ready && rank(link.peer) < best_rank) {
                best      = name;
                best_rank = rank(link.peer);
            }
        }
        if (best == route) {
            return;
        }
        const bool was_offline = route.empty();
        route                  = best;
        if (config.on_route) {
            config.on_route(route);
        }
        if (!route.empty() && engine) {
            // Announce on the first way out; a change of node only flushes
            if (was_offline) {
                engine->on_connected(now);
            } else {
                engine->tick(now);
            }
        }
    }
};

Client::Client(ClientConfig config) : impl_(std::make_unique<Impl>()) {
    impl_->config      = std::move(config);
    EngineConfig ec    = impl_->config.engine;
    ec.identity        = impl_->config.identity;
    ec.prekeys         = impl_->config.prekeys;
    ec.transport       = impl_.get();
    ec.on_event        = impl_->config.on_event;
    if (!ec.save_chat) {
        ec.save_chat = [](const ChatId &, const Bytes &) { return true; };
    }
    if (!ec.save_state) {
        ec.save_state = [](const Bytes &) { return true; };
    }
    impl_->engine = std::make_unique<Engine>(std::move(ec));
}

Client::~Client() = default;

void Client::on_connected(const std::string &connection, Peer peer, std::uint64_t now) {
    auto &link = impl_->links[connection];
    link       = Impl::Link { .peer = peer };
    impl_->ask(connection, link, now);
}

void Client::on_disconnected(const std::string &connection, std::uint64_t now) {
    if (impl_->links.erase(connection) == 0) {
        return;
    }
    if (impl_->route == connection) {
        impl_->route.clear();
        if (impl_->config.on_route) {
            impl_->config.on_route(impl_->route);
        }
    }
    impl_->choose(now);
}

void Client::on_message(const std::string &connection, std::span<const std::uint8_t> data, std::uint64_t now) {
    const auto it = impl_->links.find(connection);
    if (it == impl_->links.end()) {
        return;
    }
    auto m = RouteMessage::decode(data);
    if (!m.has_value()) {
        return;
    }
    auto &link = it->second;
    switch (m->kind) {
    case RouteKind::Key:
        if (link.state == Impl::State::AskingKey || link.node_key != m->node_key) {
            link.node_key = m->node_key;
            link.state    = Impl::State::Subscribing;
            link.asked_at = now;
            if (impl_->config.send) {
                impl_->config.send(connection,
                                   RouteMessage::subscribe(impl_->config.identity, link.node_key, now).encode());
            }
        }
        break;
    case RouteKind::Subscribed:
        if (link.state != Impl::State::Subscribing || m->identity != impl_->config.identity.public_key) {
            break;
        }
        link.state = m->status == SubscribeStatus::Ok ? Impl::State::Ready : Impl::State::Refused;
        impl_->choose(now);
        break;
    case RouteKind::Deliver:
        if (link.state == Impl::State::Ready && m->envelope.size() >= sizeof(MailboxId)) {
            MailboxId id {};
            std::copy_n(m->envelope.begin(), id.size(), id.begin());
            impl_->engine->on_envelope(id, std::span(m->envelope).subspan(id.size()), now);
        }
        break;
    default:
        break;
    }
}

void Client::tick(std::uint64_t now) {
    for (auto &[name, link] : impl_->links) {
        // A node that never answers is no router; a lost answer is asked for again
        const bool waiting = link.state == Impl::State::AskingKey || link.state == Impl::State::Subscribing;
        if (waiting && link.asks < Impl::MaxAsks && now >= link.asked_at + Impl::AskEveryMs) {
            impl_->ask(name, link, now);
        }
    }
    impl_->engine->tick(now);
}

Engine &Client::engine() {
    return *impl_->engine;
}

PreKeyBundle Client::bundle() const {
    return impl_->config.prekeys.empty() ? PreKeyBundle {} : impl_->config.prekeys.back().bundle;
}

const Key32 &Client::identity_key() const {
    return impl_->config.identity.public_key;
}

std::string Client::route() const {
    return impl_->route;
}

std::vector<std::string> Client::subscribed() const {
    std::vector<std::string> out;
    for (const auto &[name, link] : impl_->links) {
        if (link.state == Impl::State::Ready) {
            out.push_back(name);
        }
    }
    return out;
}

} // namespace SecretChat
