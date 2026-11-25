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

std::string_view kind_name(Event::Kind kind) {
    switch (kind) {
    case Event::Kind::NewChat:
        return "new chat";
    case Event::Kind::Message:
        return "message";
    case Event::Kind::Delivered:
        return "delivered";
    case Event::Kind::Read:
        return "read";
    case Event::Kind::Reaction:
        return "reaction";
    case Event::Kind::PeerOnline:
        return "peer online";
    case Event::Kind::Failed:
        return "not delivered";
    case Event::Kind::GaveUp:
        return "given up";
    }
    return "?";
}

std::span<const std::uint8_t> as_bytes(const std::string &data) {
    return { reinterpret_cast<const std::uint8_t *>(data.data()), data.size() };
}

} // namespace

SecretChatService::SecretChatService(ExtraChainNode *node) : QObject(node), node_(node) {
    auto *network = node_->network();
    network->register_custom_app(std::string(CustomAppSecretChat), false);

    if (!node_->is_client_application()) {
        RouterConfig config;
        config.keys     = RouteKeys::generate();
        config.send     = [this](const std::string &connection, const Bytes &data) {
            if (connection == LocalConnection) {
                deliver_local(false, data);
            } else {
                send_route(connection, data);
            }
        };
        config.on_abuse = [this](const std::string &connection, std::string_view what) { log_abuse(connection, what); };
        router_         = std::make_unique<Router>(std::move(config));
    }

    // The network calls these on its own threads; the router and the device live on this one
    connect(network, &NetworkManager::customMessageReceived, this,
            [this](const NetworkPackageStorage package, const CustomMessage custom) {
                if (custom.app != CustomAppSecretChat) {
                    return;
                }
                QMetaObject::invokeMethod(this, [this, connection = package.prev_identifier, data = custom.data] {
                    on_custom(connection, data);
                }, Qt::QueuedConnection);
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

bool SecretChatService::start_client() {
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
    auto prekey = SignedPreKey::generate(identity.value(), static_cast<std::uint32_t>(now_ms() / 1000));
    if (!prekey.has_value()) {
        return false;
    }

    ClientConfig config;
    config.identity = identity.value();
    config.prekeys  = { prekey.value() };
    config.send     = [this](const std::string &connection, const Bytes &data) {
        if (connection == LocalConnection) {
            deliver_local(true, data);
        } else {
            send_route(connection, data);
        }
    };
    config.on_event = [this](const Event &event) {
        log_event(event);
        if (event_handler_) {
            event_handler_(event);
        }
    };
    config.on_route = [](const std::string &route) {
        eLog("[SecretChat] {}", route.empty() ? "No node to send through" : "Subscribed, sending through a node");
    };
    client_ = std::make_unique<Client>(std::move(config));

    const auto now     = now_ms();
    auto      *network = node_->network();
    if (router_) {
        client_links_.insert(std::string(LocalConnection));
        client_->on_connected(std::string(LocalConnection), Client::Peer::Receive, now);
    }
    for (const auto &identifier : network->active_connection_identifiers()) {
        on_socket(network->connection_ip(identifier), identifier);
    }
    eLog("[SecretChat] Device started");
    return true;
}

void SecretChatService::stop_client() {
    if (!client_) {
        return;
    }
    client_.reset();
    client_links_.clear();
    if (router_) {
        router_->drop_connection(std::string(LocalConnection));
    }
    eLog("[SecretChat] Device stopped");
}

bool SecretChatService::client_running() const {
    return client_ != nullptr;
}

void SecretChatService::set_event_handler(std::function<void(const Event &)> handler) {
    event_handler_ = std::move(handler);
}

std::string SecretChatService::bundle_hex() const {
    return client_ ? to_hex(client_->bundle().serialize()) : std::string();
}

std::expected<std::string, Error> SecretChatService::start_chat(const std::string &bundle_hex,
                                                                const std::string &text) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    const auto raw = from_hex(bundle_hex);
    if (!raw.has_value()) {
        return std::unexpected(Error::InvalidBundle);
    }
    const auto bundle = PreKeyBundle::parse(raw.value());
    if (!bundle.has_value()) {
        return std::unexpected(bundle.error());
    }
    const auto chat = client_->engine().start_chat(bundle.value(), text, now_ms());
    if (!chat.has_value()) {
        return std::unexpected(chat.error());
    }
    return to_hex(chat.value());
}

std::expected<std::string, Error> SecretChatService::send_text(const std::string &chat_hex, const std::string &text) {
    if (!client_) {
        return std::unexpected(Error::NotReady);
    }
    const auto raw = from_hex(chat_hex);
    ChatId     chat {};
    if (!raw.has_value() || raw->size() != chat.size()) {
        return std::unexpected(Error::UnknownChat);
    }
    std::copy(raw->begin(), raw->end(), chat.begin());
    const auto mid = client_->engine().send_text(chat, text, now_ms());
    if (!mid.has_value()) {
        return std::unexpected(mid.error());
    }
    return to_hex(mid.value());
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

std::optional<std::string> SecretChatService::safety_number(const std::string &chat_hex) const {
    const auto raw = from_hex(chat_hex);
    ChatId     chat {};
    if (!client_ || !raw.has_value() || raw->size() != chat.size()) {
        return std::nullopt;
    }
    std::copy(raw->begin(), raw->end(), chat.begin());
    return client_->engine().safety_number(chat);
}

std::string SecretChatService::route() const {
    return client_ ? client_->route() : std::string();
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

void SecretChatService::on_custom(const std::string &connection, const std::string &data) {
    const auto now = now_ms();
    if (router_) {
        router_->on_message(connection, as_bytes(data), now);
    }
    if (client_) {
        client_->on_message(connection, as_bytes(data), now);
    }
}

void SecretChatService::on_socket(const std::string &ip, const std::string &connection) {
    if (!client_ || connection.empty()) {
        return;
    }
    const auto peer = !ip.empty() && ip == node_->network()->first_node() ? Client::Peer::Preferred : Client::Peer::Normal;
    client_links_.insert(connection);
    client_->on_connected(connection, peer, now_ms());
}

void SecretChatService::on_timer() {
    const auto  now         = now_ms();
    const auto  identifiers = node_->network()->active_connection_identifiers();
    const std::set<std::string> alive(identifiers.begin(), identifiers.end());
    if (router_) {
        router_->prune([&alive](const std::string &c) { return c == LocalConnection || alive.contains(c); });
    }
    if (client_) {
        for (auto it = client_links_.begin(); it != client_links_.end();) {
            if (*it != LocalConnection && !alive.contains(*it)) {
                client_->on_disconnected(*it, now);
                it = client_links_.erase(it);
            } else {
                ++it;
            }
        }
        client_->tick(now);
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

void SecretChatService::deliver_local(bool to_router, const Bytes &data) {
    // Queued: the router and the device must not call into each other while one is in the middle of a call
    QMetaObject::invokeMethod(this, [this, to_router, data] {
        const auto connection = std::string(LocalConnection);
        if (to_router && router_) {
            router_->on_message(connection, data, now_ms());
        } else if (!to_router && client_) {
            client_->on_message(connection, data, now_ms());
        }
    }, Qt::QueuedConnection);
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

void SecretChatService::log_event(const Event &event) const {
    eLog("[SecretChat] {}: chat {} id {}", kind_name(event.kind), to_hex(std::span(event.chat).first(4)),
         to_hex(event.mid));
}

std::uint64_t SecretChatService::now_ms() {
    return static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
}
