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

#include <sodium.h>

#include <algorithm>
#include <cstdio>
#include <deque>
#include <map>
#include <string>

using namespace SecretChat;

namespace {

int failures = 0;
int checks   = 0;

#define CHECK(cond)                                                      \
    do {                                                                 \
        ++checks;                                                        \
        if (!(cond)) {                                                   \
            ++failures;                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                \
    } while (0)

IdentityKeys identity(std::uint8_t b) {
    std::array<std::uint8_t, 32> seed {};
    seed.fill(b);
    return IdentityKeys::from_seed(seed).value();
}

// One hub and devices, each device on its own connection to the hub
struct Net {
    struct Packet {
        bool        to_router = false;
        std::string connection; // to the router: the sender's connection; to a device: its connection
        Bytes       data;
    };

    struct Device {
        std::string              name;
        std::string              connection;
        IdentityKeys             keys;
        SignedPreKey             prekey;
        std::unique_ptr<Client>  client;
        std::vector<Event>       events;
        std::vector<std::string> routes;
        bool                     online = false;

        int count(Event::Kind k) const {
            return static_cast<int>(std::count_if(events.begin(), events.end(), [&](const Event &e) { return e.kind == k; }));
        }
        std::vector<Event> of(Event::Kind k) const {
            std::vector<Event> out;
            for (const auto &e : events) {
                if (e.kind == k) {
                    out.push_back(e);
                }
            }
            return out;
        }
    };

    std::unique_ptr<Router>                 router;
    std::map<std::string, Device *>         by_connection;
    std::deque<Packet>                      queue;
    std::vector<std::pair<std::string, std::string>> abuse;
    std::uint64_t                           now = 1'800'000'000'000;
    std::function<bool(const Packet &)>     drop;

    Net() { start_router(); }

    void start_router(RouterConfig extra = {}) {
        RouterConfig c = std::move(extra);
        c.keys         = RouteKeys::generate();
        c.send         = [this](const std::string &connection, const Bytes &data) {
            queue.push_back({ false, connection, data });
        };
        c.on_abuse = [this](const std::string &connection, std::string_view what) {
            abuse.emplace_back(connection, std::string(what));
        };
        router = std::make_unique<Router>(std::move(c));
    }

    void make(Device &d, const std::string &name, std::uint8_t seed) {
        d.name       = name;
        d.connection = "conn-" + name;
        d.keys       = identity(seed);
        d.prekey     = SignedPreKey::generate(d.keys, 1).value();
        ClientConfig c;
        c.identity = d.keys;
        c.prekeys  = { d.prekey };
        c.send     = [this, &d](const std::string &connection, const Bytes &data) {
            if (connection == "hub" && d.online) {
                queue.push_back({ true, d.connection, data });
            }
        };
        c.on_event = [&d](const Event &e) { d.events.push_back(e); };
        c.on_route = [&d](const std::string &route) { d.routes.push_back(route); };
        d.client   = std::make_unique<Client>(std::move(c));
        by_connection[d.connection] = &d;
    }

    void connect(Device &d) {
        d.online = true;
        d.client->on_connected("hub", Client::Peer::Preferred, now);
        pump();
    }

    void disconnect(Device &d) {
        d.online = false;
        router->drop_connection(d.connection);
        d.client->on_disconnected("hub", now);
    }

    void pump() {
        for (int guard = 0; !queue.empty() && guard < 100000; ++guard) {
            Packet p = std::move(queue.front());
            queue.pop_front();
            if (drop && drop(p)) {
                continue;
            }
            if (p.to_router) {
                router->on_message(p.connection, p.data, now);
                continue;
            }
            const auto it = by_connection.find(p.connection);
            if (it != by_connection.end() && it->second->online) {
                it->second->client->on_message("hub", p.data, now);
            }
        }
    }

    // Time passes in steps of a second, the way the node's timer ticks
    void advance(std::uint64_t ms, std::initializer_list<Device *> devices) {
        for (std::uint64_t t = 0; t < ms; t += 1000) {
            now += 1000;
            for (auto *d : devices) {
                d->client->tick(now);
            }
            pump();
        }
    }
};

void test_format() {
    const auto alice = identity(1);
    const auto node  = RouteKeys::generate();

    CHECK(person_mailbox(alice.public_key) == person_mailbox(alice.public_key));
    CHECK(person_mailbox(alice.public_key) != person_mailbox(identity(2).public_key));

    const auto sub     = RouteMessage::subscribe(alice, node.public_key, 1234);
    const auto decoded = RouteMessage::decode(sub.encode());
    CHECK(decoded.has_value() && decoded->kind == RouteKind::Subscribe && decoded->time_ms == 1234
          && decoded->identity == alice.public_key && decoded->node_key == node.public_key);
    CHECK(verify_subscription(decoded.value()));
    auto forged    = decoded.value();
    forged.time_ms = 1235;
    CHECK(!verify_subscription(forged));
    forged          = decoded.value();
    forged.identity = identity(2).public_key;
    CHECK(!verify_subscription(forged));

    MailboxId id {};
    id.fill(7);
    const Bytes frame = frame_envelope(Bytes(100, 1));
    auto        send  = RouteMessage::send(node.public_key, person_mailbox(alice.public_key), id, frame);
    CHECK(send.has_value());
    const auto wire = send->encode();
    // One MessagePack binary, like every secret chat payload, so other applications refuse it
    CHECK(wire[0] == 0xc4 || wire[0] == 0xc5);
    const auto back = RouteMessage::decode(wire);
    CHECK(back.has_value() && back->envelope == send->envelope);
    CHECK(open_address(node, back->sealed_address).value() == person_mailbox(alice.public_key));
    CHECK(!open_address(RouteKeys::generate(), back->sealed_address).has_value());

    // Strict: a byte more, a byte less, another version and garbage are all refused
    auto fixed = open_custom_payload(sub.encode()).value();
    fixed.push_back(0);
    CHECK(!RouteMessage::decode(custom_payload(fixed)).has_value());
    fixed.pop_back();
    fixed.pop_back();
    CHECK(!RouteMessage::decode(custom_payload(fixed)).has_value());
    auto raw = open_custom_payload(wire).value();
    raw.resize(2 + 32 + 60);
    CHECK(!RouteMessage::decode(custom_payload(raw)).has_value());
    auto other_version = open_custom_payload(RouteMessage::key_request().encode()).value();
    other_version[0]   = 2;
    CHECK(!RouteMessage::decode(custom_payload(other_version)).has_value());
    CHECK(!RouteMessage::decode(Bytes { 0x93, 1, 2, 3 }).has_value());
    CHECK(!RouteMessage::decode(Bytes(MaxRouteMessage + 1, 0xc4)).has_value());
    CHECK(!RouteMessage::decode(custom_payload(Bytes { 1, 99 })).has_value());

    // The largest envelope (a first message with the longest text) fits under the route limit
    const Bytes big   = frame_envelope(Bytes(4342, 2));
    auto        large = RouteMessage::send(node.public_key, person_mailbox(alice.public_key), id, big);
    CHECK(!big.empty() && large.has_value() && large->encode().size() <= MaxRouteMessage);
}

void test_chat_through_the_hub() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);
    CHECK(a.client->route() == "hub" && b.client->route() == "hub");
    CHECK(net.router->stats().mailboxes == 2);

    MessageId first {};
    auto      chat = a.client->engine().start_chat(b.client->bundle(), "hi bob", net.now, &first);
    CHECK(chat.has_value());
    net.pump();
    CHECK(b.count(Event::Kind::NewChat) == 1);
    CHECK(b.count(Event::Kind::Message) == 1 && b.of(Event::Kind::Message)[0].text == "hi bob");
    CHECK(a.count(Event::Kind::Delivered) == 1 && a.of(Event::Kind::Delivered)[0].mid == first);

    // Bob answers to the mailbox of Alice's identity: no address travels with the first message
    const ChatId bob_side = b.client->engine().chats().at(0);
    CHECK(bob_side == a.keys.public_key);
    auto reply = b.client->engine().send_text(bob_side, "hi alice", net.now);
    CHECK(reply.has_value());
    net.pump();
    CHECK(a.count(Event::Kind::Message) == 1 && a.of(Event::Kind::Message)[0].text == "hi alice");
    CHECK(b.count(Event::Kind::Delivered) == 1);

    // Long text, both ways, many messages
    const std::string long_text(MaxTextBytes, 'x');
    CHECK(a.client->engine().send_text(*chat, long_text, net.now).has_value());
    for (int i = 0; i < 20; ++i) {
        CHECK(b.client->engine().send_text(bob_side, "m" + std::to_string(i), net.now).has_value());
    }
    net.pump();
    CHECK(b.count(Event::Kind::Message) == 2 && b.of(Event::Kind::Message)[1].text == long_text);
    CHECK(a.count(Event::Kind::Message) == 21);
    CHECK(net.abuse.empty());
}

void test_offline_recipient_is_not_delivered() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);
    auto chat = a.client->engine().start_chat(b.client->bundle(), "hello", net.now);
    net.pump();
    const ChatId bob_side = b.client->engine().chats().at(0);
    b.client->engine().send_text(bob_side, "answer", net.now);
    net.pump();

    net.disconnect(b);
    a.events.clear();
    auto lost = a.client->engine().send_text(*chat, "are you there", net.now);
    CHECK(lost.has_value());
    net.pump();
    CHECK(net.router->stats().no_subscriber >= 1);
    net.advance(30'000, { &a });
    CHECK(a.count(Event::Kind::Failed) == 1 && a.of(Event::Kind::Failed)[0].mid == *lost);
    CHECK(a.count(Event::Kind::PeerAway) == 1);
    CHECK(a.count(Event::Kind::Delivered) == 0);
    // Away for a while: kept and probed, not given up
    net.advance(600'000, { &a });
    CHECK(a.count(Event::Kind::GaveUp) == 0);
    CHECK(a.client->engine().pending(*chat).size() == 1);
    CHECK(b.count(Event::Kind::Message) == 1);
    // Back: a probe finds Bob and the message is delivered
    net.connect(b);
    net.advance(320'000, { &a, &b });
    CHECK(a.count(Event::Kind::Delivered) == 1 && a.of(Event::Kind::Delivered)[0].mid == *lost);
    CHECK(b.count(Event::Kind::Message) == 2);
    CHECK(a.client->engine().pending(*chat).empty());
}

void test_windows_that_overlap_deliver() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);
    auto chat = a.client->engine().start_chat(b.client->bundle(), "hello", net.now);
    net.pump();
    b.client->engine().send_text(b.client->engine().chats().at(0), "answer", net.now);
    net.pump();

    net.disconnect(b);
    a.events.clear();
    auto waiting = a.client->engine().send_text(*chat, "while you were away", net.now);
    net.advance(10'000, { &a, &b });
    CHECK(a.count(Event::Kind::Delivered) == 0);
    // Bob comes back while Alice is still trying: his hello makes her send at once
    net.connect(b);
    net.advance(1'000, { &a, &b });
    CHECK(b.of(Event::Kind::Message).back().text == "while you were away");
    CHECK(a.count(Event::Kind::Delivered) == 1 && a.of(Event::Kind::Delivered)[0].mid == *waiting);
    CHECK(a.count(Event::Kind::PeerOnline) >= 1);
}

void test_hub_restart() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);
    auto chat = a.client->engine().start_chat(b.client->bundle(), "hello", net.now);
    net.pump();

    // A restarted hub has a new routing key and no subscriptions; the devices reconnect
    net.disconnect(a);
    net.disconnect(b);
    net.start_router();
    CHECK(net.router->stats().mailboxes == 0);
    net.connect(a);
    net.connect(b);
    CHECK(net.router->stats().mailboxes == 2);
    a.events.clear();
    auto next = a.client->engine().send_text(*chat, "after restart", net.now);
    net.pump();
    CHECK(b.of(Event::Kind::Message).back().text == "after restart");
    CHECK(a.count(Event::Kind::Delivered) == 1 && a.of(Event::Kind::Delivered)[0].mid == *next);
}

void test_subscription_is_checked() {
    Net         net;
    Net::Device a;
    net.make(a, "alice", 1);
    const auto key = net.router->public_key();

    std::vector<SubscribeStatus> answers;
    auto ask = [&](const RouteMessage &m) {
        net.router->on_message("conn-x", m.encode(), net.now);
        while (!net.queue.empty()) {
            const auto r = RouteMessage::decode(net.queue.front().data);
            net.queue.pop_front();
            if (r.has_value() && r->kind == RouteKind::Subscribed) {
                answers.push_back(r->status);
            }
        }
    };
    ask(RouteMessage::subscribe(a.keys, RouteKeys::generate().public_key, net.now));
    ask(RouteMessage::subscribe(a.keys, key, net.now - 10 * 60'000));
    auto forged     = RouteMessage::subscribe(a.keys, key, net.now);
    forged.identity = identity(9).public_key;
    ask(forged);
    CHECK(answers.size() == 3);
    CHECK(answers[0] == SubscribeStatus::WrongNode);
    CHECK(answers[1] == SubscribeStatus::Stale);
    CHECK(answers[2] == SubscribeStatus::BadSignature);
    CHECK(net.router->stats().mailboxes == 0);

    // Someone else's subscription replayed on another connection is still just that person's
    ask(RouteMessage::subscribe(a.keys, key, net.now));
    CHECK(answers.back() == SubscribeStatus::Ok && net.router->stats().mailboxes == 1);
}

void test_limits() {
    Net net;
    const auto key = net.router->public_key();

    // Mailboxes per connection
    std::vector<SubscribeStatus> answers;
    auto take = [&] {
        while (!net.queue.empty()) {
            const auto r = RouteMessage::decode(net.queue.front().data);
            net.queue.pop_front();
            if (r.has_value() && r->kind == RouteKind::Subscribed) {
                answers.push_back(r->status);
            }
        }
    };
    for (std::uint8_t i = 1; i <= 5; ++i) {
        net.router->on_message("conn-many", RouteMessage::subscribe(identity(i), key, net.now).encode(), net.now);
        net.now += 5'000;
    }
    take();
    CHECK(answers.size() == 5 && answers[3] == SubscribeStatus::Ok && answers[4] == SubscribeStatus::Limit);

    // Connections per mailbox
    answers.clear();
    for (int i = 0; i < 5; ++i) {
        net.router->on_message("conn-" + std::to_string(i), RouteMessage::subscribe(identity(40), key, net.now).encode(), net.now);
    }
    take();
    CHECK(answers.size() == 5 && answers[3] == SubscribeStatus::Ok && answers[4] == SubscribeStatus::Limit);

    // Control messages: a burst, then about one in five seconds
    answers.clear();
    int keys = 0;
    for (int i = 0; i < 20; ++i) {
        net.router->on_message("conn-asker", RouteMessage::key_request().encode(), net.now);
    }
    while (!net.queue.empty()) {
        ++keys;
        net.queue.pop_front();
    }
    CHECK(keys == 8);

    // Sends: a burst of 40, then two a second
    MailboxId id {};
    const auto frame = frame_envelope(Bytes(10, 1));
    const auto send  = RouteMessage::send(key, person_mailbox(identity(40).public_key), id, frame)->encode();
    const auto before = net.router->stats();
    for (int i = 0; i < 60; ++i) {
        net.router->on_message("conn-sender", send, net.now);
    }
    auto after = net.router->stats();
    CHECK(after.rate_limited - before.rate_limited == 20);
    // Four subscribers of identity 40: each accepted send went to all of them
    CHECK(after.delivered - before.delivered == 40 * 4);
    net.now += 5'000;
    for (int i = 0; i < 20; ++i) {
        net.router->on_message("conn-sender", send, net.now);
    }
    CHECK(net.router->stats().rate_limited - after.rate_limited == 10);
    net.queue.clear();

    // Too large and malformed messages are refused and reported
    const auto abuse_before = net.abuse.size();
    net.router->on_message("conn-bad", Bytes(MaxRouteMessage + 10, 0xc5), net.now);
    net.router->on_message("conn-bad", Bytes { 1, 2, 3 }, net.now);
    CHECK(net.abuse.size() == abuse_before + 2);

    // A send for another node is not routed here
    const auto elsewhere = RouteMessage::send(RouteKeys::generate().public_key, person_mailbox(identity(40).public_key), id, frame);
    const auto delivered = net.router->stats().delivered;
    net.now += 60'000;
    net.router->on_message("conn-other", elsewhere->encode(), net.now);
    CHECK(net.router->stats().delivered == delivered);
    CHECK(net.queue.empty());

    // Connections that are gone lose their subscriptions
    net.router->prune([](const std::string &c) { return c != "conn-0" && c != "conn-1"; });
    CHECK(net.router->stats().connections > 0);
    net.router->on_message("conn-sender", send, net.now);
    CHECK(net.queue.size() == 2);
}

void test_route_preference_and_silent_nodes() {
    Net         net;
    Net::Device a;
    net.make(a, "alice", 1);
    a.online = true;

    // A node without a router never answers: it is asked three times and left alone
    std::vector<std::string> asked;
    ClientConfig c;
    c.identity   = a.keys;
    c.prekeys    = { a.prekey };
    c.send       = [&](const std::string &connection, const Bytes &data) {
        const auto m = RouteMessage::decode(data);
        if (m.has_value() && m->kind == RouteKind::KeyRequest) {
            asked.push_back(connection);
        }
        if (connection == "hub") {
            net.queue.push_back({ true, a.connection, data });
        }
    };
    std::vector<std::string> routes;
    c.on_route = [&](const std::string &r) { routes.push_back(r); };
    Client client(std::move(c));
    net.by_connection.clear();

    client.on_connected("silent", Client::Peer::Normal, net.now);
    for (int i = 0; i < 60; ++i) {
        net.now += 1'000;
        client.tick(net.now);
    }
    CHECK(std::count(asked.begin(), asked.end(), "silent") == 3);
    CHECK(client.route().empty());

    // A normal node is used until the preferred one is subscribed
    auto serve = [&](const std::string &name) {
        while (!net.queue.empty()) {
            auto p = net.queue.front();
            net.queue.pop_front();
            if (p.to_router) {
                net.router->on_message(p.connection, p.data, net.now);
            } else {
                client.on_message(name, p.data, net.now);
            }
        }
    };
    client.on_connected("hub", Client::Peer::Normal, net.now);
    serve("hub");
    CHECK(client.route() == "hub");
    client.on_connected("receive-only", Client::Peer::Receive, net.now);
    CHECK(client.route() == "hub");
    client.on_disconnected("hub", net.now);
    CHECK(client.route().empty());
    CHECK(routes == std::vector<std::string>({ "hub", "" }));
}

} // namespace

int main() {
    if (sodium_init() < 0) {
        return 2;
    }
    test_format();
    test_chat_through_the_hub();
    test_offline_recipient_is_not_delivered();
    test_windows_that_overlap_deliver();
    test_hub_restart();
    test_subscription_is_checked();
    test_limits();
    test_route_preference_and_silent_nodes();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
