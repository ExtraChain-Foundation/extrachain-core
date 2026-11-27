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
#include "secret_util.h"

#include <sodium.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <set>

namespace SecretChat {

using namespace detail;

namespace {

// Envelopes of one chat remembered after they were read, to recognise the same envelope again
constexpr std::size_t MaxConsumed = 512;
constexpr std::size_t MaxSeen     = 512;
// Ids of our own messages kept so a read receipt is accepted only for something we sent
constexpr std::size_t MaxSent = 1024;
// The same envelope again is answered at most this many times, the pauses growing: a relay that
// replays envelopes must not be able to make the recipient talk on the wire whenever it likes
// An envelope read before is answered again with the very receipt sent for it then, at most this
// often: the same bytes, not a new message, so a replay costs the ratchet nothing.
constexpr std::uint64_t ReackGapMs = 60'000;
// Without that copy (it is not saved, so after a restart) a receipt has to be a new message, which
// takes one of the ids the other side watches: so rarely that replays cannot use them up.
constexpr std::uint64_t FreshReackGapMs = 600'000;
// A repeated hello sends the queue again at most this often
constexpr std::uint64_t ReflushGapMs = 60'000;
// Every delivery receipt also names this many of the latest messages received: a lost receipt is
// made up for by the next one, without answering anything twice
constexpr std::size_t AckTail = 15;
constexpr std::size_t MaxKnownInitials = 4096;
// A message still waiting for its receipt after the session took this many DH steps is sealed
// again in the current chain: the other side drops keys of passed-over messages after
// MaxSkippedSteps steps, so the old bytes could no longer be read there
constexpr std::uint32_t ResealSteps = MaxSkippedSteps - 2;

Key32 hash_of(std::span<const std::uint8_t> data) {
    Key32 out {};
    crypto_generichash(out.data(), out.size(), data.data(), data.size(), nullptr, 0);
    return out;
}

bool key_less(const Key32 &a, const Key32 &b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
}

} // namespace

struct Engine::Impl {
    struct Outgoing {
        MessageId     mid {};
        MailboxId     id {};
        Bytes         wire;  // the framed envelope, sent again byte for byte
        Bytes         plain; // the payload, sealed again if the session is replaced
        std::uint32_t attempts   = 0;
        std::uint64_t next_retry = 0;
        std::uint64_t first_sent = 0;
        bool          failed     = false;
        // Ratchet step of the session when `wire` was sealed
        std::uint32_t step       = 0;
    };

    struct Consumed {
        MailboxId id {};
        MessageId mid {};
        bool      hello = false;
    };

    struct Hello {
        MessageId mid {};
        MailboxId id {};
        Bytes     wire;
    };

    struct Reack {
        std::uint64_t last = 0;
        // The receipt sent for this message, kept to be sent again byte for byte
        MailboxId     id {};
        Bytes         wire;
    };

    struct Chat {
        explicit Chat(Session s) : session(std::move(s)) {}
        Session                          session;
        std::vector<Outgoing>            out;
        std::deque<Consumed>             consumed;
        std::deque<MessageId>            seen_order;
        std::set<MessageId>              seen;
        std::deque<MessageId>            sent_order;
        std::set<MessageId>              sent;
        Key32                            initial_hash {};
        MessageId                        first_mid {};
        std::optional<Hello>             hello;
        // Something from the other side was read in this session: it is not our unanswered start
        bool                             answered = false;
        // We started it, wrote in it or accepted it: not a request from a stranger
        bool                             accepted = false;
        // The last change could not be saved: nothing goes out until it is
        bool                             unsaved = false;
        std::uint64_t                    last_flush = 0;
        std::map<MessageId, Reack>       reacked;
        std::uint64_t                    last_fresh_reack = 0;
        std::vector<MailboxId>           indexed;
        // Probing only, never saved: the other side stopped answering and is probed instead
        bool                             away       = false;
        std::uint32_t                    probes     = 0;
        std::uint64_t                    next_probe = 0;
    };

    EngineConfig                  config;
    std::map<ChatId, Chat>        chats;
    // Which chat watches which id: one lookup per envelope instead of deriving every chat's ids
    std::map<MailboxId, ChatId>   expected;
    std::map<MailboxId, ChatId>   consumed;
    // First messages already opened, with the time they arrived
    std::map<Key32, std::uint64_t> known_initials;

    explicit Impl(EngineConfig c) : config(std::move(c)) {}

    void notify(const Event &e) const {
        if (config.on_event)
            config.on_event(e);
    }

    bool persist(const ChatId &id, Chat &chat) const {
        const bool ok = !config.save_chat || config.save_chat(id, serialize(chat));
        chat.unsaved  = !ok;
        return ok;
    }

    void persist_state() const {
        if (config.save_state)
            (void)config.save_state(serialize_state());
    }

    std::uint64_t pause_after(std::uint32_t attempts) const {
        const auto &steps = config.retry_ms;
        if (steps.empty())
            return 60'000;
        const std::size_t i = attempts == 0 ? 0 : std::min<std::size_t>(attempts - 1, steps.size() - 1);
        return steps[i];
    }

    void reindex(const ChatId &cid, Chat &chat) {
        for (const auto &id : chat.indexed) {
            const auto it = expected.find(id);
            if (it != expected.end() && it->second == cid)
                expected.erase(it);
        }
        chat.indexed = chat.session.expected_receive_mailbox_ids();
        for (const auto &id : chat.indexed)
            expected[id] = cid;
    }

    void unindex(const ChatId &cid, Chat &chat) {
        for (const auto &id : chat.indexed) {
            const auto it = expected.find(id);
            if (it != expected.end() && it->second == cid)
                expected.erase(it);
        }
        chat.indexed.clear();
        for (const auto &c : chat.consumed) {
            const auto it = consumed.find(c.id);
            if (it != consumed.end() && it->second == cid)
                consumed.erase(it);
        }
    }

    // Encrypts one payload for a chat. The mailbox id has to be read before the message is made.
    std::expected<std::pair<MailboxId, Bytes>, Error> seal(Chat &chat, std::span<const std::uint8_t> plain) {
        const auto id = chat.session.next_send_mailbox_id();
        if (!id.has_value())
            return std::unexpected(Error::NotReady);
        auto wire = chat.session.encrypt(plain);
        if (!wire.has_value())
            return std::unexpected(wire.error());
        auto framed = frame_envelope(*wire);
        if (framed.empty())
            return std::unexpected(Error::TooLarge);
        return std::pair<MailboxId, Bytes> { *id, std::move(framed) };
    }

    void transmit(const ChatId &cid, const MailboxId &id, const Bytes &wire) const {
        if (config.transport)
            config.transport->send_to(cid, id, wire);
    }

    // Sends a waiting message again: the same bytes, unless the session moved on so far that the
    // other side may have dropped the key of those bytes; then it is sealed again with its id.
    // Nothing made with the new state goes out before that state is saved.
    void resend(const ChatId &cid, Chat &chat, Outgoing &o) {
        if (chat.answered && chat.session.ratchet_steps() >= o.step + ResealSteps) {
            auto sealed = seal(chat, o.plain);
            if (sealed.has_value()) {
                o.id   = sealed->first;
                o.wire = std::move(sealed->second);
                o.step = chat.session.ratchet_steps();
                if (!persist(cid, chat))
                    return;
            }
        }
        transmit(cid, o.id, o.wire);
    }

    // Fire and forget: receipts. Gives back what went out.
    std::optional<std::pair<MailboxId, Bytes>> send_untracked(const ChatId &cid, Chat &chat, const Payload &p) {
        const auto plain = p.encode();
        if (!plain.has_value())
            return std::nullopt;
        auto sealed = seal(chat, *plain);
        if (!sealed.has_value() || !persist(cid, chat))
            return std::nullopt;
        transmit(cid, sealed->first, sealed->second);
        return std::move(*sealed);
    }

    void remember_sent(Chat &chat, const MessageId &mid) {
        if (!chat.sent.insert(mid).second)
            return;
        chat.sent_order.push_back(mid);
        while (chat.sent_order.size() > MaxSent) {
            chat.sent.erase(chat.sent_order.front());
            chat.sent_order.pop_front();
        }
    }

    // Kept until the other side confirms it
    std::expected<MessageId, Error> send_tracked(const ChatId &cid, Chat &chat, const Payload &p, std::uint64_t now) {
        if (chat.out.size() >= config.max_queue)
            return std::unexpected(Error::QueueFull);
        auto encoded = p.encode();
        if (!encoded.has_value())
            return std::unexpected(encoded.error());
        const Bytes plain  = std::move(*encoded);
        auto        sealed = seal(chat, plain);
        if (!sealed.has_value())
            return std::unexpected(sealed.error());
        Outgoing o;
        o.mid        = p.mid;
        o.id         = sealed->first;
        o.wire       = std::move(sealed->second);
        o.plain      = plain;
        o.first_sent = now;
        o.step       = chat.session.ratchet_steps();
        remember_sent(chat, p.mid);
        chat.accepted = true;
        if (config.probe_when_away && chat.away) {
            // The other side is away: the message waits for it and the next probe comes sooner
            o.failed        = true;
            o.next_retry    = UINT64_MAX;
            chat.next_probe = std::min(chat.next_probe, now + probe_pause(0));
            chat.out.push_back(std::move(o));
            persist(cid, chat);
            notify_failed(cid, p.mid);
            return p.mid;
        }
        const bool saved = persist(cid, chat);
        if (saved) {
            transmit(cid, o.id, o.wire);
            o.attempts   = 1;
            o.next_retry = now + pause_after(1);
        } else {
            o.next_retry = now; // goes out with the first save that works
        }
        chat.out.push_back(std::move(o));
        if (saved)
            persist(cid, chat);
        return p.mid;
    }

    // A delivery receipt for one message, naming the latest ones received as well
    void ack(const ChatId &cid, Chat &chat, const MessageId &mid) {
        std::vector<MessageId> mids { mid };
        for (auto it = chat.seen_order.rbegin(); it != chat.seen_order.rend() && mids.size() <= AckTail; ++it) {
            if (*it != mid)
                mids.push_back(*it);
        }
        auto sent = send_untracked(cid, chat, Payload::make_receipt(Payload::ReceiptKind::Delivered, std::move(mids)));
        if (sent.has_value() && !is_zero(mid)) {
            auto &r = chat.reacked[mid];
            r.id    = sent->first;
            r.wire  = std::move(sent->second);
        }
    }

    // The other side sent again something already read: its receipt was lost, or someone replays.
    void reack(const ChatId &cid, Chat &chat, const MessageId &mid, std::uint64_t now) {
        if (is_zero(mid))
            return;
        auto &r = chat.reacked[mid];
        if (r.last != 0 && now < r.last + ReackGapMs)
            return;
        if (!r.wire.empty()) {
            r.last = now;
            transmit(cid, r.id, r.wire);
            return;
        }
        if (chat.last_fresh_reack != 0 && now < chat.last_fresh_reack + FreshReackGapMs)
            return;
        chat.last_fresh_reack = now;
        r.last                = now;
        ack(cid, chat, mid);
    }

    void remember_seen(Chat &chat, const MessageId &mid) {
        chat.seen.insert(mid);
        chat.seen_order.push_back(mid);
        while (chat.seen_order.size() > MaxSeen) {
            chat.seen.erase(chat.seen_order.front());
            chat.seen_order.pop_front();
        }
    }

    void remember_consumed(const ChatId &cid, Chat &chat, const MailboxId &id, const MessageId &mid, bool hello) {
        chat.consumed.push_back({ id, mid, hello });
        consumed[id] = cid;
        while (chat.consumed.size() > MaxConsumed) {
            const auto &old = chat.consumed.front();
            const auto  it  = consumed.find(old.id);
            if (it != consumed.end() && it->second == cid)
                consumed.erase(it);
            chat.reacked.erase(old.mid);
            chat.consumed.pop_front();
        }
    }

    // Sends what waits for the other side: the oldest at once, the rest spread over the next seconds
    void flush(const ChatId &cid, Chat &chat, std::uint64_t now) {
        if (chat.unsaved && !persist(cid, chat))
            return;
        chat.last_flush = now;
        const std::size_t batch = std::max<std::size_t>(1, config.flush_batch);
        for (std::size_t i = 0; i < chat.out.size(); ++i) {
            auto &o = chat.out[i];
            if (i < batch) {
                resend(cid, chat, o);
                if (!o.failed) {
                    ++o.attempts;
                    o.next_retry = now + pause_after(o.attempts);
                }
            } else {
                o.next_retry = std::min(o.next_retry, now + 2'000 * (i / batch));
            }
        }
        persist(cid, chat);
    }

    void notify_failed(const ChatId &cid, const MessageId &mid) const {
        Event e;
        e.kind = Event::Kind::Failed;
        e.chat = cid;
        e.mid  = mid;
        notify(e);
    }

    std::uint64_t probe_pause(std::uint32_t probes) const {
        const auto &steps = config.probe_ms;
        if (steps.empty())
            return 300'000;
        return steps[std::min<std::size_t>(probes, steps.size() - 1)];
    }

    // Probing: the other side stopped answering. Everything waiting is reported once and stays
    // quiet; a single probe stands for all of it.
    void go_away(const ChatId &cid, Chat &chat, std::uint64_t now) {
        if (chat.away)
            return;
        chat.away       = true;
        chat.probes     = 0;
        chat.next_probe = now + probe_pause(0);
        for (auto &o : chat.out) {
            if (!o.failed) {
                o.failed = true;
                notify_failed(cid, o.mid);
            }
            o.next_retry = UINT64_MAX;
        }
        Event e;
        e.kind = Event::Kind::PeerAway;
        e.chat = cid;
        notify(e);
    }

    // One envelope to find out whether the other side is back. In an answered session it is a
    // hello, sent byte for byte again until it is acknowledged, so probing does not move the
    // session past the ids the other side watches; before an answer it is the oldest message.
    void probe(const ChatId &cid, Chat &chat, std::uint64_t now) {
        ++chat.probes;
        chat.next_probe = now + probe_pause(chat.probes);
        if (chat.answered) {
            if (!chat.hello.has_value()) {
                const MessageId mid    = new_message_id();
                auto            sealed = seal(chat, Payload::make_hello(mid).encode().value());
                if (!sealed.has_value())
                    return;
                chat.hello = Hello { mid, sealed->first, sealed->second };
                if (!persist(cid, chat))
                    return;
            }
            transmit(cid, chat.hello->id, chat.hello->wire);
        } else if (!chat.out.empty()) {
            transmit(cid, chat.out.front().id, chat.out.front().wire);
        }
    }

    // Something from the other side was read: it is back, and what waited goes out a batch at a time
    void came_back(const ChatId &cid, Chat &chat, std::uint64_t now) {
        if (!chat.away)
            return;
        chat.away   = false;
        chat.probes = 0;
        for (auto &o : chat.out) {
            o.failed     = false;
            o.attempts   = 0;
            o.next_retry = UINT64_MAX;
        }
        Event e;
        e.kind = Event::Kind::PeerOnline;
        e.chat = cid;
        notify(e);
        flush(cid, chat, now);
    }

    void handle_payload(const ChatId &cid, Chat &chat, const Payload &p, const MailboxId &id, std::uint64_t now) {
        chat.answered = true;
        switch (p.type) {
        case Payload::Type::Text: {
            remember_consumed(cid, chat, id, p.mid, false);
            if (chat.seen.contains(p.mid)) {
                reack(cid, chat, p.mid, now);
                break;
            }
            remember_seen(chat, p.mid);
            Event e;
            e.kind     = Event::Kind::Message;
            e.chat     = cid;
            e.mid      = p.mid;
            e.reply_to = p.reply_to;
            e.text     = p.text;
            e.sent_at  = p.sent_at;
            e.topic    = p.topic;
            e.ttl_s    = p.ttl_s;
            notify(e);
            ack(cid, chat, p.mid);
            break;
        }
        case Payload::Type::Reaction: {
            remember_consumed(cid, chat, id, p.mid, false);
            if (chat.seen.contains(p.mid)) {
                reack(cid, chat, p.mid, now);
                break;
            }
            remember_seen(chat, p.mid);
            Event e;
            e.kind    = Event::Kind::Reaction;
            e.chat    = cid;
            e.mid     = p.mid;
            e.target  = p.target;
            e.emoji   = p.emoji;
            e.removed = p.remove;
            notify(e);
            ack(cid, chat, p.mid);
            break;
        }
        case Payload::Type::Receipt: {
            remember_consumed(cid, chat, id, MessageId {}, false);
            for (const auto &mid : p.mids) {
                if (p.kind == Payload::ReceiptKind::Delivered) {
                    if (chat.hello.has_value() && chat.hello->mid == mid) {
                        chat.hello.reset();
                        continue;
                    }
                    const auto it = std::find_if(chat.out.begin(), chat.out.end(),
                                                 [&](const Outgoing &o) { return o.mid == mid; });
                    if (it == chat.out.end())
                        continue;
                    chat.out.erase(it);
                } else if (!chat.sent.contains(mid)) {
                    continue; // read receipts only for what we sent
                }
                Event e;
                e.kind = p.kind == Payload::ReceiptKind::Delivered ? Event::Kind::Delivered : Event::Kind::Read;
                e.chat = cid;
                e.mid  = mid;
                notify(e);
            }
            break;
        }
        case Payload::Type::Hello: {
            remember_consumed(cid, chat, id, p.mid, true);
            if (chat.seen.contains(p.mid)) {
                reack(cid, chat, p.mid, now);
                break;
            }
            remember_seen(chat, p.mid);
            Event e;
            e.kind = Event::Kind::PeerOnline;
            e.chat = cid;
            notify(e);
            ack(cid, chat, p.mid);
            if (chat.last_flush != now)
                flush(cid, chat, now);
            break;
        }
        }
    }

    // The same envelope arrived again: its acknowledgement may have been lost
    void handle_repeat(const ChatId &cid, Chat &chat, const MailboxId &id, std::uint64_t now) {
        const auto it = std::find_if(chat.consumed.begin(), chat.consumed.end(),
                                     [&](const Consumed &c) { return c.id == id; });
        if (it == chat.consumed.end())
            return;
        const Consumed entry = *it;
        reack(cid, chat, entry.mid, now);
        if (entry.hello && (chat.last_flush == 0 || now >= chat.last_flush + ReflushGapMs))
            flush(cid, chat, now);
    }

    std::size_t requests() const {
        return static_cast<std::size_t>(
            std::count_if(chats.begin(), chats.end(), [](const auto &entry) { return !entry.second.accepted; }));
    }

    void remember_initial(const Key32 &digest, std::uint64_t now) {
        const std::uint64_t horizon = config.max_initial_age_ms + config.max_clock_ahead_ms;
        for (auto it = known_initials.begin(); it != known_initials.end();) {
            if (it->second + horizon < now)
                it = known_initials.erase(it);
            else
                ++it;
        }
        known_initials[digest] = now;
        while (known_initials.size() > MaxKnownInitials) {
            auto oldest = std::min_element(known_initials.begin(), known_initials.end(),
                                           [](const auto &a, const auto &b) { return a.second < b.second; });
            known_initials.erase(oldest);
        }
        persist_state();
    }

    // Moves what waited in an old session of a chat into a new one, sealing it again
    void carry_over(Chat &from, Chat &to, std::uint64_t now) {
        to.seen       = from.seen;
        to.seen_order = from.seen_order;
        to.sent       = from.sent;
        to.sent_order = from.sent_order;
        for (auto &o : from.out) {
            auto sealed = seal(to, o.plain);
            if (!sealed.has_value())
                continue;
            Outgoing moved;
            moved.mid        = o.mid;
            moved.id         = sealed->first;
            moved.wire       = std::move(sealed->second);
            moved.plain      = std::move(o.plain);
            moved.first_sent = o.first_sent;
            moved.next_retry = now;
            moved.step       = to.session.ratchet_steps();
            to.out.push_back(std::move(moved));
        }
    }

    // A first message to one of our prekeys. Returns false when it does not open with this prekey.
    bool handle_initial(const SignedPreKey &prekey, std::span<const std::uint8_t> wire, std::uint64_t now) {
        const Key32 digest = hash_of(wire);
        if (known_initials.contains(digest)) {
            for (auto &[cid, chat] : chats) {
                if (chat.initial_hash == digest) {
                    reack(cid, chat, chat.first_mid, now);
                    break;
                }
            }
            return true;
        }
        auto accepted = Session::accept(config.identity, prekey, wire);
        if (!accepted.has_value())
            return false;
        auto payload = Payload::decode(accepted->plaintext);
        if (!payload.has_value() || payload->type != Payload::Type::Text)
            return true;
        if (payload->sent_at + config.max_initial_age_ms < now || payload->sent_at > now + config.max_clock_ahead_ms)
            return true;
        remember_initial(digest, now);

        const ChatId cid      = accepted->session.peer_identity();
        auto         existing = chats.find(cid);

        // Both sides started the chat at the same time: the start of the side with the smaller
        // identity key wins on both devices, and the other side moves its queue into it
        if (existing != chats.end() && !existing->second.answered
            && key_less(config.identity.public_key, cid)) {
            auto &chat = existing->second;
            if (!chat.seen.contains(payload->mid)) {
                remember_seen(chat, payload->mid);
                if (!payload->text.empty())
                    notify(message_event(cid, *payload));
            }
            persist(cid, chat);
            return true;
        }

        const bool glare      = existing != chats.end() && !existing->second.answered;
        const bool restarted  = existing != chats.end() && existing->second.answered;
        if (existing == chats.end() && requests() >= config.max_requests)
            return true;

        Chat chat(std::move(accepted->session));
        chat.initial_hash = digest;
        chat.first_mid    = payload->mid;
        chat.answered     = true;
        if (existing != chats.end()) {
            chat.accepted = existing->second.accepted;
            carry_over(existing->second, chat, now);
            unindex(cid, existing->second);
            chats.erase(existing);
        }
        const bool fresh = !chat.seen.contains(payload->mid);
        remember_seen(chat, payload->mid);
        auto &placed = chats.emplace(cid, std::move(chat)).first->second;
        reindex(cid, placed);

        if (!glare) {
            Event created;
            created.kind    = Event::Kind::NewChat;
            created.chat    = cid;
            created.request = !placed.accepted;
            created.prekey  = prekey.public_key;
            notify(created);
        }
        // An empty first text only opens the chat, as when an invitation is taken
        if ((fresh || restarted) && !payload->text.empty())
            notify(message_event(cid, *payload));
        ack(cid, placed, payload->mid);
        // What was waiting goes out under the new session
        if (!placed.out.empty())
            flush(cid, placed, now);
        else
            persist(cid, placed);
        return true;
    }

    static Event message_event(const ChatId &cid, const Payload &p) {
        Event e;
        e.kind     = Event::Kind::Message;
        e.chat     = cid;
        e.mid      = p.mid;
        e.reply_to = p.reply_to;
        e.text     = p.text;
        e.sent_at  = p.sent_at;
        e.topic    = p.topic;
        e.ttl_s    = p.ttl_s;
        return e;
    }

    static void put_blob(Bytes &out, const Bytes &blob) {
        put_u32(out, static_cast<std::uint32_t>(blob.size()));
        put_bytes(out, blob);
    }

    static bool take_blob(Reader &r, Bytes &blob) {
        std::uint32_t len = 0;
        if (!r.u32(len) || len > r.remaining())
            return false;
        blob.resize(len);
        return len == 0 || r.take(blob.data(), len);
    }

    static Bytes serialize(const Chat &chat) {
        Bytes out { 'S', 'C', 'C', 3 };
        put_bytes(out, chat.session.peer_identity());
        put_blob(out, chat.session.serialize());
        put_bytes(out, chat.initial_hash);
        put_bytes(out, chat.first_mid);
        out.push_back(static_cast<std::uint8_t>((chat.answered ? 1 : 0) | (chat.accepted ? 2 : 0)));
        out.push_back(chat.hello.has_value() ? 1 : 0);
        if (chat.hello.has_value()) {
            put_bytes(out, chat.hello->mid);
            put_bytes(out, chat.hello->id);
            put_blob(out, chat.hello->wire);
        }
        put_u32(out, static_cast<std::uint32_t>(chat.out.size()));
        for (const auto &o : chat.out) {
            put_bytes(out, o.mid);
            put_bytes(out, o.id);
            put_u32(out, o.attempts);
            put_u64(out, o.next_retry);
            put_u64(out, o.first_sent);
            out.push_back(o.failed ? 1 : 0);
            put_u32(out, o.step);
            put_blob(out, o.wire);
            put_blob(out, o.plain);
        }
        put_u32(out, static_cast<std::uint32_t>(chat.consumed.size()));
        for (const auto &c : chat.consumed) {
            put_bytes(out, c.id);
            put_bytes(out, c.mid);
            out.push_back(c.hello ? 1 : 0);
        }
        put_u32(out, static_cast<std::uint32_t>(chat.seen_order.size()));
        for (const auto &mid : chat.seen_order)
            put_bytes(out, mid);
        put_u32(out, static_cast<std::uint32_t>(chat.sent_order.size()));
        for (const auto &mid : chat.sent_order)
            put_bytes(out, mid);
        return out;
    }

    Bytes serialize_state() const {
        Bytes out { 'S', 'C', 'E', 1 };
        put_u32(out, static_cast<std::uint32_t>(known_initials.size()));
        for (const auto &[digest, at] : known_initials) {
            put_bytes(out, digest);
            put_u64(out, at);
        }
        return out;
    }
};

Engine::Engine(EngineConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {
    (void)sodium_init();
}
Engine::~Engine() = default;

std::expected<ChatId, Error> Engine::start_chat(const PreKeyBundle &peer, std::string first_text, std::uint64_t now,
                                                MessageId *first_mid) {
    if (first_text.size() > MaxTextBytes || !utf8_valid(first_text))
        return std::unexpected(Error::InvalidArgument);
    const MessageId mid     = new_message_id();
    const Payload   payload = Payload::make_text(mid, std::move(first_text), now);
    auto            encoded = payload.encode();
    if (!encoded.has_value())
        return std::unexpected(encoded.error());
    const Bytes plain   = std::move(*encoded);
    auto            started = Session::initiate(impl_->config.identity, peer, plain);
    if (!started.has_value())
        return std::unexpected(started.error());
    auto framed = frame_envelope(started->wire);
    if (framed.empty())
        return std::unexpected(Error::TooLarge);

    const ChatId cid = started->session.peer_identity();
    if (auto old = impl_->chats.find(cid); old != impl_->chats.end()) {
        impl_->unindex(cid, old->second);
        impl_->chats.erase(old);
    }
    auto &chat    = impl_->chats.emplace(cid, Impl::Chat(std::move(started->session))).first->second;
    chat.accepted = true;
    impl_->reindex(cid, chat);
    Impl::Outgoing o;
    o.mid        = mid;
    o.id         = started->mailbox_id;
    o.wire       = std::move(framed);
    o.plain      = plain;
    o.first_sent = now;
    impl_->remember_sent(chat, mid);
    const bool saved = impl_->persist(cid, chat);
    if (saved) {
        impl_->transmit(cid, o.id, o.wire);
        o.attempts   = 1;
        o.next_retry = now + impl_->pause_after(1);
    } else {
        o.next_retry = now;
    }
    chat.out.push_back(std::move(o));
    if (saved)
        impl_->persist(cid, chat);
    if (first_mid)
        *first_mid = mid;
    return cid;
}

std::expected<MessageId, Error> Engine::send_text(const ChatId &chat, std::string text, std::uint64_t now,
                                                  const MessageId &reply_to, std::uint32_t ttl_s, std::string topic) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    if (text.size() > MaxTextBytes || !utf8_valid(text) || topic.size() > MaxTopicBytes || !utf8_valid(topic))
        return std::unexpected(Error::InvalidArgument);
    return impl_->send_tracked(
        chat, it->second,
        Payload::make_text(new_message_id(), std::move(text), now, reply_to, ttl_s, std::move(topic)), now);
}

std::expected<MessageId, Error> Engine::send_reaction(const ChatId &chat, const MessageId &target, std::string emoji,
                                                      bool remove, std::uint64_t now) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    if (is_zero(target))
        return std::unexpected(Error::InvalidArgument);
    // encode makes the same checks the receiving side makes, so nothing is queued that it would refuse
    return impl_->send_tracked(chat, it->second, Payload::make_reaction(new_message_id(), target, std::move(emoji), remove),
                               now);
}

std::expected<void, Error> Engine::send_read(const ChatId &chat, std::vector<MessageId> mids, std::uint64_t) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    if (mids.empty())
        return {};
    it->second.accepted = true;
    // A receipt names a bounded number of messages; longer lists go in several
    for (std::size_t i = 0; i < mids.size(); i += MaxReceiptMids) {
        const std::size_t end = std::min(mids.size(), i + MaxReceiptMids);
        impl_->send_untracked(chat, it->second,
                              Payload::make_receipt(Payload::ReceiptKind::Read,
                                                    std::vector<MessageId>(mids.begin() + static_cast<std::ptrdiff_t>(i),
                                                                           mids.begin() + static_cast<std::ptrdiff_t>(end))));
    }
    return {};
}

std::expected<void, Error> Engine::accept_chat(const ChatId &chat) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    it->second.accepted = true;
    impl_->persist(chat, it->second);
    return {};
}

bool Engine::is_request(const ChatId &chat) const {
    const auto it = impl_->chats.find(chat);
    return it != impl_->chats.end() && !it->second.accepted;
}

bool Engine::cancel(const ChatId &chat, const MessageId &mid) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return false;
    auto      &c     = it->second;
    const auto found = std::find_if(c.out.begin(), c.out.end(), [&](const Impl::Outgoing &o) { return o.mid == mid; });
    if (found == c.out.end())
        return false;
    c.out.erase(found);
    (void)impl_->persist(chat, c);
    return true;
}

std::expected<void, Error> Engine::retry(const ChatId &chat, std::uint64_t now) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    auto &c = it->second;
    if (c.away) {
        c.probes = 0;
        impl_->probe(chat, c, now);
    } else {
        impl_->flush(chat, c, now);
    }
    return {};
}

bool Engine::is_away(const ChatId &chat) const {
    const auto it = impl_->chats.find(chat);
    return it != impl_->chats.end() && it->second.away;
}

void Engine::add_prekey(const SignedPreKey &prekey) {
    impl_->config.prekeys.push_back(prekey);
}

void Engine::remove_prekey(const Key32 &public_key) {
    std::erase_if(impl_->config.prekeys, [&](const SignedPreKey &p) { return p.public_key == public_key; });
}

void Engine::on_envelope(const MailboxId &id, std::span<const std::uint8_t> envelope, std::uint64_t now) {
    auto wire = unframe_envelope(envelope);
    if (!wire.has_value())
        return;

    if (const auto seen = impl_->consumed.find(id); seen != impl_->consumed.end()) {
        const ChatId cid = seen->second;
        if (auto it = impl_->chats.find(cid); it != impl_->chats.end())
            impl_->handle_repeat(cid, it->second, id, now);
        return;
    }

    if (const auto watched = impl_->expected.find(id); watched != impl_->expected.end()) {
        const ChatId cid = watched->second;
        auto         it  = impl_->chats.find(cid);
        if (it == impl_->chats.end())
            return;
        auto &chat  = it->second;
        auto  plain = chat.session.decrypt(*wire, id);
        if (!plain.has_value())
            return;
        impl_->reindex(cid, chat);
        impl_->came_back(cid, chat, now);
        auto payload = Payload::decode(*plain);
        if (payload.has_value())
            impl_->handle_payload(cid, chat, *payload, id, now);
        impl_->persist(cid, chat);
        return;
    }

    for (const auto &prekey : impl_->config.prekeys) {
        if (is_initial_mailbox_id(id, prekey.public_key) && impl_->handle_initial(prekey, *wire, now))
            return;
    }
}

void Engine::on_connected(std::uint64_t now) {
    for (auto &[cid, chat] : impl_->chats) {
        if (chat.unsaved && !impl_->persist(cid, chat))
            continue;
        if (impl_->config.probe_when_away && chat.away) {
            chat.probes = 0;
            impl_->probe(cid, chat, now);
            continue;
        }
        if (impl_->config.announce_presence && chat.accepted && chat.answered) {
            if (chat.hello.has_value()) {
                // Not acknowledged yet: the same hello again, so hellos lost while the other side
                // is away do not move it past the ids it watches
                impl_->transmit(cid, chat.hello->id, chat.hello->wire);
            } else {
                const MessageId mid    = new_message_id();
                auto            sealed = impl_->seal(chat, Payload::make_hello(mid).encode().value());
                if (sealed.has_value()) {
                    chat.hello = Impl::Hello { mid, sealed->first, sealed->second };
                    if (impl_->persist(cid, chat))
                        impl_->transmit(cid, chat.hello->id, chat.hello->wire);
                }
            }
        }
        impl_->flush(cid, chat, now);
    }
}

void Engine::tick(std::uint64_t now) {
    for (auto &[cid, chat] : impl_->chats) {
        if (chat.unsaved && !impl_->persist(cid, chat))
            continue;
        bool       changed = false;
        const bool probing = impl_->config.probe_when_away && chat.away;
        for (auto it = chat.out.begin(); it != chat.out.end();) {
            auto &o = *it;
            if (o.failed && now >= o.first_sent + impl_->config.give_up_ms) {
                Event e;
                e.kind = Event::Kind::GaveUp;
                e.chat = cid;
                e.mid  = o.mid;
                it     = chat.out.erase(it);
                changed = true;
                impl_->notify(e);
                continue;
            }
            ++it;
            if (probing || now < o.next_retry)
                continue;
            if (o.failed) {
                impl_->resend(cid, chat, o);
                o.next_retry = now + impl_->config.failed_retry_ms;
                changed      = true;
                continue;
            }
            if (o.attempts >= impl_->config.max_attempts) {
                if (impl_->config.probe_when_away) {
                    // Out of attempts: the other side is away, and the whole queue waits for it
                    impl_->go_away(cid, chat, now);
                    changed = true;
                    break;
                }
                o.failed     = true;
                o.next_retry = now + impl_->config.failed_retry_ms;
                changed      = true;
                impl_->notify_failed(cid, o.mid);
                continue;
            }
            impl_->resend(cid, chat, o);
            ++o.attempts;
            o.next_retry = now + impl_->pause_after(o.attempts);
            changed      = true;
        }
        if (impl_->config.probe_when_away && chat.away && !chat.out.empty() && now >= chat.next_probe) {
            impl_->probe(cid, chat, now);
            changed = true;
        }
        if (changed)
            impl_->persist(cid, chat);
    }
}

std::expected<void, Error> Engine::restore_chat(std::span<const std::uint8_t> blob) {
    Reader                      r(blob);
    std::array<std::uint8_t, 4> magic {};
    if (!r.take(magic) || magic != std::array<std::uint8_t, 4> { 'S', 'C', 'C', 3 })
        return std::unexpected(Error::BadFormat);
    ChatId peer {};
    Bytes  session_bytes;
    if (!r.take(peer) || !Impl::take_blob(r, session_bytes))
        return std::unexpected(Error::BadFormat);
    auto session = Session::deserialize(session_bytes);
    if (!session.has_value())
        return std::unexpected(session.error());
    if (session->peer_identity() != peer)
        return std::unexpected(Error::BadFormat);

    Impl::Chat    chat(std::move(*session));
    std::uint8_t  flags     = 0;
    std::uint8_t  has_hello = 0;
    std::uint32_t count     = 0;
    if (!r.take(chat.initial_hash) || !r.take(chat.first_mid) || !r.u8(flags) || flags > 3 || !r.u8(has_hello)
        || has_hello > 1)
        return std::unexpected(Error::BadFormat);
    chat.answered = (flags & 1) != 0;
    chat.accepted = (flags & 2) != 0;
    if (has_hello == 1) {
        Impl::Hello hello;
        if (!r.take(hello.mid) || !r.take(hello.id) || !Impl::take_blob(r, hello.wire))
            return std::unexpected(Error::BadFormat);
        chat.hello = std::move(hello);
    }
    if (!r.u32(count) || count > impl_->config.max_queue + 1)
        return std::unexpected(Error::BadFormat);
    for (std::uint32_t i = 0; i < count; ++i) {
        Impl::Outgoing o;
        std::uint8_t   failed = 0;
        if (!r.take(o.mid) || !r.take(o.id) || !r.u32(o.attempts) || !r.u64(o.next_retry) || !r.u64(o.first_sent)
            || !r.u8(failed) || failed > 1 || !r.u32(o.step) || !Impl::take_blob(r, o.wire)
            || !Impl::take_blob(r, o.plain))
            return std::unexpected(Error::BadFormat);
        o.failed = failed == 1;
        chat.out.push_back(std::move(o));
    }
    if (!r.u32(count) || count > MaxConsumed)
        return std::unexpected(Error::BadFormat);
    for (std::uint32_t i = 0; i < count; ++i) {
        Impl::Consumed c;
        std::uint8_t   hello = 0;
        if (!r.take(c.id) || !r.take(c.mid) || !r.u8(hello) || hello > 1)
            return std::unexpected(Error::BadFormat);
        c.hello = hello == 1;
        chat.consumed.push_back(c);
    }
    if (!r.u32(count) || count > MaxSeen)
        return std::unexpected(Error::BadFormat);
    for (std::uint32_t i = 0; i < count; ++i) {
        MessageId mid {};
        if (!r.take(mid))
            return std::unexpected(Error::BadFormat);
        chat.seen.insert(mid);
        chat.seen_order.push_back(mid);
    }
    if (!r.u32(count) || count > MaxSent)
        return std::unexpected(Error::BadFormat);
    for (std::uint32_t i = 0; i < count; ++i) {
        MessageId mid {};
        if (!r.take(mid))
            return std::unexpected(Error::BadFormat);
        chat.sent.insert(mid);
        chat.sent_order.push_back(mid);
    }
    if (r.remaining() != 0)
        return std::unexpected(Error::BadFormat);

    if (auto old = impl_->chats.find(peer); old != impl_->chats.end()) {
        impl_->unindex(peer, old->second);
        impl_->chats.erase(old);
    }
    auto &placed = impl_->chats.emplace(peer, std::move(chat)).first->second;
    impl_->reindex(peer, placed);
    for (const auto &c : placed.consumed)
        impl_->consumed[c.id] = peer;
    return {};
}

std::expected<void, Error> Engine::restore_state(std::span<const std::uint8_t> blob) {
    Reader                      r(blob);
    std::array<std::uint8_t, 4> magic {};
    std::uint32_t               count = 0;
    if (!r.take(magic) || magic != std::array<std::uint8_t, 4> { 'S', 'C', 'E', 1 } || !r.u32(count)
        || count > MaxKnownInitials)
        return std::unexpected(Error::BadFormat);
    std::map<Key32, std::uint64_t> known;
    for (std::uint32_t i = 0; i < count; ++i) {
        Key32         digest {};
        std::uint64_t at = 0;
        if (!r.take(digest) || !r.u64(at))
            return std::unexpected(Error::BadFormat);
        known[digest] = at;
    }
    if (r.remaining() != 0)
        return std::unexpected(Error::BadFormat);
    impl_->known_initials = std::move(known);
    return {};
}

void Engine::remove_chat(const ChatId &chat) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return;
    impl_->unindex(chat, it->second);
    impl_->chats.erase(it);
}

std::vector<ChatId> Engine::chats() const {
    std::vector<ChatId> out;
    for (const auto &[cid, chat] : impl_->chats)
        out.push_back(cid);
    return out;
}

std::optional<std::string> Engine::safety_number(const ChatId &chat) const {
    const auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::nullopt;
    return it->second.session.safety_number();
}

std::vector<Engine::Pending> Engine::pending(const ChatId &chat) const {
    std::vector<Pending> out;
    const auto           it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return out;
    for (const auto &o : it->second.out)
        out.push_back({ o.mid, o.attempts, o.failed });
    return out;
}

} // namespace SecretChat
