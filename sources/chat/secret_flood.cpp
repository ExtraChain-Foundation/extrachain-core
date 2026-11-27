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
#include "secret_util.h"

namespace SecretChat {

using namespace detail;

namespace {

constexpr std::uint8_t FloodVersion = 1;
// Smallest framed envelope: its length field and one byte
constexpr std::size_t MinFrame = 2;

} // namespace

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

Bytes FloodMessage::encode() const {
    Bytes out { FloodVersion, static_cast<std::uint8_t>(kind) };
    if (kind == FloodKind::Envelope)
        put_bytes(out, id);
    put_bytes(out, body);
    return custom_payload(out);
}

std::expected<FloodMessage, Error> FloodMessage::decode(std::span<const std::uint8_t> data) {
    if (data.size() > MaxFloodMessage)
        return std::unexpected(Error::TooLarge);
    auto raw = open_custom_payload(data);
    if (!raw.has_value())
        return std::unexpected(raw.error());
    Reader       r(raw.value());
    std::uint8_t version = 0;
    std::uint8_t kind    = 0;
    if (!r.u8(version) || !r.u8(kind) || version != FloodVersion)
        return std::unexpected(Error::BadFormat);
    FloodMessage m;
    switch (static_cast<FloodKind>(kind)) {
    case FloodKind::Envelope:
        m.kind = FloodKind::Envelope;
        if (!r.take(m.id) || r.remaining() < MinFrame)
            return std::unexpected(Error::BadFormat);
        break;
    case FloodKind::Invite:
        m.kind = FloodKind::Invite;
        if (r.remaining() != InviteSealedSize)
            return std::unexpected(Error::BadFormat);
        break;
    default:
        return std::unexpected(Error::BadFormat);
    }
    const auto rest = r.rest();
    m.body.assign(rest.begin(), rest.end());
    return m;
}

RateLimiter::RateLimiter(std::size_t per_key, std::size_t total, std::uint64_t window_ms)
    : per_key_(per_key), total_(total), window_ms_(window_ms) {}

bool RateLimiter::has_room(std::string_view key, std::uint64_t now) {
    // A new window, also when the clock went back
    if (now >= window_start_ + window_ms_ || now < window_start_) {
        window_start_ = now;
        count_        = 0;
        counts_.clear();
    }
    if (count_ >= total_)
        return false;
    const auto it = counts_.find(key);
    return it == counts_.end() || it->second < per_key_;
}

void RateLimiter::charge(std::string_view key, std::uint64_t now) {
    if (now >= window_start_ + window_ms_ || now < window_start_) {
        window_start_ = now;
        count_        = 0;
        counts_.clear();
    }
    // Only up to the total, so the map never holds more keys than the total allows
    if (count_ >= total_)
        return;
    auto it = counts_.find(key);
    if (it == counts_.end())
        it = counts_.emplace(std::string(key), 0).first;
    ++it->second;
    ++count_;
}

bool RateLimiter::allow(std::string_view key, std::uint64_t now) {
    if (!has_room(key, now))
        return false;
    charge(key, now);
    return true;
}

struct FloodClient::Impl : Transport {
    FloodClientConfig       config;
    std::unique_ptr<Engine> engine;
    bool                    connected = false;
    // Attempts to open an invitation, whatever comes of them, and invitations that open here
    RateLimiter             opens { MaxInviteOpensPerMinute, MaxInviteOpensPerMinute };
    RateLimiter             invites { MaxInvitesPerSenderPerMinute, MaxInvitesPerMinute };

    void send(const MailboxId &id, const Bytes &wire) override {
        if (!connected || !config.broadcast)
            return;
        FloodMessage m;
        m.kind = FloodKind::Envelope;
        m.id   = id;
        m.body = wire;
        config.broadcast(m.encode());
    }
};

FloodClient::FloodClient(FloodClientConfig config) : impl_(std::make_unique<Impl>()) {
    impl_->config   = std::move(config);
    impl_->opens    = RateLimiter(impl_->config.invite_opens, impl_->config.invite_opens);
    impl_->invites  = RateLimiter(impl_->config.invites_per_sender, impl_->config.invites_total);
    EngineConfig ec = impl_->config.engine;
    ec.identity     = impl_->config.identity;
    ec.prekeys      = impl_->config.prekeys;
    ec.transport    = impl_.get();
    ec.on_event     = impl_->config.on_event;
    if (!ec.save_chat)
        ec.save_chat = [](const ChatId &, const Bytes &) { return true; };
    if (!ec.save_state)
        ec.save_state = [](const Bytes &) { return true; };
    impl_->engine = std::make_unique<Engine>(std::move(ec));
}

FloodClient::~FloodClient() = default;

void FloodClient::on_connected(std::uint64_t now) {
    const bool was = impl_->connected;
    impl_->connected = true;
    if (!was)
        impl_->engine->on_connected(now);
}

void FloodClient::on_disconnected() {
    impl_->connected = false;
}

void FloodClient::on_message(std::span<const std::uint8_t> data, std::uint64_t now, std::string_view sender) {
    auto m = FloodMessage::decode(data);
    if (!m.has_value())
        return;
    if (m->kind == FloodKind::Envelope) {
        impl_->engine->on_envelope(m->id, m->body, now);
        return;
    }
    // Charged only when it opens here: invitations for others do not use up what is left for ours
    if (!impl_->config.on_invite || !impl_->invites.has_room(sender, now) || !impl_->opens.allow({}, now))
        return;
    if (impl_->config.on_invite(m->body))
        impl_->invites.charge(sender, now);
}

void FloodClient::tick(std::uint64_t now) {
    if (impl_->connected)
        impl_->engine->tick(now);
}

bool FloodClient::send_invite(std::span<const std::uint8_t> sealed) {
    if (!impl_->connected || !impl_->config.broadcast || sealed.size() != InviteSealedSize)
        return false;
    FloodMessage m;
    m.kind = FloodKind::Invite;
    m.body.assign(sealed.begin(), sealed.end());
    impl_->config.broadcast(m.encode());
    return true;
}

Engine &FloodClient::engine() {
    return *impl_->engine;
}

const Key32 &FloodClient::identity_key() const {
    return impl_->config.identity.public_key;
}

bool FloodClient::connected() const {
    return impl_->connected;
}

} // namespace SecretChat
