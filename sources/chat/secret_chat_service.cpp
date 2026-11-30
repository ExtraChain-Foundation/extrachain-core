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
#include "secret_util.h"

#include <sodium.h>

#include <algorithm>
#include <chrono>

#include <boost/asio/post.hpp>

#include "chain/actor_index.h"
#include "chat/chat_manager.h"
#include "managers/account_controller.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "runtime/periodic_task.h"
#include "utils/exc_logs.h"

namespace {

using namespace SecretChat;
using namespace SecretChat::detail;

// The secret chat identity is its own key, derived from the seed apart from every actor
constexpr std::string_view IdentityContext = "RaccoonLine 2026-11-28 secret-chat identity";
// An invitation is sent again at these pauses (the last one repeats) and expires after a while
constexpr std::array<std::uint64_t, 6> InviteResendMs { 5'000, 15'000, 30'000, 60'000, 120'000, 300'000 };
constexpr std::uint64_t                InviteLifetimeMs = 15 * 60'000;
// Keys of unknown inviters are asked for from the network at most this often, for this many
constexpr std::uint64_t KeyRequestEveryMs = 60'000;
constexpr std::size_t   MaxKeyRequests    = 256;
// Messages waiting for a person with no chat open, and how long they wait
constexpr std::size_t   MaxQueued    = 100;
constexpr std::uint64_t QueueGiveUpMs = 24ull * 3600 * 1000;
// Messages received and not taken by the application yet; beyond this the oldest go
constexpr std::size_t MaxInbox = 1000;
// People with messages waiting, no chat and no invitation (it could not be made) are looked for
// again this often
constexpr std::uint64_t ReachEveryMs = 5'000;
// What goes out the moment the device connects is often lost while the connection is still being
// set up (seen on the live network: hellos sent then never arrived). It goes again this long after.
constexpr std::array<std::uint64_t, 2> SettleMs { 4'000, 15'000 };
// A person seen online by another way (peer_active) is looked for at most this often
constexpr std::uint64_t PeerActiveEveryMs = 10'000;
// A message of the other side in an ordinary chat this fresh (by its own clock, either way) means
// that they are online now; one caught up after a while offline tells nothing
constexpr std::uint64_t FreshChatMessageMs = 2 * 60'000;

// Record names in the store; on disk every file is named by a keyed hash of its name
constexpr std::string_view StateRecord   = "state";
constexpr std::string_view PeersRecord   = "peers";
constexpr std::string_view InvitesRecord = "invites";
constexpr std::string_view SeenRecord    = "seen";
constexpr std::string_view InboxRecord   = "inbox";
constexpr std::string_view ChatPrefix    = "chat:";
constexpr std::string_view QueuePrefix   = "queue:";
constexpr std::string_view HistoryPrefix = "hist:";

std::string record(std::string_view prefix, const std::string &key) {
    return std::string(prefix) + key;
}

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

void put_string(Bytes &out, const std::string &s) {
    put_u32(out, static_cast<std::uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

bool take_string(Reader &r, std::string &s) {
    std::uint32_t len = 0;
    if (!r.u32(len) || len > r.remaining()) {
        return false;
    }
    s.resize(len);
    return len == 0 || r.take(reinterpret_cast<std::uint8_t *>(s.data()), len);
}

void wipe_prekey(SignedPreKey &prekey) {
    sodium_memzero(prekey.secret_key.data(), prekey.secret_key.size());
    sodium_memzero(prekey.pq_secret_key.data(), prekey.pq_secret_key.size());
}

} // namespace

SecretChatService::SecretChatService(ExtraChain::Core::ExtraChainNode *node)
    : node_(node)
    , strand_(boost::asio::make_strand(node->runtime_executor()))
    , life_(std::make_shared<Life>()) {
    auto *network = node_->network();
    // Reserved for delivery through the node (docs/SECRET_CHATS.md); nothing uses it yet, and it
    // stays registered so that nodes do not pass such messages on
    network->register_custom_app(std::string(CustomAppSecretChat), false);
    // Broadcast secret chat messages travel through every node, the way older nodes pass them on
    network->register_custom_app(std::string(CustomAppSecretFlood), true);

    // The network and the chats publish on their own threads; the device lives on its strand
    connections_.emplace_back(
        network->custom_message_event().subscribe([this](const NetworkPackageStorage &, const CustomMessage &custom) {
            if (custom.app != CustomAppSecretFlood) {
                return;
            }
            post([this, app = custom.app, data = custom.data, owner = custom.owner.to_string()] {
                on_custom(app, data, owner);
            });
        }));
    connections_.emplace_back(
        network->socket_activated_event().subscribe([this](const std::string &ip, const std::string &identifier) {
            post([this, ip, identifier] { on_socket(ip, identifier); });
        }));
    // A fresh message of the other side in a dialogue: they are online now (see peer_active)
    connections_.emplace_back(node_->chat_manager()->message_added_event().subscribe(
        [this](const ActorId &owner_id, const std::string &file_id, const Chat::Message &message) {
            post([this, owner_id, file_id, author = message.actor, time = message.timestamp] {
                const auto now = now_ms();
                if (!client_ || time + FreshChatMessageMs < now || time > now + FreshChatMessageMs) {
                    return;
                }
                const auto chat = node_->chat_manager()->get_chat(owner_id, file_id);
                if (!chat.has_value() || !chat->peer_chat_main_id.has_value()
                    || (chat->chat.chat_type.has_value() && chat->chat.chat_type.value() != Chat::Dialogue)
                    || (chat->my_per_chat_id.has_value() && chat->my_per_chat_id.value() == author)
                    || node_->chat_manager()->my_chat_main_id() == author) {
                    return;
                }
                peer_active(chat->peer_chat_main_id->to_string());
            });
        }));
    timer_ = ExtraChain::Core::PeriodicTask::create(strand_, std::chrono::seconds(1), [this, life = life_] {
        std::lock_guard lock(life->mutex);
        if (life->alive) {
            on_timer();
        }
    });
    timer_->start();
}

SecretChatService::~SecretChatService() {
    // No new work from the network or the chats, no more ticks
    connections_.clear();
    if (timer_) {
        timer_->stop();
    }
    // Work running on the strand finishes first; what is still queued is dropped
    if (strand_.running_in_this_thread()) {
        life_->alive = false;
    } else {
        std::lock_guard lock(life_->mutex);
        life_->alive = false;
    }
}

void SecretChatService::post(std::function<void()> work) {
    boost::asio::post(strand_, [life = life_, work = std::move(work)] {
        std::lock_guard lock(life->mutex);
        if (life->alive) {
            work();
        }
    });
}

bool SecretChatService::on_strand() const {
    return strand_.running_in_this_thread();
}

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
    blake3_derive(IdentityContext, { reinterpret_cast<const std::uint8_t *>(seed.data()), seed.size() }, secret);
    auto identity = IdentityKeys::from_seed(secret);
    sodium_memzero(secret.data(), secret.size());
    if (!identity.has_value()) {
        return false;
    }
    identity_ = identity.value();

    // No published prekey: a chat starts only on the prekey of an invitation
    FloodClientConfig config;
    config.identity         = identity_;
    config.broadcast        = [this](const Bytes &data) { broadcast(data); };
    config.on_event         = [this](const Event &event) { on_event(event); };
    config.on_invite        = [this](std::span<const std::uint8_t> sealed) { return on_invite(sealed); };
    config.engine.admit_chat = [this](const Event &event) { return admit_chat(event); };
    if (storage_key.has_value()) {
        store_ = std::make_unique<SecretStore>(store_dir(), storage_key.value());
        // A state that is sent from must be on disk first (see EngineConfig::save_chat)
        config.engine.save_chat = [this](const ChatId &chat, const Bytes &blob) {
            return store_ && store_->put(record(ChatPrefix, to_hex(chat)), blob);
        };
        config.engine.save_state = [this](const Bytes &blob) {
            return store_ && store_->put(std::string(StateRecord), blob);
        };
    }
    client_ = std::make_unique<FloodClient>(std::move(config));

    if (store_) {
        if (const auto state = store_->get(std::string(StateRecord))) {
            (void)client_->engine().restore_state(state.value());
        }
        std::size_t restored = 0;
        for (const auto &name : store_->names(ChatPrefix)) {
            auto blob = store_->get(name);
            if (blob.has_value() && client_->engine().restore_chat(blob.value()).has_value()) {
                ++restored;
            }
            if (blob.has_value()) {
                sodium_memzero(blob->data(), blob->size());
            }
        }
        // Our invitations come back with their prekeys, so an answer that arrives now still opens
        if (auto invites = store_->get(std::string(InvitesRecord))) {
            if (!invites_.restore_outgoing(invites.value(), identity_.public_key)) {
                eWarning("[SecretChat] Saved invitations could not be read");
            }
            sodium_memzero(invites->data(), invites->size());
            for (const auto &[id, pending] : invites_.outgoing) {
                client_->engine().add_prekey(pending.prekey);
            }
        }
        // Invitations looked at: one taken before must not be taken again after a restart
        if (const auto seen = store_->get(std::string(SeenRecord))) {
            if (!invites_.restore_seen(seen.value(), now_ms())) {
                eWarning("[SecretChat] Saved invitations looked at could not be read");
            }
        }
        if (const auto peers = store_->get(std::string(PeersRecord))) {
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
        for (const auto &name : store_->names(QueuePrefix)) {
            const auto blob = store_->get(name);
            if (!blob.has_value()) {
                continue;
            }
            Reader             r(blob.value());
            std::uint32_t      count = 0;
            std::vector<Queued> queue;
            bool               ok = r.u32(count) && count <= MaxQueued;
            for (std::uint32_t i = 0; ok && i < count; ++i) {
                Queued       q;
                std::uint8_t failed = 0;
                ok = r.take(q.mid) && r.u64(q.created) && r.u32(q.ttl_s) && r.u8(failed) && take_string(r, q.topic)
                  && take_string(r, q.text);
                q.failed = failed != 0;
                if (ok) {
                    queue.push_back(std::move(q));
                }
            }
            if (ok && r.remaining() == 0 && !queue.empty()) {
                queues_[name.substr(QueuePrefix.size())] = std::move(queue);
            }
        }
        if (const auto inbox = store_->get(std::string(InboxRecord))) {
            Reader        r(inbox.value());
            std::uint32_t count = 0;
            bool          ok    = r.u32(count) && count <= MaxInbox;
            for (std::uint32_t i = 0; ok && i < count; ++i) {
                SecretChatNotice n;
                n.kind = SecretChatNotice::Kind::Message;
                ok = take_string(r, n.chat) && take_string(r, n.peer) && take_string(r, n.mid) && take_string(r, n.text)
                  && take_string(r, n.topic) && r.u32(n.ttl_s) && r.u64(n.sent_at);
                if (ok) {
                    inbox_.push_back(std::move(n));
                }
            }
        }
        eLog("[SecretChat] {} chats restored, {} invitations, {} people with waiting messages, {} messages in the inbox",
             restored, invites_.outgoing.size(), queues_.size(), inbox_.size());
    }

    if (!offline()) {
        connect_client(now_ms());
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
    invites_.clear();
    next_reach_ = 0;
    settle_at_.clear();
    active_at_.clear();
    peers_.clear();
    queues_.clear();
    inbox_.clear();
    histories_.clear();
    deferred_.clear();
    sodium_memzero(identity_.secret_key.data(), identity_.secret_key.size());
    eLog("[SecretChat] Device stopped");
}

bool SecretChatService::client_running() const {
    return client_ != nullptr;
}

void SecretChatService::set_notice_handler(std::function<void(const SecretChatNotice &)> handler) {
    notice_handler_ = std::move(handler);
}

bool SecretChatService::valid_peer(const std::string &peer) const {
    return actor_id(peer).has_value() && peer.size() <= MaxInviteActorId
        && peer != node_->chat_manager()->my_chat_main_id().to_string();
}

std::expected<std::string, Error> SecretChatService::invite(const std::string &peer_chat_main) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    if (!valid_peer(peer_chat_main)) {
        return std::unexpected(Error::InvalidArgument);
    }
    if (!node_->account_controller()->chat_actor().has_value()) {
        return std::unexpected(Error::NotReady);
    }
    if (const auto pending = invites_.outgoing_to(peer_chat_main); !pending.empty()) {
        return pending;
    }
    std::uint32_t prekey_id = 0;
    randombytes_buf(&prekey_id, sizeof(prekey_id));
    auto prekey = SignedPreKey::generate(identity_, prekey_id);
    if (!prekey.has_value()) {
        return std::unexpected(prekey.error());
    }
    const auto     now = now_ms();
    OutgoingInvite pending { .peer = peer_chat_main, .prekey = prekey.value(), .created = now, .next_send = now };
    wipe_prekey(prekey.value());
    client_->engine().add_prekey(pending.prekey);
    const auto id     = invite_id(pending.prekey.public_key);
    auto      &placed = invites_.outgoing.emplace(id, pending).first->second;
    wipe_prekey(pending.prekey);
    // Kept before it goes out: an answer that comes after a restart must still open
    save_outgoing();
    // Sent at once when it can be; otherwise the timer sends it once the other side's key is here
    // and the device is connected
    if (!send_invite(placed, now)) {
        eLog("[SecretChat] Invitation {} waits to be sent", id.substr(0, 8));
    } else {
        eLog("[SecretChat] Invitation {} sent", id.substr(0, 8));
    }
    return id;
}

void SecretChatService::forget_invite(const std::string &invite) {
    const auto it = invites_.outgoing.find(invite);
    if (it == invites_.outgoing.end()) {
        return;
    }
    if (client_) {
        client_->engine().remove_prekey(it->second.prekey.public_key);
    }
    invites_.forget_outgoing(invite);
    save_outgoing();
}

void SecretChatService::cancel_invite(const std::string &invite) {
    forget_invite(invite);
}

std::expected<std::string, Error> SecretChatService::accept_invite(const std::string &invite) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    const auto it = invites_.incoming.find(invite);
    if (it == invites_.incoming.end()) {
        return std::unexpected(Error::UnknownChat);
    }
    const Invite taken = it->second.invite;
    auto         chat_main = node_->account_controller()->chat_actor();
    if (!chat_main.has_value()) {
        return std::unexpected(Error::NotReady);
    }
    const auto       &mine    = chat_main->get();
    const std::string mine_id = mine.id().to_string();
    // Our own invitation to this person went out after theirs had arrived: the same rule as for
    // crossed invitations, or both sides would take one and drop the other's prekey
    const bool crossed = !invites_.outgoing_to(taken.from).empty();
    if (crossed && !(mine_id < taken.from)) {
        return std::unexpected(Error::NotReady);
    }
    // The answer proves that it comes from the invited chat_main (see sign_invite_answer)
    const auto proof = sign_invite_answer(identity_.public_key, taken.bundle.signed_prekey, taken.from, mine_id,
                                          mine.key().secret_key());
    if (!proof.has_value()) {
        return std::unexpected(proof.error());
    }
    invites_.incoming.erase(it);
    save_seen();
    const auto chat = client_->engine().start_chat(taken.bundle, std::string(), now_ms(), nullptr, proof.value());
    if (!chat.has_value()) {
        return std::unexpected(chat.error());
    }
    const auto hex = to_hex(chat.value());
    chat_started(taken.from, hex, invite);
    return hex;
}

void SecretChatService::drop_invites_with(const std::string &peer) {
    // A chat with this person is open: other invitations between us are void
    for (auto id = invites_.outgoing_to(peer); !id.empty(); id = invites_.outgoing_to(peer)) {
        notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = id, .peer = peer });
        forget_invite(id);
    }
    bool dropped = false;
    for (auto id = invites_.incoming_from(peer); !id.empty(); id = invites_.incoming_from(peer)) {
        notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = id, .peer = peer });
        invites_.incoming.erase(id);
        dropped = true;
    }
    if (dropped) {
        save_seen();
    }
}

void SecretChatService::decline_invite(const std::string &invite) {
    if (invites_.incoming.erase(invite) > 0) {
        save_seen(); // not asked about again after a restart
    }
}

// A chat with a person is open (we took an invitation, or ours was taken). Older chats with the
// same person under another identity key end here: nothing of their sessions goes along, only
// what still waited in them, sealed again in the new one with the same ids.
void SecretChatService::chat_started(const std::string &peer, const std::string &chat, const std::string &invite) {
    const auto               now = now_ms();
    const auto               cid = chat_id(chat);
    std::vector<std::string> replaced;
    for (const auto &[other, who] : peers_) {
        if (who == peer && other != chat) {
            replaced.push_back(other);
        }
    }
    peers_[chat] = peer;
    for (const auto &old : replaced) {
        const auto old_id = chat_id(old);
        if (client_ && old_id.has_value() && cid.has_value()) {
            const auto moved = client_->engine().move_queue(old_id.value(), cid.value(), now);
            client_->engine().remove_chat(old_id.value());
            // Never a chat_main or a full key in the log: it would tell who talks to whom
            eLog("[SecretChat] Key changed, {} waiting messages moved to chat {}", moved, chat.substr(0, 8));
        }
        if (store_) {
            store_->remove(record(ChatPrefix, old));
        }
        peers_.erase(old);
    }
    save_peers();
    drop_invites_with(peer);
    notify({ .kind = SecretChatNotice::Kind::ChatStarted, .invite = invite, .peer = peer, .chat = chat });
    for (const auto &old : replaced) {
        notify({ .kind = SecretChatNotice::Kind::KeyChanged, .peer = peer, .chat = chat, .text = old });
    }
    drain_queue(peer);
}

// Called by the engine before it takes a chat someone else starts: only an answer to one of our
// invitations, proven to come from the chat_main it was sent to
bool SecretChatService::admit_chat(const Event &event) {
    const auto invite = to_hex(event.prekey);
    const auto it     = invites_.outgoing.find(invite);
    if (it == invites_.outgoing.end()) {
        return false;
    }
    auto       chat_main = node_->account_controller()->chat_actor();
    const auto peer      = actor_id(it->second.peer);
    if (!event.proof.has_value() || !chat_main.has_value() || !peer.has_value()) {
        eWarning("[SecretChat] Answer to invitation {} carries no proof, not taken", invite.substr(0, 8));
        return false;
    }
    // The invitation was sealed to this key, so it is here
    const auto key_of = [&](ActorGetType type) -> std::optional<ActorPublicKey> {
        auto found = node_->actor_index()->read_actor(peer.value(), type);
        if (!found.has_value()) {
            return std::nullopt;
        }
        return found->key().public_key();
    };
    auto key = key_of(ActorGetType::NoRequest);
    if (!key.has_value()) {
        key = key_of(ActorGetType::Request);
    }
    if (!key.has_value()
        || !verify_invite_answer(event.proof.value(), event.chat, event.prekey, chat_main->get().id().to_string(),
                                 it->second.peer, key.value())) {
        eWarning("[SecretChat] Answer to invitation {} is not from the person invited, not taken", invite.substr(0, 8));
        return false;
    }
    return true;
}

void SecretChatService::invitation_taken(const std::string &invite, const ChatId &chat) {
    const auto hex = to_hex(chat);
    const auto it  = invites_.outgoing.find(invite);
    if (it == invites_.outgoing.end()) {
        // Admitted only for an invitation of ours, so it was cancelled in between
        client_->engine().remove_chat(chat);
        if (store_) {
            store_->remove(record(ChatPrefix, hex));
        }
        return;
    }
    client_->engine().accept_chat(chat);
    const std::string peer = it->second.peer;
    forget_invite(invite);
    eLog("[SecretChat] Invitation {} taken", invite.substr(0, 8));
    chat_started(peer, hex, invite);
}

std::string SecretChatService::chat_of(const std::string &peer_chat_main) const {
    if (!client_) {
        return {};
    }
    const auto open = client_->engine().chats();
    for (const auto &[chat, peer] : peers_) {
        const auto cid = chat_id(chat);
        if (peer == peer_chat_main && cid.has_value() && std::find(open.begin(), open.end(), cid.value()) != open.end()) {
            return chat;
        }
    }
    return {};
}

std::expected<void, Error> SecretChatService::reach(const std::string &peer) {
    if (!invites_.outgoing_to(peer).empty()) {
        return {};
    }
    // They invited us and wait: writing to them takes their invitation
    if (const auto theirs = invites_.incoming_from(peer); !theirs.empty() && accept_invite(theirs).has_value()) {
        return {};
    }
    const auto sent = invite(peer);
    if (!sent.has_value()) {
        // Not ready (no chat_main key yet) is tried again by the timer, without filling the log
        if (sent.error() != Error::NotReady) {
            eWarning("[SecretChat] An invitation could not be made: error {}", static_cast<int>(sent.error()));
        }
        return std::unexpected(sent.error());
    }
    return {};
}

std::expected<std::string, Error> SecretChatService::send_to_peer(const std::string &peer_chat_main,
                                                                  const std::string &text, std::uint32_t ttl_s,
                                                                  const std::string &topic, const std::string &mid) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    if (!valid_peer(peer_chat_main)) {
        return std::unexpected(Error::InvalidArgument);
    }
    MessageId id {};
    if (mid.empty()) {
        id = new_message_id();
    } else {
        const auto given = message_id(mid);
        if (!given.has_value() || is_zero(given.value())) {
            return std::unexpected(Error::InvalidArgument);
        }
        id = given.value();
    }
    // The same checks the other side makes, before anything waits
    if (!Payload::make_text(id, text, 0, {}, ttl_s, topic).encode().has_value()) {
        return std::unexpected(Error::InvalidArgument);
    }
    // Handed over before (the application gives a message again after a restart): nothing is sent
    if (const auto queued = queues_.find(peer_chat_main);
        queued != queues_.end()
        && std::any_of(queued->second.begin(), queued->second.end(), [&](const Queued &q) { return q.mid == id; })) {
        return std::unexpected(Error::DuplicateId);
    }
    const auto now  = now_ms();
    const auto chat = chat_of(peer_chat_main);
    if (!chat.empty()) {
        // The chat refuses an id it sent or queued already (DuplicateId) before anything is sealed
        const auto sent = client_->engine().send_text(chat_id(chat).value(), text, now, {}, ttl_s, topic, id);
        if (!sent.has_value()) {
            return std::unexpected(sent.error());
        }
        return to_hex(id);
    }
    auto &queue = queues_[peer_chat_main];
    if (queue.size() >= MaxQueued) {
        return std::unexpected(Error::QueueFull);
    }
    // Written to again after our invitation went unanswered: it goes again at once, as if new
    const bool unanswered = std::any_of(queue.begin(), queue.end(), [](const Queued &q) { return q.failed; });
    queue.push_back({ .mid = id, .text = text, .topic = topic, .ttl_s = ttl_s, .created = now });
    save_queue(peer_chat_main);
    if (unanswered) {
        (void)retry_peer(peer_chat_main);
    } else {
        (void)reach(peer_chat_main);
    }
    return to_hex(id);
}

// The chat with a person is open: what waited for it goes in, in order, with its ids
void SecretChatService::drain_queue(const std::string &peer) {
    const auto it = queues_.find(peer);
    if (!client_ || it == queues_.end()) {
        return;
    }
    const auto chat = chat_id(chat_of(peer));
    if (!chat.has_value()) {
        return;
    }
    const auto  now   = now_ms();
    auto       &queue = it->second;
    std::size_t done  = 0;
    for (; done < queue.size(); ++done) {
        const auto &q    = queue[done];
        const auto  sent = client_->engine().send_text(chat.value(), q.text, now, {}, q.ttl_s, q.topic, q.mid);
        if (sent.has_value() || sent.error() == Error::DuplicateId) {
            continue; // in the chat now (or already, from a drain cut short)
        }
        if (sent.error() == Error::QueueFull || sent.error() == Error::NotReady) {
            break; // the rest goes on the next round of the timer
        }
        notify({ .kind = SecretChatNotice::Kind::GaveUp, .peer = peer, .mid = to_hex(q.mid) });
    }
    queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(done));
    if (queue.empty()) {
        queues_.erase(it);
    }
    save_queue(peer);
}

void SecretChatService::expire_queues(std::uint64_t now) {
    for (auto it = queues_.begin(); it != queues_.end();) {
        auto      &queue   = it->second;
        const auto peer    = it->first;
        const auto before  = queue.size();
        for (auto q = queue.begin(); q != queue.end();) {
            if (now >= q->created + QueueGiveUpMs) {
                notify({ .kind = SecretChatNotice::Kind::GaveUp, .peer = peer, .mid = to_hex(q->mid) });
                q = queue.erase(q);
            } else {
                ++q;
            }
        }
        const bool changed = queue.size() != before;
        it                 = queue.empty() ? queues_.erase(it) : std::next(it);
        if (changed) {
            save_queue(peer);
        }
    }
}

bool SecretChatService::cancel_message(const std::string &peer_chat_main, const std::string &mid) {
    const auto id = message_id(mid);
    if (!client_ || !id.has_value()) {
        return false;
    }
    if (const auto it = queues_.find(peer_chat_main); it != queues_.end()) {
        auto      &queue = it->second;
        const auto found = std::find_if(queue.begin(), queue.end(), [&](const Queued &q) { return q.mid == id.value(); });
        if (found != queue.end()) {
            queue.erase(found);
            if (queue.empty()) {
                queues_.erase(it);
            }
            save_queue(peer_chat_main);
            return true;
        }
    }
    const auto chat = chat_id(chat_of(peer_chat_main));
    return chat.has_value() && client_->engine().cancel(chat.value(), id.value());
}

std::vector<std::string> SecretChatService::waiting_for_peer(const std::string &peer_chat_main) const {
    std::vector<std::string> out;
    if (!client_) {
        return out;
    }
    if (const auto chat = chat_id(chat_of(peer_chat_main)); chat.has_value()) {
        for (const auto &pending : client_->engine().pending(chat.value())) {
            out.push_back(to_hex(pending.mid));
        }
    }
    if (const auto it = queues_.find(peer_chat_main); it != queues_.end()) {
        for (const auto &q : it->second) {
            out.push_back(to_hex(q.mid));
        }
    }
    return out;
}

std::expected<void, Error> SecretChatService::mark_read(const std::string &peer_chat_main, const std::vector<std::string> &mids) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    const auto chat = chat_id(chat_of(peer_chat_main));
    if (!chat.has_value()) {
        return std::unexpected(Error::UnknownChat);
    }
    std::vector<MessageId> ids;
    for (const auto &mid : mids) {
        const auto raw = from_hex(mid);
        MessageId  id {};
        if (!raw.has_value() || raw->size() != id.size()) {
            return std::unexpected(Error::InvalidArgument);
        }
        std::copy(raw->begin(), raw->end(), id.begin());
        ids.push_back(id);
    }
    if (ids.empty()) {
        return {};
    }
    return client_->engine().send_read(chat.value(), std::move(ids), now_ms());
}

std::expected<void, Error> SecretChatService::retry_peer(const std::string &peer_chat_main) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    if (const auto chat = chat_id(chat_of(peer_chat_main)); chat.has_value()) {
        return client_->engine().retry(chat.value(), now_ms());
    }
    if (!valid_peer(peer_chat_main)) {
        return std::unexpected(Error::InvalidArgument);
    }
    // Reported again if this invitation goes unanswered too
    if (const auto it = queues_.find(peer_chat_main); it != queues_.end()) {
        for (auto &q : it->second) {
            q.failed = false;
        }
        save_queue(peer_chat_main);
    }
    // Ours is still out: it goes again at once and at the short pauses, and its time to report the
    // messages failed starts over from this send
    if (const auto id = invites_.outgoing_to(peer_chat_main); !id.empty()) {
        auto      &pending = invites_.outgoing.at(id);
        const auto now     = now_ms();
        pending.first_sent = 0;
        pending.sends      = 0;
        pending.next_send  = now;
        save_outgoing();
        if (!offline()) {
            (void)send_invite(pending, now);
        }
        return {};
    }
    (void)reach(peer_chat_main);
    return {};
}

void SecretChatService::peer_active(const std::string &peer_chat_main) {
    if (!client_ || offline() || !valid_peer(peer_chat_main)) {
        return;
    }
    const auto now  = now_ms();
    auto      &last = active_at_[peer_chat_main];
    if (last != 0 && now < last + PeerActiveEveryMs && last <= now) {
        return;
    }
    if (const auto chat = chat_id(chat_of(peer_chat_main)); chat.has_value()) {
        auto &engine = client_->engine();
        // Only when something waits: a probe of an idle chat would tell nothing new
        if (engine.is_away(chat.value()) || !engine.pending(chat.value()).empty()) {
            last = now;
            eLog("[SecretChat] The other side is active: looking for it now");
            (void)engine.retry(chat.value(), now);
            run_deferred();
        }
        return;
    }
    const auto queued = queues_.find(peer_chat_main);
    if (queued == queues_.end() || queued->second.empty()) {
        return;
    }
    last = now;
    eLog("[SecretChat] The person is active: inviting now for {} waiting messages", queued->second.size());
    (void)retry_peer(peer_chat_main);
}

std::expected<void, Error> SecretChatService::restart_peer(const std::string &peer_chat_main) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    if (!valid_peer(peer_chat_main)) {
        return std::unexpected(Error::InvalidArgument);
    }
    const auto now = now_ms();
    // What still waited in the chat, as it was written and with its ids, goes before what waited
    // for the person outside it (written later)
    std::vector<Queued> moved;
    if (const auto chat = chat_of(peer_chat_main); !chat.empty()) {
        for (const auto &p : client_->engine().queued_payloads(chat_id(chat).value())) {
            if (p.type != Payload::Type::Text) {
                // Only texts wait for a person; the service sends nothing else that is tracked
                notify({ .kind = SecretChatNotice::Kind::GaveUp, .peer = peer_chat_main, .mid = to_hex(p.mid) });
                continue;
            }
            moved.push_back({ .mid     = p.mid,
                              .text    = p.text,
                              .topic   = p.topic,
                              .ttl_s   = p.ttl_s,
                              .created = std::min(p.sent_at, now) });
        }
        // Its session and saved record go; the person's history and the inbox stay
        end_chat(chat);
    }
    if (const auto it = queues_.find(peer_chat_main); it != queues_.end()) {
        for (auto &q : it->second) {
            if (std::none_of(moved.begin(), moved.end(), [&](const Queued &w) { return w.mid == q.mid; })) {
                moved.push_back(std::move(q));
            }
        }
    }
    while (moved.size() > MaxQueued) {
        notify({ .kind = SecretChatNotice::Kind::GaveUp, .peer = peer_chat_main, .mid = to_hex(moved.back().mid) });
        moved.pop_back();
    }
    // Reported again if the new invitation goes unanswered
    for (auto &q : moved) {
        q.failed = false;
    }
    if (moved.empty()) {
        queues_.erase(peer_chat_main);
    } else {
        queues_[peer_chat_main] = std::move(moved);
    }
    save_queue(peer_chat_main);
    // A new invitation, not one of ours made before
    for (auto id = invites_.outgoing_to(peer_chat_main); !id.empty(); id = invites_.outgoing_to(peer_chat_main)) {
        forget_invite(id);
    }
    return reach(peer_chat_main);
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
    const auto id  = message_id(mid);
    if (!client_ || !cid.has_value() || !id.has_value()) {
        return false;
    }
    return client_->engine().cancel(cid.value(), id.value());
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
        store_->remove(record(ChatPrefix, chat));
        save_peers();
    }
}

std::vector<SecretChatNotice> SecretChatService::inbox() const {
    return inbox_;
}

void SecretChatService::clear_inbox(const std::vector<std::string> &mids) {
    const auto before = inbox_.size();
    std::erase_if(inbox_, [&](const SecretChatNotice &n) { return std::find(mids.begin(), mids.end(), n.mid) != mids.end(); });
    if (inbox_.size() != before) {
        save_inbox();
    }
}

bool SecretChatService::put_peer_history(const std::string &peer_chat_main, const Bytes &data) {
    if (!actor_id(peer_chat_main).has_value() || !SecretStore::valid_name(record(HistoryPrefix, peer_chat_main))) {
        return false;
    }
    if (!store_) {
        histories_[peer_chat_main] = data;
        return true;
    }
    return store_->put(record(HistoryPrefix, peer_chat_main), data);
}

std::vector<std::pair<std::string, Bytes>> SecretChatService::peer_histories() const {
    std::vector<std::pair<std::string, Bytes>> out;
    if (!store_) {
        for (const auto &[peer, data] : histories_) {
            out.emplace_back(peer, data);
        }
        return out;
    }
    for (const auto &name : store_->names(HistoryPrefix)) {
        if (auto data = store_->get(name)) {
            out.emplace_back(name.substr(HistoryPrefix.size()), std::move(data.value()));
        }
    }
    return out;
}

void SecretChatService::remove_peer_history(const std::string &peer_chat_main) {
    histories_.erase(peer_chat_main);
    if (store_ && SecretStore::valid_name(record(HistoryPrefix, peer_chat_main))) {
        store_->remove(record(HistoryPrefix, peer_chat_main));
    }
}

void SecretChatService::wipe_storage() {
    if (store_) {
        store_->wipe();
    } else {
        std::error_code ec;
        std::filesystem::remove_all(store_dir(), ec);
    }
    queues_.clear();
    inbox_.clear();
    histories_.clear();
}

void SecretChatService::save_peers() const {
    if (!store_) {
        return;
    }
    std::string text;
    for (const auto &[chat, peer] : peers_) {
        text += chat + ' ' + peer + '\n';
    }
    (void)store_->put(std::string(PeersRecord), as_bytes(text));
}

void SecretChatService::save_outgoing() const {
    if (!store_) {
        return;
    }
    if (invites_.outgoing.empty()) {
        store_->remove(std::string(InvitesRecord));
        return;
    }
    // The prekey secrets are in it: only the encrypted store keeps it, and the copy is wiped
    auto blob = invites_.save_outgoing();
    if (!store_->put(std::string(InvitesRecord), blob)) {
        eWarning("[SecretChat] Invitations could not be saved");
    }
    sodium_memzero(blob.data(), blob.size());
}

void SecretChatService::save_seen() const {
    if (!store_) {
        return;
    }
    if (!store_->put(std::string(SeenRecord), invites_.save_seen())) {
        eWarning("[SecretChat] Invitations looked at could not be saved");
    }
}

void SecretChatService::save_queue(const std::string &peer) const {
    if (!store_ || !SecretStore::valid_name(record(QueuePrefix, peer))) {
        return;
    }
    const auto it = queues_.find(peer);
    if (it == queues_.end() || it->second.empty()) {
        store_->remove(record(QueuePrefix, peer));
        return;
    }
    Bytes out;
    put_u32(out, static_cast<std::uint32_t>(it->second.size()));
    for (const auto &q : it->second) {
        put_bytes(out, q.mid);
        put_u64(out, q.created);
        put_u32(out, q.ttl_s);
        out.push_back(q.failed ? 1 : 0);
        put_string(out, q.topic);
        put_string(out, q.text);
    }
    (void)store_->put(record(QueuePrefix, peer), out);
    sodium_memzero(out.data(), out.size());
}

void SecretChatService::save_inbox() const {
    if (!store_) {
        return;
    }
    Bytes out;
    put_u32(out, static_cast<std::uint32_t>(inbox_.size()));
    for (const auto &n : inbox_) {
        put_string(out, n.chat);
        put_string(out, n.peer);
        put_string(out, n.mid);
        put_string(out, n.text);
        put_string(out, n.topic);
        put_u32(out, n.ttl_s);
        put_u64(out, n.sent_at);
    }
    if (!store_->put(std::string(InboxRecord), out)) {
        eWarning("[SecretChat] The inbox could not be saved");
    }
    sodium_memzero(out.data(), out.size());
}

bool SecretChatService::offline() const {
    return test_offline_ || node_->network()->active_connection_identifiers().empty();
}

std::uint64_t SecretChatService::invite_lifetime() const {
    return test_invite_lifetime_ > 0 ? test_invite_lifetime_ : InviteLifetimeMs;
}

void SecretChatService::set_test_offline(bool offline) {
    test_offline_ = offline;
    eLog("[SecretChat] Test: {}", offline ? "offline" : "online");
}

void SecretChatService::set_test_invite_lifetime(std::uint64_t ms) {
    test_invite_lifetime_ = ms;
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

std::string SecretChatService::identity_key() const {
    return client_ ? to_hex(identity_.public_key) : std::string();
}

std::optional<std::vector<std::string>> SecretChatService::safety_emoji(const std::string &chat) const {
    const auto cid = chat_id(chat);
    if (!client_ || !cid.has_value()) {
        return std::nullopt;
    }
    return client_->engine().safety_emoji(cid.value());
}

std::optional<std::string> SecretChatService::safety_number(const std::string &chat) const {
    const auto cid = chat_id(chat);
    if (!client_ || !cid.has_value()) {
        return std::nullopt;
    }
    return client_->engine().safety_number(cid.value());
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

std::optional<MessageId> SecretChatService::message_id(const std::string &mid) {
    const auto raw = from_hex(mid);
    MessageId  id {};
    if (!raw.has_value() || raw->size() != id.size()) {
        return std::nullopt;
    }
    std::copy(raw->begin(), raw->end(), id.begin());
    return id;
}

void SecretChatService::run_deferred() {
    while (!deferred_.empty()) {
        auto actions = std::move(deferred_);
        deferred_.clear();
        for (auto &action : actions) {
            if (client_) {
                action();
            }
        }
    }
}

void SecretChatService::on_custom(const std::string &app, const std::string &data, const std::string &owner) {
    if (app == CustomAppSecretFlood && client_ && !test_offline_) {
        client_->on_message(as_bytes(data), now_ms(), owner);
        run_deferred();
    }
}

void SecretChatService::on_socket(const std::string &, const std::string &connection) {
    if (client_ && !connection.empty() && !test_offline_) {
        connect_client(now_ms());
        run_deferred();
    }
}

void SecretChatService::on_timer() {
    if (!client_) {
        return;
    }
    const auto now = now_ms();
    expire_queues(now);
    bool unanswered = false;
    for (auto it = invites_.incoming.begin(); it != invites_.incoming.end();) {
        if (now >= it->second.received + InviteLifetimeMs) {
            notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = it->first, .peer = it->second.invite.from });
            it         = invites_.incoming.erase(it);
            unanswered = true;
        } else {
            ++it;
        }
    }
    if (unanswered) {
        save_seen();
    }
    // Connected or not: what waits for the person is reported failed on time
    expire_outgoing(now);
    if (offline()) {
        client_->on_disconnected();
        settle_at_.clear();
        return;
    }
    connect_client(now);
    if (!settle_at_.empty() && now >= settle_at_.front()) {
        settle_at_.erase(settle_at_.begin());
        client_->engine().announce_again(now);
        for (auto &[id, pending] : invites_.outgoing) {
            pending.next_send = now;
        }
    }
    client_->tick(now);
    run_deferred();

    for (auto &[id, pending] : invites_.outgoing) {
        if (now >= pending.next_send) {
            send_invite(pending, now);
        }
    }
    reach_waiting(now);
    // A chat open with messages still queued outside it (the engine queue was full)
    std::vector<std::string> open;
    for (const auto &[peer, queue] : queues_) {
        if (!chat_of(peer).empty()) {
            open.push_back(peer);
        }
    }
    for (const auto &peer : open) {
        drain_queue(peer);
    }
}

// Our invitations that got no answer in time. The time counts from when an invitation first went
// out: one made while the device is offline only goes once the queue it was made for gives up.
// While messages wait for the person, the invitation stays and keeps going out at the longest pause
// (the person may come back any time within the day the queue waits); the messages are reported
// as not delivered yet. With nothing waiting it is forgotten.
void SecretChatService::expire_outgoing(std::uint64_t now) {
    std::vector<std::string> expired;
    std::vector<std::string> unanswered;
    for (const auto &[id, pending] : invites_.outgoing) {
        const bool out = pending.first_sent > 0;
        if (now < (out ? pending.first_sent + invite_lifetime() : pending.created + QueueGiveUpMs)) {
            continue;
        }
        const auto queue = queues_.find(pending.peer);
        if (out && queue != queues_.end() && !queue->second.empty()) {
            unanswered.push_back(pending.peer);
        } else {
            expired.push_back(id);
        }
    }
    for (const auto &peer : unanswered) {
        auto &queue   = queues_.at(peer);
        bool  changed = false;
        for (auto &q : queue) {
            if (!q.failed) {
                q.failed = true;
                changed  = true;
                notify({ .kind = SecretChatNotice::Kind::Failed, .peer = peer, .mid = to_hex(q.mid) });
            }
        }
        if (changed) {
            save_queue(peer);
        }
    }
    for (const auto &id : expired) {
        const std::string peer = invites_.outgoing.at(id).peer;
        notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = id, .peer = peer });
        forget_invite(id);
    }
}

// A person with messages waiting that are not reported failed yet, no chat open and no invitation
// of ours pending: the invitation could not be made (no key of our chat_main yet, say) or was lost.
// Looked for again. Messages reported failed have our invitation going out at the longest pause
// (see expire_outgoing); when there is none they wait for send_to_peer, retry_peer, peer_active or
// the device connecting again.
void SecretChatService::reach_waiting(std::uint64_t now) {
    if (now < next_reach_ && next_reach_ <= now + ReachEveryMs) {
        return;
    }
    next_reach_ = now + ReachEveryMs;
    std::vector<std::string> lost;
    for (const auto &[peer, queue] : queues_) {
        const bool waiting = std::any_of(queue.begin(), queue.end(), [](const Queued &q) { return !q.failed; });
        if (waiting && invites_.outgoing_to(peer).empty() && chat_of(peer).empty()) {
            lost.push_back(peer);
        }
    }
    for (const auto &peer : lost) {
        (void)reach(peer);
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
        eWarning("[SecretChat] Invitation {}: no key of the person invited yet",
                 invite_id(pending.prekey.public_key).substr(0, 8));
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
        pending.next_send = now + InviteResendMs.front();
        return false;
    }
    pending.next_send = now + InviteResendMs[std::min<std::size_t>(pending.sends, InviteResendMs.size() - 1)];
    ++pending.sends;
    if (pending.first_sent == 0) {
        pending.first_sent = now;
        save_outgoing();
    }
    return true;
}

void SecretChatService::connect_client(std::uint64_t now) {
    const bool was = client_->connected();
    if (!was) {
        eLog("[SecretChat] Connected: telling recent chats and sending what waits");
        settle_at_.clear();
        for (const auto pause : SettleMs) {
            settle_at_.push_back(now + pause);
        }
    }
    client_->on_connected(now);
    if (!was) {
        connected_again();
    }
}

// Connected again, once per connection: our invitations still out go at once instead of at their
// next pause, and whoever has messages reported failed with no invitation of ours (it could not be
// kept, say) is invited again.
void SecretChatService::connected_again() {
    const auto now = now_ms();
    for (auto &[id, pending] : invites_.outgoing) {
        pending.next_send = now;
    }
    std::vector<std::string> failed;
    for (const auto &[peer, queue] : queues_) {
        const bool any = std::any_of(queue.begin(), queue.end(), [](const Queued &q) { return q.failed; });
        if (any && invites_.outgoing_to(peer).empty() && chat_of(peer).empty()) {
            failed.push_back(peer);
        }
    }
    for (const auto &peer : failed) {
        eLog("[SecretChat] Connected again: inviting once more for {} waiting messages", queues_.at(peer).size());
        (void)retry_peer(peer);
    }
}

bool SecretChatService::on_invite(std::span<const std::uint8_t> sealed) {
    auto chat_main = node_->account_controller()->chat_actor();
    if (!chat_main.has_value()) {
        return false;
    }
    const auto &mine   = chat_main->get();
    const auto  now    = now_ms();
    auto        opened = open_invite(
        sealed, mine.id().to_string(), mine.key().secret_key(), mine.key().public_key(),
        [this, now](const std::string &id) -> std::optional<ActorPublicKey> {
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
            auto &asked = key_requests_[id];
            if (asked == 0 || now >= asked + KeyRequestEveryMs) {
                asked = now;
                if (key_requests_.size() > MaxKeyRequests) {
                    key_requests_.clear();
                }
                (void)node_->actor_index()->read_actor(actor.value(), ActorGetType::Request);
            }
            return std::nullopt;
        },
        now);
    if (!opened.has_value()) {
        // Not sealed to us: it does not count towards the limits on invitations (FloodClientConfig)
        return opened.error() != Error::AuthFailed && opened.error() != Error::CryptoFailure;
    }
    const auto id = invite_id(opened->bundle.signed_prekey);
    invites_.expire_seen(now);
    // Kept for the person to answer, at most one per inviter (see InviteBook::keep_incoming). A
    // newer one from the same inviter replaces the older, which the application drops.
    const auto keep = [&]() {
        std::string replaced;
        const auto  kept = invites_.keep_incoming(id, opened.value(), now, &replaced);
        if (!replaced.empty()) {
            save_seen();
            notify({ .kind = SecretChatNotice::Kind::InviteExpired, .invite = replaced, .peer = opened->from });
        }
        return kept == InviteBook::Kept::Yes || kept == InviteBook::Kept::Replaced;
    };

    // A live chat with this person under the same identity: the other side lost its session (a new
    // phone with the same profile, a reinstall) and starts again. A replay cannot pose as that: the
    // invitation is signed by its chat_main, dated within minutes, each one is taken once
    // (InviteBook::seen, kept across a restart), and only one dated after everything heard in the
    // chat counts, so a copy recorded before the other side last spoke cannot replace the live
    // session. An older one is ignored, and not remembered: a later copy carries a later time. It is
    // taken at once, and what still waits for that person moves into the new session. Under another
    // identity it is a new key, and the person is asked.
    if (const auto chat = chat_id(chat_of(opened->from)); chat.has_value() && chat.value() == opened->bundle.identity_key
        && client_->engine().is_answered(chat.value())) {
        if (!invite_restarts_chat(opened.value(), client_->engine().last_heard(chat.value())) || !keep()) {
            return true;
        }
        eLog("[SecretChat] Invitation {}: the other side starts again", id.substr(0, 8));
        (void)accept_invite(id);
        return true;
    }

    // Both invited each other: only the side with the smaller chat_main id takes the other's
    // invitation. The larger side neither takes nor reports it, as the person would accept it and
    // both sides would then drop the prekey the other one's first message is aimed at.
    const bool crossed = !invites_.outgoing_to(opened->from).empty();
    if (crossed) {
        if (!(mine.id().to_string() < opened->from)) {
            return true;
        }
        if (!invites_.incoming.contains(id) && !keep()) {
            return true; // declined or taken before, or no room
        }
        (void)accept_invite(id);
        return true;
    }
    if (!keep()) {
        return true;
    }
    eLog("[SecretChat] Invitation {} received", id.substr(0, 8));
    notify({ .kind = SecretChatNotice::Kind::InviteReceived, .invite = id, .peer = opened->from });
    return true;
}

void SecretChatService::on_event(const Event &event) {
    const auto chat = to_hex(event.chat);
    const auto mid  = to_hex(event.mid);
    SecretChatNotice notice { .peer = peer_of(chat), .chat = chat, .mid = mid };
    switch (event.kind) {
    case Event::Kind::NewChat:
        // Admitted already (admit_chat). The rest calls into the engine, which is still busy with
        // the first message: done once it returns.
        deferred_.push_back([this, invite = to_hex(event.prekey), cid = event.chat] { invitation_taken(invite, cid); });
        return;
    case Event::Kind::Message:
        notice.kind    = SecretChatNotice::Kind::Message;
        notice.text    = event.text;
        notice.topic   = event.topic;
        notice.ttl_s   = event.ttl_s;
        notice.sent_at = event.sent_at;
        // Kept before the engine acknowledges it, which it does once this returns: "delivered"
        // on the other side never comes before the message is stored here
        if (std::none_of(inbox_.begin(), inbox_.end(),
                         [&](const SecretChatNotice &n) { return n.mid == mid && n.chat == chat; })) {
            inbox_.push_back(notice);
            if (inbox_.size() > MaxInbox) {
                eWarning("[SecretChat] Inbox full, the oldest message not taken by the application is dropped");
                inbox_.erase(inbox_.begin());
            }
            save_inbox();
        }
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
        eLog("[SecretChat] Chat {} answers again", chat.substr(0, 8));
        notice.kind = SecretChatNotice::Kind::PeerOnline;
        break;
    case Event::Kind::PeerAway:
        eLog("[SecretChat] Chat {} stopped answering: probing it", chat.substr(0, 8));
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

void SecretChatService::broadcast(const Bytes &data) {
    auto *account = node_->account_controller();
    if (account == nullptr || account->empty()) {
        return;
    }
    // Nothing in it names this profile: the owner is random and the network message goes out under a
    // throwaway sender (send_anonymous_broadcast), so the network cannot tell who takes part in a
    // secret chat. The first node still sees the connection the message came on.
    std::array<std::uint8_t, 20> raw {};
    randombytes_buf(raw.data(), raw.size());
    CustomMessage message;
    message.owner = ActorId(to_hex(raw));
    message.data.assign(data.begin(), data.end());
    message.app = std::string(CustomAppSecretFlood);
    node_->network()->send_anonymous_broadcast(std::move(message));
}

std::uint64_t SecretChatService::now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}
