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

#include "chat/secret_engine.h"

#include <sodium.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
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

struct Net;

struct Node : Transport {
    std::string                 name;
    Net                        *net = nullptr;
    std::unique_ptr<Engine>     engine;
    std::vector<Event>          events;
    std::map<ChatId, Bytes>     saved;
    bool                        online = true;
    bool                        fail_saves = false;
    Bytes                       state;
    std::vector<std::pair<MailboxId, Bytes>> log;
    // In order: "send", "save" (a chat or the engine state), "message" (a Message event)
    std::vector<std::string>    trace;
    IdentityKeys                identity;
    SignedPreKey                prekey;

    void send(const MailboxId &id, const Bytes &wire) override;

    int count(Event::Kind k) const {
        return static_cast<int>(std::count_if(events.begin(), events.end(), [&](const Event &e) { return e.kind == k; }));
    }
    std::vector<Event> of(Event::Kind k) const {
        std::vector<Event> out;
        for (const auto &e : events)
            if (e.kind == k)
                out.push_back(e);
        return out;
    }
    void clear() { events.clear(); }
};

struct Net {
    struct Packet {
        Node     *from;
        Node     *to;
        MailboxId id;
        Bytes     wire;
    };
    Node                                a, b;
    std::vector<Packet>                 queue;
    std::function<bool(const Packet &)> drop;
    bool                                duplicate = false;
    std::uint64_t                       rng       = 88172645463325252ull;
    std::uint64_t                       now       = 1'000'000;

    void clear() {
        a.clear();
        b.clear();
    }

    std::uint64_t next() {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    }

    void push(Node *from, const MailboxId &id, const Bytes &wire) {
        Node *to = from == &a ? &b : &a;
        Packet p { from, to, id, wire };
        if (!to->online || (drop && drop(p)))
            return;
        queue.push_back(p);
        if (duplicate)
            queue.push_back(p);
    }

    void pump() {
        for (int guard = 0; !queue.empty() && guard < 100000; ++guard) {
            Packet p = queue.front();
            queue.erase(queue.begin());
            if (p.to->online)
                p.to->engine->on_envelope(p.id, p.wire, now);
        }
    }

    void make(Node &n, const std::string &name, std::uint8_t seed_byte, bool fresh_prekey = true) {
        n.name = name;
        n.net  = this;
        std::array<std::uint8_t, 32> seed {};
        seed.fill(seed_byte);
        n.identity = IdentityKeys::from_seed(seed).value();
        if (fresh_prekey)
            n.prekey = SignedPreKey::generate(n.identity, 1).value();
        revive(n);
    }

    void revive(Node &n, EngineConfig extra = {}) {
        EngineConfig c      = std::move(extra);
        c.identity          = n.identity;
        c.prekeys           = { n.prekey };
        c.transport         = &n;
        c.on_event          = [&n](const Event &e) {
            n.events.push_back(e);
            if (e.kind == Event::Kind::Message)
                n.trace.push_back("message");
        };
        c.save_chat         = [&n](const ChatId &id, const Bytes &blob) {
            n.trace.push_back("save");
            if (n.fail_saves)
                return false;
            n.saved[id] = blob;
            return true;
        };
        c.save_state        = [&n](const Bytes &blob) {
            n.trace.push_back("save");
            n.state = blob;
            return true;
        };
        n.engine            = std::make_unique<Engine>(std::move(c));
    }
};

void test_basic_flow() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);

    MessageId first {};
    auto      chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi bob", net.now, &first);
    CHECK(chat.has_value());
    net.pump();

    CHECK(net.b.events.size() >= 2);
    CHECK(net.b.events[0].kind == Event::Kind::NewChat);
    CHECK(net.b.events[1].kind == Event::Kind::Message && net.b.events[1].text == "hi bob");
    CHECK(net.b.events[1].mid == first);
    CHECK(net.a.count(Event::Kind::Delivered) == 1 && net.a.of(Event::Kind::Delivered)[0].mid == first);
    CHECK(net.a.engine->pending(*chat).empty());
    CHECK(net.a.engine->safety_number(*chat) == net.b.engine->safety_number(net.b.engine->chats().at(0)));

    const ChatId bob_side = net.b.engine->chats().at(0);
    auto reply = net.b.engine->send_text(bob_side, "hi alice", net.now);
    CHECK(reply.has_value());
    net.pump();
    CHECK(net.a.count(Event::Kind::Message) == 1 && net.a.of(Event::Kind::Message)[0].text == "hi alice");
    CHECK(net.b.count(Event::Kind::Delivered) == 1);

    // A reaction is delivered and acknowledged like a message
    auto reaction = net.a.engine->send_reaction(*chat, *reply, "\xF0\x9F\x91\x8D", false, net.now);
    CHECK(reaction.has_value());
    net.pump();
    auto reactions = net.b.of(Event::Kind::Reaction);
    CHECK(reactions.size() == 1 && reactions[0].target == *reply && reactions[0].emoji == "\xF0\x9F\x91\x8D"
          && !reactions[0].removed);
    CHECK(net.a.count(Event::Kind::Delivered) == 2);
    // and taken back
    CHECK(net.a.engine->send_reaction(*chat, *reply, "", true, net.now).has_value());
    net.pump();
    reactions = net.b.of(Event::Kind::Reaction);
    CHECK(reactions.size() == 2 && reactions[1].removed);

    // Read receipt: two ticks on the other side
    CHECK(net.a.engine->send_read(*chat, { *reply }, net.now).has_value());
    net.pump();
    CHECK(net.b.count(Event::Kind::Read) == 1 && net.b.of(Event::Kind::Read)[0].mid == *reply);
    CHECK(net.b.engine->pending(bob_side).empty());
}

void test_lost_first_message_is_resent() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    int dropped = 0;
    net.drop = [&](const Net::Packet &p) { return p.from == &net.a && dropped++ == 0; };
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "first", net.now);
    CHECK(chat.has_value());
    net.pump();
    CHECK(net.b.events.empty());
    net.now += 9'000;
    net.a.engine->tick(net.now);
    net.pump();
    CHECK(net.b.events.empty()); // not yet due
    net.now += 2'000;
    net.a.engine->tick(net.now);
    net.pump();
    CHECK(net.b.count(Event::Kind::Message) == 1);
    CHECK(net.a.count(Event::Kind::Delivered) == 1);
}

void test_lost_ack_does_not_duplicate() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "once", net.now);
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "warm up", net.now).has_value());
    net.pump();
    net.clear();

    // Bob's acknowledgements are lost for a while
    bool lose_acks = true;
    net.drop       = [&](const Net::Packet &p) { return lose_acks && p.from == &net.b; };
    auto mid = net.a.engine->send_text(*chat, "did you get this", net.now).value();
    net.pump();
    CHECK(net.b.count(Event::Kind::Message) == 1);
    CHECK(net.a.count(Event::Kind::Delivered) == 0);

    lose_acks = false;
    net.now += 11'000;
    net.a.engine->tick(net.now); // resends the very same bytes
    net.pump();
    CHECK(net.b.count(Event::Kind::Message) == 1); // not shown twice
    CHECK(net.a.count(Event::Kind::Delivered) == 1 && net.a.of(Event::Kind::Delivered)[0].mid == mid);
    CHECK(net.a.engine->pending(*chat).empty());
}

void test_duplicated_network() {
    Net net;
    net.duplicate = true;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "dup?", net.now);
    net.pump();
    CHECK(net.b.engine->chats().size() == 1);
    CHECK(net.b.count(Event::Kind::NewChat) == 1);
    CHECK(net.b.count(Event::Kind::Message) == 1);
    const ChatId bob_side = net.b.engine->chats().at(0);
    for (int i = 0; i < 5; ++i)
        CHECK(net.a.engine->send_text(*chat, "m" + std::to_string(i), net.now).has_value());
    net.pump();
    CHECK(net.b.count(Event::Kind::Message) == 6);
    CHECK(net.a.count(Event::Kind::Delivered) == 6);
    (void)bob_side;
}

void test_offline_recipient_gets_it_after_hello() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hello", net.now);
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "hello back", net.now).has_value());
    net.pump();
    net.clear();

    net.b.online = false;
    std::vector<MessageId> sent;
    for (int i = 0; i < 3; ++i)
        sent.push_back(net.a.engine->send_text(*chat, "while away " + std::to_string(i), net.now).value());
    net.pump();
    CHECK(net.b.events.empty());

    // Time passes with no one there: attempts run out, the messages stay queued as failed
    for (int step = 0; step < 4000; ++step) {
        net.now += 1'000;
        net.a.engine->tick(net.now);
        net.pump();
    }
    CHECK(net.a.count(Event::Kind::Failed) == 3);
    auto pending = net.a.engine->pending(*chat);
    CHECK(pending.size() == 3);
    for (const auto &p : pending)
        CHECK(p.failed);

    // Bob comes back and says hello: Alice sends everything at once
    net.b.online = true;
    net.b.engine->on_connected(net.now);
    net.pump();
    CHECK(net.a.count(Event::Kind::PeerOnline) == 1);
    auto got = net.b.of(Event::Kind::Message);
    CHECK(got.size() == 3);
    for (std::size_t i = 0; i < got.size() && i < 3; ++i)
        CHECK(got[i].text == "while away " + std::to_string(i));
    CHECK(net.a.count(Event::Kind::Delivered) == 3);
    CHECK(net.a.engine->pending(*chat).empty());
}

void test_presence_can_be_switched_off() {
    Net net;
    net.make(net.a, "alice", 1);
    EngineConfig quiet;
    quiet.announce_presence = false;
    net.make(net.b, "bob", 2);
    net.revive(net.b, std::move(quiet));
    net.a.engine->start_chat(net.b.prekey.bundle, "x", net.now);
    net.pump();
    net.clear();
    net.b.engine->on_connected(net.now);
    net.pump();
    CHECK(net.a.count(Event::Kind::PeerOnline) == 0);
}

// With presence switched off nobody tells Alice that Bob is back: a message that ran out of
// attempts must still be tried again now and then.
void test_failed_messages_keep_being_tried() {
    Net net;
    net.make(net.a, "alice", 1);
    EngineConfig quiet;
    quiet.announce_presence = false;
    net.make(net.b, "bob", 2);
    net.revive(net.b, std::move(quiet));
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hello", net.now);
    net.pump();
    net.clear();
    net.b.online = false;
    auto mid = net.a.engine->send_text(*chat, "are you there", net.now).value();
    for (int step = 0; step < 3000; ++step) {
        net.now += 1'000;
        net.a.engine->tick(net.now);
        net.pump();
    }
    CHECK(net.a.count(Event::Kind::Failed) == 1);
    CHECK(net.a.engine->pending(*chat).size() == 1 && net.a.engine->pending(*chat)[0].failed);

    net.b.online = true; // no hello: nothing tells Alice
    for (int step = 0; step < 1200; ++step) {
        net.now += 1'000;
        net.a.engine->tick(net.now);
        net.pump();
    }
    CHECK(net.b.count(Event::Kind::Message) == 1 && net.b.of(Event::Kind::Message)[0].mid == mid);
    CHECK(net.a.count(Event::Kind::Delivered) == 1);
    CHECK(net.a.engine->pending(*chat).empty());
    CHECK(net.a.count(Event::Kind::Failed) == 1); // reported once, not on every retry
}

void test_restart_keeps_the_conversation_and_the_queue() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "before restart", net.now);
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();

    // Bob is away while Alice sends; then Alice's app restarts from what it saved
    net.clear();
    net.b.online = false;
    auto pending_mid = net.a.engine->send_text(*chat, "queued across a restart", net.now).value();
    net.pump();
    const Bytes blob = net.a.saved.at(*chat);
    net.revive(net.a);
    CHECK(net.a.engine->restore_chat(blob).has_value());
    CHECK(net.a.engine->chats().size() == 1);
    CHECK(net.a.engine->pending(*chat).size() == 1);

    net.b.online = true;
    net.b.engine->on_connected(net.now);
    net.pump();
    auto got = net.b.of(Event::Kind::Message);
    CHECK(!got.empty() && got.back().text == "queued across a restart" && got.back().mid == pending_mid);
    CHECK(net.a.count(Event::Kind::Delivered) == 1);

    // The restored session keeps working in both directions
    CHECK(net.a.engine->send_text(*chat, "after restart", net.now).has_value());
    CHECK(net.b.engine->send_text(bob_side, "welcome back", net.now).has_value());
    net.pump();
    CHECK(net.b.of(Event::Kind::Message).back().text == "after restart");
    CHECK(net.a.of(Event::Kind::Message).back().text == "welcome back");

    CHECK(!net.a.engine->restore_chat(Bytes { 1, 2, 3 }).has_value());
    Bytes damaged = blob;
    damaged.resize(damaged.size() - 3);
    CHECK(!net.a.engine->restore_chat(damaged).has_value());
}

void test_garbage_is_ignored() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hello", net.now);
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    net.clear();

    MailboxId random_id {};
    randombytes_buf(random_id.data(), random_id.size());
    Bytes garbage(300);
    randombytes_buf(garbage.data(), garbage.size());
    net.b.engine->on_envelope(random_id, garbage, net.now);
    net.b.engine->on_envelope(initial_mailbox_id(net.b.prekey.public_key), garbage, net.now);
    // A real expected id with damaged contents
    auto id = net.a.engine->send_text(*chat, "real", net.now);
    CHECK(id.has_value());
    CHECK(net.b.events.empty());
    net.pump();
    CHECK(net.b.count(Event::Kind::Message) == 1);
    // The conversation is untouched
    CHECK(net.b.engine->send_text(bob_side, "still fine", net.now).has_value());
    net.pump();
    CHECK(net.a.count(Event::Kind::Message) == 1);
}

void test_arguments_are_checked() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hello", net.now);
    net.pump();
    ChatId nobody {};
    CHECK(net.a.engine->send_text(nobody, "x", net.now).error() == Error::UnknownChat);
    CHECK(net.a.engine->send_text(*chat, std::string("\xFF\xFE"), net.now).error() == Error::InvalidArgument);
    CHECK(net.a.engine->send_text(*chat, std::string(MaxTextBytes + 1, 'a'), net.now).error() == Error::InvalidArgument);
    CHECK(net.a.engine->send_text(*chat, std::string(MaxTextBytes, 'a'), net.now).has_value());
    CHECK(net.a.engine->send_reaction(*chat, MessageId {}, "x", false, net.now).error() == Error::InvalidArgument);
    CHECK(net.a.engine->send_reaction(*chat, new_message_id(), "", false, net.now).error() == Error::InvalidArgument);
    CHECK(net.a.engine->send_reaction(*chat, new_message_id(), std::string(40, 'x'), false, net.now).error()
          == Error::InvalidArgument);
    CHECK(net.a.engine->send_reaction(*chat, new_message_id(), "\n", false, net.now).error() == Error::InvalidArgument);
    CHECK(!net.a.engine->start_chat(net.b.prekey.bundle, std::string("\xC0\x80"), net.now).has_value());
    auto forged = net.b.prekey.bundle;
    forged.signature[0] ^= 1;
    CHECK(net.a.engine->start_chat(forged, "hi", net.now).error() == Error::BadSignature);
    CHECK(net.a.engine->send_read(nobody, { new_message_id() }, net.now).error() == Error::UnknownChat);
    // Read receipts for messages Bob never sent are not shown to him
    std::vector<MessageId> unknown;
    for (int i = 0; i < 5; ++i)
        unknown.push_back(new_message_id());
    CHECK(net.a.engine->send_read(*chat, unknown, net.now).has_value());
    net.pump();
    CHECK(net.b.count(Event::Kind::Read) == 0);
    // A long list of read messages goes in several receipts
    const ChatId bob_side = net.b.engine->chats().at(0);
    std::vector<MessageId> many;
    for (int i = 0; i < 70; ++i)
        many.push_back(net.b.engine->send_text(bob_side, "n" + std::to_string(i), net.now).value());
    net.pump();
    CHECK(net.a.engine->send_read(*chat, many, net.now).has_value());
    net.pump();
    CHECK(net.b.count(Event::Kind::Read) == 70);
}

void test_peer_that_reinstalls_replaces_the_chat() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "first life", net.now);
    net.pump();
    net.clear();
    // Alice loses her state and starts again with the same identity, later than anything she
    // said in the old session
    net.revive(net.a);
    net.now += 1'000;
    auto again = net.a.engine->start_chat(net.b.prekey.bundle, "second life", net.now);
    CHECK(again.has_value() && *again == *chat);
    net.pump();
    CHECK(net.b.count(Event::Kind::NewChat) == 1);
    CHECK(net.b.of(Event::Kind::Message).back().text == "second life");
    CHECK(net.b.engine->chats().size() == 1);
    CHECK(net.b.engine->send_text(net.b.engine->chats().at(0), "welcome again", net.now).has_value());
    net.pump();
    CHECK(net.a.of(Event::Kind::Message).back().text == "welcome again");
}

// Both sides talk over a lossy network that reorders and drops a third of everything.
// Every message must arrive exactly once and every sender must end up with an empty queue.
void test_lossy_conversation() {
    for (std::uint64_t seed = 1; seed <= 5; ++seed) {
        Net net;
        net.rng = 0x9E3779B97F4A7C15ull * seed;
        net.make(net.a, "alice", 1);
        net.make(net.b, "bob", 2);
        net.drop = [&](const Net::Packet &) { return net.next() % 100 < 30; };

        std::set<MessageId> sent_by_a;
        std::set<MessageId> sent_by_b;
        MessageId           first {};
        auto                chat = net.a.engine->start_chat(net.b.prekey.bundle, "start", net.now, &first);
        sent_by_a.insert(first);
        ChatId bob_side {};
        int    sent = 0;

        for (int step = 0; step < 6000; ++step) {
            net.now += 1'000;
            if (bob_side == ChatId {} && !net.b.engine->chats().empty())
                bob_side = net.b.engine->chats().at(0);
            if (step < 300 && step % 10 == 0 && sent < 30) {
                sent_by_a.insert(net.a.engine->send_text(*chat, "a" + std::to_string(sent), net.now).value());
                if (bob_side != ChatId {})
                    sent_by_b.insert(net.b.engine->send_text(bob_side, "b" + std::to_string(sent), net.now).value());
                ++sent;
            }
            net.a.engine->tick(net.now);
            net.b.engine->tick(net.now);
            // Reorder what is in flight
            for (std::size_t i = net.queue.size(); i > 1; --i)
                std::swap(net.queue[i - 1], net.queue[net.next() % i]);
            net.pump();
            if (step > 300 && net.a.engine->pending(*chat).empty() && net.b.engine->pending(bob_side).empty())
                break;
        }

        // Receipts of the tail may still be on their way; give the sides a final nudge
        net.a.engine->on_connected(net.now);
        net.b.engine->on_connected(net.now);
        for (int i = 0; i < 20; ++i) {
            net.now += 1'000;
            net.pump();
        }

        CHECK(net.a.engine->pending(*chat).empty());
        CHECK(net.b.engine->pending(bob_side).empty());
        std::multiset<std::string> at_b;
        std::multiset<std::string> at_a;
        for (const auto &e : net.b.of(Event::Kind::Message))
            at_b.insert(e.text);
        for (const auto &e : net.a.of(Event::Kind::Message))
            at_a.insert(e.text);
        CHECK(at_b.size() == 31);
        CHECK(at_a.size() == sent_by_b.size());
        CHECK(std::set<std::string>(at_b.begin(), at_b.end()).size() == at_b.size()); // none twice
        CHECK(std::set<std::string>(at_a.begin(), at_a.end()).size() == at_a.size());
        std::set<MessageId> delivered_a;
        for (const auto &e : net.a.of(Event::Kind::Delivered))
            delivered_a.insert(e.mid);
        CHECK(delivered_a == sent_by_a);
        std::set<MessageId> delivered_b;
        for (const auto &e : net.b.of(Event::Kind::Delivered))
            delivered_b.insert(e.mid);
        CHECK(delivered_b == sent_by_b);
        CHECK(sent_by_b.size() >= 25);
    }
}

void run_for(Net &net, int seconds) {
    for (int i = 0; i < seconds; ++i) {
        net.now += 1'000;
        net.a.engine->tick(net.now);
        net.b.engine->tick(net.now);
        net.pump();
    }
}

bool got_message(const Node &n, const MessageId &mid) {
    for (const auto &e : n.events)
        if (e.kind == Event::Kind::Message && e.mid == mid)
            return true;
    return false;
}

// Review 1: hellos lost while the other side is away must not push it past the ids it watches
void test_lost_hellos_do_not_break_the_chat() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "hey", net.now).has_value());
    net.pump();
    net.b.online = false;
    const std::size_t before = net.a.log.size();
    for (int i = 0; i < 70; ++i)
        net.a.engine->on_connected(net.now);
    std::set<Bytes> hellos;
    for (std::size_t i = before; i < net.a.log.size(); ++i)
        hellos.insert(net.a.log[i].second);
    CHECK(hellos.size() == 1); // the same hello again, not 70 new ones
    net.b.online = true;
    auto mid = net.a.engine->send_text(chat, "are you there", net.now).value();
    net.pump();
    CHECK(got_message(net.b, mid));
    net.a.clear();
    CHECK(net.b.engine->send_text(bob_side, "reply", net.now).has_value());
    net.pump();
    CHECK(net.a.count(Event::Kind::Message) == 1);
    // Once acknowledged, the next connection makes a new hello
    net.a.engine->on_connected(net.now);
    net.pump();
    const std::size_t mark = net.a.log.size();
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.size() > mark);
}

// Review 2: both sides start the chat at the same moment
void test_simultaneous_start() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    MessageId fa {};
    MessageId fb {};
    auto ca = net.a.engine->start_chat(net.b.prekey.bundle, "from alice", net.now, &fa).value();
    auto cb = net.b.engine->start_chat(net.a.prekey.bundle, "from bob", net.now, &fb).value();
    net.pump();
    run_for(net, 30);
    CHECK(net.b.count(Event::Kind::Message) == 1 && got_message(net.b, fa));
    CHECK(net.a.count(Event::Kind::Message) == 1 && got_message(net.a, fb));
    CHECK(net.a.engine->safety_number(ca) == net.b.engine->safety_number(cb));
    auto m1 = net.a.engine->send_text(ca, "after A", net.now).value();
    auto m2 = net.b.engine->send_text(cb, "after B", net.now).value();
    net.pump();
    run_for(net, 30);
    CHECK(got_message(net.b, m1));
    CHECK(got_message(net.a, m2));
    CHECK(net.a.engine->pending(ca).empty());
    CHECK(net.b.engine->pending(cb).empty());
    CHECK(net.a.count(Event::Kind::Message) == 2 && net.b.count(Event::Kind::Message) == 2); // nothing twice
}

// Review 4: a recorded first message must not bring a deleted chat back
void test_replayed_first_message() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    net.a.engine->start_chat(net.b.prekey.bundle, "old secret", net.now).value();
    const auto first = net.a.log.front();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    net.b.engine->remove_chat(bob_side);
    net.b.clear();
    net.b.engine->on_envelope(first.first, first.second, net.now + 60'000);
    CHECK(net.b.events.empty() && net.b.engine->chats().empty());

    // After a restart, from the saved engine state
    const Bytes state = net.b.state;
    net.revive(net.b);
    CHECK(net.b.engine->restore_state(state).has_value());
    net.b.engine->on_envelope(first.first, first.second, net.now + 120'000);
    CHECK(net.b.events.empty() && net.b.engine->chats().empty());

    // A month later even without that state: too old to open
    net.revive(net.b);
    net.b.engine->on_envelope(first.first, first.second, net.now + 30ull * 24 * 3600 * 1000);
    CHECK(net.b.events.empty() && net.b.engine->chats().empty());
    // and one dated far ahead
    Net later;
    later.make(later.a, "alice", 1);
    later.make(later.b, "bob", 2);
    later.a.engine->start_chat(later.b.prekey.bundle, "from the future", later.now + 3ull * 24 * 3600 * 1000).value();
    later.pump();
    CHECK(later.b.engine->chats().empty());
    CHECK(!later.b.engine->restore_state(Bytes { 'S', 'C', 'E', 1, 9 }).has_value());
}

// Review 5: a relay that replays envelopes gets only a few answers out of the recipient
void test_replays_get_few_answers() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    CHECK(net.a.engine->send_text(chat, "msg", net.now).has_value());
    const auto seen = net.a.log.back();
    net.pump();
    // Replays every 6 s for 4 minutes: answered at most once a minute, always with the same
    // receipt, so no answer is a new message of the ratchet
    std::set<Bytes> answers;
    int             answered = 0;
    for (int i = 0; i < 40; ++i) {
        net.now += 6'000;
        const std::size_t before = net.b.log.size();
        net.b.engine->on_envelope(seen.first, seen.second, net.now);
        if (net.b.log.size() > before) {
            ++answered;
            answers.insert(net.b.log.back().second);
        }
        net.queue.clear();
    }
    CHECK(answered >= 1 && answered <= 5);
    CHECK(answers.size() == 1);
    // A replayed first message as well
    const auto      first = net.a.log.front();
    std::set<Bytes> first_answers;
    int             first_answered = 0;
    for (int i = 0; i < 40; ++i) {
        net.now += 6'000;
        const std::size_t before = net.b.log.size();
        net.b.engine->on_envelope(first.first, first.second, net.now);
        if (net.b.log.size() > before) {
            ++first_answered;
            first_answers.insert(net.b.log.back().second);
        }
        net.queue.clear();
    }
    CHECK(first_answered <= 5);
    CHECK(first_answers.size() <= 1);
}

// Release review 27.11: a message replayed for hours is answered again at most eight times, the
// pauses growing (at once, after a minute, ten minutes, an hour, then every hour), always with the
// receipt sent for it at first
void test_replays_are_answered_at_most_eight_times() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    CHECK(net.a.engine->send_text(chat, "msg", net.now).has_value());
    const auto seen = net.a.log.back();
    net.pump();
    std::set<Bytes>            answers;
    std::vector<std::uint64_t> at;
    for (int i = 0; i < 24 * 120; ++i) {
        net.now += 30'000;
        const std::size_t before = net.b.log.size();
        net.b.engine->on_envelope(seen.first, seen.second, net.now);
        if (net.b.log.size() > before) {
            at.push_back(net.now);
            answers.insert(net.b.log.back().second);
        }
        net.queue.clear();
    }
    CHECK(at.size() == 8);
    CHECK(answers.size() == 1);
    const std::uint64_t pauses[] = { 60'000, 600'000, 3'600'000, 3'600'000, 3'600'000, 3'600'000, 3'600'000 };
    for (std::size_t i = 1; i < at.size() && i <= std::size(pauses); ++i) {
        CHECK(at[i] - at[i - 1] >= pauses[i - 1]);
        CHECK(at[i] - at[i - 1] < pauses[i - 1] + 30'000);
    }
}

// Review 5: ordinary messages of one step have the same size on the wire
void test_envelope_sizes() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "short", net.now).value();
    net.pump();
    CHECK(net.a.engine->send_text(chat, "short", net.now).has_value());
    CHECK(net.a.engine->send_text(chat, "other", net.now).has_value());
    const auto &log = net.a.log;
    // Ordinary messages of one step look the same; the first one carries the ML-KEM ciphertext
    // and has a size of its own (PQXDH)
    CHECK(log.size() >= 3 && log[log.size() - 1].second.size() == log[log.size() - 2].second.size());
    CHECK(log.size() >= 3 && log.front().second.size() > log.back().second.size() + 1000);
    std::set<std::size_t> sizes;
    for (std::size_t len : { 0, 100, 300, 700, 1500, 3000, 3900 }) {
        CHECK(net.a.engine->send_text(chat, std::string(len, 'x'), net.now).has_value());
        sizes.insert(net.a.log.back().second.size());
    }
    CHECK(sizes.size() == 5);
    net.pump();
}

// Review 3: a state rolled back to an older copy must not encrypt two texts with one keystream
void test_rollback_does_not_reuse_the_keystream() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "hey", net.now).has_value());
    net.pump();
    const Bytes snapshot = net.a.saved.at(chat);
    CHECK(net.a.engine->send_text(chat, std::string(200, 'A'), net.now).has_value());
    const Bytes w1 = net.a.log.back().second;
    net.revive(net.a);
    CHECK(net.a.engine->restore_chat(snapshot).has_value());
    CHECK(net.a.engine->send_text(chat, std::string(200, 'B'), net.now).has_value());
    const Bytes w2 = net.a.log.back().second;
    // frame length (2), version (1), sealed header (24 + 48 + 16), nonce (24); the text starts at 26
    const std::size_t off = 2 + 1 + 88 + 24 + 26;
    int               equal_xor = 0;
    for (std::size_t i = off; i < off + 200 && i < w1.size() && i < w2.size(); ++i)
        if ((w1[i] ^ w2[i]) == ('A' ^ 'B'))
            ++equal_xor;
    CHECK(equal_xor < 10);
}

// Review 3: nothing goes out from a state that could not be saved
void test_unsaved_state_is_not_sent_from() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    net.a.fail_saves = true;
    const std::size_t before = net.a.log.size();
    auto              mid    = net.a.engine->send_text(chat, "held back", net.now).value();
    net.a.engine->tick(net.now + 20'000);
    net.a.engine->on_connected(net.now + 20'000);
    CHECK(net.a.log.size() == before);
    net.a.fail_saves = false;
    net.now += 21'000;
    net.a.engine->tick(net.now);
    net.pump();
    CHECK(got_message(net.b, mid));
    CHECK(net.a.engine->pending(chat).empty());
}

// Review 7: a receipt lost and then many more messages: the message is still settled
void test_lost_receipt_then_many_messages() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    auto mid = net.a.engine->send_text(chat, "M", net.now).value();
    net.b.engine->on_envelope(net.queue.front().id, net.queue.front().wire, net.now);
    net.queue.clear(); // Bob has it, his receipt is lost
    for (int i = 0; i < 300; ++i) {
        CHECK(net.a.engine->send_text(chat, "x" + std::to_string(i), net.now).has_value());
        net.pump();
    }
    run_for(net, 2 * 3600);
    bool still_pending = false;
    for (const auto &p : net.a.engine->pending(chat))
        if (p.mid == mid)
            still_pending = true;
    CHECK(!still_pending);
}

// Review 7: a message that cannot be delivered for a week is taken out of the queue
void test_undeliverable_message_is_given_up() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    net.b.online = false;
    auto mid = net.a.engine->send_text(chat, "lost", net.now).value();
    for (int step = 0; step < 8 * 24 * 4; ++step) {
        net.now += 900'000;
        net.a.engine->tick(net.now);
        net.pump();
    }
    auto gave_up = net.a.of(Event::Kind::GaveUp);
    CHECK(gave_up.size() == 1 && gave_up[0].mid == mid);
    CHECK(net.a.engine->pending(chat).empty());
}

// Review 8: bounded queue, bounded bursts, bounded requests from strangers
void test_limits() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    EngineConfig small;
    small.max_queue = 100;
    net.revive(net.a, std::move(small));
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    net.b.online = false;
    for (int i = 0; i < 100; ++i)
        CHECK(net.a.engine->send_text(chat, "q" + std::to_string(i), net.now).has_value());
    CHECK(net.a.engine->send_text(chat, "one too many", net.now).error() == Error::QueueFull);
    const std::size_t before = net.a.log.size();
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.size() - before <= 33); // a hello and one batch, the rest later
    net.b.online = true;
    run_for(net, 120);
    CHECK(net.b.count(Event::Kind::Message) == 101);
    CHECK(net.a.engine->pending(chat).empty());

    // Strangers: no more than max_requests unanswered chats
    Net crowd;
    crowd.make(crowd.b, "bob", 2);
    std::vector<std::unique_ptr<Engine>> strangers;
    struct Wire : Transport {
        Engine *to  = nullptr;
        std::uint64_t now = 0;
        void send(const MailboxId &id, const Bytes &wire) override {
            if (to)
                to->on_envelope(id, wire, now);
        }
    };
    std::vector<std::unique_ptr<Wire>> wires;
    for (int i = 0; i < 25; ++i) {
        std::array<std::uint8_t, 32> seed {};
        seed[0] = 50;
        seed[1] = static_cast<std::uint8_t>(i);
        auto wire = std::make_unique<Wire>();
        wire->to  = crowd.b.engine.get();
        wire->now = crowd.now;
        EngineConfig c;
        c.identity  = IdentityKeys::from_seed(seed).value();
        c.transport = wire.get();
        strangers.push_back(std::make_unique<Engine>(std::move(c)));
        CHECK(strangers.back()->start_chat(crowd.b.prekey.bundle, "spam " + std::to_string(i), crowd.now).has_value());
        wires.push_back(std::move(wire));
    }
    CHECK(crowd.b.engine->chats().size() == 20);
    int requests = 0;
    for (const auto &e : crowd.b.of(Event::Kind::NewChat))
        requests += e.request ? 1 : 0;
    CHECK(requests == 20);
    CHECK(crowd.b.engine->is_request(crowd.b.engine->chats().at(0)));
    CHECK(crowd.b.engine->accept_chat(crowd.b.engine->chats().at(0)).has_value());
    CHECK(!crowd.b.engine->is_request(crowd.b.engine->chats().at(0)));
}

// Review 9: a saved chat must belong to the identity it claims
void test_restore_checks_the_peer() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    Bytes blob = net.a.saved.at(chat);
    CHECK(net.a.engine->restore_chat(blob).has_value());
    blob[4] ^= 1; // the peer key right after the magic
    CHECK(!net.a.engine->restore_chat(blob).has_value());
}

// Review 6: an envelope that is not ours costs a lookup, not the ids of every chat
void test_foreign_envelopes_are_cheap() {
    IdentityKeys me  = IdentityKeys::from_seed(std::array<std::uint8_t, 32> { 7 }).value();
    SignedPreKey spk = SignedPreKey::generate(me, 1).value();
    struct Null : Transport {
        void send(const MailboxId &, const Bytes &) override {}
    } null;
    EngineConfig c;
    c.identity     = me;
    c.prekeys      = { spk };
    c.transport    = &null;
    c.max_requests = 1000;
    Engine engine(std::move(c));
    for (int i = 0; i < 100; ++i) {
        std::array<std::uint8_t, 32> seed {};
        seed[0]    = 100;
        seed[1]    = static_cast<std::uint8_t>(i);
        auto peer  = IdentityKeys::from_seed(seed).value();
        auto start = Session::initiate(peer, spk.bundle,
                                       Payload::make_text(new_message_id(), "x", 1'000'000).encode().value())
                         .value();
        engine.on_envelope(start.mailbox_id, frame_envelope(start.wire), 1'000'000);
    }
    CHECK(engine.chats().size() == 100);
    Bytes junk = frame_envelope(Bytes(300, 1));
    const auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < 2000; ++r) {
        MailboxId id {};
        randombytes_buf(id.data(), id.size());
        engine.on_envelope(id, junk, 1'000'000);
    }
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("foreign envelopes with 100 chats: %.1f us each\n", us / 2000.0);
    CHECK(us / 2000.0 < 500.0);
}

// A receipt is not sent from a state that was not saved either
void test_unsaved_state_sends_no_receipt() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    net.clear();
    net.b.fail_saves = true;
    auto mid = net.a.engine->send_text(chat, "while Bob cannot save", net.now).value();
    net.pump();
    CHECK(got_message(net.b, mid));
    CHECK(net.a.count(Event::Kind::Delivered) == 0);
    net.b.fail_saves = false;
    run_for(net, 30);
    CHECK(net.a.count(Event::Kind::Delivered) == 1);
    CHECK(net.b.count(Event::Kind::Message) == 1);
}

// Up to MaxSkip messages may be lost in a row: the next one is still read at once
void test_long_gap_is_still_read() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    bool lose = true;
    net.drop  = [&](const Net::Packet &p) { return lose && p.from == &net.a; };
    for (int i = 0; i < 90; ++i)
        CHECK(net.a.engine->send_text(chat, "lost " + std::to_string(i), net.now).has_value());
    net.pump();
    lose     = false;
    auto mid = net.a.engine->send_text(chat, "after the gap", net.now).value();
    net.pump();
    CHECK(got_message(net.b, mid));
}

void test_payload_codec() {
    const MessageId m1 = new_message_id();
    const MessageId m2 = new_message_id();
    auto text = Payload::decode(Payload::make_text(m1, "h\xC3\xA9llo \xF0\x9F\x98\x80", 12345, m2).encode().value());
    CHECK(text.has_value() && text->mid == m1 && text->reply_to == m2 && text->sent_at == 12345
          && text->text == "h\xC3\xA9llo \xF0\x9F\x98\x80");
    auto receipt = Payload::decode(Payload::make_receipt(Payload::ReceiptKind::Read, { m1, m2 }).encode().value());
    CHECK(receipt.has_value() && receipt->kind == Payload::ReceiptKind::Read && receipt->mids.size() == 2);
    auto reaction = Payload::decode(Payload::make_reaction(m1, m2, "\xE2\x9D\xA4", false).encode().value());
    CHECK(reaction.has_value() && reaction->target == m2 && reaction->emoji == "\xE2\x9D\xA4" && !reaction->remove);
    CHECK(Payload::decode(Payload::make_hello(m1).encode().value()).has_value());

    CHECK(!Payload::decode(Bytes {}).has_value());
    CHECK(!Payload::decode(Bytes { 2, 4 }).has_value());      // unknown version
    CHECK(!Payload::decode(Bytes { 1, 9 }).has_value());      // unknown type
    Bytes long_hello = Payload::make_hello(m1).encode().value();
    long_hello.push_back(0);
    CHECK(!Payload::decode(long_hello).has_value()); // trailing bytes on a hello
    Bytes zero_mid = Payload::make_text(m1, "x", 1).encode().value();
    std::fill(zero_mid.begin() + 2, zero_mid.begin() + 10, 0);
    CHECK(!Payload::decode(zero_mid).has_value());
    Bytes bad_utf8 = Payload::make_text(m1, "x", 1).encode().value();
    bad_utf8.push_back(0xFF);
    CHECK(!Payload::decode(bad_utf8).has_value());
    Bytes truncated_surrogate = Payload::make_text(m1, "", 1).encode().value();
    for (std::uint8_t b : { 0xED, 0xA0, 0x80 }) // a UTF-16 surrogate encoded in UTF-8
        truncated_surrogate.push_back(b);
    CHECK(!Payload::decode(truncated_surrogate).has_value());
    Bytes long_text = Payload::make_text(m1, std::string(MaxTextBytes, 'a'), 1).encode().value();
    long_text.push_back('a');
    CHECK(!Payload::decode(long_text).has_value());
    Bytes cut = Payload::make_text(m1, "hi", 1).encode().value();
    cut.resize(10);
    CHECK(!Payload::decode(cut).has_value());

    // The encoder refuses what the decoder refuses instead of cutting a length to one byte: a
    // topic of 256 bytes used to go out with a length of 0 and the topic glued to the text
    CHECK(Payload::make_text(m1, std::string(MaxTextBytes, 'a'), 1, {}, 0, std::string(MaxTopicBytes, 't')).encode());
    CHECK(Payload::make_text(m1, "x", 1, {}, 0, std::string(256, 't')).encode().error() == Error::InvalidArgument);
    CHECK(!Payload::make_text(m1, "x", 1, {}, 0, std::string(MaxTopicBytes + 1, 't')).encode().has_value());
    CHECK(!Payload::make_text(m1, std::string(MaxTextBytes + 1, 'a'), 1).encode().has_value());
    CHECK(!Payload::make_text(m1, std::string("\xFF"), 1).encode().has_value());
    CHECK(!Payload::make_text(m1, "x", 1, {}, 0, std::string("\xC0\x80")).encode().has_value());
    CHECK(!Payload::make_text(MessageId {}, "x", 1).encode().has_value());
    CHECK(!Payload::make_hello(MessageId {}).encode().has_value());
    CHECK(!Payload::make_receipt(Payload::ReceiptKind::Read, {}).encode().has_value());
    CHECK(Payload::make_receipt(Payload::ReceiptKind::Read, std::vector<MessageId>(MaxReceiptMids, m1)).encode());
    CHECK(!Payload::make_receipt(Payload::ReceiptKind::Read, std::vector<MessageId>(MaxReceiptMids + 1, m1)).encode());
    // 256 ids used to be written with a count of 0
    CHECK(!Payload::make_receipt(Payload::ReceiptKind::Read, std::vector<MessageId>(256, m1)).encode().has_value());
    auto odd_kind = Payload::make_receipt(Payload::ReceiptKind::Read, { m1 });
    odd_kind.kind = static_cast<Payload::ReceiptKind>(7);
    CHECK(!odd_kind.encode().has_value());
    CHECK(!Payload::make_reaction(m1, m2, "", false).encode().has_value());
    CHECK(Payload::make_reaction(m1, m2, "", true).encode().has_value());
    CHECK(!Payload::make_reaction(m1, MessageId {}, "x", false).encode().has_value());
    CHECK(!Payload::make_reaction(m1, m2, std::string(MaxEmojiBytes + 1, 'x'), false).encode().has_value());
    CHECK(!Payload::make_reaction(m1, m2, "\x07", false).encode().has_value());
}

void test_cancelled_message_never_arrives() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hello", net.now);
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "hello back", net.now).has_value());
    net.pump();
    net.clear();

    // Bob is away: two messages wait; the first is taken back before he returns
    net.b.online = false;
    const auto kept      = net.a.engine->send_text(*chat, "kept", net.now).value();
    const auto withdrawn = net.a.engine->send_text(*chat, "withdrawn", net.now).value();
    net.pump();
    CHECK(net.a.engine->cancel(*chat, withdrawn));
    CHECK(!net.a.engine->cancel(*chat, withdrawn)); // gone already
    CHECK(net.a.engine->pending(*chat).size() == 1);
    CHECK(net.a.engine->pending(*chat).at(0).mid == kept);

    // The queue survives a restart without it
    auto blob = net.a.saved.at(*chat);
    net.a.engine->remove_chat(*chat);
    CHECK(net.a.engine->restore_chat(blob).has_value());
    CHECK(net.a.engine->pending(*chat).size() == 1);

    net.b.online = true;
    net.b.engine->on_connected(net.now);
    for (int step = 0; step < 30; ++step) {
        net.now += 1'000;
        net.a.engine->tick(net.now);
        net.pump();
    }
    auto got = net.b.of(Event::Kind::Message);
    CHECK(got.size() == 1);
    CHECK(!got.empty() && got[0].text == "kept");
    CHECK(net.a.engine->pending(*chat).empty());
    // Not waiting any more: a delivered message cannot be taken back
    CHECK(!net.a.engine->cancel(*chat, kept));
}

// Review 27.11: replayed envelopes must not use up the ratchet. Every answer to a replay used to be
// a new message, and past MailboxWindow of them the other side never found Bob's messages again.
void test_replays_do_not_burn_the_window() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "hi back", net.now).has_value());
    net.pump();
    for (int i = 0; i < 60; ++i)
        CHECK(net.a.engine->send_text(chat, "m" + std::to_string(i), net.now).has_value());
    net.pump();
    std::vector<std::pair<MailboxId, Bytes>> recorded(net.a.log.end() - 60, net.a.log.end());

    // Alice is away; anyone replays her old envelopes to Bob, again and again
    net.a.online = false;
    for (int round = 0; round < 4; ++round) {
        net.now += 61'000;
        for (const auto &[id, wire] : recorded)
            net.b.engine->on_envelope(id, wire, net.now);
        net.pump();
    }

    // Alice is back and still reads what Bob writes
    net.a.online = true;
    net.a.clear();
    CHECK(net.b.engine->send_text(bob_side, "after the replays", net.now).has_value());
    net.pump();
    auto got = net.a.of(Event::Kind::Message);
    CHECK(got.size() == 1 && got[0].text == "after the replays");
}


// A message lost while the conversation went on for many turns of the ratchet: the other side has
// dropped the key of the old bytes by then, so the resend is sealed again in the current chain
void test_old_message_is_sealed_again() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    bool lose = true;
    net.drop  = [&](const Net::Packet &p) { return lose && p.from == &net.a; };
    auto lost = net.a.engine->send_text(chat, "lost once", net.now).value();
    net.pump();
    lose = false;
    for (int i = 0; i < 3 * static_cast<int>(MaxSkippedSteps); ++i) {
        CHECK(net.a.engine->send_text(chat, "a" + std::to_string(i), net.now).has_value());
        net.pump();
        CHECK(net.b.engine->send_text(bob_side, "b" + std::to_string(i), net.now).has_value());
        net.pump();
    }
    CHECK(!got_message(net.b, lost));
    run_for(net, 15);
    CHECK(got_message(net.b, lost));
    CHECK(net.a.engine->pending(chat).empty());
}

// Release review 27.11: a hello lost while the conversation went on for many turns of the ratchet.
// The other side drops the key of the old bytes after MaxSkippedSteps steps, so a hello sent byte for
// byte forever would never be read nor acknowledged; it is sealed again in the current chain.
void test_lost_hello_is_sealed_again() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    bool lose = true;
    net.drop  = [&](const Net::Packet &p) { return lose && p.from == &net.a; };
    net.a.engine->on_connected(net.now);
    const auto hello = net.a.log.back();
    net.pump();
    lose = false;
    for (int i = 0; i < 3 * static_cast<int>(MaxSkippedSteps); ++i) {
        CHECK(net.a.engine->send_text(chat, "a" + std::to_string(i), net.now).has_value());
        net.pump();
        CHECK(net.b.engine->send_text(bob_side, "b" + std::to_string(i), net.now).has_value());
        net.pump();
    }
    // The old bytes cannot be read any more
    net.b.clear();
    net.b.engine->on_envelope(hello.first, hello.second, net.now);
    net.pump();
    CHECK(net.b.count(Event::Kind::PeerOnline) == 0);
    // The next connection sends it sealed again: read, and acknowledged
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.back().second != hello.second);
    net.pump();
    CHECK(net.b.count(Event::Kind::PeerOnline) == 1);
    // Acknowledged: the connection after that makes a new hello, which is read as well
    net.b.clear();
    net.a.engine->on_connected(net.now);
    net.pump();
    CHECK(net.b.count(Event::Kind::PeerOnline) == 1);
    // A hello sealed in the current step is still sent byte for byte while it waits
    net.b.online = false;
    net.a.engine->on_connected(net.now);
    const auto waiting = net.a.log.back().second;
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.back().second == waiting);
    // and survives a restart with the step it was sealed at
    const Bytes blob = net.a.saved.at(chat);
    net.revive(net.a);
    CHECK(net.a.engine->restore_chat(blob).has_value());
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.back().second == waiting);
}


EngineConfig probing_config() {
    EngineConfig c;
    c.retry_ms        = { 2'000, 4'000, 6'000 };
    c.max_attempts    = 3;
    c.probe_when_away = true;
    c.probe_ms        = { 5'000, 15'000, 30'000, 60'000, 120'000, 300'000 };
    c.flush_batch     = 4;
    return c;
}

// Review 27.11, glare: both start at once, and the losing side's first message arrives only after
// that side moved into the winner's session and acknowledged there. It must not replace the live
// session, or the winner talks into a session the other side no longer has.
void test_late_start_of_the_glare_loser() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    const bool a_wins = std::lexicographical_compare(net.a.identity.public_key.begin(), net.a.identity.public_key.end(),
                                                     net.b.identity.public_key.begin(), net.b.identity.public_key.end());
    Node &w  = a_wins ? net.a : net.b;
    Node &l  = a_wins ? net.b : net.a;
    auto  cw = w.engine->start_chat(l.prekey.bundle, "from the winner", net.now).value();
    auto  cl = l.engine->start_chat(w.prekey.bundle, "from the loser", net.now).value();
    CHECK(net.queue.size() == 2 && net.queue[1].from == &l);
    const auto late = net.queue[1];
    net.queue.erase(net.queue.begin() + 1);
    net.pump(); // the loser takes the winner's start, moves its text into it and acknowledges
    CHECK(w.engine->is_answered(cw));
    net.now += 1'000;
    w.engine->on_envelope(late.id, late.wire, net.now);
    net.pump();
    run_for(net, 30);
    auto m1 = w.engine->send_text(cw, "after", net.now).value();
    auto m2 = l.engine->send_text(cl, "after too", net.now).value();
    net.pump();
    run_for(net, 30);
    CHECK(got_message(l, m1));
    CHECK(got_message(w, m2));
    CHECK(w.engine->pending(cw).empty());
    CHECK(l.engine->pending(cl).empty());
    CHECK(w.count(Event::Kind::Message) == 2 && l.count(Event::Kind::Message) == 2); // nothing twice
    CHECK(w.count(Event::Kind::NewChat) == 0);
    CHECK(w.engine->safety_number(cw) == l.engine->safety_number(cl));
}

// Review 27.11: a new start with someone whose chat still holds a queue carries the queue over
void test_new_start_keeps_the_queue() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    net.b.online = false;
    const auto q1 = net.a.engine->send_text(chat, "waiting 1", net.now).value();
    const auto q2 = net.a.engine->send_text(chat, "waiting 2", net.now).value();
    net.pump();
    net.now += 5'000;
    MessageId first {};
    auto      again = net.a.engine->start_chat(net.b.prekey.bundle, "", net.now, &first);
    CHECK(again.has_value() && *again == chat);
    const auto pending = net.a.engine->pending(chat);
    CHECK(pending.size() == 3 && pending[0].mid == first && pending[1].mid == q1 && pending[2].mid == q2);
    net.b.online = true;
    run_for(net, 30);
    CHECK(got_message(net.b, q1) && got_message(net.b, q2));
    CHECK(net.b.count(Event::Kind::Message) == 3); // "hi" and the two; the empty first text only opened the session
    CHECK(net.a.engine->pending(chat).empty());
    CHECK(net.b.engine->send_text(bob_side, "in the new session", net.now).has_value());
    net.pump();
    CHECK(net.a.of(Event::Kind::Message).back().text == "in the new session");
}

// Review 27.11: probing state used to be lost with a restart; the failed messages then waited for
// the other side to announce itself, which it never does when it only comes back to the network
void test_away_state_survives_a_restart() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    net.revive(net.a, probing_config());
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    net.b.online = false;
    const auto mid = net.a.engine->send_text(chat, "while you are away", net.now).value();
    run_for(net, 20);
    CHECK(net.a.engine->is_away(chat));
    const Bytes blob = net.a.saved.at(chat);
    net.revive(net.a, probing_config());
    CHECK(net.a.engine->restore_chat(blob).has_value());
    CHECK(net.a.engine->is_away(chat));
    net.b.online = true; // back on the network, but says nothing
    run_for(net, 30);
    CHECK(got_message(net.b, mid));
    CHECK(net.a.engine->pending(chat).empty());
    CHECK(!net.a.engine->is_away(chat));
}

// Release review 27.11: a message from a contact who was away reaches the application before the
// envelope it came in saves or sends anything. The application keeps it then (the inbox); a session
// saved first, past the key of the message, would lose it to a crash in between.
void test_message_is_kept_before_anything_is_saved() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    net.revive(net.b, probing_config());
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    // Alice is away while Bob writes to her
    net.a.online = false;
    const auto waiting = net.b.engine->send_text(bob_side, "waiting for alice", net.now).value();
    run_for(net, 20);
    CHECK(net.b.engine->is_away(bob_side));
    // She is back and writes first
    net.a.online = true;
    net.b.trace.clear();
    net.b.clear();
    const auto mid = net.a.engine->send_text(chat, "back", net.now).value();
    net.pump();
    CHECK(got_message(net.b, mid));
    CHECK(!net.b.trace.empty() && net.b.trace.front() == "message");
    CHECK(net.b.count(Event::Kind::PeerOnline) == 1);
    CHECK(!net.b.engine->is_away(bob_side));
    // and what waited for her goes out at once
    CHECK(got_message(net.a, waiting));
    CHECK(net.b.engine->pending(bob_side).empty());

    // The first message of a session as well: the message before the state that remembers it
    Net first;
    first.make(first.a, "alice", 1);
    first.make(first.b, "bob", 2);
    first.b.trace.clear();
    first.a.engine->start_chat(first.b.prekey.bundle, "hello", first.now).value();
    first.pump();
    CHECK(first.b.count(Event::Kind::Message) == 1);
    CHECK(!first.b.trace.empty() && first.b.trace.front() == "message");
}

// Review 27.11: the same hello played again makes the other side send its queue at most once per
// five minutes, not every minute
void test_replayed_hello_flushes_rarely() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    net.a.engine->on_connected(net.now);
    const auto hello = net.a.log.back();
    net.pump();
    net.a.online = false;
    CHECK(net.b.engine->send_text(bob_side, "for alice", net.now).has_value());
    const Bytes waiting = net.b.log.back().second;
    net.pump();
    int flushes = 0;
    for (int i = 0; i < 60; ++i) {
        net.now += 10'000;
        const std::size_t before = net.b.log.size();
        net.b.engine->on_envelope(hello.first, hello.second, net.now);
        for (std::size_t k = before; k < net.b.log.size(); ++k)
            flushes += net.b.log[k].second == waiting ? 1 : 0;
        net.queue.clear();
    }
    CHECK(flushes >= 1 && flushes <= 2);
    (void)chat;
}

// Live test 28.11: the hello sent the moment a device connects was lost on the real network every
// time. A few seconds later the device says it again (the same bytes while unacknowledged), and the
// other side, probing slowly by then, sends what waited at once instead of at its next probe.
void test_hello_lost_at_connect_goes_again() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    net.revive(net.a, probing_config());
    net.revive(net.b, probing_config());
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    net.b.online = false;
    const auto mid = net.a.engine->send_text(chat, "while you are away", net.now).value();
    run_for(net, 240); // away, probed at 5, 20, 50, 110 and 230 s: the next probe is minutes off
    CHECK(net.a.engine->is_away(chat));
    net.b.online = true;
    net.drop = [&](const Net::Packet &packet) { return packet.from == &net.b; };
    net.b.engine->on_connected(net.now);
    net.pump();
    net.drop = nullptr;
    CHECK(net.a.engine->is_away(chat));
    CHECK(!got_message(net.b, mid));
    net.now += 4'000;
    const std::size_t before = net.b.log.size();
    net.b.engine->announce_again(net.now);
    CHECK(net.b.log.size() == before + 1);
    net.pump();
    CHECK(!net.a.engine->is_away(chat));
    CHECK(got_message(net.b, mid));
    CHECK(net.a.engine->pending(chat).empty());
    // Acknowledged now: saying it again seals nothing new and sends nothing
    const std::size_t after = net.b.log.size();
    net.now += 11'000;
    net.b.engine->announce_again(net.now);
    CHECK(net.b.log.size() == after);
}

// Live test 28.11: the other side opened the app for a moment, its hello was read here and it closed
// before our receipt for it came. Opening again a few minutes later it says the same hello byte for
// byte. That used to send nothing while the last flush here was under five minutes old, and what
// waited went only at the next probe, up to five minutes on.
void test_repeated_hello_brings_back_the_away_side() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    net.revive(net.a, probing_config());
    net.revive(net.b, probing_config());
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    // Bob's hello reaches Alice, her receipt for it is lost
    net.drop = [&](const Net::Packet &packet) { return packet.from == &net.a; };
    net.b.engine->on_connected(net.now);
    net.pump();
    net.drop = nullptr;
    net.b.online = false;
    const auto mid = net.a.engine->send_text(chat, "while you are away", net.now).value();
    run_for(net, 240); // away, probed at 5, 20, 50, 110 and 230 s; the hello came under 5 minutes ago
    CHECK(net.a.engine->is_away(chat));
    net.a.clear();
    net.b.online = true;
    net.b.engine->on_connected(net.now); // the same hello again: Alice has read it before
    net.pump();
    CHECK(net.a.count(Event::Kind::PeerOnline) == 1);
    CHECK(!net.a.engine->is_away(chat));
    CHECK(got_message(net.b, mid));
    CHECK(net.a.engine->pending(chat).empty());
}

// Review 27.11: the application names its messages from the start; an id used once is refused
void test_caller_gives_the_message_id() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const MessageId mine = new_message_id();
    auto            sent = net.a.engine->send_text(chat, "with my id", net.now, {}, 0, {}, mine);
    CHECK(sent.has_value() && *sent == mine);
    CHECK(net.a.engine->send_text(chat, "again", net.now, {}, 0, {}, mine).error() == Error::DuplicateId);
    net.pump();
    CHECK(got_message(net.b, mine));
    CHECK(net.a.count(Event::Kind::Delivered) == 2 && net.a.of(Event::Kind::Delivered).back().mid == mine);
    CHECK(net.a.engine->send_text(chat, "after delivery", net.now, {}, 0, {}, mine).error() == Error::DuplicateId);
    const Bytes blob = net.a.saved.at(chat);
    net.revive(net.a);
    CHECK(net.a.engine->restore_chat(blob).has_value());
    CHECK(net.a.engine->send_text(chat, "after a restart", net.now, {}, 0, {}, mine).error() == Error::DuplicateId);
    CHECK(net.a.engine->send_text(chat, "a new one", net.now).has_value());
}

// Release review 27.11: what still waits in a chat can be taken out as it was written, to go into a
// new session when the person starts over
void test_queued_payloads_as_written() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "", net.now).value();
    CHECK(net.a.engine->queued_payloads(chat).empty()); // the first message only opens the session
    net.b.online = false;
    const MessageId mine = new_message_id();
    CHECK(net.a.engine->send_text(chat, "one", net.now, {}, 60, "owner:file", mine).has_value());
    const auto two = net.a.engine->send_text(chat, "two", net.now + 1).value();
    const auto waiting = net.a.engine->queued_payloads(chat);
    CHECK(waiting.size() == 2);
    if (waiting.size() == 2) {
        CHECK(waiting[0].type == Payload::Type::Text && waiting[0].mid == mine && waiting[0].text == "one"
              && waiting[0].ttl_s == 60 && waiting[0].topic == "owner:file" && waiting[0].sent_at == net.now);
        CHECK(waiting[1].mid == two && waiting[1].text == "two");
    }
    CHECK(net.a.engine->pending(chat).size() == 3); // still waiting in the chat as well
    net.a.engine->remove_chat(chat);
    CHECK(net.a.engine->queued_payloads(chat).empty());
}

// Review 27.11: a first message dropped because too many requests wait is not remembered as seen,
// so the same envelope opens once a request is settled
void test_start_over_the_limit_opens_later() {
    Net net;
    net.make(net.b, "bob", 2);
    EngineConfig small;
    small.max_requests = 2;
    net.revive(net.b, std::move(small));
    struct Capture : Transport {
        std::vector<std::pair<MailboxId, Bytes>> log;
        void send(const MailboxId &id, const Bytes &wire) override { log.emplace_back(id, wire); }
    };
    std::vector<std::unique_ptr<Capture>> captures;
    std::vector<std::unique_ptr<Engine>>  strangers;
    std::vector<ChatId>                   ids;
    for (int i = 0; i < 3; ++i) {
        std::array<std::uint8_t, 32> seed {};
        seed[0] = 70;
        seed[1] = static_cast<std::uint8_t>(i);
        captures.push_back(std::make_unique<Capture>());
        EngineConfig c;
        c.identity  = IdentityKeys::from_seed(seed).value();
        c.transport = captures.back().get();
        ids.push_back(c.identity.public_key);
        strangers.push_back(std::make_unique<Engine>(std::move(c)));
        CHECK(strangers.back()->start_chat(net.b.prekey.bundle, "hello " + std::to_string(i), net.now).has_value());
        const auto &first = captures.back()->log.front();
        net.b.engine->on_envelope(first.first, first.second, net.now);
    }
    CHECK(net.b.engine->chats().size() == 2);
    net.b.engine->remove_chat(ids[0]);
    const auto &third = captures[2]->log.front();
    net.b.engine->on_envelope(third.first, third.second, net.now + 10'000);
    const auto chats = net.b.engine->chats();
    CHECK(chats.size() == 2 && std::find(chats.begin(), chats.end(), ids[2]) != chats.end());
}

// Review 27.11: a device says it is online only to chats used within the last 30 days
void test_hello_only_to_recent_chats() {
    Net net;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
    net.pump();
    const ChatId bob_side = net.b.engine->chats().at(0);
    CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
    net.pump();
    const std::uint64_t day = 24ull * 3600 * 1000;
    net.now += 29 * day;
    std::size_t before = net.a.log.size();
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.size() == before + 1); // a hello
    net.pump();
    net.now += 31 * day;
    before = net.a.log.size();
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.size() == before);
    // Used again: announced again
    CHECK(net.a.engine->send_text(chat, "a month later", net.now).has_value());
    net.pump();
    before = net.a.log.size();
    net.a.engine->on_connected(net.now);
    CHECK(net.a.log.size() == before + 1);
}

// Review 27.11: the wall clock going back a day must not hold a waiting message for a day
void test_clock_going_back_does_not_hold_messages() {
    for (const bool probing : { false, true }) {
        Net net;
        net.now = 100ull * 24 * 3600 * 1000;
        net.make(net.a, "alice", 1);
        net.make(net.b, "bob", 2);
        if (probing)
            net.revive(net.a, probing_config());
        auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "hi", net.now).value();
        net.pump();
        const ChatId bob_side = net.b.engine->chats().at(0);
        CHECK(net.b.engine->send_text(bob_side, "ready", net.now).has_value());
        net.pump();
        net.b.online   = false;
        const auto mid = net.a.engine->send_text(chat, "before the clock went back", net.now).value();
        run_for(net, probing ? 20 : 12);
        CHECK(!probing || net.a.engine->is_away(chat));
        net.now -= 24ull * 3600 * 1000;
        net.b.online = true;
        run_for(net, 400);
        CHECK(got_message(net.b, mid));
        CHECK(net.a.engine->pending(chat).empty());
    }
}


// A chat is admitted before it is taken: refused, the first message is neither answered nor
// remembered, and the same bytes open once the answer is yes
void test_admission_before_a_chat_is_taken() {
    Net  net;
    bool admit = false;
    int  asked = 0;
    net.make(net.a, "alice", 1);
    net.make(net.b, "bob", 2);
    EngineConfig gate;
    gate.admit_chat = [&](const Event &e) {
        ++asked;
        CHECK(e.kind == Event::Kind::NewChat && e.chat == net.a.identity.public_key
              && e.prekey == net.b.prekey.public_key);
        return admit;
    };
    net.revive(net.b, std::move(gate));
    auto chat = net.a.engine->start_chat(net.b.prekey.bundle, "let me in", net.now).value();
    const auto first = net.a.log.front();
    net.pump();
    CHECK(asked == 1 && net.b.engine->chats().empty() && net.b.events.empty());
    CHECK(net.a.count(Event::Kind::Delivered) == 0);
    admit = true;
    net.b.engine->on_envelope(first.first, first.second, net.now + 1'000);
    net.pump();
    CHECK(asked == 2 && net.b.engine->chats().size() == 1 && got_message(net.b, net.b.of(Event::Kind::Message).at(0).mid));
    CHECK(net.a.count(Event::Kind::Delivered) == 1);
    (void)chat;
}

} // namespace

void Node::send(const MailboxId &id, const Bytes &wire) {
    trace.push_back("send");
    log.emplace_back(id, wire);
    net->push(this, id, wire);
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (sodium_init() < 0)
        return 2;
    test_basic_flow();
    test_lost_first_message_is_resent();
    test_lost_ack_does_not_duplicate();
    test_duplicated_network();
    test_offline_recipient_gets_it_after_hello();
    test_presence_can_be_switched_off();
    test_failed_messages_keep_being_tried();
    test_restart_keeps_the_conversation_and_the_queue();
    test_garbage_is_ignored();
    test_arguments_are_checked();
    test_peer_that_reinstalls_replaces_the_chat();
    test_lossy_conversation();
    test_payload_codec();
    test_lost_hellos_do_not_break_the_chat();
    test_simultaneous_start();
    test_replayed_first_message();
    test_replays_get_few_answers();
    test_replays_are_answered_at_most_eight_times();
    test_envelope_sizes();
    test_rollback_does_not_reuse_the_keystream();
    test_unsaved_state_is_not_sent_from();
    test_lost_receipt_then_many_messages();
    test_undeliverable_message_is_given_up();
    test_limits();
    test_restore_checks_the_peer();
    test_foreign_envelopes_are_cheap();
    test_unsaved_state_sends_no_receipt();
    test_long_gap_is_still_read();
    test_cancelled_message_never_arrives();
    test_replays_do_not_burn_the_window();
    test_old_message_is_sealed_again();
    test_lost_hello_is_sealed_again();
    test_late_start_of_the_glare_loser();
    test_new_start_keeps_the_queue();
    test_away_state_survives_a_restart();
    test_replayed_hello_flushes_rarely();
    test_hello_lost_at_connect_goes_again();
    test_repeated_hello_brings_back_the_away_side();
    test_message_is_kept_before_anything_is_saved();
    test_caller_gives_the_message_id();
    test_queued_payloads_as_written();
    test_start_over_the_limit_opens_later();
    test_hello_only_to_recent_chats();
    test_clock_going_back_does_not_hold_messages();
    test_admission_before_a_chat_is_taken();
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
