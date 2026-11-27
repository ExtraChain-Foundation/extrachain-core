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

#include "chat/secret_chat_service.h"

#include <QDateTime>

#include <sodium.h>

#include <algorithm>

#include "chain/actor_index.h"
#include "chat/chat_manager.h"
#include "managers/account_controller.h"
#include "managers/extrachain_node.h"
#include "network/network_manager.h"
#include "utils/exc_logs.h"

namespace {

using namespace SecretChat;

// The secret chat identity is its own key, derived from the seed apart from every actor
constexpr std::string_view IdentityLabel = "secret-chat/identity/v1";
// One abuse line per connection in this long
constexpr std::uint64_t AbuseLogEveryMs = 60'000;
// An invitation is sent again at these pauses (the last one repeats) and expires after a while
constexpr std::array<std::uint64_t, 6> InviteResendMs { 5'000, 15'000, 30'000, 60'000, 120'000, 300'000 };
constexpr std::uint64_t                InviteLifetimeMs = 15 * 60'000;
// Invitations from others waiting for an answer, and ids of invitations already seen
constexpr std::size_t MaxIncomingInvites = 20;
constexpr std::size_t MaxSeenInvites     = 1024;
// Keys of unknown inviters are asked for from the network at most this often, for this many
constexpr std::uint64_t KeyRequestEveryMs = 60'000;
constexpr std::size_t   MaxKeyRequests    = 256;

std::span<const std::uint8_t> as_bytes(const std::string &data) {
    return { reinterpret_cast<const std::uint8_t *>(data.data()), data.size() };
}

std::optional<ActorId> actor_id(const std::string &id) {
    auto created = ActorId::create(id);
    if (!created.has_value()) {
        return std::nullopt;
    }
    return created.value();
}

} // namespace

SecretChatService::SecretChatService(ExtraChainNode *node) : QObject(node), node_(node) {
    auto *network = node_->network();
    network->register_custom_app(std::string(CustomAppSecretChat), false);
    // Broadcast secret chat messages travel through every node, the way older nodes pass them on
    network->register_custom_app(std::string(CustomAppSecretFlood), true);

    if (!node_->is_client_application()) {
        RouterConfig config;
        config.keys     = RouteKeys::generate();
        config.send     = [this](const std::string &connection, const Bytes &data) {
            if (connection != LocalConnection) {
                send_route(connection, data);
            }
        };
        config.on_abuse = [this](const std::string &connection, std::string_view what) { log_abuse(connection, what); };
        router_         = std::make_unique<Router>(std::move(config));
    }

    // The network calls these on its own threads; the router and the device live on this one
    connect(network, &NetworkManager::customMessageReceived, this,
            [this](const NetworkPackageStorage package, const CustomMessage custom) {
                if (custom.app != CustomAppSecretChat && custom.app != CustomAppSecretFlood) {
                    return;
                }
                QMetaObject::invokeMethod(this, [this, connection = package.prev_identifier, app = custom.app,
                                                 data = custom.data] { on_custom(connection, app, data); },
                                          Qt::QueuedConnection);
            }, Qt::DirectConnection);
    connect(network, &NetworkManager::newSocketActivatedWithParams, this,
            [this](const std::string ip, const std::string identifier) {
                QMetaObject::invokeMethod(this, [this, ip, identifier] { on_socket(ip, identifier); },
                                          Qt::QueuedConnection);
            }, Qt::DirectConnection);
    connect(&timer_, &QTimer::timeout, this, &SecretChatService::on_timer);
    timer_.start(1000);
}

SecretChatService::~SecretChatService() = default;

bool SecretChatService::start_client(std::optional<Key32> storage_key) {
    if (client_) {
        return true;
    }
    auto *account = node_->account_controller();
    if (account == nullptr || account->empty() || account->profile_type() == ProfileType::Old) {
        eWarning("[SecretChat] No profile with a seed, the device is not started");
        return false;
    }
    const auto                   seed = account->profile_seed.seed();
    std::array<std::uint8_t, 32> secret {};
    crypto_generichash(secret.data(), secret.size(), reinterpret_cast<const unsigned char *>(IdentityLabel.data()),
                       IdentityLabel.size(), seed.data(), seed.size());
    auto identity = IdentityKeys::from_seed(secret);
    sodium_memzero(secret.data(), secret.size());
    if (!identity.has_value()) {
        return false;
    }
    identity_ = identity.value();

    // No published prekey: a chat starts only on the prekey of an invitation
    FloodClientConfig config;
    config.identity  = identity_;
    config.broadcast = [this](const Bytes &data) { broadcast(data); };
    config.on_event  = [this](const Event &event) { on_event(event); };
    config.on_invite = [this](std::span<const std::uint8_t> sealed) { on_invite(sealed); };
    if (storage_key.has_value()) {
        store_ = std::make_unique<SecretStore>(store_dir(), storage_key.value());
        // A state that is sent from must be on disk first (see EngineConfig::save_chat)
        config.engine.save_chat = [this](const ChatId &chat, const Bytes &blob) {
            return store_ && store_->put("chat-" + to_hex(chat), blob);
        };
        config.engine.save_state = [this](const Bytes &blob) { return store_ && store_->put("state", blob); };
    }
    client_ = std::make_unique<FloodClient>(std::move(config));

    if (store_) {
        if (const auto state = store_->get("state")) {
            (void)client_->engine().restore_state(state.value());
        }
        std::size_t restored = 0;
        for (const auto &name : store_->names()) {
            if (name.starts_with("chat-")) {
                const auto blob = store_->get(name);
                if (blob.has_value() && client_->engine().restore_chat(blob.value()).has_value()) {
                    ++restored;
                }
            }
        }
        if (const auto peers = store_->get("peers")) {
            // chat hex, space, chat_main id, one per line
            const std::string text(peers->begin(), peers->end());
            std::size_t       at = 0;
            while (at < text.size()) {
                const auto end  = text.find('\n', at);
                const auto line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
                const auto gap  = line.find(' ');
                if (gap != std::string::npos) {
                    peers_[line.substr(0, gap)] = line.substr(gap + 1);
                }
                at = end == std::string::npos ? text.size() : end + 1;
            }
        }
        eLog("[SecretChat] {} chats restored", restored);
    }

    if (!node_->network()->active_connection_identifiers().empty()) {
        client_->on_connected(now_ms());
    }
    eLog("[SecretChat] Device started");
    return true;
}

void SecretChatService::stop_client() {
    if (!client_) {
        return;
    }
    client_.reset();
    store_.reset();
    outgoing_.clear();
    incoming_.clear();
    seen_invites_.clear();
    peers_.clear();
    sodium_memzero(identity_.secret_key.data(), identity_.secret_key.size());
    eLog("[SecretChat] Device stopped");
}

bool SecretChatService::client_running() const {
    return client_ != nullptr;
}

void SecretChatService::set_notice_handler(std::function<void(const SecretChatNotice &)> handler) {
    notice_handler_ = std::move(handler);
}

std::expected<std::string, Error> SecretChatService::invite(const std::string &peer_chat_main) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    const auto peer = actor_id(peer_chat_main);
    if (!peer.has_value() || peer_chat_main == node_->chat_manager()->my_chat_main_id().to_string()) {
        return std::unexpected(Error::InvalidArgument);
    }
    for (const auto &[id, pending] : outgoing_) {
        if (pending.peer == peer_chat_main) {
            return id;
        }
    }
    std::uint32_t prekey_id = 0;
    randombytes_buf(&prekey_id, sizeof(prekey_id));
    auto prekey = SignedPreKey::generate(identity_, prekey_id);
    if (!prekey.has_value()) {
        return std::unexpected(prekey.error());
    }
    const auto     now = now_ms();
    OutgoingInvite pending { .peer = peer_chat_main, .prekey = prekey.value(), .created = now, .next_send = now };
    if (!send_invite(pending, now)) {
        return std::unexpected(Error::NotReady);
    }
    client_->engine().add_prekey(pending.prekey);
    const auto id = to_hex(pending.prekey.public_key);
    outgoing_.emplace(id, std::move(pending));
    eLog("[SecretChat] Invitation {} sent", id.substr(0, 8));
    return id;
}

void SecretChatService::cancel_invite(const std::string &invite) {
    const auto it = outgoing_.find(invite);
    if (it == outgoing_.end()) {
        return;
    }
    if (client_) {
        client_->engine().remove_prekey(it->second.prekey.public_key);
    }
    outgoing_.erase(it);
}

std::expected<std::string, Error> SecretChatService::accept_invite(const std::string &invite) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    const auto it = incoming_.find(invite);
    if (it == incoming_.end()) {
        return std::unexpected(Error::UnknownChat);
    }
    const Invite taken = it->second;
    // Our own invitation to this person went out after theirs had arrived: the same rule as for
    // crossed invitations, or both sides would take one and drop the other's prekey
    const bool crossed = std::any_of(outgoing_.begin(), outgoing_.end(),
                                     [&](const auto &entry) { return entry.second.peer == taken.from; });
    const auto chat_main = node_->account_controller()->chat_actor();
    if (crossed && chat_main.has_value() && !(chat_main->get().id().to_string() < taken.from)) {
        return std::unexpected(Error::NotReady);
    }
    incoming_.erase(it);
    // An empty first text only opens the chat on the other side
    const auto chat = client_->engine().start_chat(taken.bundle, std::string(), now_ms());
    if (!chat.has_value()) {
        return std::unexpected(chat.error());
    }
    const auto hex = to_hex(chat.value());
    peers_[hex]    = taken.from;
    save_peers();
    drop_invites_with(taken.from);
    notify({ .kind = SecretChatNotice::Kind::ChatStarted, .invite = invite, .peer = taken.from, .chat = hex });
    return hex;
}

void SecretChatService::drop_invites_with(const std::string &peer) {
    // A chat with this person is open: other invitations between us are void
    for (auto it = outgoing_.begin(); it != outgoing_.end();) {
        if (it->second.peer == peer) {
            if (client_) {
                client_->engine().remove_prekey(it->second.prekey.public_key);
            }
            notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = it->first, .peer = peer });
            it = outgoing_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = incoming_.begin(); it != incoming_.end();) {
        if (it->second.from == peer) {
            notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = it->first, .peer = peer });
            it = incoming_.erase(it);
        } else {
            ++it;
        }
    }
}

void SecretChatService::decline_invite(const std::string &invite) {
    incoming_.erase(invite);
}

std::expected<std::string, Error> SecretChatService::send_text(const std::string &chat, const std::string &text,
                                                               std::uint32_t ttl_s, const std::string &topic) {
    const auto cid = chat_id(chat);
    if (!client_ || !cid.has_value()) {
        return std::unexpected(client_ ? Error::UnknownChat : Error::NotReady);
    }
    const auto mid = client_->engine().send_text(cid.value(), text, now_ms(), {}, ttl_s, topic);
    if (!mid.has_value()) {
        return std::unexpected(mid.error());
    }
    return to_hex(mid.value());
}

std::expected<void, Error> SecretChatService::retry(const std::string &chat) {
    const auto cid = chat_id(chat);
    if (!client_ || !cid.has_value()) {
        return std::unexpected(client_ ? Error::UnknownChat : Error::NotReady);
    }
    return client_->engine().retry(cid.value(), now_ms());
}

bool SecretChatService::cancel(const std::string &chat, const std::string &mid) {
    const auto cid = chat_id(chat);
    const auto raw = from_hex(mid);
    MessageId  id {};
    if (!client_ || !cid.has_value() || !raw.has_value() || raw->size() != id.size()) {
        return false;
    }
    std::copy(raw->begin(), raw->end(), id.begin());
    return client_->engine().cancel(cid.value(), id);
}

std::vector<std::string> SecretChatService::waiting(const std::string &chat) const {
    std::vector<std::string> out;
    const auto               cid = chat_id(chat);
    if (!client_ || !cid.has_value()) {
        return out;
    }
    for (const auto &pending : client_->engine().pending(cid.value())) {
        out.push_back(to_hex(pending.mid));
    }
    return out;
}

void SecretChatService::end_chat(const std::string &chat) {
    const auto cid = chat_id(chat);
    if (client_ && cid.has_value()) {
        client_->engine().remove_chat(cid.value());
    }
    peers_.erase(chat);
    if (store_ && cid.has_value()) {
        store_->remove("chat-" + chat);
        store_->remove("hist-" + chat);
        save_peers();
    }
}

bool SecretChatService::put_history(const std::string &chat, const Bytes &data) {
    return store_ && chat_id(chat).has_value() && store_->put("hist-" + chat, data);
}

std::optional<Bytes> SecretChatService::history(const std::string &chat) const {
    if (!store_ || !chat_id(chat).has_value()) {
        return std::nullopt;
    }
    return store_->get("hist-" + chat);
}

void SecretChatService::wipe_storage() {
    if (store_) {
        store_->wipe();
    } else {
        std::error_code ec;
        std::filesystem::remove_all(store_dir(), ec);
    }
}

void SecretChatService::save_peers() const {
    if (!store_) {
        return;
    }
    std::string text;
    for (const auto &[chat, peer] : peers_) {
        text += chat + ' ' + peer + '\n';
    }
    (void)store_->put("peers", as_bytes(text));
}

std::filesystem::path SecretChatService::store_dir() const {
    // In the node's data directory, one folder per profile
    auto *account = node_->account_controller();
    const std::string profile =
        account != nullptr && !account->empty() ? account->system_actor().id().to_string() : std::string("none");
    return std::filesystem::current_path() / "secret-chats" / profile;
}

std::vector<std::string> SecretChatService::chats() const {
    std::vector<std::string> out;
    if (client_) {
        for (const auto &chat : client_->engine().chats()) {
            out.push_back(to_hex(chat));
        }
    }
    return out;
}

std::string SecretChatService::peer_of(const std::string &chat) const {
    const auto it = peers_.find(chat);
    return it == peers_.end() ? std::string() : it->second;
}

bool SecretChatService::is_away(const std::string &chat) const {
    const auto cid = chat_id(chat);
    return client_ && cid.has_value() && client_->engine().is_away(cid.value());
}

std::optional<std::string> SecretChatService::safety_number(const std::string &chat) const {
    const auto cid = chat_id(chat);
    if (!client_ || !cid.has_value()) {
        return std::nullopt;
    }
    return client_->engine().safety_number(cid.value());
}

bool SecretChatService::router_running() const {
    return router_ != nullptr;
}

RouterStats SecretChatService::router_stats() const {
    return router_ ? router_->stats() : RouterStats {};
}

std::string SecretChatService::to_hex(std::span<const std::uint8_t> bytes) {
    std::string out(bytes.size() * 2 + 1, '\0');
    sodium_bin2hex(out.data(), out.size(), bytes.data(), bytes.size());
    out.pop_back();
    return out;
}

std::optional<Bytes> SecretChatService::from_hex(const std::string &hex) {
    Bytes       out(hex.size() / 2);
    std::size_t length = 0;
    if (hex.size() % 2 != 0
        || sodium_hex2bin(out.data(), out.size(), hex.data(), hex.size(), nullptr, &length, nullptr) != 0
        || length != out.size()) {
        return std::nullopt;
    }
    return out;
}

std::optional<ChatId> SecretChatService::chat_id(const std::string &chat) const {
    const auto raw = from_hex(chat);
    ChatId     cid {};
    if (!raw.has_value() || raw->size() != cid.size()) {
        return std::nullopt;
    }
    std::copy(raw->begin(), raw->end(), cid.begin());
    return cid;
}

void SecretChatService::on_custom(const std::string &connection, const std::string &app, const std::string &data) {
    const auto now = now_ms();
    if (app == CustomAppSecretFlood) {
        if (client_) {
            client_->on_message(as_bytes(data), now);
        }
    } else if (router_) {
        router_->on_message(connection, as_bytes(data), now);
    }
}

void SecretChatService::on_socket(const std::string &, const std::string &connection) {
    if (client_ && !connection.empty()) {
        client_->on_connected(now_ms());
    }
}

void SecretChatService::on_timer() {
    const auto now         = now_ms();
    const auto identifiers = node_->network()->active_connection_identifiers();
    if (router_) {
        const std::set<std::string> alive(identifiers.begin(), identifiers.end());
        router_->prune([&alive](const std::string &c) { return alive.contains(c); });
    }
    if (!client_) {
        return;
    }
    if (identifiers.empty()) {
        client_->on_disconnected();
        return;
    }
    client_->on_connected(now);
    client_->tick(now);

    for (auto it = outgoing_.begin(); it != outgoing_.end();) {
        auto &pending = it->second;
        if (now >= pending.created + InviteLifetimeMs) {
            client_->engine().remove_prekey(pending.prekey.public_key);
            notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = it->first, .peer = pending.peer });
            it = outgoing_.erase(it);
            continue;
        }
        if (now >= pending.next_send) {
            send_invite(pending, now);
        }
        ++it;
    }
}

bool SecretChatService::send_invite(OutgoingInvite &pending, std::uint64_t now) {
    auto chat_main = node_->account_controller()->chat_actor();
    if (!chat_main.has_value()) {
        return false;
    }
    const auto peer = actor_id(pending.peer);
    if (!peer.has_value()) {
        return false;
    }
    auto peer_actor = node_->actor_index()->read_actor(peer.value(), ActorGetType::Request);
    if (!peer_actor.has_value()) {
        eWarning("[SecretChat] Invitation: no key for {}", pending.peer);
        pending.next_send = now + InviteResendMs.front();
        return false;
    }
    const auto &mine = chat_main->get();
    // Sealed again every time with the current time, so the other side never sees a stale one
    Invite invite { .from    = mine.id().to_string(),
                    .to      = pending.peer,
                    .time_ms = now,
                    .bundle  = pending.prekey.bundle };
    auto sealed = seal_invite(invite, mine.key().secret_key(), peer_actor->key().public_key());
    if (!sealed.has_value() || !client_->send_invite(sealed.value())) {
        return false;
    }
    pending.next_send = now + InviteResendMs[std::min<std::size_t>(pending.sends, InviteResendMs.size() - 1)];
    ++pending.sends;
    return true;
}

void SecretChatService::on_invite(std::span<const std::uint8_t> sealed) {
    auto chat_main = node_->account_controller()->chat_actor();
    if (!chat_main.has_value()) {
        return;
    }
    const auto &mine   = chat_main->get();
    auto        opened = open_invite(
        sealed, mine.id().to_string(), mine.key().secret_key(), mine.key().public_key(),
        [this](const std::string &id) -> std::optional<ActorPublicKey> {
            const auto actor = actor_id(id);
            if (!actor.has_value()) {
                return std::nullopt;
            }
            auto found = node_->actor_index()->read_actor(actor.value(), ActorGetType::NoRequest);
            if (found.has_value()) {
                return found->key().public_key();
            }
            // Not known here yet: asked for once a minute per inviter, and the invitation, sent
            // again in a few seconds, opens once the key is here
            const auto now = now_ms();
            auto      &asked = key_requests_[id];
            if (asked == 0 || now >= asked + KeyRequestEveryMs) {
                asked = now;
                if (key_requests_.size() > MaxKeyRequests) {
                    key_requests_.clear();
                }
                (void)node_->actor_index()->read_actor(actor.value(), ActorGetType::Request);
            }
            return std::nullopt;
        },
        now_ms());
    if (!opened.has_value()) {
        return;
    }
    const auto id = to_hex(opened->bundle.signed_prekey);
    // Both invited each other: only the side with the smaller chat_main id takes the other's
    // invitation. The larger side neither takes nor reports it, as the person would accept it and
    // both sides would then drop the prekey the other one's first message is aimed at. It is not
    // marked seen either, so a resend is looked at again once our own invitation is gone.
    const bool crossed = std::any_of(outgoing_.begin(), outgoing_.end(),
                                     [&](const auto &entry) { return entry.second.peer == opened->from; });
    if (crossed && !(mine.id().to_string() < opened->from)) {
        return;
    }
    if (!seen_invites_.insert(id).second) {
        return;
    }
    if (seen_invites_.size() > MaxSeenInvites) {
        seen_invites_.clear();
        seen_invites_.insert(id);
    }
    if (incoming_.size() >= MaxIncomingInvites) {
        return;
    }
    if (crossed) {
        incoming_.emplace(id, opened.value());
        (void)accept_invite(id);
        return;
    }
    incoming_.emplace(id, opened.value());
    eLog("[SecretChat] Invitation {} received from {}", id.substr(0, 8), opened->from);
    notify({ .kind = SecretChatNotice::Kind::InviteReceived, .invite = id, .peer = opened->from });
}

void SecretChatService::on_event(const Event &event) {
    const auto chat = to_hex(event.chat);
    const auto mid  = to_hex(event.mid);
    SecretChatNotice notice { .peer = peer_of(chat), .chat = chat, .mid = mid };
    switch (event.kind) {
    case Event::Kind::NewChat: {
        const auto invite = to_hex(event.prekey);
        const auto it     = outgoing_.find(invite);
        if (it == outgoing_.end()) {
            // Nothing else reaches the engine: it has no prekey but those of our invitations
            client_->engine().remove_chat(event.chat);
            if (store_) {
                store_->remove("chat-" + chat);
            }
            return;
        }
        client_->engine().accept_chat(event.chat);
        client_->engine().remove_prekey(it->second.prekey.public_key);
        const std::string peer = it->second.peer;
        outgoing_.erase(it);
        peers_[chat]  = peer;
        save_peers();
        notice.kind   = SecretChatNotice::Kind::ChatStarted;
        notice.invite = invite;
        notice.peer   = peer;
        drop_invites_with(peer);
        eLog("[SecretChat] Invitation {} taken", invite.substr(0, 8));
        break;
    }
    case Event::Kind::Message:
        notice.kind    = SecretChatNotice::Kind::Message;
        notice.text    = event.text;
        notice.topic   = event.topic;
        notice.ttl_s   = event.ttl_s;
        notice.sent_at = event.sent_at;
        break;
    case Event::Kind::Delivered:
        notice.kind = SecretChatNotice::Kind::Delivered;
        break;
    case Event::Kind::Read:
        notice.kind = SecretChatNotice::Kind::Read;
        break;
    case Event::Kind::Failed:
        notice.kind = SecretChatNotice::Kind::Failed;
        break;
    case Event::Kind::GaveUp:
        notice.kind = SecretChatNotice::Kind::GaveUp;
        break;
    case Event::Kind::PeerOnline:
        notice.kind = SecretChatNotice::Kind::PeerOnline;
        break;
    case Event::Kind::PeerAway:
        notice.kind = SecretChatNotice::Kind::PeerAway;
        break;
    case Event::Kind::Reaction:
        return;
    }
    notify(std::move(notice));
}

void SecretChatService::notify(SecretChatNotice notice) const {
    if (notice_handler_) {
        notice_handler_(notice);
    }
}

void SecretChatService::send_route(const std::string &connection, const Bytes &data) {
    auto *account = node_->account_controller();
    if (account == nullptr || account->empty()) {
        return;
    }
    CustomMessage message;
    message.owner = account->system_actor().id();
    message.data.assign(data.begin(), data.end());
    message.app = std::string(CustomAppSecretChat);
    Responder responder;
    responder.add_identifier(connection);
    node_->network()->send_message(message, MessageType::Custom, SendMode::Focused, MessageStatus::NoStatus, responder);
}

void SecretChatService::broadcast(const Bytes &data) {
    auto *account = node_->account_controller();
    if (account == nullptr || account->empty()) {
        return;
    }
    CustomMessage message;
    message.owner = account->system_actor().id();
    message.data.assign(data.begin(), data.end());
    message.app = std::string(CustomAppSecretFlood);
    node_->network()->send_message(message, MessageType::Custom, SendMode::Broadcast);
}

void SecretChatService::log_abuse(const std::string &connection, std::string_view what) {
    const auto now = now_ms();
    auto      &last = abuse_logged_[connection];
    if (last != 0 && now < last + AbuseLogEveryMs) {
        return;
    }
    last = now;
    if (abuse_logged_.size() > 4096) {
        abuse_logged_.clear();
    }
    eWarning("[SecretChat] Connection {} refused: {}", connection, what);
}

std::uint64_t SecretChatService::now_ms() {
    return static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
}
