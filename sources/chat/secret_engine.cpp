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
// A message read before and arriving again is answered again (its receipt may have been lost) with
// the very receipt sent for it then: the same bytes, not a new message, so a replay costs the ratchet
// nothing. A relay that replays envelopes must not be able to make the recipient talk on the wire
// whenever it likes, so each message is answered again at most MaxReacks times, after these pauses
// from the answer before (the last one repeats).
constexpr std::array<std::uint64_t, 4> ReackPausesMs { 0, 60'000, 600'000, 3'600'000 };
constexpr std::uint32_t                MaxReacks = 8;
// Without that copy (it is not saved, so after a restart) a receipt has to be a new message, which
// takes one of the ids the other side watches: so rarely that replays cannot use them up.
constexpr std::uint64_t FreshReackGapMs = 600'000;
// The same hello again (byte for byte: its receipt was lost, or someone replays it) sends the queue
// again at most this often, counted from the last time a repeated hello did; a new hello always does
constexpr std::uint64_t ReflushGapMs = 300'000;
// Every delivery receipt also names this many of the latest messages received: a lost receipt is
// made up for by the next one, without answering anything twice
constexpr std::size_t AckTail = 15;
constexpr std::size_t MaxKnownInitials = 4096;
// A message still waiting for its receipt after the session took this many DH steps is sealed
// again in the current chain: the other side drops keys of passed-over messages after
// MaxSkippedSteps steps, so the old bytes could no longer be read there
constexpr std::uint32_t ResealSteps = MaxSkippedSteps - 2;

Key32 hash_of(std::span<const std::uint8_t> data) {
    return blake3_hash(data);
}

bool key_less(const Key32 &a, const Key32 &b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
}

void wipe_bytes(Bytes &data) {
    if (!data.empty())
        sodium_memzero(data.data(), data.size());
}

void wipe_prekey(SignedPreKey &prekey) {
    sodium_memzero(prekey.secret_key.data(), prekey.secret_key.size());
    sodium_memzero(prekey.pq_secret_key.data(), prekey.pq_secret_key.size());
}

// A payload that only opened a session (an empty first text, an answer to an invitation): nothing
// to deliver in another one
bool only_opens(std::span<const std::uint8_t> plain) {
    const auto p = Payload::decode(plain);
    return p.has_value()
        && ((p->type == Payload::Type::Text && p->text.empty()) || p->type == Payload::Type::Answer);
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
        MessageId     mid {};
        MailboxId     id {};
        Bytes         wire;
        // Ratchet step of the session when `wire` was sealed
        std::uint32_t step = 0;
    };

    struct Reack {
        // When it was last answered again, and how many times
        std::uint64_t last  = 0;
        std::uint32_t count = 0;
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
        // Latest time the other side put on anything read in this session (its clock): a first
        // message dated no later than this is not a restart of the chat
        std::uint64_t                    last_heard = 0;
        // When anything was last sent or read in this chat (our clock)
        std::uint64_t                    last_activity = 0;
        std::uint64_t                    last_flush = 0;
        // When a repeated hello last sent the queue (see handle_repeat)
        std::uint64_t                    last_reflush = 0;
        std::map<MessageId, Reack>       reacked;
        std::uint64_t                    last_fresh_reack = 0;
        std::vector<MailboxId>           indexed;
        // Probing only: the other side stopped answering and is probed instead. Not saved as such: a
        // chat restored with failed messages is away again and probed at once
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
    ~Impl() {
        sodium_memzero(config.identity.secret_key.data(), config.identity.secret_key.size());
        for (auto &prekey : config.prekeys)
            wipe_prekey(prekey);
    }

    void notify(const Event &e) const {
        if (config.on_event)
            config.on_event(e);
    }

    bool persist(const ChatId &id, Chat &chat) const {
        bool ok = true;
        if (config.save_chat) {
            Bytes blob = serialize(chat);
            ok         = config.save_chat(id, blob);
            wipe_bytes(blob);
        }
        chat.unsaved = !ok;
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

    bool id_taken(const Chat &chat, const MessageId &mid) const {
        return chat.sent.contains(mid)
            || std::any_of(chat.out.begin(), chat.out.end(), [&](const Outgoing &o) { return o.mid == mid; });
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
        chat.accepted      = true;
        chat.last_activity = now;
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
    void ack(const ChatId &cid, Chat &chat, const MessageId &mid, std::uint64_t now) {
        std::vector<MessageId> mids { mid };
        for (auto it = chat.seen_order.rbegin(); it != chat.seen_order.rend() && mids.size() <= AckTail; ++it) {
            if (*it != mid)
                mids.push_back(*it);
        }
        auto sent =
            send_untracked(cid, chat, Payload::make_receipt(Payload::ReceiptKind::Delivered, std::move(mids), now));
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
        if (r.count >= MaxReacks || now < r.last + ReackPausesMs[std::min<std::size_t>(r.count, ReackPausesMs.size() - 1)])
            return;
        if (!r.wire.empty()) {
            r.last = now;
            ++r.count;
            transmit(cid, r.id, r.wire);
            return;
        }
        if (chat.last_fresh_reack != 0 && now < chat.last_fresh_reack + FreshReackGapMs)
            return;
        chat.last_fresh_reack = now;
        r.last                = now;
        ++r.count;
        ack(cid, chat, mid, now);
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

    // The hello of a chat. One not acknowledged yet goes out again byte for byte, so hellos lost
    // while the other side is away do not move the session past the ids it watches. Once the session
    // has taken ResealSteps DH steps since it was sealed, the other side may soon drop the key of
    // those bytes (and never read them), so it is sealed again in the current chain, under a new
    // mailbox id with the same message id, as resend() does for a waiting message. Nothing made with
    // the new state goes out before that state is saved.
    void send_hello(const ChatId &cid, Chat &chat, std::uint64_t now) {
        if (chat.hello.has_value() && chat.session.ratchet_steps() < chat.hello->step + ResealSteps) {
            transmit(cid, chat.hello->id, chat.hello->wire);
            return;
        }
        const MessageId mid     = chat.hello.has_value() ? chat.hello->mid : new_message_id();
        auto            encoded = Payload::make_hello(mid, now).encode();
        if (!encoded.has_value())
            return;
        auto sealed = seal(chat, *encoded);
        if (!sealed.has_value())
            return;
        chat.hello = Hello { mid, sealed->first, std::move(sealed->second), chat.session.ratchet_steps() };
        if (persist(cid, chat))
            transmit(cid, chat.hello->id, chat.hello->wire);
    }

    // One envelope to find out whether the other side is back. In an answered session it is the
    // hello (see send_hello), so probing does not move the session past the ids the other side
    // watches; before an answer it is the oldest message.
    void probe(const ChatId &cid, Chat &chat, std::uint64_t now) {
        ++chat.probes;
        chat.next_probe = now + probe_pause(chat.probes);
        if (chat.answered) {
            send_hello(cid, chat, now);
        } else if (!chat.out.empty()) {
            transmit(cid, chat.out.front().id, chat.out.front().wire);
        }
    }

    // Something from the other side was read: it is back. Only the state changes here; whoever
    // calls it reports the other side online and sends what waited (a batch at a time) once the
    // envelope itself is handled. Returns whether the other side was away.
    bool mark_back(Chat &chat) {
        if (!chat.away)
            return false;
        chat.away   = false;
        chat.probes = 0;
        for (auto &o : chat.out) {
            o.failed     = false;
            o.attempts   = 0;
            o.next_retry = UINT64_MAX;
        }
        return true;
    }

    // Returns whether what waits for the other side should go out now (a new hello)
    bool handle_payload(const ChatId &cid, Chat &chat, const Payload &p, const MailboxId &id, std::uint64_t now) {
        bool flush_wanted  = false;
        chat.answered      = true;
        chat.last_heard    = std::max(chat.last_heard, p.sent_at);
        chat.last_activity = now;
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
            ack(cid, chat, p.mid, now);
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
            ack(cid, chat, p.mid, now);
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
        case Payload::Type::Answer:
            // The first message of the session sealed again after the session moved on (its
            // receipt was lost): there is nothing to show, only the receipt to send again
            remember_consumed(cid, chat, id, p.mid, false);
            if (chat.seen.contains(p.mid)) {
                reack(cid, chat, p.mid, now);
                break;
            }
            remember_seen(chat, p.mid);
            ack(cid, chat, p.mid, now);
            break;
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
            ack(cid, chat, p.mid, now);
            flush_wanted = chat.last_flush != now;
            break;
        }
        }
        return flush_wanted;
    }

    // The same envelope arrived again: its acknowledgement may have been lost
    void handle_repeat(const ChatId &cid, Chat &chat, const MailboxId &id, std::uint64_t now) {
        const auto it = std::find_if(chat.consumed.begin(), chat.consumed.end(),
                                     [&](const Consumed &c) { return c.id == id; });
        if (it == chat.consumed.end())
            return;
        const Consumed entry = *it;
        reack(cid, chat, entry.mid, now);
        if (!entry.hello || (chat.last_reflush != 0 && now < chat.last_reflush + ReflushGapMs))
            return;
        // The other side connected again and says the hello we read before, as our receipt for it
        // never reached it (it went offline at once, say). It is back as much as with a new hello:
        // what waits goes now, not at the next probe minutes later. Counted apart from other
        // flushes, so a recent send does not hold it back; a replay still gets one every
        // ReflushGapMs at most.
        chat.last_reflush = now;
        if (mark_back(chat)) {
            Event e;
            e.kind = Event::Kind::PeerOnline;
            e.chat = cid;
            notify(e);
        }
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

    // Moves what waits in one chat into another, sealed again with the same ids. What does not
    // fit is reported as given up rather than dropped silently.
    void carry_queue(const ChatId &to_id, Chat &from, Chat &to, std::uint64_t now) {
        for (auto &o : from.out) {
            if (only_opens(o.plain))
                continue;
            std::optional<std::pair<MailboxId, Bytes>> sealed;
            if (to.out.size() <= config.max_queue) {
                if (auto made = seal(to, o.plain); made.has_value())
                    sealed = std::move(*made);
            }
            if (!sealed.has_value()) {
                Event e;
                e.kind = Event::Kind::GaveUp;
                e.chat = to_id;
                e.mid  = o.mid;
                notify(e);
                continue;
            }
            Outgoing moved;
            moved.mid        = o.mid;
            moved.id         = sealed->first;
            moved.wire       = std::move(sealed->second);
            moved.plain      = std::move(o.plain);
            moved.first_sent = o.first_sent;
            moved.next_retry = now;
            moved.step       = to.session.ratchet_steps();
            if (config.probe_when_away && to.away) {
                moved.failed    = true;
                moved.next_retry = UINT64_MAX;
                to.next_probe   = std::min(to.next_probe, now + probe_pause(0));
            }
            remember_sent(to, moved.mid);
            to.out.push_back(std::move(moved));
        }
        from.out.clear();
    }

    // Moves what waited in an old session of a chat into a new one, sealing it again
    void carry_over(const ChatId &cid, Chat &from, Chat &to, std::uint64_t now) {
        to.seen       = from.seen;
        to.seen_order = from.seen_order;
        to.sent       = from.sent;
        to.sent_order = from.sent_order;
        carry_queue(cid, from, to, now);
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
        wipe_bytes(accepted->plaintext);
        if (!payload.has_value() || (payload->type != Payload::Type::Text && payload->type != Payload::Type::Answer))
            return true;
        if (payload->sent_at + config.max_initial_age_ms < now || payload->sent_at > now + config.max_clock_ahead_ms)
            return true;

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
            // Saved after the message reached the application (see on_envelope)
            remember_initial(digest, now);
            persist(cid, chat);
            return true;
        }

        // The chat is live and this start is no newer than what the other side last said in it:
        // the start of the side that lost a glare, arriving after that side moved into ours, or
        // an old start played again. Taking it would replace the session the other side goes on
        // using. A real restart (a reinstall) is dated after everything of the old session.
        if (existing != chats.end() && existing->second.answered && payload->sent_at <= existing->second.last_heard) {
            remember_initial(digest, now);
            return true;
        }

        const bool glare      = existing != chats.end() && !existing->second.answered;
        const bool restarted  = existing != chats.end() && existing->second.answered;
        // Remembered only once it is taken: a start dropped for the limit opens when it is sent
        // again after a request is settled
        if (existing == chats.end() && requests() >= config.max_requests)
            return true;
        Event created;
        created.kind    = Event::Kind::NewChat;
        created.chat    = cid;
        created.request = existing == chats.end() || !existing->second.accepted;
        created.prekey  = prekey.public_key;
        if (payload->type == Payload::Type::Answer)
            created.proof = payload->proof;
        if (config.admit_chat && !config.admit_chat(created))
            return true;

        Chat chat(std::move(accepted->session));
        chat.initial_hash  = digest;
        chat.first_mid     = payload->mid;
        chat.answered      = true;
        chat.last_heard    = payload->sent_at;
        chat.last_activity = now;
        if (existing != chats.end()) {
            chat.accepted = existing->second.accepted;
            carry_over(cid, existing->second, chat, now);
            unindex(cid, existing->second);
            chats.erase(existing);
        }
        const bool fresh = !chat.seen.contains(payload->mid);
        remember_seen(chat, payload->mid);
        auto &placed = chats.emplace(cid, std::move(chat)).first->second;
        reindex(cid, placed);

        if (!glare)
            notify(created);
        // An empty first text only opens the chat, as when an invitation is taken
        if ((fresh || restarted) && !payload->text.empty())
            notify(message_event(cid, *payload));
        // Saved only once the message reached the application (see on_envelope)
        remember_initial(digest, now);
        ack(cid, placed, payload->mid, now);
        // What was waiting goes out under the new session
        if (!placed.out.empty())
            flush(cid, placed, now);
        else
            persist(cid, placed);
        return true;
    }

    std::uint64_t longest_pause() const {
        std::uint64_t longest = std::max<std::uint64_t>(config.failed_retry_ms, 300'000);
        for (const auto pause : config.retry_ms)
            longest = std::max(longest, pause);
        for (const auto pause : config.probe_ms)
            longest = std::max(longest, pause);
        return longest;
    }

    // The wall clock went back (set by hand, corrected by the network): times planned from the
    // later reading would hold everything up until the clock reached them again. Nothing is ever
    // planned further ahead than the longest pause, so anything beyond that is due now, and the
    // limits on answering count from now.
    void rebase(Chat &chat, std::uint64_t now) const {
        const std::uint64_t horizon = now + longest_pause();
        for (auto &o : chat.out) {
            if (o.next_retry != UINT64_MAX && o.next_retry > horizon)
                o.next_retry = now;
            o.first_sent = std::min(o.first_sent, now);
        }
        if (chat.next_probe > horizon)
            chat.next_probe = now;
        chat.last_flush       = std::min(chat.last_flush, now);
        chat.last_reflush     = std::min(chat.last_reflush, now);
        chat.last_fresh_reack = std::min(chat.last_fresh_reack, now);
        chat.last_activity    = std::min(chat.last_activity, now);
        for (auto &[mid, r] : chat.reacked)
            r.last = std::min(r.last, now);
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
        Bytes       session = chat.session.serialize();
        // Reserved in full first: growing would leave copies of the session keys and the waiting
        // texts in freed memory
        std::size_t size    = 4 + 32 + 4 + session.size() + 32 + 8 + 1 + 16 + 1 + 4 + 4 + 4 + 4
                         + chat.consumed.size() * 25 + (chat.seen_order.size() + chat.sent_order.size()) * 8;
        if (chat.hello.has_value())
            size += 8 + 16 + 4 + 4 + chat.hello->wire.size();
        for (const auto &o : chat.out)
            size += 8 + 16 + 4 + 8 + 8 + 1 + 4 + 4 + o.wire.size() + 4 + o.plain.size();
        Bytes out;
        out.reserve(size);
        out.insert(out.end(), { 'S', 'C', 'C', 4 });
        put_bytes(out, chat.session.peer_identity());
        put_blob(out, session);
        wipe_bytes(session);
        put_bytes(out, chat.initial_hash);
        put_bytes(out, chat.first_mid);
        out.push_back(static_cast<std::uint8_t>((chat.answered ? 1 : 0) | (chat.accepted ? 2 : 0)));
        put_u64(out, chat.last_heard);
        put_u64(out, chat.last_activity);
        out.push_back(chat.hello.has_value() ? 1 : 0);
        if (chat.hello.has_value()) {
            put_bytes(out, chat.hello->mid);
            put_bytes(out, chat.hello->id);
            put_u32(out, chat.hello->step);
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
                                                MessageId *first_mid, const std::optional<Signature> &proof) {
    if (proof.has_value() && !first_text.empty())
        return std::unexpected(Error::InvalidArgument);
    const MessageId mid     = new_message_id();
    auto            encoded = proof.has_value() ? Payload::make_answer(mid, *proof, now).encode()
                                                : Payload::make_text(mid, std::move(first_text), now).encode();
    if (!encoded.has_value())
        return std::unexpected(encoded.error());
    const Bytes plain   = std::move(*encoded);
    auto        started = Session::initiate(impl_->config.identity, peer, plain);
    if (!started.has_value())
        return std::unexpected(started.error());
    auto framed = frame_envelope(started->wire);
    if (framed.empty())
        return std::unexpected(Error::TooLarge);

    const ChatId cid = started->session.peer_identity();
    Impl::Chat   chat(std::move(started->session));
    chat.accepted      = true;
    chat.last_activity = now;
    Impl::Outgoing o;
    o.mid        = mid;
    o.id         = started->mailbox_id;
    o.wire       = std::move(framed);
    o.plain      = plain;
    o.first_sent = now;
    impl_->remember_sent(chat, mid);
    chat.out.push_back(std::move(o));
    // What still waited for this person in an older session goes on in the new one, after the
    // first message and with the same ids
    if (auto old = impl_->chats.find(cid); old != impl_->chats.end()) {
        impl_->carry_over(cid, old->second, chat, now);
        impl_->unindex(cid, old->second);
        impl_->chats.erase(old);
    }
    auto &placed = impl_->chats.emplace(cid, std::move(chat)).first->second;
    impl_->reindex(cid, placed);
    auto &first = placed.out.front();
    if (impl_->persist(cid, placed)) {
        impl_->transmit(cid, first.id, first.wire);
        first.attempts   = 1;
        first.next_retry = now + impl_->pause_after(1);
        impl_->persist(cid, placed);
    } else {
        first.next_retry = now;
    }
    if (first_mid)
        *first_mid = mid;
    return cid;
}

std::expected<MessageId, Error> Engine::send_text(const ChatId &chat, std::string text, std::uint64_t now,
                                                  const MessageId &reply_to, std::uint32_t ttl_s, std::string topic,
                                                  const MessageId &mid) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    MessageId id = mid;
    if (is_zero(id))
        id = new_message_id();
    else if (impl_->id_taken(it->second, id))
        return std::unexpected(Error::DuplicateId);
    // encode refuses a text or topic the other side would refuse
    return impl_->send_tracked(chat, it->second,
                               Payload::make_text(id, std::move(text), now, reply_to, ttl_s, std::move(topic)), now);
}

std::expected<MessageId, Error> Engine::send_reaction(const ChatId &chat, const MessageId &target, std::string emoji,
                                                      bool remove, std::uint64_t now) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    if (is_zero(target))
        return std::unexpected(Error::InvalidArgument);
    // encode makes the same checks the receiving side makes, so nothing is queued that it would refuse
    return impl_->send_tracked(
        chat, it->second, Payload::make_reaction(new_message_id(), target, std::move(emoji), remove, now), now);
}

std::expected<void, Error> Engine::send_read(const ChatId &chat, std::vector<MessageId> mids, std::uint64_t now) {
    auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::unexpected(Error::UnknownChat);
    if (mids.empty())
        return {};
    it->second.accepted      = true;
    it->second.last_activity = now;
    // A receipt names a bounded number of messages; longer lists go in several
    for (std::size_t i = 0; i < mids.size(); i += MaxReceiptMids) {
        const std::size_t end = std::min(mids.size(), i + MaxReceiptMids);
        impl_->send_untracked(chat, it->second,
                              Payload::make_receipt(Payload::ReceiptKind::Read,
                                                    std::vector<MessageId>(mids.begin() + static_cast<std::ptrdiff_t>(i),
                                                                           mids.begin() + static_cast<std::ptrdiff_t>(end)),
                                                    now));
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

bool Engine::is_answered(const ChatId &chat) const {
    const auto it = impl_->chats.find(chat);
    return it != impl_->chats.end() && it->second.answered;
}

std::uint64_t Engine::last_heard(const ChatId &chat) const {
    const auto it = impl_->chats.find(chat);
    return it == impl_->chats.end() ? 0 : it->second.last_heard;
}

std::size_t Engine::move_queue(const ChatId &from, const ChatId &to, std::uint64_t now) {
    if (from == to)
        return 0;
    auto source = impl_->chats.find(from);
    auto target = impl_->chats.find(to);
    if (source == impl_->chats.end() || target == impl_->chats.end())
        return 0;
    const std::size_t before = target->second.out.size();
    impl_->carry_queue(to, source->second, target->second, now);
    impl_->persist(from, source->second);
    impl_->persist(to, target->second);
    return target->second.out.size() - before;
}

void Engine::add_prekey(const SignedPreKey &prekey) {
    impl_->config.prekeys.push_back(prekey);
}

void Engine::remove_prekey(const Key32 &public_key) {
    for (auto &prekey : impl_->config.prekeys) {
        if (prekey.public_key == public_key)
            wipe_prekey(prekey);
    }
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
        const bool back    = impl_->mark_back(chat);
        auto       payload = Payload::decode(*plain);
        wipe_bytes(*plain);
        // What the envelope carries comes first: a message reaches the application, which keeps it
        // (the inbox), before anything is saved or sent for this envelope. Saving the session first
        // and dying before the message is kept would lose it: the session is past its key by then.
        bool flush = false;
        if (payload.has_value())
            flush = impl_->handle_payload(cid, chat, *payload, id, now);
        if (back) {
            Event e;
            e.kind = Event::Kind::PeerOnline;
            e.chat = cid;
            impl_->notify(e);
        }
        if (back || flush)
            impl_->flush(cid, chat, now);
        impl_->persist(cid, chat);
        return;
    }

    // Copies: whoever hears of a new chat may take a prekey away meanwhile
    std::vector<SignedPreKey> bucket;
    for (const auto &prekey : impl_->config.prekeys) {
        if (is_initial_mailbox_id(id, prekey.public_key))
            bucket.push_back(prekey);
    }
    for (auto &prekey : bucket) {
        if (impl_->handle_initial(prekey, *wire, now))
            break;
    }
    for (auto &prekey : bucket)
        wipe_prekey(prekey);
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
        // Only to chats in use lately: an old contact is not told whenever this device connects
        const bool recent = chat.last_activity + impl_->config.presence_window_ms >= now;
        if (impl_->config.announce_presence && chat.accepted && chat.answered && recent)
            impl_->send_hello(cid, chat, now);
        impl_->flush(cid, chat, now);
    }
}

void Engine::announce_again(std::uint64_t now) {
    for (auto &[cid, chat] : impl_->chats) {
        if (chat.unsaved && !impl_->persist(cid, chat))
            continue;
        if (impl_->config.probe_when_away && chat.away) {
            impl_->probe(cid, chat, now);
            continue;
        }
        if (chat.hello.has_value())
            impl_->send_hello(cid, chat, now);
    }
}

void Engine::tick(std::uint64_t now) {
    for (auto &[cid, chat] : impl_->chats) {
        impl_->rebase(chat, now);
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
    if (!r.take(magic) || magic != std::array<std::uint8_t, 4> { 'S', 'C', 'C', 4 })
        return std::unexpected(Error::BadFormat);
    ChatId peer {};
    Bytes  session_bytes;
    if (!r.take(peer) || !Impl::take_blob(r, session_bytes)) {
        wipe_bytes(session_bytes);
        return std::unexpected(Error::BadFormat);
    }
    auto session = Session::deserialize(session_bytes);
    wipe_bytes(session_bytes);
    if (!session.has_value())
        return std::unexpected(session.error());
    if (session->peer_identity() != peer)
        return std::unexpected(Error::BadFormat);

    Impl::Chat    chat(std::move(*session));
    std::uint8_t  flags     = 0;
    std::uint8_t  has_hello = 0;
    std::uint32_t count     = 0;
    if (!r.take(chat.initial_hash) || !r.take(chat.first_mid) || !r.u8(flags) || flags > 3 || !r.u64(chat.last_heard)
        || !r.u64(chat.last_activity) || !r.u8(has_hello) || has_hello > 1)
        return std::unexpected(Error::BadFormat);
    chat.answered = (flags & 1) != 0;
    chat.accepted = (flags & 2) != 0;
    if (has_hello == 1) {
        Impl::Hello hello;
        if (!r.take(hello.mid) || !r.take(hello.id) || !r.u32(hello.step) || !Impl::take_blob(r, hello.wire))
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
    // The other side was away when this was saved: it still is until it answers, and it is probed
    // at once instead of waiting for it to announce itself
    if (impl_->config.probe_when_away
        && std::any_of(placed.out.begin(), placed.out.end(), [](const Impl::Outgoing &o) { return o.failed; })) {
        placed.away       = true;
        placed.probes     = 0;
        placed.next_probe = 0;
    }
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

std::optional<std::vector<std::string>> Engine::safety_emoji(const ChatId &chat) const {
    const auto it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return std::nullopt;
    return it->second.session.safety_emoji();
}

std::vector<Payload> Engine::queued_payloads(const ChatId &chat) const {
    std::vector<Payload> out;
    const auto           it = impl_->chats.find(chat);
    if (it == impl_->chats.end())
        return out;
    for (const auto &o : it->second.out) {
        if (only_opens(o.plain))
            continue;
        if (auto p = Payload::decode(o.plain); p.has_value())
            out.push_back(std::move(*p));
    }
    return out;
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
