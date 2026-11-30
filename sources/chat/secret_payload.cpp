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

#include "chat/secret_payload.h"
#include "secret_util.h"

#include <sodium.h>

#include <algorithm>

namespace SecretChat {

using namespace detail;

namespace {
// 3: every payload carries the sender's time, so the other side knows how recent the last thing
// it heard in a session is (a late start of the same chat is told from a real restart by it)
constexpr std::uint8_t PayloadVersion = 3;
}

MessageId new_message_id() {
    MessageId id {};
    do {
        randombytes_buf(id.data(), id.size());
    } while (is_zero(id));
    return id;
}

bool is_zero(const MessageId &id) {
    return std::all_of(id.begin(), id.end(), [](std::uint8_t b) { return b == 0; });
}

namespace {

bool printable_emoji(const std::string &emoji) {
    return std::none_of(emoji.begin(), emoji.end(), [](char ch) {
        return static_cast<std::uint8_t>(ch) < 0x20 || static_cast<std::uint8_t>(ch) == 0x7F;
    });
}

// The rules both sides keep: the encoder refuses what the decoder would refuse, so a length never
// has to be cut to fit its field
bool valid(const Payload &p) {
    switch (p.type) {
    case Payload::Type::Text:
        return !is_zero(p.mid) && p.topic.size() <= MaxTopicBytes && utf8_valid(p.topic)
            && p.text.size() <= MaxTextBytes && utf8_valid(p.text);
    case Payload::Type::Receipt:
        return (p.kind == Payload::ReceiptKind::Delivered || p.kind == Payload::ReceiptKind::Read) && !p.mids.empty()
            && p.mids.size() <= MaxReceiptMids;
    case Payload::Type::Reaction:
        return !is_zero(p.mid) && !is_zero(p.target) && p.emoji.size() <= MaxEmojiBytes && utf8_valid(p.emoji)
            && (p.remove || !p.emoji.empty()) && printable_emoji(p.emoji);
    case Payload::Type::Hello:
    case Payload::Type::Answer:
        return !is_zero(p.mid);
    }
    return false;
}

} // namespace

std::expected<Bytes, Error> Payload::encode() const {
    if (!valid(*this))
        return std::unexpected(Error::InvalidArgument);
    Bytes out { PayloadVersion, static_cast<std::uint8_t>(type) };
    switch (type) {
    case Type::Text:
        put_bytes(out, mid);
        put_bytes(out, reply_to);
        put_u64(out, sent_at);
        put_u32(out, ttl_s);
        out.push_back(static_cast<std::uint8_t>(topic.size()));
        out.insert(out.end(), topic.begin(), topic.end());
        out.insert(out.end(), text.begin(), text.end());
        break;
    case Type::Receipt:
        put_u64(out, sent_at);
        out.push_back(static_cast<std::uint8_t>(kind));
        out.push_back(static_cast<std::uint8_t>(mids.size()));
        for (const auto &m : mids)
            put_bytes(out, m);
        break;
    case Type::Reaction:
        put_bytes(out, mid);
        put_bytes(out, target);
        put_u64(out, sent_at);
        out.push_back(remove ? 1 : 0);
        out.insert(out.end(), emoji.begin(), emoji.end());
        break;
    case Type::Hello:
        put_bytes(out, mid);
        put_u64(out, sent_at);
        break;
    case Type::Answer:
        put_bytes(out, mid);
        put_u64(out, sent_at);
        put_bytes(out, proof);
        break;
    }
    return out;
}

std::expected<Payload, Error> Payload::decode(std::span<const std::uint8_t> data) {
    Reader       r(data);
    std::uint8_t version = 0;
    std::uint8_t type    = 0;
    if (!r.u8(version) || version != PayloadVersion || !r.u8(type))
        return std::unexpected(Error::BadFormat);
    Payload p;
    switch (type) {
    case static_cast<std::uint8_t>(Type::Text): {
        p.type = Type::Text;
        std::uint8_t topic_size = 0;
        if (!r.take(p.mid) || !r.take(p.reply_to) || !r.u64(p.sent_at) || !r.u32(p.ttl_s) || !r.u8(topic_size)
            || topic_size > r.remaining())
            return std::unexpected(Error::BadFormat);
        p.topic.resize(topic_size);
        if (topic_size > 0 && !r.take(reinterpret_cast<std::uint8_t *>(p.topic.data()), topic_size))
            return std::unexpected(Error::BadFormat);
        const auto rest = r.rest();
        if (rest.size() > MaxTextBytes)
            return std::unexpected(Error::BadFormat);
        p.text.assign(rest.begin(), rest.end());
        break;
    }
    case static_cast<std::uint8_t>(Type::Receipt): {
        p.type = Type::Receipt;
        std::uint8_t kind  = 0;
        std::uint8_t count = 0;
        if (!r.u64(p.sent_at) || !r.u8(kind) || kind > 1 || !r.u8(count) || count == 0 || count > MaxReceiptMids)
            return std::unexpected(Error::BadFormat);
        p.kind = static_cast<ReceiptKind>(kind);
        for (std::uint8_t i = 0; i < count; ++i) {
            MessageId m {};
            if (!r.take(m))
                return std::unexpected(Error::BadFormat);
            p.mids.push_back(m);
        }
        if (r.remaining() != 0)
            return std::unexpected(Error::BadFormat);
        break;
    }
    case static_cast<std::uint8_t>(Type::Reaction): {
        p.type = Type::Reaction;
        std::uint8_t flags = 0;
        if (!r.take(p.mid) || !r.take(p.target) || !r.u64(p.sent_at) || !r.u8(flags) || flags > 1)
            return std::unexpected(Error::BadFormat);
        p.remove = flags == 1;
        const auto rest = r.rest();
        if (rest.size() > MaxEmojiBytes)
            return std::unexpected(Error::BadFormat);
        p.emoji.assign(rest.begin(), rest.end());
        break;
    }
    case static_cast<std::uint8_t>(Type::Hello):
        p.type = Type::Hello;
        if (!r.take(p.mid) || !r.u64(p.sent_at) || r.remaining() != 0)
            return std::unexpected(Error::BadFormat);
        break;
    case static_cast<std::uint8_t>(Type::Answer):
        p.type = Type::Answer;
        if (!r.take(p.mid) || !r.u64(p.sent_at) || !r.take(p.proof) || r.remaining() != 0)
            return std::unexpected(Error::BadFormat);
        break;
    default:
        return std::unexpected(Error::BadFormat);
    }
    if (!valid(p))
        return std::unexpected(Error::BadFormat);
    return p;
}

Payload Payload::make_text(const MessageId &mid, std::string text, std::uint64_t sent_at, const MessageId &reply_to,
                           std::uint32_t ttl_s, std::string topic) {
    Payload p;
    p.type     = Type::Text;
    p.mid      = mid;
    p.reply_to = reply_to;
    p.sent_at  = sent_at;
    p.ttl_s    = ttl_s;
    p.topic    = std::move(topic);
    p.text     = std::move(text);
    return p;
}

Payload Payload::make_receipt(ReceiptKind kind, std::vector<MessageId> mids, std::uint64_t sent_at) {
    Payload p;
    p.type    = Type::Receipt;
    p.kind    = kind;
    p.mids    = std::move(mids);
    p.sent_at = sent_at;
    return p;
}

Payload Payload::make_reaction(const MessageId &mid, const MessageId &target, std::string emoji, bool remove,
                               std::uint64_t sent_at) {
    Payload p;
    p.type    = Type::Reaction;
    p.mid     = mid;
    p.target  = target;
    p.emoji   = std::move(emoji);
    p.remove  = remove;
    p.sent_at = sent_at;
    return p;
}

Payload Payload::make_answer(const MessageId &mid, const Signature &proof, std::uint64_t sent_at) {
    Payload p;
    p.type    = Type::Answer;
    p.mid     = mid;
    p.proof   = proof;
    p.sent_at = sent_at;
    return p;
}

Payload Payload::make_hello(const MessageId &mid, std::uint64_t sent_at) {
    Payload p;
    p.type    = Type::Hello;
    p.mid     = mid;
    p.sent_at = sent_at;
    return p;
}

} // namespace SecretChat
