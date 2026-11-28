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

#include "chat/secret_flood.h"
#include "chat/secret_invite.h"
#include "chat/secret_store.h"

#include <sodium.h>

#include <algorithm>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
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

// A chat_main actor: an id and Ed25519 keys
struct Actor {
    std::string    id;
    ActorPublicKey public_key {};
    ActorSecretKey secret_key {};

    static Actor make(const std::string &id) {
        Actor a;
        a.id = id;
        crypto_sign_keypair(a.public_key.data(), a.secret_key.data());
        return a;
    }
};

// Everyone hears every broadcast, as through a hub that passes everything on
struct Net {
    struct Device {
        std::string                  name;
        Actor                        actor;
        IdentityKeys                 keys;
        std::unique_ptr<FloodClient> client;
        std::vector<Event>           events;
        std::vector<Invite>          invites;
        bool                         online = false;
        int                          sent   = 0;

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

    std::deque<std::pair<Device *, Bytes>> queue;
    std::vector<Device *>                  devices;
    std::map<std::string, ActorPublicKey>  index;
    std::uint64_t                          now = 1'800'000'000'000;

    void make(Device &d, const std::string &name, std::uint8_t seed) {
        d.name  = name;
        d.actor = Actor::make("main-" + name);
        d.keys  = identity(seed);
        index[d.actor.id] = d.actor.public_key;
        build(d);
        devices.push_back(&d);
    }

    // The application of a device starts again: a new client, nothing kept from the old one
    void restart(Device &d) {
        d.client.reset();
        d.events.clear();
        build(d);
        if (d.online) {
            d.client->on_connected(now);
        }
    }

    void build(Device &d) {
        FloodClientConfig c;
        c.identity  = d.keys;
        c.prekeys   = { SignedPreKey::generate(d.keys, 1).value() };
        c.broadcast = [this, &d](const Bytes &data) {
            ++d.sent;
            if (d.online) {
                queue.emplace_back(&d, data);
            }
        };
        c.on_event  = [&d](const Event &e) { d.events.push_back(e); };
        c.on_invite = [this, &d](std::span<const std::uint8_t> sealed) {
            auto invite = open_invite(sealed, d.actor.id, d.actor.secret_key, d.actor.public_key,
                                      [this](const std::string &id) -> std::optional<ActorPublicKey> {
                                          const auto it = index.find(id);
                                          if (it == index.end()) {
                                              return std::nullopt;
                                          }
                                          return it->second;
                                      },
                                      now);
            if (invite.has_value()) {
                d.invites.push_back(*invite);
            }
            return invite.has_value() || invite.error() != Error::AuthFailed;
        };
        d.client = std::make_unique<FloodClient>(std::move(c));
    }

    void connect(Device &d) {
        d.online = true;
        d.client->on_connected(now);
        pump();
    }

    void disconnect(Device &d) {
        d.online = false;
        d.client->on_disconnected();
    }

    void pump() {
        for (int guard = 0; !queue.empty() && guard < 100000; ++guard) {
            auto [from, data] = std::move(queue.front());
            queue.pop_front();
            for (auto *d : devices) {
                if (d != from && d->online) {
                    d->client->on_message(data, now, from->name);
                }
            }
        }
    }

    void advance(std::uint64_t ms) {
        for (std::uint64_t t = 0; t < ms; t += 1000) {
            now += 1000;
            for (auto *d : devices) {
                d->client->tick(now);
            }
            pump();
        }
    }

    // Alice invites Bob with a prekey made for this one invitation
    SignedPreKey invite(Device &from, Device &to) {
        auto prekey = SignedPreKey::generate(from.keys, 77).value();
        from.client->engine().add_prekey(prekey);
        Invite invite { .from = from.actor.id, .to = to.actor.id, .time_ms = now, .bundle = prekey.bundle };
        auto   sealed = seal_invite(invite, from.actor.secret_key, to.actor.public_key);
        CHECK(sealed.has_value());
        CHECK(from.client->send_invite(*sealed));
        pump();
        return prekey;
    }
};

void test_invite_format() {
    const auto alice = Actor::make("main-alice");
    const auto bob   = Actor::make("main-bob");
    const auto carol = Actor::make("main-carol");
    const auto keys  = identity(1);
    const auto pk    = SignedPreKey::generate(keys, 5).value();
    const std::uint64_t now = 1'800'000'000'000;

    std::map<std::string, ActorPublicKey> index { { alice.id, alice.public_key }, { bob.id, bob.public_key },
                                                  { carol.id, carol.public_key } };
    auto lookup = [&](const std::string &id) -> std::optional<ActorPublicKey> {
        const auto it = index.find(id);
        return it == index.end() ? std::nullopt : std::optional<ActorPublicKey>(it->second);
    };

    Invite invite { .from = alice.id, .to = bob.id, .time_ms = now, .bundle = pk.bundle };
    auto   sealed = seal_invite(invite, alice.secret_key, bob.public_key);
    CHECK(sealed.has_value() && sealed->size() == InviteSealedSize);

    auto opened = open_invite(*sealed, bob.id, bob.secret_key, bob.public_key, lookup, now + 1000);
    CHECK(opened.has_value() && opened->from == alice.id && opened->to == bob.id && opened->time_ms == now
          && opened->bundle.serialize() == pk.bundle.serialize());

    // Nobody else opens it
    CHECK(open_invite(*sealed, carol.id, carol.secret_key, carol.public_key, lookup, now).error() == Error::AuthFailed);
    // Sealed to Bob but naming Carol: Bob refuses it, so a signed invitation cannot be redirected
    Invite to_carol = invite;
    to_carol.to     = carol.id;
    auto redirected = seal_invite(to_carol, alice.secret_key, bob.public_key);
    CHECK(!open_invite(*redirected, bob.id, bob.secret_key, bob.public_key, lookup, now).has_value());
    // Signed by someone other than the one it names
    auto forged = seal_invite(invite, carol.secret_key, bob.public_key);
    CHECK(open_invite(*forged, bob.id, bob.secret_key, bob.public_key, lookup, now).error() == Error::BadSignature);
    // An inviter nobody knows
    Invite stranger = invite;
    stranger.from   = "main-nobody";
    auto unknown    = seal_invite(stranger, alice.secret_key, bob.public_key);
    CHECK(open_invite(*unknown, bob.id, bob.secret_key, bob.public_key, lookup, now).error() == Error::BadSignature);
    // Too old and too far ahead
    CHECK(!open_invite(*sealed, bob.id, bob.secret_key, bob.public_key, lookup, now + 11 * 60'000).has_value());
    CHECK(!open_invite(*sealed, bob.id, bob.secret_key, bob.public_key, lookup, now - 11 * 60'000).has_value());
    // A changed byte
    auto broken = *sealed;
    broken[100] ^= 1;
    CHECK(!open_invite(broken, bob.id, bob.secret_key, bob.public_key, lookup, now).has_value());
    // Bad arguments are refused before anything is sealed
    Invite empty = invite;
    empty.from.clear();
    CHECK(!seal_invite(empty, alice.secret_key, bob.public_key).has_value());
    Invite bad_bundle = invite;
    bad_bundle.bundle.signature[0] ^= 1;
    CHECK(!seal_invite(bad_bundle, alice.secret_key, bob.public_key).has_value());
}

void test_flood_format() {
    FloodMessage m;
    m.kind = FloodKind::Envelope;
    m.id.fill(3);
    m.body = frame_envelope(Bytes(50, 9));
    const auto wire = m.encode();
    CHECK(wire[0] == 0xc4 || wire[0] == 0xc5);
    auto back = FloodMessage::decode(wire);
    CHECK(back.has_value() && back->kind == FloodKind::Envelope && back->id == m.id && back->body == m.body);

    FloodMessage inv;
    inv.kind = FloodKind::Invite;
    inv.body = Bytes(InviteSealedSize, 1);
    CHECK(FloodMessage::decode(inv.encode()).has_value());
    inv.body.push_back(0);
    CHECK(!FloodMessage::decode(inv.encode()).has_value());
    CHECK(!FloodMessage::decode(Bytes { 1, 2, 3 }).has_value());
}

void test_invitation_opens_a_chat() {
    Net         net;
    Net::Device a, b, c;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.make(c, "carol", 3);
    net.connect(a);
    net.connect(b);
    net.connect(c);

    const auto prekey = net.invite(a, b);
    CHECK(b.invites.size() == 1 && b.invites[0].from == a.actor.id);
    CHECK(c.invites.empty());

    // Bob takes it: a session on the prekey of the invitation, with no text of its own
    auto chat = b.client->engine().start_chat(b.invites[0].bundle, "", net.now);
    CHECK(chat.has_value() && *chat == a.keys.public_key);
    net.pump();
    CHECK(a.count(Event::Kind::NewChat) == 1);
    const auto created = a.of(Event::Kind::NewChat).at(0);
    CHECK(created.prekey == prekey.public_key && created.chat == b.keys.public_key);
    CHECK(a.count(Event::Kind::Message) == 0);
    CHECK(c.count(Event::Kind::NewChat) == 0);
    CHECK(b.count(Event::Kind::Delivered) == 1);

    a.client->engine().accept_chat(created.chat);
    a.client->engine().remove_prekey(prekey.public_key);
    auto sent = a.client->engine().send_text(created.chat, "hi bob", net.now);
    CHECK(sent.has_value());
    net.pump();
    CHECK(b.count(Event::Kind::Message) == 1 && b.of(Event::Kind::Message)[0].text == "hi bob");
    CHECK(a.count(Event::Kind::Delivered) == 1 && a.of(Event::Kind::Delivered)[0].mid == *sent);
    CHECK(c.count(Event::Kind::Message) == 0);
    CHECK(a.client->engine().safety_number(created.chat) == b.client->engine().safety_number(*chat));

    // A text carries its lifetime and where it was written
    auto timed = a.client->engine().send_text(created.chat, "gone in a day", net.now, {}, 86400, "owner:file");
    CHECK(timed.has_value());
    net.pump();
    const auto got = b.of(Event::Kind::Message).back();
    CHECK(got.text == "gone in a day" && got.ttl_s == 86400 && got.topic == "owner:file");
    CHECK(!a.client->engine().send_text(created.chat, "x", net.now, {}, 0, std::string(MaxTopicBytes + 1, 'a')).has_value());
    auto encoded = Payload::make_text(new_message_id(), "t", 1, {}, 5, "topic").encode().value();
    CHECK(Payload::decode(encoded).has_value());
    encoded[2 + 8 + 8 + 8 + 4] = 200; // a topic longer than the rest
    CHECK(!Payload::decode(encoded).has_value());
}

// Bob is away: Alice's messages are not sent one by one, a single probe looks for him at growing
// pauses, and when he is back everything arrives in order
void test_away_contact_is_probed() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);
    net.invite(a, b);
    const auto chat = b.client->engine().start_chat(b.invites.at(0).bundle, "", net.now).value();
    net.pump();
    const ChatId bob = a.of(Event::Kind::NewChat).at(0).chat;
    a.client->engine().accept_chat(bob);

    net.disconnect(b);
    a.events.clear();
    std::vector<MessageId> mids;
    mids.push_back(a.client->engine().send_text(bob, "one", net.now).value());
    net.advance(15'000);
    CHECK(a.count(Event::Kind::Failed) == 1);
    CHECK(a.count(Event::Kind::PeerAway) == 1);
    CHECK(a.client->engine().is_away(bob));

    // While he is away new messages wait without going out
    const int before = a.sent;
    for (const char *t : { "two", "three", "four", "five", "six" }) {
        mids.push_back(a.client->engine().send_text(bob, t, net.now).value());
    }
    CHECK(a.sent == before);
    CHECK(a.count(Event::Kind::Failed) == 6);

    // Ten minutes away: probes 5, 15, 30, 60, 120 and 300 seconds apart, not the queue again and again
    const int start = a.sent;
    net.advance(600'000);
    const int probes = a.sent - start;
    CHECK(probes >= 5 && probes <= 7);

    // A retry by hand sends one probe at once
    const int manual = a.sent;
    CHECK(a.client->engine().retry(bob, net.now).has_value());
    CHECK(a.sent == manual + 1);

    // Bob is back; the next probe finds him and the queue follows
    net.connect(b);
    net.advance(320'000);
    CHECK(!a.client->engine().is_away(bob));
    CHECK(a.count(Event::Kind::PeerOnline) >= 1);
    CHECK(a.count(Event::Kind::Delivered) == 6);
    const auto got = b.of(Event::Kind::Message);
    CHECK(got.size() == 6);
    for (std::size_t i = 0; i < got.size() && i < mids.size(); ++i) {
        CHECK(got[i].mid == mids[i]);
    }
    CHECK(a.client->engine().pending(bob).empty());
    (void)chat;
}

// Bob answering is enough for Alice to know he is back, without waiting for her probe
void test_message_from_away_contact_brings_queue() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);
    net.invite(a, b);
    const auto alice = b.client->engine().start_chat(b.invites.at(0).bundle, "", net.now).value();
    net.pump();
    const ChatId bob = a.of(Event::Kind::NewChat).at(0).chat;
    a.client->engine().accept_chat(bob);

    net.disconnect(b);
    a.client->engine().send_text(bob, "waiting", net.now);
    net.advance(15'000);
    CHECK(a.client->engine().is_away(bob));

    // Bob comes back and writes first, between two probes
    b.online = true;
    b.client->on_disconnected();
    b.client->on_connected(net.now);
    b.client->engine().send_text(alice, "back", net.now);
    net.pump();
    CHECK(!a.client->engine().is_away(bob));
    CHECK(b.count(Event::Kind::Message) == 1 && b.of(Event::Kind::Message)[0].text == "waiting");
    CHECK(a.count(Event::Kind::Message) == 1 && a.of(Event::Kind::Message)[0].text == "back");
}

// An invitation to someone who is not there goes nowhere and nothing waits for them
void test_invitation_to_someone_away() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.invite(a, b);
    net.connect(b);
    net.advance(60'000);
    CHECK(b.invites.empty());
    CHECK(a.client->engine().chats().empty());
}


void test_store() {
    const auto dir = std::filesystem::temp_directory_path() / ("secret-store-test-" + std::to_string(randombytes_random()));
    Key32      key {};
    randombytes_buf(key.data(), key.size());
    auto files = [&] {
        std::vector<std::string> out;
        for (const auto &entry : std::filesystem::directory_iterator(dir))
            out.push_back(entry.path().filename().string());
        std::sort(out.begin(), out.end());
        return out;
    };
    const std::string peer = "chat:0123456789abcdef";
    {
        SecretStore store(dir, key);
        const Bytes data { 1, 2, 3, 4, 5 };
        CHECK(store.put(peer, data));
        CHECK(store.get(peer) == data);
        CHECK(!store.get("chat:other").has_value());
        CHECK(!store.put("", data));
        CHECK(!store.put(std::string(256, 'n'), data));
        CHECK(store.put("../escape", data)); // only a name: the file is named by its hash
        CHECK(store.put("state", Bytes {}));
        CHECK(store.get("state").has_value() && store.get("state")->empty());
        CHECK((store.names() == std::vector<std::string> { "../escape", peer, "state" }));
        CHECK((store.names("chat:") == std::vector<std::string> { peer }));
        // On disk the names say nothing: three files named by 32 hex digits, none of the names
        // or the contents readable in them, and no temporary file left behind
        const auto listed = files();
        CHECK(listed.size() == 3);
        for (const auto &file : listed) {
            CHECK(file.size() == 32 + 4 && file.ends_with(".rec"));
            CHECK(file.find("chat") == std::string::npos && file.find("state") == std::string::npos);
            std::ifstream f(dir / file, std::ios::binary);
            const std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            CHECK(raw.find("0123456789abcdef") == std::string::npos && raw.find("state") == std::string::npos);
            CHECK(raw.find(std::string("\x01\x02\x03\x04\x05")) == std::string::npos);
        }
        // A record copied over another one does not open as that one, and is not listed under
        // either name
        const auto before = files();
        CHECK(store.put("chat:victim", Bytes { 9 }));
        std::string victim_file;
        for (const auto &file : files())
            if (std::find(before.begin(), before.end(), file) == before.end())
                victim_file = file;
        CHECK(!victim_file.empty());
        std::filesystem::copy_file(dir / before[0], dir / victim_file, std::filesystem::copy_options::overwrite_existing);
        CHECK(!store.get("chat:victim").has_value());
        CHECK(store.names("chat:victim").empty());
        // Junk in the directory is passed over
        std::ofstream(dir / "junk.rec") << "junk";
        std::ofstream(dir / (std::string(32, 'a') + ".rec")) << "SCR";
        CHECK((store.names() == std::vector<std::string> { "../escape", peer, "state" }));
        store.remove(peer);
        CHECK(!store.get(peer).has_value());
        CHECK(store.names("chat:").empty());
    }
    {
        // Another key opens nothing and lists nothing
        Key32 other = key;
        other[0] ^= 1;
        SecretStore store(dir, other);
        CHECK(!store.get("state").has_value());
        CHECK(store.names().empty());
        store.wipe();
        CHECK(!std::filesystem::exists(dir));
    }
}

// A device restarts with its chats on disk: the session goes on and what waited is delivered
// 28.11, BLAKE3: records of the older format (keys and names by BLAKE2b) cannot be opened any more,
// so opening the store removes them; anything else in the folder is left alone
void test_store_drops_older_format() {
    const auto dir = std::filesystem::temp_directory_path() / ("secret-store-old-" + std::to_string(randombytes_random()));
    std::filesystem::create_directories(dir);
    auto write = [&](const std::string &name, std::uint8_t version) {
        std::ofstream out(dir / name, std::ios::binary);
        const char    head[] = { 'S', 'C', 'R', static_cast<char>(version), 1, 2, 3, 4 };
        out.write(head, sizeof(head));
    };
    write(std::string(32, 'a') + ".rec", 2);
    write(std::string(32, 'b') + ".rec", 3);
    write("notes.txt", 2);
    Key32 key {};
    randombytes_buf(key.data(), key.size());
    {
        SecretStore store(dir, key);
        CHECK(!std::filesystem::exists(dir / (std::string(32, 'a') + ".rec")));
        CHECK(std::filesystem::exists(dir / (std::string(32, 'b') + ".rec")));
        CHECK(std::filesystem::exists(dir / "notes.txt"));
        const Bytes data { 7, 8, 9 };
        CHECK(store.put("state", data));
        CHECK(store.get("state") == data);
    }
    {
        // What this format wrote stays
        SecretStore store(dir, key);
        CHECK(store.get("state") == (Bytes { 7, 8, 9 }));
    }
    std::filesystem::remove_all(dir);
}

void test_restart_keeps_the_chat() {
    const auto dir = std::filesystem::temp_directory_path() / ("secret-restart-test-" + std::to_string(randombytes_random()));
    Key32      key {};
    randombytes_buf(key.data(), key.size());
    auto store = std::make_unique<SecretStore>(dir, key);

    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    // Bob keeps his chats on disk
    auto make_bob = [&](Net::Device &d) {
        d.name  = "bob";
        if (d.actor.id.empty()) {
            d.actor = Actor::make("main-bob");
        }
        d.keys  = identity(2);
        net.index[d.actor.id] = d.actor.public_key;
        FloodClientConfig c;
        c.identity  = d.keys;
        c.broadcast = [&net, &d](const Bytes &data) {
            ++d.sent;
            if (d.online) {
                net.queue.emplace_back(&d, data);
            }
        };
        c.on_event  = [&d](const Event &e) { d.events.push_back(e); };
        c.on_invite = [&net, &d](std::span<const std::uint8_t> sealed) {
            auto invite = open_invite(sealed, d.actor.id, d.actor.secret_key, d.actor.public_key,
                                      [&net](const std::string &id) -> std::optional<ActorPublicKey> {
                                          const auto it = net.index.find(id);
                                          return it == net.index.end() ? std::nullopt : std::optional(it->second);
                                      },
                                      net.now);
            if (invite.has_value()) {
                d.invites.push_back(*invite);
            }
            return invite.has_value() || invite.error() != Error::AuthFailed;
        };
        c.engine.save_chat  = [&store](const ChatId &chat, const Bytes &blob) {
            std::string hex(chat.size() * 2, '0');
            static const char *digits = "0123456789abcdef";
            for (std::size_t i = 0; i < chat.size(); ++i) {
                hex[2 * i]     = digits[chat[i] >> 4];
                hex[2 * i + 1] = digits[chat[i] & 15];
            }
            return store->put("chat:" + hex, blob);
        };
        c.engine.save_state = [&store](const Bytes &blob) { return store->put("state", blob); };
        d.client = std::make_unique<FloodClient>(std::move(c));
        if (std::find(net.devices.begin(), net.devices.end(), &d) == net.devices.end()) {
            net.devices.push_back(&d);
        }
        if (const auto state = store->get("state")) {
            d.client->engine().restore_state(*state);
        }
        for (const auto &name : store->names("chat:")) {
            d.client->engine().restore_chat(*store->get(name));
        }
    };
    make_bob(b);
    net.connect(a);
    net.connect(b);
    net.invite(a, b);
    const ChatId alice = b.client->engine().start_chat(b.invites.at(0).bundle, "", net.now).value();
    net.pump();
    const ChatId bob = a.of(Event::Kind::NewChat).at(0).chat;
    a.client->engine().accept_chat(bob);
    a.client->engine().send_text(bob, "before", net.now);
    net.pump();
    CHECK(b.count(Event::Kind::Message) == 1);

    // Bob's app goes away; Alice writes meanwhile; Bob comes back from disk
    net.disconnect(b);
    a.client->engine().send_text(bob, "while you were gone", net.now);
    net.advance(15'000);
    CHECK(a.client->engine().is_away(bob));
    b.client.reset();
    store = std::make_unique<SecretStore>(dir, key);
    b.events.clear();
    make_bob(b);
    CHECK(b.client->engine().chats().size() == 1 && b.client->engine().chats()[0] == alice);
    net.connect(b);
    net.advance(60'000);
    CHECK(!a.client->engine().is_away(bob));
    CHECK(b.count(Event::Kind::Message) == 1 && b.of(Event::Kind::Message)[0].text == "while you were gone");
    CHECK(a.client->engine().pending(bob).empty());
    // And Bob can still write in the same session
    b.client->engine().send_text(alice, "back from disk", net.now);
    net.pump();
    CHECK(a.of(Event::Kind::Message).back().text == "back from disk");
    store->wipe();
}

// Review 27.11: a profile that floods invitations makes every device open at most a few of them a
// minute, and the network as a whole at most a bounded number. Release review 27.11: only those that
// open here are charged, so invitations for others (or junk) cannot use up the budget for one's own;
// attempts to open are capped apart, generously.
void test_invitation_limits() {
    RateLimiter limiter(3, 5);
    const std::uint64_t t0 = 1'000'000;
    CHECK(limiter.allow("a", t0) && limiter.allow("a", t0) && limiter.allow("a", t0));
    CHECK(!limiter.allow("a", t0 + 1));
    CHECK(limiter.allow("b", t0 + 2) && limiter.allow("c", t0 + 3));
    CHECK(!limiter.allow("d", t0 + 4)); // five in all
    CHECK(limiter.allow("a", t0 + 60'000));
    CHECK(limiter.allow("a", t0)); // the clock went back: a new window
    // Looking does not count, charging does
    RateLimiter two(2, 10);
    CHECK(two.has_room("x", t0) && two.has_room("x", t0) && two.has_room("x", t0));
    two.charge("x", t0);
    two.charge("x", t0);
    CHECK(!two.has_room("x", t0) && two.has_room("y", t0));

    int        attempted = 0;
    int        opened    = 0;
    bool       for_me    = false;
    const auto me        = identity(9);
    FloodClientConfig c;
    c.identity  = me;
    c.broadcast = [](const Bytes &) {};
    c.on_invite = [&](std::span<const std::uint8_t>) {
        ++attempted;
        opened += for_me ? 1 : 0;
        return for_me;
    };
    FloodClient client(std::move(c));
    FloodMessage invite;
    invite.kind = FloodKind::Invite;
    invite.body = Bytes(InviteSealedSize, 7);
    const Bytes wire = invite.encode();
    std::uint64_t now = 1'800'000'000'000;

    // Invitations for others from many senders, more than the budget for one's own: all are tried,
    // none is charged, and one's own still opens after them
    for (int i = 0; i < 500; ++i)
        client.on_message(wire, now, "main-other-" + std::to_string(i % 50));
    CHECK(attempted == 500);
    for_me = true;
    client.on_message(wire, now, "main-friend");
    CHECK(attempted == 501 && opened == 1);
    // Attempts are capped per minute in all, whatever comes of them
    for_me = false;
    for (int i = 0; i < 200; ++i)
        client.on_message(wire, now, "main-other");
    CHECK(attempted == static_cast<int>(MaxInviteOpensPerMinute));
    for_me = true;
    client.on_message(wire, now, "main-friend");
    CHECK(opened == 1);

    // A minute later: invitations that open here are charged by sender and in all
    now += 60'000;
    attempted = 0;
    opened    = 0;
    for (int i = 0; i < 25; ++i)
        client.on_message(wire, now, "main-spammer");
    CHECK(opened == static_cast<int>(MaxInvitesPerSenderPerMinute));
    CHECK(attempted == static_cast<int>(MaxInvitesPerSenderPerMinute)); // the rest dropped unopened
    for (int sender = 0; sender < 40; ++sender)
        for (int i = 0; i < 5; ++i)
            client.on_message(wire, now, "main-" + std::to_string(sender));
    CHECK(opened == static_cast<int>(MaxInvitesPerMinute));
    // A minute later the spammer is heard again, within its share
    now += 60'000;
    opened = 0;
    for (int i = 0; i < 25; ++i)
        client.on_message(wire, now, "main-spammer");
    CHECK(opened == static_cast<int>(MaxInvitesPerSenderPerMinute));
}

// Release review 27.11: our invitation outlives a restart of the application. Its prekey (the X25519
// and ML-KEM secrets included) is kept with it, so an answer that arrives after the restart opens.
void test_invitation_survives_a_restart() {
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);

    InviteBook                book;
    const auto                prekey  = SignedPreKey::generate(a.keys, 77).value();
    const auto                id      = invite_id(prekey.public_key);
    const std::uint64_t       created = net.now;
    CHECK(id.size() == 64);
    book.outgoing[id] = OutgoingInvite { .peer = b.actor.id, .prekey = prekey, .created = created, .next_send = created + 5'000, .sends = 1 };
    CHECK(book.outgoing_to(b.actor.id) == id && book.outgoing_to(a.actor.id).empty());
    a.client->engine().add_prekey(prekey);
    Invite invite { .from = a.actor.id, .to = b.actor.id, .time_ms = net.now, .bundle = prekey.bundle };
    CHECK(a.client->send_invite(seal_invite(invite, a.actor.secret_key, b.actor.public_key).value()));
    net.pump();
    CHECK(b.invites.size() == 1);

    // Alice's application goes away before Bob answers; it comes back knowing nothing in memory
    Bytes saved = book.save_outgoing();
    book.clear();
    CHECK(book.outgoing.empty());
    net.restart(a);
    const auto proof = sign_invite_answer(b.keys.public_key, b.invites[0].bundle.signed_prekey, a.actor.id, b.actor.id,
                                          b.actor.secret_key)
                           .value();
    CHECK(b.client->engine().start_chat(b.invites[0].bundle, "", net.now, nullptr, proof).has_value());
    net.pump();
    CHECK(a.count(Event::Kind::NewChat) == 0); // nothing here opens it yet

    // The saved invitation comes back with its prekey, and Bob's answer, sent again, opens
    InviteBook back;
    CHECK(back.restore_outgoing(saved, a.keys.public_key));
    CHECK(back.outgoing.size() == 1 && back.outgoing.contains(id));
    const auto &restored = back.outgoing.at(id);
    CHECK(restored.peer == b.actor.id && restored.created == created);
    CHECK(restored.next_send == 0 && restored.sends == 0); // sent again at once
    CHECK(restored.prekey.bundle.serialize() == prekey.bundle.serialize());
    for (const auto &[_, pending] : back.outgoing) {
        a.client->engine().add_prekey(pending.prekey);
    }
    net.advance(10'000);
    CHECK(a.count(Event::Kind::NewChat) == 1);
    if (a.count(Event::Kind::NewChat) == 1) {
        const auto taken = a.of(Event::Kind::NewChat)[0];
        CHECK(taken.prekey == prekey.public_key && taken.chat == b.keys.public_key && taken.proof.has_value()
              && verify_invite_answer(*taken.proof, taken.chat, taken.prekey, a.actor.id, b.actor.id, b.actor.public_key));
    }
    CHECK(b.count(Event::Kind::Delivered) == 1);

    // Restored once more, it replaces the one with the same id instead of doubling it
    CHECK(back.restore_outgoing(saved, a.keys.public_key) && back.outgoing.size() == 1);
    // Made under another identity: left out. Damaged: nothing comes back.
    InviteBook other;
    CHECK(other.restore_outgoing(saved, b.keys.public_key) && other.outgoing.empty());
    Bytes broken = saved;
    broken[broken.size() - 10] ^= 1;
    CHECK(!other.restore_outgoing(broken, a.keys.public_key) && other.outgoing.empty());
    Bytes longer = saved;
    longer.push_back(0);
    CHECK(!other.restore_outgoing(longer, a.keys.public_key) && other.outgoing.empty());
    Bytes wrong_secret = saved;
    wrong_secret[4 + 4 + 1 + b.actor.id.size() + 8 + 4 + 32 + 5] ^= 1; // a byte of the X25519 secret
    CHECK(!other.restore_outgoing(wrong_secret, a.keys.public_key) && other.outgoing.empty());
    CHECK(!other.restore_outgoing(Bytes { 'S', 'C', 'O' }, a.keys.public_key));
    back.forget_outgoing(id);
    CHECK(back.outgoing.empty());
    sodium_memzero(saved.data(), saved.size());
}

// Release review 27.11: one person cannot take the room for invitations waiting for an answer: at
// most one of theirs waits, a newer one replacing the older
void test_one_invitation_waits_per_inviter() {
    const auto          keys = identity(5);
    const std::uint64_t now  = 1'800'000'000'000;
    auto make = [&](const std::string &from, std::uint64_t time) {
        Invite invite { .from = from, .to = "main-me", .time_ms = time, .bundle = SignedPreKey::generate(keys, 1).value().bundle };
        return std::pair { invite_id(invite.bundle.signed_prekey), invite };
    };
    InviteBook  book;
    std::string last;
    for (int i = 0; i < 30; ++i) {
        const auto [id, invite] = make("main-stranger", now + i);
        std::string replaced;
        const auto  kept = book.keep_incoming(id, invite, now + i, &replaced);
        CHECK(kept == (i == 0 ? InviteBook::Kept::Yes : InviteBook::Kept::Replaced));
        CHECK(replaced == last);
        CHECK(book.seen.contains(id));
        last = id;
    }
    CHECK(book.incoming.size() == 1 && book.incoming_from("main-stranger") == last);
    // Everyone else still finds room, up to the limit
    for (std::size_t i = 1; i < MaxIncomingInvites; ++i) {
        const auto [id, invite] = make("main-" + std::to_string(i), now);
        CHECK(book.keep_incoming(id, invite, now) == InviteBook::Kept::Yes);
    }
    CHECK(book.incoming.size() == MaxIncomingInvites);
    const auto [late, late_invite] = make("main-late", now);
    CHECK(book.keep_incoming(late, late_invite, now) == InviteBook::Kept::Full);
    CHECK(!book.seen.contains(late)); // looked at again when it is resent
    // An older one from the same inviter does not replace the newer, nor is it remembered
    const auto [old_id, old_invite] = make("main-stranger", now - 1'000);
    CHECK(book.keep_incoming(old_id, old_invite, now) == InviteBook::Kept::Older);
    CHECK(book.incoming_from("main-stranger") == last && !book.seen.contains(old_id));
    // The same one again: looked at already, also once it is declined
    CHECK(book.keep_incoming(last, book.incoming.at(last).invite, now) == InviteBook::Kept::Seen);
    book.incoming.erase(last);
    CHECK(book.keep_incoming(last, make("main-stranger", now + 100).second, now) == InviteBook::Kept::Seen);
    // Remembered for SeenInviteMs
    book.expire_seen(now + SeenInviteMs - 1);
    CHECK(book.seen.contains(last));
    book.expire_seen(now + 30 + SeenInviteMs);
    CHECK(!book.seen.contains(last));
}

// Release review 27.11: an invitation from a person whose answered chat is open under the same key
// restarts the chat only when it is dated after everything heard from them in it, and invitations
// looked at are remembered across a restart, so a recorded copy cannot replace the live session
void test_invitation_restarts_only_a_newer_session() {
    Invite at_1000;
    at_1000.time_ms = 1'000;
    CHECK(invite_restarts_chat(at_1000, 0));
    CHECK(invite_restarts_chat(at_1000, 999));
    CHECK(!invite_restarts_chat(at_1000, 1'000));
    CHECK(!invite_restarts_chat(at_1000, 5'000));

    // What the engine heard last is the latest time the other side put on anything read
    Net         net;
    Net::Device a, b;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.connect(a);
    net.connect(b);
    net.invite(a, b);
    const auto invited = b.invites.at(0);
    CHECK(a.client->engine().last_heard(b.keys.public_key) == 0);
    const std::uint64_t answered_at = net.now;
    const ChatId        alice       = b.client->engine().start_chat(invited.bundle, "", net.now).value();
    net.pump();
    const ChatId bob = a.of(Event::Kind::NewChat).at(0).chat;
    a.client->engine().accept_chat(bob);
    CHECK(a.client->engine().last_heard(bob) == answered_at);
    // Bob invites Alice again (a copy recorded now), then goes on talking in the chat
    net.advance(30'000);
    const auto recorded = SignedPreKey::generate(b.keys, 9).value();
    Invite     copy { .from = b.actor.id, .to = a.actor.id, .time_ms = net.now, .bundle = recorded.bundle };
    net.advance(30'000);
    CHECK(b.client->engine().send_text(alice, "still here", net.now).has_value());
    net.pump();
    CHECK(a.client->engine().last_heard(bob) == net.now);
    // The copy is older than what Bob said since: it does not restart the chat. A real restart is
    // dated after it.
    CHECK(!invite_restarts_chat(copy, a.client->engine().last_heard(bob)));
    copy.time_ms = net.now + 1;
    CHECK(invite_restarts_chat(copy, a.client->engine().last_heard(bob)));
    CHECK(a.client->engine().last_heard(a.keys.public_key) == 0); // no such chat

    // Invitations looked at survive a restart, except those still waiting for an answer
    const std::uint64_t now  = net.now;
    InviteBook          book;
    auto                make = [&](const std::string &from) {
        Invite invite { .from = from, .to = a.actor.id, .time_ms = now, .bundle = SignedPreKey::generate(b.keys, 3).value().bundle };
        return std::pair { invite_id(invite.bundle.signed_prekey), invite };
    };
    const auto [taken, taken_invite]     = make("main-bob");
    const auto [waiting, waiting_invite] = make("main-carol");
    CHECK(book.keep_incoming(taken, taken_invite, now) == InviteBook::Kept::Yes);
    CHECK(book.keep_incoming(waiting, waiting_invite, now) == InviteBook::Kept::Yes);
    book.incoming.erase(taken); // taken, as a restart of the chat is
    const Bytes saved = book.save_seen();
    InviteBook  back;
    CHECK(back.restore_seen(saved, now + 60'000));
    CHECK(back.seen.contains(taken) && back.seen.at(taken) == book.seen.at(taken));
    CHECK(!back.seen.contains(waiting));
    // The taken one played again after the restart is not taken twice; the waiting one is asked again
    CHECK(back.keep_incoming(taken, taken_invite, now + 60'000) == InviteBook::Kept::Seen);
    CHECK(back.keep_incoming(waiting, waiting_invite, now + 60'000) == InviteBook::Kept::Yes);
    // Due ones do not come back, and a clock that went back keeps none longer than SeenInviteMs
    InviteBook later;
    CHECK(later.restore_seen(saved, now + SeenInviteMs) && later.seen.empty());
    InviteBook earlier;
    CHECK(earlier.restore_seen(saved, now - 3'600'000) && earlier.seen.at(taken) == now - 3'600'000 + SeenInviteMs);
    InviteBook damaged;
    Bytes      longer = saved;
    longer.push_back(0);
    CHECK(!damaged.restore_seen(longer, now) && damaged.seen.empty());
    CHECK(!damaged.restore_seen(Bytes { 'S', 'C', 'V', 1, 9 }, now));
}

// Review 27.11: the answer to an invitation proves that it comes from the invited chat_main. The
// prekey alone does not: it is public key material, and whoever got hold of it could answer.
void test_invitation_answer_is_bound() {
    const auto  alice    = Actor::make("main-alice");
    const auto  bob      = Actor::make("main-bob");
    const auto  carol    = Actor::make("main-carol");
    const Key32 bob_id   = identity(2).public_key;
    const Key32 carol_id = identity(3).public_key;
    const Key32 prekey   = SignedPreKey::generate(identity(1), 5).value().public_key;
    const auto  proof    = sign_invite_answer(bob_id, prekey, alice.id, bob.id, bob.secret_key);
    CHECK(proof.has_value());
    CHECK(verify_invite_answer(*proof, bob_id, prekey, alice.id, bob.id, bob.public_key));
    // Each part is bound: another identity (someone replaying Bob's proof with their own session),
    // another invitation, other chat_main ids, another key
    CHECK(!verify_invite_answer(*proof, carol_id, prekey, alice.id, bob.id, bob.public_key));
    Key32 other_prekey = prekey;
    other_prekey[0] ^= 1;
    CHECK(!verify_invite_answer(*proof, bob_id, other_prekey, alice.id, bob.id, bob.public_key));
    CHECK(!verify_invite_answer(*proof, bob_id, prekey, carol.id, bob.id, bob.public_key));
    CHECK(!verify_invite_answer(*proof, bob_id, prekey, alice.id, carol.id, bob.public_key));
    CHECK(!verify_invite_answer(*proof, bob_id, prekey, alice.id, bob.id, carol.public_key));
    // The ids are framed with their lengths: moving a byte from one to the other changes the message
    CHECK(!verify_invite_answer(*proof, bob_id, prekey, alice.id + "m", std::string("ain-bob"), bob.public_key));
    CHECK(!sign_invite_answer(bob_id, prekey, "", bob.id, bob.secret_key).has_value());
    CHECK(!sign_invite_answer(bob_id, prekey, alice.id, std::string(MaxInviteActorId + 1, 'x'), bob.secret_key).has_value());

    // Through a session: Bob takes Alice's invitation with his proof, which reaches Alice with the chat
    Net         net;
    Net::Device a, b, c, d;
    net.make(a, "alice", 1);
    net.make(b, "bob", 2);
    net.make(c, "carol", 3);
    net.make(d, "dave", 4);
    net.connect(a);
    net.connect(b);
    net.connect(c);
    net.connect(d);
    const auto invitation = net.invite(a, b);
    CHECK(b.invites.size() == 1);
    const auto bobs = sign_invite_answer(b.keys.public_key, b.invites[0].bundle.signed_prekey, a.actor.id, b.actor.id,
                                         b.actor.secret_key)
                          .value();
    CHECK(b.client->engine().start_chat(b.invites[0].bundle, "with text", net.now, nullptr, bobs).error()
          == Error::InvalidArgument);
    CHECK(b.client->engine().start_chat(b.invites[0].bundle, "", net.now, nullptr, bobs).has_value());
    net.pump();
    CHECK(a.count(Event::Kind::NewChat) == 1);
    const auto taken = a.of(Event::Kind::NewChat).back();
    CHECK(taken.chat == b.keys.public_key && taken.prekey == invitation.public_key);
    CHECK(taken.proof.has_value()
          && verify_invite_answer(*taken.proof, taken.chat, taken.prekey, a.actor.id, b.actor.id, b.actor.public_key));
    CHECK(a.count(Event::Kind::Message) == 0);
    CHECK(b.count(Event::Kind::Delivered) == 1);

    // Carol has the prekey and answers in Bob's name, with her own signature or with Bob's proof:
    // neither holds for the chat her session opens
    for (const auto &claimed : { sign_invite_answer(c.keys.public_key, invitation.public_key, a.actor.id, b.actor.id,
                                                    c.actor.secret_key)
                                     .value(),
                                 bobs }) {
        CHECK(c.client->engine().start_chat(invitation.bundle, "", net.now, nullptr, claimed).has_value());
        net.pump();
        const auto forged = a.of(Event::Kind::NewChat).back();
        CHECK(forged.chat == c.keys.public_key && forged.proof.has_value());
        CHECK(!verify_invite_answer(*forged.proof, forged.chat, forged.prekey, a.actor.id, b.actor.id, b.actor.public_key));
        a.client->engine().remove_chat(forged.chat);
        c.client->engine().remove_chat(a.keys.public_key);
        net.now += 1'000;
    }
    // Dave answers with no proof at all
    CHECK(d.client->engine().start_chat(invitation.bundle, "", net.now, nullptr).has_value());
    net.pump();
    CHECK(a.of(Event::Kind::NewChat).back().chat == d.keys.public_key && !a.of(Event::Kind::NewChat).back().proof.has_value());

    // The answer as a payload
    const MessageId mid = new_message_id();
    auto            answer = Payload::decode(Payload::make_answer(mid, bobs, 42).encode().value());
    CHECK(answer.has_value() && answer->type == Payload::Type::Answer && answer->mid == mid && answer->proof == bobs
          && answer->sent_at == 42);
    Bytes longer = Payload::make_answer(mid, bobs, 42).encode().value();
    longer.push_back(0);
    CHECK(!Payload::decode(longer).has_value());
    CHECK(!Payload::make_answer(MessageId {}, bobs, 42).encode().has_value());
}
} // namespace

int main() {
    if (sodium_init() < 0) {
        return 1;
    }
    test_invite_format();
    test_flood_format();
    test_invitation_opens_a_chat();
    test_away_contact_is_probed();
    test_message_from_away_contact_brings_queue();
    test_invitation_to_someone_away();
    test_store();
    test_store_drops_older_format();
    test_restart_keeps_the_chat();
    test_invitation_limits();
    test_invitation_answer_is_bound();
    test_invitation_survives_a_restart();
    test_one_invitation_waits_per_inviter();
    test_invitation_restarts_only_a_newer_session();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
