#include "network/peer_access.h"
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

#include "utils/msgpack_limits.h"
#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "consensus/shadow_consensus.h"
#include "contracts/contract_transaction.h"
#include "dfs/dfs_service.h"
#include "managers/data_mining_manager.h"
#include "managers/token_manager.h"
#include "core/extrachain_node.h"
#include "managers/luminance_manager.h"
#include "network/network_service.h"
#include "network/packet_compression.h"
#include "dfs/vector_sync.h"
#include "network/websocket_service.h"
#include "utils/exc_logs.h"
#include "utils/msgpack_limits.h"
#include "dfs/historical_collection.h"
#include "dfs/dirs_manager.h"

#include <filesystem>
#include <fstream>
#include <algorithm>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/ip/address.hpp>

namespace {
    thread_local std::optional<SocketService::Priority> priority_override;
    constexpr std::int64_t LIVE_DAG_QUEUE_MAX_BYTES        = 256 * 1024;
    constexpr long         LIVE_DAG_QUEUE_MAX_MESSAGES     = 256;
    constexpr std::size_t  LIVE_DAG_BATCH_MAX_TRANSACTIONS = 64;
    constexpr std::size_t  LIVE_DAG_BATCH_MAX_BYTES        = 128 * 1024;
    constexpr int          LIVE_DAG_BATCH_DELAY_MS         = 5;

    // The first key of the map went when it was full: with ids in order, a flood of high ones kept every honest id
    // out, and each copy of a message was handled and passed on again
    template <class Map>
    void forget_oldest(Map &entries, std::deque<std::string> &order, const std::string &added, std::size_t limit) {
        order.push_back(added);
        while (order.size() > std::max<std::size_t>(limit, 1)) {
            entries.erase(order.front());
            order.pop_front();
        }
    }

    constexpr std::size_t MaximumPendingAccepts = 128;
    // A peer shares a few addresses at a time, as numbers: names were dialled one behind another through its DNS
    constexpr std::size_t MaximumSharedAddresses = 64;
    // Below this size a payload cannot grow into much memory
    constexpr std::size_t UnboundedPayload = 64 * 1024;
    constexpr std::size_t MaximumStartRequestBytes  = 128;
    constexpr std::size_t MaximumStartResponseBytes = 24 * 1024 * 1024 + 5;

    bool is_shadow_start(MessageType type) {
        return type == MessageType::ConsensusStartRequest || type == MessageType::ConsensusStartResponse;
    }

    bool peer_matches_network(const PeerMeta &meta, const ActorId &local_network) {
        return local_network.is_zero() || meta.handshake_network_id.is_zero()
               || local_network == meta.handshake_network_id;
    }

    bool valid_shadow_start(MessageType type, SendMode mode, MessageStatus status, std::string_view data) {
        const bool request = type == MessageType::ConsensusStartRequest;
        if (mode != SendMode::Focused || status != (request ? MessageStatus::Request : MessageStatus::Response)
            || data.empty() || data.size() > (request ? MaximumStartRequestBytes : MaximumStartResponseBytes)) {
            return false;
        }
        const auto marker = static_cast<unsigned char>(data.front());
        return ((marker >= 0xa0 && marker <= 0xbf) || (marker >= 0xd9 && marker <= 0xdb))
               && MessagePack::has_bounded_structure(data, 1, 0, 0);
    }

    // The host of an IPv4 address, and the network an IPv6 host is given as a whole
    std::string address_block(const std::string &ip) {
        boost::system::error_code error;
        const auto                address = boost::asio::ip::make_address(ip, error);
        if (error || address.is_v4() || address.to_v6().is_v4_mapped())
            return ip;
        const auto bytes = address.to_v6().to_bytes();
        return std::string(bytes.begin(), bytes.begin() + 8);
    }

    bool is_ip_literal(std::string_view host) {
        boost::system::error_code error;
        static_cast<void>(boost::asio::ip::make_address(std::string(host), error));
        return !error;
    }

    bool is_migration_protocol_transaction(std::string_view payload) {
        const auto decode = [&](WireFormat::Mode mode) -> std::optional<Transaction> {
            WireFormat::Scope scope(mode);
            auto              transaction = MessagePack::deserialize<Transaction>(std::string(payload));
            if (!transaction.has_value()) {
                return std::nullopt;
            }
            return transaction.value();
        };
        auto transaction = decode(WireFormat::Mode::Canonical);
        if (!transaction.has_value()) {
            transaction = decode(WireFormat::Mode::Legacy);
        }
        if (!transaction.has_value()) {
            return false;
        }
        if (is_token_migration_transaction(transaction.value().type())) {
            return true;
        }
        if (!is_contract_transaction(transaction.value().type()) || !transaction.value().meta().has_value()) {
            return false;
        }
        auto metadata = Json::deserialize<ContractTransactionData>(transaction.value().meta().value());
        return metadata.has_value() && metadata.value().legacy_migration.has_value();
    }

    bool is_public_address(std::string_view value) {
        boost::system::error_code error;
        const auto                address = boost::asio::ip::make_address(value, error);
        if (error || address.is_unspecified() || address.is_loopback() || address.is_multicast()) {
            return false;
        }
        if (address.is_v6()) {
            const auto ipv6         = address.to_v6();
            const auto bytes        = ipv6.to_bytes();
            const bool site_local   = bytes[0] == 0xfeU && (bytes[1] & 0xc0U) == 0xc0U;
            const bool unique_local = (bytes[0] & 0xfeU) == 0xfcU;
            return !ipv6.is_link_local() && !site_local && !unique_local;
        }

        const auto bytes = address.to_v4().to_bytes();
        return bytes[0] != 10 && bytes[0] != 127 && !(bytes[0] == 169 && bytes[1] == 254)
               && !(bytes[0] == 172 && bytes[1] >= 16 && bytes[1] <= 31) && !(bytes[0] == 192 && bytes[1] == 168);
    }
} // namespace

SafePtr<std::set<SocketService::Ptr>> NetworkService::connections() const {
    return connections_;
}

std::vector<SocketService::Ptr> NetworkService::connection_snapshot() const {
    auto locked = *connections_;
    return { locked->begin(), locked->end() };
}

std::optional<PeerMeta> NetworkService::peer_meta_for(const std::string &identifier) const {
    const auto connections = connection_snapshot();
    for (const auto &svc : connections) {
        if (svc->is_active() && svc->identifier() == identifier) {
            return svc->peer_meta();
        }
    }
    return std::nullopt;
}

bool NetworkService::compares_catalog_rows(const std::string &identifier) const {
    for (const auto &service : connection_snapshot()) {
        if (service->identifier() == identifier) {
            const auto &meta = service->peer_meta();
            return meta.capabilities.contains(std::string(DFS_HELD_VECTORS_CAPABILITY))
                   && (meta.dfs_mode != DfsMode::Full || service->told_dfs_mode() != DfsMode::Full);
        }
    }
    return false;
}

bool NetworkService::peer_keeps_chain(const std::string &identifier) const {
    return std::ranges::any_of(connection_snapshot(), [&](const auto &service) {
        return service->is_active() && service->identifier() == identifier && service->keeps_chain();
    });
}

std::optional<SocketDirection> NetworkService::peer_direction(const std::string &identifier) const {
    for (const auto &service : connection_snapshot()) {
        if (service->identifier() == identifier) {
            return service->direction();
        }
    }
    return std::nullopt;
}

bool NetworkService::server_status(Network::Protocol protocol) const {
    switch (protocol) {
    case Network::Protocol::Udp:
        break;
    case Network::Protocol::WebSocket:
        return network_runtime_ && network_runtime_->listening();
    case Network::Protocol::Undefined:
        return false;
    }
    return false;
}

void NetworkService::connect_network() {
    schedule_reconnection(0);
}

void NetworkService::dispatch_serial(std::function<void()> handler) {
    if (!handler || stopping_.load(std::memory_order_acquire)) {
        return;
    }
    boost::asio::dispatch(serial_executor_,
                          ExtraChain::Core::Runtime::guard_handler("network",
                                                                   [this, handler = std::move(handler)]() mutable {
                                                                       if (!stopping_.load(
                                                                               std::memory_order_acquire)) {
                                                                           handler();
                                                                       }
                                                                   }));
}

SafePtr<std::map<NetworkReconnect, std::string>> NetworkService::reconnections() {
    return reconnections_to_identifier_;
}
CalculateTraffic *NetworkService::calculate_traffic() const {
    return calculate_traffic_;
}

NetworkService::SocketActivatedEvent &NetworkService::socket_activated_event() noexcept {
    return socket_activated_event_;
}

ExtraChain::Core::Event<> &NetworkService::socket_ready_event() noexcept {
    return socket_ready_event_;
}

NetworkService::ConnectionStateEvent &NetworkService::connection_state_event() noexcept {
    return connection_state_event_;
}

NetworkService::ConnectionErrorEvent &NetworkService::connection_error_event() noexcept {
    return connection_error_event_;
}

NetworkService::CustomMessageEvent &NetworkService::custom_message_event() noexcept {
    return custom_message_event_;
}

std::string NetworkService::public_ip() const {
    std::lock_guard lock(public_ip_mutex_);
    return public_ip_;
}

// One peer could tell a node the address of another as its own, and the node never dialled that one again
bool NetworkService::is_confirmed_public_ip(const std::string &host) const {
    std::lock_guard lock(public_ip_mutex_);
    const auto      reporters = public_ip_reporters_.find(host);
    return reporters != public_ip_reporters_.end() && reporters->second.size() >= 2;
}

void NetworkService::set_public_ip(const std::string &reported_ip, const std::string &reporter) {
    if (reported_ip.empty()) {
        return;
    }
    const auto new_public_ip = ExtraChain::Core::peer_address(reported_ip);

    if (!is_public_address(new_public_ip)) {
        return;
    }

    std::lock_guard lock(public_ip_mutex_);
    public_ip_ = new_public_ip;
    if (!reporter.empty()) {
        if (public_ip_reporters_.size() >= 32 && !public_ip_reporters_.contains(new_public_ip)) {
            public_ip_reporters_.clear();
        }
        auto &reporters = public_ip_reporters_[new_public_ip];
        if (reporters.size() < 16) {
            reporters.insert(reporter);
        }
    }
}

ActorId NetworkService::local_network_id() const {
    return node->actor_index()->network_id();
}

bool NetworkService::defer_network_id_adoption() const {
    return !ExtraChain::Consensus::pinned_start_hash().empty();
}

void NetworkService::adopt_network_id(const ActorId &network_id) {
    node->actor_index()->set_network_id(network_id);
}

std::string NetworkService::local_node_identifier() const {
    return node->node_identifier();
}

std::optional<Actor<KeyPublic>> NetworkService::local_system_actor() const {
    if (node->account_controller()->empty()) {
        return std::nullopt;
    }
    return node->account_controller()->system_actor().to_public();
}

std::string NetworkService::local_node_nonce() const {
    return node->node_nonce();
}

std::expected<Signature, Cryptography::CryptoError> NetworkService::sign_handshake(const Bytes &transcript) const {
    if (node->account_controller()->empty()) {
        return std::unexpected(Cryptography::CryptoError::EmptyKey);
    }
    return node->account_controller()->system_actor().key().sign(transcript);
}

DfsMode NetworkService::local_dfs_mode() const {
    return node->dfs_service()->mode();
}

bool NetworkService::local_keeps_chain() const {
    return node->dag() == nullptr || node->dag()->mode() != DagMode::Light;
}

void NetworkService::announce_chain_mode() {
    const bool keeps = local_keeps_chain();
    for (const auto &connection : connection_snapshot()) {
        if (!connection->is_active() || connection->told_keeps_chain() == keeps
            || !connection->peer_meta().supports_chain_mode()) {
            continue;
        }
        connection->set_told_keeps_chain(keeps);
        Responder responder(nullptr);
        responder.add_identifier(connection->identifier());
        send_message(keeps, MessageType::ChainMode, SendMode::Focused, MessageStatus::NoStatus, responder);
    }
}

bool NetworkService::has_active_duplicate(std::string_view identifier, const SocketService *candidate) {
    // A peer that vanished without closing its link (a phone changing networks, a killed process) comes back
    // under the same signed identifier, while its old link still looks active until TCP gives up, about fifteen
    // minutes later. Holding the old one refused the peer for that long and sent its replies into the dead link.
    // An old link that has said nothing for this long gives way; two live links dialled at once keep the first.
    constexpr std::int64_t SilentLinkMs = 30'000;
    SocketService::Ptr     stale;
    const auto             connections = connection_snapshot();
    for (const auto &connection : connections) {
        if (connection.get() == candidate || connection->identifier() != identifier) {
            continue;
        }
        if (connection->is_active()
            && SocketService::steady_now_ms() - connection->last_incoming_ms() < SilentLinkMs) {
            return true;
        }
        stale = connection;
        break;
    }
    if (stale != nullptr) {
        stale->close_connection();
    }
    return false;
}

std::optional<std::size_t> NetworkService::queued_messages(std::string_view identifier) const {
    for (const auto &connection : connection_snapshot()) {
        if (connection->identifier() == identifier && connection->is_active()) {
            return connection->queue_size();
        }
    }
    return std::nullopt;
}

int NetworkService::active_peer_count() const {
    const auto connections = connection_snapshot();
    int        count       = 0;
    for (const auto &connection : connections) {
        if (connection->is_active()) {
            ++count;
        }
    }
    return count;
}

int NetworkService::peer_limit() const {
    return max_connections();
}

std::set<PeerConnection> NetworkService::shareable_peers(std::string_view remote_ip) const {
    std::set<PeerConnection> result;
    for (const auto &entry : address_book_.shareable(8, remote_ip)) {
        result.insert(PeerConnection {
            Network::format_endpoint({ entry.host, entry.port }, ExtraChain::Core::DefaultPeerPort),
            entry.identifier });
    }
    return result;
}

void NetworkService::peer_authenticated(std::string_view identifier, std::string_view public_ip) {
    set_public_ip(std::string(public_ip), std::string(identifier));
}

std::uint16_t NetworkService::local_server_port() const {
    return ws_port_;
}

bool NetworkService::peer_processing_enabled() const {
    return node_enabled.load(std::memory_order_acquire);
}

NetworkService::NetworkService(ExtraChain::Core::ExtraChainNode *node,
                               ExtraChain::Core::NetworkRuntime &runtime,
                               std::uint16_t                     port)
    : node(node)
    , network_runtime_(&runtime)
    , serial_executor_(node->serial_executor())
    , ws_port_(port) {
    local_inizialization();
    address_book_.load();
    const auto settings = Utils::read_settings();
    if (settings.gateway.has_value()) {
        learn_address(settings.gateway.value(), settings.gateway.value());
    }
    if (settings.seeds.has_value()) {
        seed_addresses_ = settings.seeds.value();
    }

    reconnect_timer_             = ExtraChain::Core::DeadlineTask::create(serial_executor_, [this] {
        if (!stopping_.load(std::memory_order_acquire)) {
            reconnection();
        }
    });
    clear_network_caches_timer_  = ExtraChain::Core::DeadlineTask::create(serial_executor_, [this] {
        if (!stopping_.load(std::memory_order_acquire)) {
            clear_network_caches();
        }
    });
    live_dag_batch_timer_        = ExtraChain::Core::DeadlineTask::create(serial_executor_, [this] {
        if (!stopping_.load(std::memory_order_acquire)) {
            flush_live_dag_batches();
        }
    });
    calculate_traffic_           = CalculateTraffic::get_instance();
    runtime_activity_connection_ = node->runtime_activity_event().subscribe([this](RuntimeActivity activity) {
        if (this->node->runtime_profile() == RuntimeProfile::FullNode) {
            return;
        }

        if (activity == RuntimeActivity::Background) {
            std::vector<std::pair<int, SocketService::Ptr>> active_services;
            {
                auto locked = *connections_;
                for (const auto &service : *locked) {
                    if (!service || !service->is_active()) {
                        continue;
                    }

                    active_services.emplace_back(service->is_constant() ? 1 : 0, service);
                }
            }

            std::stable_sort(active_services.begin(),
                             active_services.end(),
                             [](const auto &left, const auto &right) {
                                 return left.first > right.first;
                             });
            const auto keep_count = this->node->runtime_limits().peer_limit;
            for (std::size_t index = keep_count; index < active_services.size(); ++index) {
                if (active_services[index].second) {
                    active_services[index].second->close_connection();
                }
            }
        }
        schedule_reconnection(activity == RuntimeActivity::Background ? 60000 : 1000);
    });

    process();
}

ExtraChain::Core::NetworkStatus &NetworkService::network_status() noexcept {
    return network_status_;
}

void NetworkService::add_all_services_identifiers_to_message(MessageBody &msg) {
    for (const auto &it : msg.nodes_identifiers_to_ignore_later) {
        msg.nodes_identifiers_to_ignore.emplace(it);
    }
    msg.nodes_identifiers_to_ignore_later.clear();

    msg.nodes_identifiers_to_ignore_later.emplace(node->node_identifier());

    const auto connections = connection_snapshot();
    for (const auto &service : connections) {
        // Only peers we can actually reach. The send loop skips inactive sockets,
        // so listing one here would tell every relay that this peer is already
        // served — and the message would reach it neither directly nor forwarded.
        if (!service->is_active())
            continue;

        std::string ident = service->identifier();

        if (!ident.empty())
            msg.nodes_identifiers_to_ignore_later.emplace(ident);
    }
}

void NetworkService::process() {
    schedule_reconnection(Utils::RECONNECT_INTERVAL);
}

void NetworkService::schedule_reconnection(int delay_ms) {
    if (delay_ms < 0) {
        return;
    }
    reconnect_timer_->schedule_earlier(std::chrono::milliseconds(delay_ms));
}

void NetworkService::go_offline() {
    offline_ = true;
    reconnect_timer_->cancel();
    live_dag_batch_timer_->cancel();
    live_dag_peer_queues_.clear();
    {
        auto reconnectionsLocked = *reconnections_to_identifier_;
        reconnectionsLocked->clear();
    }
    const auto connections = connection_snapshot();
    for (const auto &connection : connections) {
        connection->close_connection();
    }
    eWarning("[NetworkService] offline mode: all connections closed, reconnects disabled");
}

bool NetworkService::is_own_address(const std::string &ip) const {
    if (ip.empty()) {
        return false;
    }
    boost::system::error_code error;
    const auto                target = boost::asio::ip::make_address(ip, error);
    if (error) {
        return false;
    }
    const auto address = target.to_string();
    if (target.is_loopback()) {
        return !node->bind_address().empty() && address == node->bind_address();
    }
    return !local_ip_.empty() && address == local_ip_;
}

void NetworkService::set_avoided_peers(const std::set<std::string> &ips) {
    {
        std::lock_guard lock(avoided_peers_mutex_);
        avoided_peers_ = ips;
    }
    if (ips.empty()) {
        return;
    }
    dispatch_serial([this] {
        for (const auto &connection : connection_snapshot()) {
            if (!connection->is_closed() && is_avoided_peer(connection->ip())) {
                eLog("[Network] Dropping the link to {}: it is kept away", connection->ip());
                connection->close_connection();
            }
        }
    });
}

void NetworkService::allow_custom_for_restricted_peers(bool allowed) {
    restricted_custom_.store(allowed, std::memory_order_relaxed);
}

bool NetworkService::restricted_message_allowed(MessageType type, MessageStatus status, bool incoming) const {
    if (type == MessageType::Custom)
        return restricted_custom_.load(std::memory_order_relaxed);
    return Network::restricted_peer_message_allowed(type, status, incoming);
}

bool NetworkService::is_avoided_peer(const std::string &ip) const {
    std::lock_guard lock(avoided_peers_mutex_);
    return avoided_peers_.contains(ip);
}

void NetworkService::reconnection() {
    if (offline_) {
        return;
    }
    if (node->account_controller()->empty()) {
        schedule_reconnection(30000);
        return;
    }

    const auto                      now = Utils::current_date_ms();
    std::set<std::string>           connected_identifiers;
    std::set<Network::PeerEndpoint> dialed;
    int                             open_connections = 0;
    for (const auto &connection : connection_snapshot()) {
        if (connection->is_closed()) {
            continue;
        }
        if (!connection->is_active() && now - connection->timestamp() >= 30000) {
            connection->close_connection();
            continue;
        }
        ++open_connections;
        if (connection->is_active()) {
            connected_identifiers.insert(connection->identifier());
        }
        if (connection->direction() == SocketDirection::Outgoing) {
            dialed.insert({ connection->ip(), connection->port() });
        }
    }

    if (address_book_.tried_count() + address_book_.new_count() == 0) {
        for (const auto &seed : seed_addresses_) {
            // A seed is this node's own setting: the checks of a peer's word dropped one like 127.0.0.1:17600
            const auto endpoint = Network::parse_endpoint(seed, ExtraChain::Core::DefaultPeerPort);
            if (endpoint.has_value()) {
                address_book_.learned(endpoint.value());
            }
        }
    }

    // After 17 minutes without the network each address waited up to 11 minutes for its next attempt, also after a
    // restart: a phone that opened the application saw nobody
    const bool alone = connected_identifiers.empty();
    if (alone && !alone_) {
        address_book_.forget_waits();
    }
    alone_ = alone;

    int free_slots = max_connections() - open_connections;
    for (const auto &endpoint :
         address_book_.due(Network::AddressBook::MaximumTried + Network::AddressBook::MaximumNew, now)) {
        if (free_slots <= 0) {
            break;
        }
        const bool own_endpoint =
            endpoint.port == ws_port_ && (is_confirmed_public_ip(endpoint.host) || is_own_address(endpoint.host));
        if (own_endpoint || dialed.contains(endpoint) || failed_ips_.contains(endpoint.host)
            || is_avoided_peer(endpoint.host)) {
            continue;
        }
        const auto entry = address_book_.find(endpoint);
        if (entry.has_value() && !entry.value().identifier.empty()
            && connected_identifiers.contains(entry.value().identifier)) {
            continue;
        }
        address_book_.attempted(endpoint, now, alone);
        request_endpoint(endpoint.host, endpoint.port);
        --free_slots;
    }
    address_book_.save();
    schedule_reconnection(node->runtime_activity() == RuntimeActivity::Background ? 60000 : 30000);
}

void NetworkService::reconnect_now() {
    dispatch_serial([this] {
        // The attempts during the change have failed, and each address waited 30 seconds after it
        if (std::ranges::none_of(connection_snapshot(), [](const auto &connection) {
                return !connection->is_closed() && connection->is_active();
            })) {
            address_book_.forget_waits();
        }
        reconnection();
    });
}

void NetworkService::learn_address(std::string_view listed, std::string_view sender_ip) {
    const auto endpoint = Network::parse_endpoint(listed, ExtraChain::Core::DefaultPeerPort);
    if (!endpoint.has_value() || failed_ips_.contains(endpoint.value().host)
        || (listed != sender_ip && !is_ip_literal(endpoint.value().host))
        || (Network::is_loopback(endpoint.value().host) && !Network::is_loopback(sender_ip))) {
        return;
    }
    address_book_.learned(endpoint.value());
}

void NetworkService::connectWsService(const std::shared_ptr<WebSocketService> &service, bool requestListNodes) {
    (void)requestListNodes;
    service->on_error = [this](SocketService::Ptr,
                               Network::SocketServiceError error,
                               const std::string          &error_data,
                               const std::string          &ip,
                               const std::string          &identifier,
                               SocketDirection             direction) {
        dispatch_serial([this, error, error_data, ip, identifier, direction] {
            socket_error(error, error_data, ip, identifier, direction);
        });
    };
    service->on_disconnected = [this](SocketService::Ptr disconnected) {
        const std::weak_ptr<SocketService> weak = disconnected;
        dispatch_serial([this, weak] {
            const auto connection = weak.lock();
            if (connection) {
                remove_socket_connection(connection);
            }
        });
    };
    service->on_activated = [this](SocketService::Ptr activated) {
        const std::weak_ptr<SocketService> weak = activated;
        dispatch_serial([this, weak] {
            const auto activated = weak.lock();
            if (!activated) {
                return;
            }
            if (is_avoided_peer(activated->ip())) {
                eLog("[Network] Dropping the link to {}: it is kept away", activated->ip());
                activated->close_connection();
                return;
            }
            check_connections_status();
            // The mode can change between the handshake and here
            announce_chain_mode();
            socket_activated_event_.publish(activated->ip(), activated->identifier());
            socket_ready_event_.publish();

            if ((activated->mode() == SocketMode::Full || activated->peer_meta().update_required)
                && activated->direction() == SocketDirection::Outgoing) {
                // Only a completed outbound handshake proves a listening endpoint.
                // An accepted socket's remote port is an ephemeral client port.
                address_book_.succeeded({ activated->ip(), activated->port() },
                                        activated->identifier(),
                                        Utils::current_date_ms());
                address_book_.save();
            }
        });
    };
    service->on_message = [this](SocketService::Ptr              socket,
                                 SocketService::ReceivedMessage &message,
                                 std::string                     ip,
                                 std::string                     identifier) {
        if (stopping_.load(std::memory_order_acquire)) {
            socket->close_connection();
            return true;
        }
        if (!message.reservation)
            message.reservation = incoming_budget_.reserve_waiting(identifier, message.data.size());
        // Two peers could fill the shared budget, and every other one was dropped with its next frame: it waits
        // now
        if (!message.reservation && incoming_budget_.has_share(identifier, message.data.size()))
            return false;
        if (!message.reservation) {
            eWarning("[Network] Inbound byte or waiting-frame budget exhausted for {}: message={} bytes",
                     identifier,
                     message.data.size());
            socket->close_connection();
            return true;
        }
        if (!message.reservation->try_start())
            return false;
        dispatch_serial([this,
                         ticket     = std::move(message.reservation),
                         message    = std::move(message.data),
                         ip         = std::move(ip),
                         identifier = std::move(identifier)] {
            if (!ticket->stopped())
                message_received(message, ip, identifier);
        });
        return true;
    };
    service->on_share_connections = [this](SocketService::Ptr                         sender,
                                           const std::set<SocketService::SocketPair> &connections) {
        dispatch_serial([this, sender_ip = sender ? sender->ip() : std::string {}, connections] {
            for (const auto &[listed, identifier] : connections) {
                if (identifier != node->node_identifier()) {
                    learn_address(listed, sender_ip);
                }
            }
            schedule_reconnection(0);
        });
    };

    auto locked = *connections_;
    locked->insert(service);
}

void NetworkService::disconnect_peer(std::string identifier) {
    if (identifier.empty()) {
        eFatal("Try remove with empty identifier");
    }
    dispatch_serial([this, identifier = std::move(identifier)] {
        const auto         connections = connection_snapshot();
        SocketService::Ptr target;
        for (const auto &connection : connections) {
            if (connection->identifier() == identifier) {
                target = connection;
                break;
            }
        }
        if (target != nullptr) {
            target->close_connection();
        }
    });
}

void NetworkService::request_connection(std::string       ip,
                                        Network::Protocol protocol,
                                        bool              request,
                                        bool              is_constant,
                                        bool              is_light) {
    dispatch_serial([this,
                     ip = ExtraChain::Core::peer_address(Utils::trim(ip)),
                     protocol,
                     request,
                     is_constant,
                     is_light]() mutable {
        check_port(std::move(ip), protocol, request, is_constant, is_light);
    });
}

void NetworkService::check_port(std::string       ip,
                                Network::Protocol protocol,
                                bool              request,
                                bool              is_constant,
                                bool              is_light) {
    if (offline_ || is_avoided_peer(ip)) {
        return;
    }
    // Limit already reached — no need for new probes (the app used to handshake the entire
    // node list, killing dozens of excess sockets right after creation).
    if (active_connections_count() >= Network::maxConnections) {
        return;
    }

    // Also cap in-flight candidates, but with headroom: not all nodes hold the network's DFS
    // data, so too narrow a search leaves us with neighbours lacking the needed files
    // (normal responses become Unknown, and files don't download).
    static std::atomic_int pending_probes { 0 };
    if (pending_probes.load() + active_connections_count() >= Network::maxConnections * 5) {
        return;
    }
    pending_probes.fetch_add(1);
    struct PendingProbe final {
        explicit PendingProbe(std::atomic_int &value)
            : count(&value) {
        }
        PendingProbe(const PendingProbe &)            = delete;
        PendingProbe &operator=(const PendingProbe &) = delete;

        ~PendingProbe() {
            count->fetch_sub(1, std::memory_order_acq_rel);
        }

        std::atomic_int *count;
    };
    const auto pending_probe = std::make_shared<PendingProbe>(pending_probes);

    network_runtime_->async_probe(ip,
                                  ws_port_,
                                  std::chrono::seconds(3),
                                  [this,
                                   ip = std::move(ip),
                                   protocol,
                                   request,
                                   is_constant,
                                   is_light,
                                   pending_probe](bool connected, std::string) {
                                      if (!connected) {
                                          return;
                                      }
                                      dispatch_serial([this, ip, protocol, request, is_constant, is_light] {
                                          connect_node(ip, protocol, request, is_constant, is_light);
                                      });
                                  });
}

NetworkService::~NetworkService() {
    prepare_shutdown();
    network_runtime_->stop();
}

void NetworkService::prepare_shutdown() {
    incoming_budget_.stop();
    if (stopping_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    runtime_activity_connection_.disconnect();
    network_status_connection_.disconnect();

    eLog("[NetworkService] Finish him with {} connections", connections_->size());

    // Messages still being handled re-armed the two-minute cache cleanup after a plain cancel,
    // which kept the runtime from stopping for up to two minutes.
    reconnect_timer_->stop();
    clear_network_caches_timer_->stop();
    live_dag_batch_timer_->stop();
    network_runtime_->stop_listening();

    std::set<SocketService::Ptr> copied;
    {
        auto connectionsLocked = *connections_;
        copied                 = **connections_;
    }

    for (const auto &connection : copied) {
        // Socket callbacks remain immutable while socket threads can read them.
        // dispatch_serial drops callbacks after stopping_; the runtime joins
        // its workers before this service and its queues are destroyed.
        connection->flush();
        connection->close_connection();
    }
    const auto close_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (const auto &connection : copied) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            close_deadline - std::chrono::steady_clock::now());
        if (!connection->wait_closed(std::max(remaining, std::chrono::milliseconds::zero()))) {
            eWarning("[NetworkService] Timed out while closing {}", connection->ip());
        }
    }
    {
        auto locked = *connections_;
        locked->clear();
    }
}

void NetworkService::check_connections_status() {
    std::unordered_set<std::string> ind_temp;
    // m_reconnectTimer->stop();
    bool       flag        = false;
    int        count       = 0;
    const auto connections = connection_snapshot();
    for (const auto &connection : connections) {
        const auto active = connection->is_active();
        flag              = flag || active;
        if (active) {
            ++count;
            ind_temp.insert(connection->identifier());
        }
    }
    connection_state_event_.publish(flag, count);
}

void NetworkService::start_network() {
    eLog("[NetworkService] Start servers... {}", (ws_port_ == 17593 ? "Network" : "Else"));

    if (node->runtime_profile() == RuntimeProfile::MobileLight) {
        eLog("[NetworkService] Inbound server is disabled for the mobile light profile");
        return;
    }

    if (local_ip_.empty()) {
        eWarning("[NetworkService] Local address is unavailable; listener will use the wildcard address");
    }

    if (!Network::isStartedServer)
        return;

    if (network_runtime_->listening()) {
        return;
    }

    const auto result =
        network_runtime_->listen(ExtraChain::Core::NetworkConfig { .bind_address = node->bind_address(),
                                                                   .port         = ws_port_ },
                                 [this](ExtraChain::Core::NetworkRuntime::Tcp::socket socket) {
                                     boost::system::error_code error;
                                     const auto                endpoint = socket.remote_endpoint(error);
                                     if (error) {
                                         socket.close(error);
                                         return;
                                     }
                                     const auto  ip      = ExtraChain::Core::peer_address(endpoint.address());
                                     std::size_t pending = 0;
                                     std::size_t pending_from_ip = 0;
                                     std::size_t active            = 0;
                                     std::size_t active_from_range = 0;
                                     const auto  block             = address_block(ip);
                                     for (const auto &connection : connection_snapshot()) {
                                         if (connection->is_closed()) {
                                             continue;
                                         }
                                         if (connection->is_active()) {
                                             ++active;
                                             active_from_range += address_block(connection->ip()) == block ? 1 : 0;
                                         } else {
                                             ++pending;
                                             pending_from_ip += address_block(connection->ip()) == block ? 1 : 0;
                                         }
                                     }
                                     // One host took every place with free identities, and the node itself could
                                     // not dial out then. Phones behind one carrier address still fit in a share
                                     const auto limit = static_cast<std::size_t>(std::max(max_connections(), 1));
                                     if (active + limit / 16 >= limit
                                         || active_from_range >= std::max<std::size_t>(limit / 8, 8)
                                         || pending >= MaximumPendingAccepts || pending_from_ip >= 4) {
                                         socket.close(error);
                                         return;
                                     }

                                     auto service = WebSocketService::from_accepted(*network_runtime_,
                                                                                    std::move(socket),
                                                                                    *this);
                                     service->set_direction(SocketDirection::Incoming);
                                     connectWsService(service);
                                     network_runtime_->spawn(service->run(true));
                                 });
    if (!result.has_value()) {
        eWarning("[NetworkService] Can't listen on port {}: {}", ws_port_, result.error());
        return;
    }

    eLog("[WS] Start listening on port {}", ws_port_);
}

boost::asio::awaitable<void> NetworkService::connect_websocket(std::string   ip,
                                                               std::uint16_t port,
                                                               bool          request_list_nodes,
                                                               bool          is_constant,
                                                               bool          is_light) {
    auto result = co_await WebSocketService::connect(*network_runtime_, ip, port, *this, is_constant, is_light);
    if (stopping_.load(std::memory_order_acquire)) {
        co_return;
    }
    if (!result.has_value()) {
        const auto detail = result.error();
        dispatch_serial([this, ip = std::move(ip), detail] {
            socket_error(Network::SocketServiceError::Unknown, detail, ip, {}, SocketDirection::Outgoing);
        });
        co_return;
    }

    auto service = std::move(result.value());
    service->set_direction(SocketDirection::Outgoing);
    connectWsService(service, request_list_nodes);
    dispatch_serial([this, ip, port] {
        reconnections_to_identifier_
            ->emplace(NetworkReconnect { .ip = ip, .port = port, .protocol = Network::Protocol::WebSocket }, "");
    });
    co_await service->run(false);
}

void NetworkService::connect_node(std::string       ip,
                                  Network::Protocol protocol,
                                  bool              request,
                                  bool              is_constant,
                                  bool              is_light) {
    if (active_connections_count() >= max_connections()) {
        if (is_constant && !remove_one_connection()) {
            eLog("[NetworkService] Can't connect because the maximum number of connections");
            return;
        }
    }

    if (ip.empty()) {
        return;
    }

    const std::uint16_t port = (protocol == Network::Protocol::WebSocket ? ws_port_ : 0);
    eLog("[NetworkService] Connect to {}, protocol: {}, port: {}", ip, Utils::enum_value_name(protocol), port);

    using Network::Protocol;
    switch (protocol) {
    case Protocol::Udp:
        break;
    case Protocol::WebSocket:
        connect_to_websocket(std::move(ip), port, request, is_constant, is_light);
        break;
    case Protocol::Undefined:
        eFatal("Undefined connectToNode");
    }
}

void NetworkService::request_endpoint(std::string   ip,
                                      std::uint16_t port,
                                      bool          request_list_nodes,
                                      bool          is_constant,
                                      bool          is_light) {
    dispatch_serial([this,
                     ip = ExtraChain::Core::peer_address(Utils::trim(ip)),
                     port,
                     request_list_nodes,
                     is_constant,
                     is_light]() mutable {
        if (ip.empty() || port == 0) {
            eWarning("[NetworkService] Invalid endpoint {}:{}", ip, port);
            return;
        }
        if (active_connections_count() >= Network::maxConnections && (!is_constant || !remove_one_connection())) {
            eWarning("[NetworkService] Can't connect to {}:{}: maximum connections reached", ip, port);
            return;
        }
        eLog("[NetworkService] Connect to endpoint {}:{}", ip, port);
        connect_to_websocket(std::move(ip), port, request_list_nodes, is_constant, is_light);
    });
}

namespace {
    constexpr std::uint64_t HandshakeGraceMs = 15000;
} // namespace

void NetworkService::connect_to_websocket(std::string   ip,
                                          std::uint16_t port,
                                          bool          request_list_nodes,
                                          bool          is_constant,
                                          bool          is_light) {
    if (ip.empty()) {
        return;
    }
    if (is_avoided_peer(ip)) {
        eLog("[NetworkService] Skip {}: it is kept away", ip);
        return;
    }

    const auto                      connections = connection_snapshot();
    std::vector<SocketService::Ptr> to_close;
    for (const auto &connection : connections) {
        if (connection->direction() == SocketDirection::Outgoing && connection->ip() == ip
            && connection->port() == port) {
            if (connection->is_active()) {
                return;
            }
            if (!connection->is_closed()) {
                // A link still shaking hands: a second dial used to cut it off in the middle of the key exchange.
                // Only one that has hung there is replaced
                const auto now = static_cast<std::uint64_t>(Utils::current_date_ms());
                if (connection->timestamp() <= now && now < connection->timestamp() + HandshakeGraceMs) {
                    return;
                }
                to_close.push_back(connection);
            }
        }
    }
    for (const auto &el : to_close) {
        el->close_connection();
    }

    network_runtime_->spawn(connect_websocket(std::move(ip), port, request_list_nodes, is_constant, is_light));
}

void NetworkService::clear_network_caches() {
    const auto now = std::chrono::steady_clock::now();
    {
        auto network_forwarded_messages_locked = *forwarded_messages_;
        for (auto it = network_forwarded_messages_locked->begin();
             it != network_forwarded_messages_locked->end();) {
            if (now - it->second.second >= std::chrono::minutes(2)) {
                it = network_forwarded_messages_locked->erase(it);
            } else
                ++it;
        }
    }

    {
        auto messages_locked = *messages_;
        for (auto it = messages_locked->begin(); it != messages_locked->end();) {
            if (now - it->second.second >= std::chrono::minutes(2)) {
                // eTemp("MessageID erased: {}", it->first);
                it = messages_locked->erase(it);
            } else
                ++it;
        }
    }

    {
        for (auto it = msg_hash_list_.begin(); it != msg_hash_list_.end();) {
            if (now - it->second.second >= std::chrono::minutes(2)) {
                it = msg_hash_list_.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (!forwarded_messages_->empty() || !messages_->empty() || !msg_hash_list_.empty()) {
        schedule_cache_cleanup();
    }
}

void NetworkService::schedule_cache_cleanup() {
    if (!clear_network_caches_timer_->active()) {
        clear_network_caches_timer_->schedule_after(std::chrono::minutes(2));
    }
}

NetworkService::PriorityScope::PriorityScope(SocketService::Priority priority)
    : previous_(priority_override) {
    priority_override = priority;
}

NetworkService::PriorityScope::~PriorityScope() {
    priority_override = previous_;
}

bool NetworkService::send_message_checker(MessageType      type,
                                          SendMode         send_mode,
                                          MessageStatus    status,
                                          const Responder &responder) {
    if (/*send_mode != SendMode::Broadcast && */ status == MessageStatus::Response
        && responder.message_id().empty() && responder.identifiers().empty()) {
        eCritical("[Network] Send message error: empty message id or receiver identifiers for response message");
        return false;
    }
    if (!node) {
        eCritical("[Network] Send message error: accountController is bye 1!");
        return false;
    }
    if (!node->account_controller()) {
        eCritical("[Network] Send message error: accountController is bye 2!");
        return false;
    }
    if (node->account_controller()->empty()) {
        eCritical("[Network] Send message error: accountController is empty!");
        return false;
    }
    if (/*send_mode != SendMode::Broadcast && */ status == MessageStatus::Response
        && send_mode != SendMode::Focused) {
        eWarning(
            "[Network] Send message warning: incorrect type send for response message, set to focused, "
            "type: "
            "{}",
            type);
        send_mode = SendMode::Focused;
    }

    return true;
}

std::string NetworkService::send_response(const std::string &data_serialized,
                                          MessageType        type,
                                          SendMode           send_mode,
                                          MessageStatus      status,
                                          const Responder   &responder) {
    if (!send_message_checker(type, send_mode, status, responder)) {
        return {};
    }
    return send_message_send(data_serialized, type, send_mode, status, responder);
}

std::string NetworkService::send_message_send(const std::string &data_serialized,
                                              const std::string &data_serialized_legacy,
                                              MessageType        type,
                                              SendMode           send_mode,
                                              MessageStatus      status,
                                              const Responder   &responder) {
    if (!is_shadow_start(type) && node->consensus() != nullptr && node->consensus()->waiting_for_start()) {
        return {};
    }
    if (is_shadow_start(type)) {
        if (!valid_shadow_start(type, send_mode, status, data_serialized)
            || (!data_serialized_legacy.empty()
                && !valid_shadow_start(type, send_mode, status, data_serialized_legacy))
            || responder.identifiers().size() != 1
            || (status == MessageStatus::Response && (responder.message_id().empty() || !local_keeps_chain()))) {
            return {};
        }
        const auto &identifier = *responder.identifiers().begin();
        const auto  meta       = peer_meta_for(identifier);
        if (!meta.has_value() || !meta.value().supports_shadow_start()
            || !peer_matches_network(meta.value(), local_network_id())
            || (status == MessageStatus::Request && !peer_keeps_chain(identifier))) {
            return {};
        }
    }
    auto &main_actor = node->account_controller()->system_actor();

    // Build two parallel outer envelopes: canonical (decimal wire) and legacy (hex wire).
    // Outer MessageBody carries the inner payload as-is plus signature; it has to be
    // built and signed separately per variant so the signed hash matches the bytes
    // that actually hit the network.
    MessageBody message        = make_init_message(data_serialized,
                                            send_mode,
                                            type,
                                            status,
                                            main_actor.id(),
                                            responder.message_id(),
                                            node->node_identifier());
    const bool  legacy_needed  = !data_serialized_legacy.empty();
    MessageBody message_legacy = message;
    if (legacy_needed)
        message_legacy.data = data_serialized_legacy;

    if (send_mode == SendMode::Broadcast) {
        this->add_all_services_identifiers_to_message(message);
        // Reuse broadcast identifiers in the legacy envelope.
        message_legacy.nodes_identifiers_to_ignore = message.nodes_identifiers_to_ignore;
    }

    auto sign_envelope = [&main_actor](MessageBody &m) -> std::optional<std::string> {
        auto serialized      = m.serialize();
        auto serialized_hash = m.calculate_hash();
        auto sign_result     = main_actor.key().sign(ByteArray(serialized_hash).toBytes());
        if (!sign_result.has_value())
            return std::nullopt;
        auto sign = ByteArray(sign_result.value()).toString();
        return serialized + sign;
    };

    auto canonical_blob = sign_envelope(message);
    auto legacy_blob    = legacy_needed ? sign_envelope(message_legacy) : canonical_blob;
    if (!canonical_blob.has_value() || !legacy_blob.has_value()) {
        return "";
    }

    std::string to_message_id = responder.message_id();
    std::string receiver_identifier;
    if (!to_message_id.empty()) {
        auto messages_locked = *messages_;
        if (messages_locked->count(to_message_id)) {
            receiver_identifier = messages_locked->at(to_message_id).first;
        }
    }

    if (!responder.identifiers().empty()) {
        receiver_identifier = *responder.identifiers().begin();
    }

#ifndef NDEBUG
    if (Network::networkDebug) {
        auto                   serialized   = message.serialize();
        msgpack::object_handle oh           = msgpack::unpack(serialized.data(),
                                                    serialized.size(),
                                                    nullptr,
                                                    nullptr,
                                                    MessagePack::unpack_limits(serialized.size()));
        msgpack::object        deserialized = oh.get();
        eLog("[Network Message] Send: type {}, status {}, id {}, type send {}, body: {}",
             message.message_type,
             message.status,
             message.message_id,
             send_mode,
             (std::stringstream() << deserialized).str());
    }
#endif

    const auto send_to = [&](const std::string &identifier) {
        send_message_connections(canonical_blob.value(),
                                 legacy_blob.value(),
                                 message,
                                 send_mode,
                                 identifier,
                                 type,
                                 status);
    };
    if (send_mode == SendMode::Focused && !responder.identifiers().empty()) {
        for (const auto &identifier : responder.identifiers()) {
            send_to(identifier);
        }
    } else {
        send_to(receiver_identifier);
    }

    return message.message_id;
}

bool NetworkService::needs_legacy_payload(SendMode send_mode, const Responder &responder) const {
    if (WireFormat::wire() == WireFormat::Mode::Legacy)
        return false;

    std::string focused_identifier;
    if (!responder.identifiers().empty()) {
        focused_identifier = *responder.identifiers().begin();
    } else if (!responder.message_id().empty()) {
        auto messages_locked = *messages_;
        auto found           = messages_locked->find(responder.message_id());
        if (found != messages_locked->end())
            focused_identifier = found->second.first;
    }

    const auto connections = connection_snapshot();
    for (const auto &service : connections) {
        if (service == nullptr || !service->is_active())
            continue;
        if (send_mode == SendMode::Focused) {
            const bool selected = responder.identifiers().empty()
                                      ? service->identifier() == focused_identifier
                                      : responder.identifiers().contains(service->identifier());
            if (!selected) {
                continue;
            }
        }
        if (service->peer_meta().is_legacy_dag())
            return true;
    }
    return false;
}

void NetworkService::send_message_connections(const std::string &serialized_message,
                                              const std::string &serialized_message_legacy,
                                              const MessageBody &non_serialized_message,
                                              SendMode           send_mode,
                                              const std::string &receiver_identifier,
                                              MessageType        message_type,
                                              MessageStatus      status_info,
                                              PeerSelection      peer_selection) {
    if (!is_shadow_start(message_type) && node->consensus() != nullptr && node->consensus()->waiting_for_start()) {
        return;
    }
    if (!is_active_connection_exists()) {
        // Cache canonical payload — if connection later comes back, peer version is unknown.
        if (!is_shadow_start(message_type)) {
            save_to_cache(serialized_message, send_mode, receiver_identifier);
        }
        return;
    }

    auto payload_for = [&](const SocketService::Ptr &s) -> const std::string & {
        return s->peer_meta().is_legacy_dag() ? serialized_message_legacy : serialized_message;
    };

    static auto is_send_check = [](const SendMode    &type_send,
                                   const std::string &receiver_identifier,
                                   const std::string &socket_identifier,
                                   const MessageBody &package) {
        switch (type_send) {
        case SendMode::Except:
            return socket_identifier != receiver_identifier;
        case SendMode::Focused:
            return socket_identifier == receiver_identifier;
        case SendMode::Neighbours:
            return true;
        case SendMode::Broadcast: {
            bool res = !package.nodes_identifiers_to_ignore.contains(socket_identifier);

            if (res) {
                // eTemp("[Network] Broadcast further to socket: {}", socket_identifier);
            }
            return res;
        }
        default:
            return false;
        }
    };

    SocketService::Priority priority = SocketService::Priority::Normal;

    if (message_type == MessageType::DfsFileExistNotification || message_type == MessageType::DfsFileFragment
        || message_type == MessageType::Actors || message_type == MessageType::DfsSyncDirRows
        || message_type == MessageType::DfsSyncDigest || message_type == MessageType::DfsSyncDigestReply
        || message_type == MessageType::DfsVectorSyncReply || message_type == MessageType::DfsHeldVectors
        || (message_type == MessageType::DagLightData
            && non_serialized_message.status == MessageStatus::Response)) {
        // The digest reply must not overtake the rows it announces (#75): same lane.
        priority = SocketService::Priority::Low;
    }

    const bool high_priority_dag_sync =
        message_type == MessageType::DagSections
        || (message_type == MessageType::DagLightData && non_serialized_message.status == MessageStatus::Request)
        || message_type == MessageType::DagFileSections || message_type == MessageType::DagPackData
        || message_type == MessageType::DagCacheSnapshotData;
    const bool high_priority_shadow =
        message_type == MessageType::ConsensusChallenge || message_type == MessageType::ConsensusAuthentication
        || message_type == MessageType::ConsensusProposal || message_type == MessageType::ConsensusVote
        || message_type == MessageType::ConsensusCertificate || message_type == MessageType::ConsensusTimeoutVote
        || message_type == MessageType::ConsensusTimeoutCertificate
        || message_type == MessageType::ConsensusBatchRequest || message_type == MessageType::ConsensusSyncRequest
        || message_type == MessageType::ConsensusIntentOffer || message_type == MessageType::ConsensusIntentRequest
        || message_type == MessageType::ConsensusRelayOffer || message_type == MessageType::ConsensusRelayRequest;
    const bool high_priority_shadow_control =
        message_type == MessageType::ConsensusBootstrapRequest || message_type == MessageType::ConsensusRecovery
        || message_type == MessageType::ConsensusStartRequest
        || (message_type == MessageType::ConsensusRelay && non_serialized_message.data.size() <= 1024 * 1024);
    if (message_type == MessageType::NewActor || message_type == MessageType::DagTransactionResult
        || message_type == MessageType::DagIntervalHash || message_type == MessageType::DagSyncLastInfo
        || message_type == MessageType::DagControlRangeRequest
        || message_type == MessageType::DagControlRangeResponse || message_type == MessageType::DagPackList
        || message_type == MessageType::DagPackRequest || message_type == MessageType::DagCacheSnapshotRequest
        || message_type == MessageType::TokenMigrationReadiness || high_priority_dag_sync || high_priority_shadow
        || high_priority_shadow_control) {
        priority = SocketService::Priority::High;
    }
    if (priority_override.has_value())
        priority = priority_override.value();

    const auto connections = connection_snapshot();

    const bool packable = Network::can_shrink(non_serialized_message.message_type);
    const auto deliver  = [&](const SocketService::Ptr &service) {
        const std::string &payload = payload_for(service);
        if (!packable) {
            service->send_message(payload, priority);
            return;
        }
        service->send_packable_message(std::span(reinterpret_cast<const std::uint8_t *>(payload.data()),
                                                 payload.size()),
                                       priority);
    };

    const auto network_id = local_network_id();
    if (send_mode == SendMode::NeighboursRandom || send_mode == SendMode::OneNeighbourRandom) {
        std::vector<SocketService::Ptr> active_identifiers;
        const int                       randoms = send_mode == SendMode::NeighboursRandom ? 3 : 1;

        for (const auto &service : connections) {
            if (service->is_active() && peer_matches_network(service->peer_meta(), network_id)
                && (!service->peer_meta().update_required
                    || restricted_message_allowed(message_type, non_serialized_message.status, false))) {
                active_identifiers.push_back(service);
            }
        }

        if (active_identifiers.empty()) {
            return;
        }

        auto indexes = Utils::random_indices<3>(active_identifiers.size());
        if (send_mode == SendMode::NeighboursRandom && active_identifiers.size() > 3) {

            for (int index : indexes) {
                deliver(active_identifiers[index]);
            }

            return;
        }

        if (send_mode == SendMode::OneNeighbourRandom) {
            deliver(active_identifiers[indexes[0]]);
        }
    }

    if (serialized_message.size() > 10000
        && (non_serialized_message.message_type != MessageType::DfsFileExistNotification
            && non_serialized_message.message_type != MessageType::DfsFileFragment)) {
        eTemp("Message: BIG {} {}", serialized_message.size(), non_serialized_message.message_type);
    }

    TIMER_START(kkk)

    const bool apply_live_dag_backpressure =
        (message_type == MessageType::DagTransaction || message_type == MessageType::DagTransactionBatch)
        && send_mode != SendMode::Focused;
    const bool migration_protocol = message_type == MessageType::DagTransaction
                                    && is_migration_protocol_transaction(non_serialized_message.data);

    int skipped_inactive = 0;
    int skipped_light    = 0;
    int sent_to          = 0;

    for (const auto &service : connections) {
        if (!service->is_active()) {
            ++skipped_inactive;
            continue;
        }
        if (!peer_matches_network(service->peer_meta(), network_id)
            || (is_shadow_start(message_type)
                && (!service->peer_meta().supports_shadow_start()
                    || (status_info == MessageStatus::Request && !service->keeps_chain())))) {
            continue;
        }
        if (service->peer_meta().update_required
            && !restricted_message_allowed(message_type, non_serialized_message.status, false))
            continue;

        // A peer awaiting an update is held to a light socket, yet the host may still address it with Custom
        const bool restricted_custom = message_type == MessageType::Custom && service->peer_meta().update_required
                                       && restricted_custom_.load(std::memory_order_relaxed);
        // A light client learns a new wallet from this broadcast only: without it a transfer to a wallet
        // registered after the client started was refused as to an unknown user
        const bool new_actor = message_type == MessageType::NewActor;
        if (service->mode() == SocketMode::Light && send_mode != SendMode::Focused && !restricted_custom
            && !new_actor) {
            ++skipped_light;
            continue;
        }
        if (!service->keeps_chain() && send_mode != SendMode::Focused
            && (message_type == MessageType::ConsensusIntent || message_type == MessageType::DagIntervalHash
                || message_type == MessageType::DagTransaction)) {
            ++skipped_light;
            continue;
        }

        if (peer_selection == PeerSelection::LegacyDag && !service->peer_meta().is_legacy_dag()) {
            continue;
        }
        if (migration_protocol && !service->peer_meta().supports_token_migration()) {
            continue;
        }

        bool send_checked =
            is_send_check(send_mode, receiver_identifier, service->identifier(), non_serialized_message);
        if (send_mode == SendMode::Broadcast && !receiver_identifier.empty()) {
            send_checked = send_checked && service->identifier() == receiver_identifier;
        }

        if (send_checked) {
            // A peer can recover a skipped live transaction through verified DAG sync.
            // Keep its socket queue available for control messages and sync data.
            if (apply_live_dag_backpressure
                && (service->pending_bytes() >= LIVE_DAG_QUEUE_MAX_BYTES
                    || service->queue_size() >= LIVE_DAG_QUEUE_MAX_MESSAGES)) {
                eWarning("[Network] Live DAG backpressure: dropping {} to {} (pending {} bytes, {} queued)",
                         message_type,
                         service->ip(),
                         service->pending_bytes(),
                         service->queue_size());
                continue;
            }

            calculate_traffic_->add_bytes_sent(service->ip(), payload_for(service).size());
            deliver(service);
            ++sent_to;
            if (send_mode == SendMode::Focused) {
                break;
            }
        }
    }
    // Consensus liveness depends on these messages actually leaving the node;
    // a silent skip here has produced week-long ghost hunts. Name the outcome
    // whenever a consensus-class message misses anyone it should have reached.
    if ((message_type == MessageType::ConsensusProposal || message_type == MessageType::ConsensusCertificate
         || message_type == MessageType::ConsensusVote || message_type == MessageType::ConsensusTimeoutVote
         || message_type == MessageType::ConsensusTimeoutCertificate)
        && (sent_to == 0 || skipped_inactive > 0)) {
        eWarning("[Network] {} delivery: sent_to={} skipped_inactive={} skipped_light={} mode={} receiver={}",
                 message_type,
                 sent_to,
                 skipped_inactive,
                 skipped_light,
                 static_cast<int>(send_mode),
                 receiver_identifier.empty() ? "-" : receiver_identifier.substr(0, 12));
    }

    if (send_mode == SendMode::Focused && sent_to == 0) {
        std::optional<std::size_t> report;
        {
            std::lock_guard lock(unreached_mutex_);
            auto           &entry = unreached_[message_type];
            const auto      now   = std::chrono::steady_clock::now();
            if (now - entry.first >= std::chrono::seconds(10)) {
                report = entry.second;
                entry  = { now, 0 };
            } else {
                ++entry.second;
            }
        }
        // A phone that turns its VPN on closes the links in the middle of an exchange: usual, so no warning
        if (report.has_value() && report.value() == 0) {
            eInfo("[Network] Focused {} reached no connected target", message_type);
        } else if (report.has_value()) {
            eInfo("[Network] Focused {} reached no connected target ({} more since the last line)",
                  message_type,
                  report.value());
        }
    }
    if (message_type == MessageType::DagTransaction && sent_to == 0) {
        // Distinguish the two cases, because only one of them is a loss.
        //
        // A *relay* reaching nobody is normal: `nodes_identifiers_to_ignore` carries
        // "already delivered", so once every neighbour has the message there is
        // correctly nobody left to forward it to.
        //
        // Our *own* transaction reaching nobody is a silent loss. A locally created
        // transaction is not written to our chain when we send it — it waits in
        // `sended_transactions_` until a peer answers DagTransactionResult, and only
        // then is it saved (dag.cpp: network_transaction_result). If it left the node
        // for no one, that answer can never arrive: the transaction is gone, with no
        // rejection and no retry.
        // Only a locally created transaction is worth a line here: it is not written to
        // our chain when sent, it waits in `sended_transactions_` for a peer's
        // DagTransactionResult and is saved only then. Leaving the node for no one means
        // that answer can never arrive — a silent loss with no rejection and no retry.
        //
        // A relay reaching nobody is the normal end of a broadcast:
        // `nodes_identifiers_to_ignore` means "already delivered", so an empty result
        // just says every neighbour already has it. Measured: 1036 of 1036 such cases in
        // one run were relays. Counting them as losses is what made this look alarming.
        if (non_serialized_message.nodes_identifiers_to_ignore.empty()) {
            std::string peers;
            for (const auto &service : connections) {
                peers += service->identifier().substr(0, 6) + " ";
            }
            eCritical(
                "[Network] Own transaction reached nobody — it can never be approved: "
                "{} connections, {} inactive, {} light, peers=[{}]",
                connections.size(),
                skipped_inactive,
                skipped_light,
                peers);
        }
    }

    const auto k =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - kkk).count();
    if (k > 5) {
        eLog("____ send {} ms {}", k, message_type);
    }
}

bool NetworkService::remember_live_dag_hash(const std::string &hash) {
    std::lock_guard lock(recent_dag_hashes_mutex_);
    if (!recent_dag_hashes_.insert(hash).second)
        return false;
    recent_dag_hash_order_.push_back(hash);
    const auto limit = node->runtime_limits().cached_transactions;
    while (recent_dag_hash_order_.size() > limit) {
        recent_dag_hashes_.erase(recent_dag_hash_order_.front());
        recent_dag_hash_order_.pop_front();
    }
    return true;
}

void NetworkService::forget_live_dag_hash(const std::string &hash) {
    std::lock_guard lock(recent_dag_hashes_mutex_);
    recent_dag_hashes_.erase(hash);
    std::erase(recent_dag_hash_order_, hash);
}

void NetworkService::queue_live_dag_transaction(const Transaction                     &transaction,
                                                const std::string                     &source_identifier,
                                                const std::unordered_set<std::string> &ignored_identifiers) {
    dispatch_serial([this, transaction, source_identifier, ignored_identifiers] {
        queue_live_dag_transaction_serial(transaction, source_identifier, ignored_identifiers);
    });
}

void NetworkService::queue_live_dag_transaction_serial(Transaction                     transaction,
                                                       std::string                     source_identifier,
                                                       std::unordered_set<std::string> ignored_identifiers) {
    std::size_t serialized_size = 0;
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        serialized_size = MessagePack::serialize(transaction).size();
    }
    if (serialized_size > LIVE_DAG_BATCH_MAX_BYTES)
        return;

    bool flush_now = false;
    {
        auto connections_locked = *connections_;
        for (const auto &service : *connections_locked) {
            if (service == nullptr || !service->is_active() || service->mode() == SocketMode::Light
                || !service->keeps_chain() || !service->peer_meta().supports_dag_tx_batch()) {
                continue;
            }
            const auto identifier = service->identifier();
            if (identifier.empty() || identifier == source_identifier || ignored_identifiers.contains(identifier))
                continue;

            auto &queue = live_dag_peer_queues_[identifier];
            if (queue.entries.size() >= static_cast<std::size_t>(LIVE_DAG_QUEUE_MAX_MESSAGES)
                || queue.bytes + serialized_size > static_cast<std::size_t>(LIVE_DAG_QUEUE_MAX_BYTES)) {
                continue;
            }
            queue.entries.push_back(LiveDagQueueEntry { transaction, serialized_size });
            queue.bytes += serialized_size;
            flush_now = flush_now || queue.entries.size() >= LIVE_DAG_BATCH_MAX_TRANSACTIONS;
        }
    }

    if (flush_now) {
        flush_live_dag_batches();
    } else if (!live_dag_peer_queues_.empty() && !live_dag_batch_timer_->active()) {
        live_dag_batch_timer_->schedule_after(std::chrono::milliseconds(LIVE_DAG_BATCH_DELAY_MS));
    }
}

void NetworkService::flush_live_dag_batches() {
    std::vector<std::pair<std::string, DagTransactionBatch>> batches;
    for (auto queue = live_dag_peer_queues_.begin(); queue != live_dag_peer_queues_.end();) {
        auto meta = peer_meta_for(queue->first);
        if (!meta.has_value() || !meta.value().supports_dag_tx_batch()) {
            queue = live_dag_peer_queues_.erase(queue);
            continue;
        }

        DagTransactionBatch batch;
        std::size_t         bytes = 0;
        while (!queue->second.entries.empty() && batch.transactions.size() < LIVE_DAG_BATCH_MAX_TRANSACTIONS) {
            const auto &entry = queue->second.entries.front();
            if (!batch.transactions.empty() && bytes + entry.serialized_size > LIVE_DAG_BATCH_MAX_BYTES - 1024) {
                break;
            }
            bytes += entry.serialized_size;
            queue->second.bytes -= entry.serialized_size;
            batch.transactions.push_back(std::move(queue->second.entries.front().transaction));
            queue->second.entries.pop_front();
        }
        if (!batch.transactions.empty())
            batches.emplace_back(queue->first, std::move(batch));
        if (queue->second.entries.empty()) {
            queue = live_dag_peer_queues_.erase(queue);
        } else {
            ++queue;
        }
    }

    for (auto &[identifier, batch] : batches)
        send_live_dag_batch(identifier, std::move(batch));
    if (!live_dag_peer_queues_.empty())
        live_dag_batch_timer_->schedule_after(std::chrono::milliseconds(LIVE_DAG_BATCH_DELAY_MS));
}

void NetworkService::send_live_dag_batch(const std::string &peer_identifier, DagTransactionBatch batch) {
    std::string serialized;
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        serialized = MessagePack::serialize(batch);
    }
    if (serialized.empty() || serialized.size() > LIVE_DAG_BATCH_MAX_BYTES)
        return;

    auto &main_actor = node->account_controller()->system_actor();
    auto  message    = make_init_message(serialized,
                                     SendMode::Broadcast,
                                     MessageType::DagTransactionBatch,
                                     MessageStatus::NoStatus,
                                     main_actor.id(),
                                     "",
                                     node->node_identifier());
    add_all_services_identifiers_to_message(message);
    const auto message_hash = message.calculate_hash();
    auto       signature    = main_actor.key().sign(ByteArray(message_hash).toBytes());
    if (!signature.has_value())
        return;
    const auto blob = message.serialize() + ByteArray(signature.value()).toString();
    send_message_connections(blob,
                             blob,
                             message,
                             SendMode::Broadcast,
                             peer_identifier,
                             MessageType::DagTransactionBatch,
                             MessageStatus::NoStatus);
}

void NetworkService::send_live_dag_transaction_to_legacy(const Transaction &transaction) {
    std::string canonical;
    std::string legacy;
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        canonical = MessagePack::serialize(transaction);
    }
    {
        WireFormat::Scope scope(WireFormat::Mode::Legacy);
        legacy = MessagePack::serialize(transaction);
    }

    auto &main_actor = node->account_controller()->system_actor();
    auto  message    = make_init_message(canonical,
                                     SendMode::Broadcast,
                                     MessageType::DagTransaction,
                                     MessageStatus::NoStatus,
                                     main_actor.id(),
                                     "",
                                     node->node_identifier());
    add_all_services_identifiers_to_message(message);
    auto legacy_message = message;
    legacy_message.data = legacy;
    const auto sign     = [&](MessageBody &body) -> std::optional<std::string> {
        auto signature = main_actor.key().sign(ByteArray(body.calculate_hash()).toBytes());
        if (!signature.has_value())
            return std::nullopt;
        return body.serialize() + ByteArray(signature.value()).toString();
    };
    auto canonical_blob = sign(message);
    auto legacy_blob    = sign(legacy_message);
    if (!canonical_blob.has_value() || !legacy_blob.has_value())
        return;
    send_message_connections(canonical_blob.value(),
                             legacy_blob.value(),
                             message,
                             SendMode::Broadcast,
                             "",
                             MessageType::DagTransaction,
                             MessageStatus::NoStatus,
                             PeerSelection::LegacyDag);
}

void NetworkService::send_broadcast_message_further(const NetworkPackageStorage &package_data,
                                                    bool                         legacy_dag_only) {
    if (package_data.msg_body.send_type != SendMode::Broadcast) {
        eWarning("Send Broadcast Message error - wrong network send type: {}", package_data.msg_body.send_type);
        return;
    }

    auto network_forwarded_messages_locked = *forwarded_messages_;
    // A broadcast arrives from several peers and goes further once: a later copy is expected (847 a night on a
    // phone at the warning level)
    if (network_forwarded_messages_locked->contains(package_data.msg_body.message_id)) {
        eDebug("Broadcast {} was already sent further", package_data.msg_body.message_id);
        return;
    }

    auto &mainActor = node->account_controller()->system_actor();

    MessageBody message_edited = package_data.msg_body;
    message_edited.sender_id   = node->account_controller()->system_actor().id();
    message_edited.nodes_identifiers_to_ignore.emplace(package_data.prev_identifier);
    add_all_services_identifiers_to_message(message_edited);

    auto serialized = message_edited.serialize();
    auto full_blob  = serialized + package_data.sign;
    send_message_connections(full_blob,
                             full_blob,
                             message_edited,
                             SendMode::Broadcast,
                             "",
                             message_edited.message_type,
                             message_edited.status,
                             legacy_dag_only ? PeerSelection::LegacyDag : PeerSelection::All);

    // eTemp("Message forwarded with messageId: {}", package_data.msg_body.message_id);

    network_forwarded_messages_locked->emplace(message_edited.message_id,
                                               std::make_pair(package_data.prev_identifier,
                                                              std::chrono::steady_clock::now()));
    forget_oldest(*network_forwarded_messages_locked,
                  forwarded_order_,
                  message_edited.message_id,
                  node->runtime_limits().cached_transactions);
    schedule_cache_cleanup();
}

void NetworkService::save_to_cache(const std::string &serialized_message,
                                   SendMode           send_mode,
                                   const std::string &receiver_identifier) {
    static_cast<void>(serialized_message);
    static_cast<void>(send_mode);
    static_cast<void>(receiver_identifier);
}

void NetworkService::send_from_cache() {
    std::error_code error;
    std::filesystem::remove(NetworkCacheFile, error);
    if (error) {
        eWarning("[NetworkService] Cannot remove disabled cache file {}: {}", NetworkCacheFile, error.message());
    }
}

bool NetworkService::is_connection_exists(const std::string &identifier) {
    const auto connections = connection_snapshot();
    for (const auto &service : connections) {
        if (!service->is_active()) {
            continue;
        }
        if (service->identifier() == identifier) {
            return true;
        }
    }

    return false;
}

bool NetworkService::is_active_connection_exists() {
    const auto connections = connection_snapshot();
    if (connections.empty()) {
        return false;
    }

    for (const auto &el : connections) {
        if (el && el->is_active()) {
            return true;
        }
    }

    return false;
}

int NetworkService::active_connections_count() {
    const auto connections = connection_snapshot();
    if (connections.empty()) {
        return 0;
    }

    int count = 0;
    for (const auto &el : connections) {
        if (el && el->is_active()) {
            count++;
        }
    }

    return count;
}

int NetworkService::max_connections() const {
    const auto profile_limit = node->runtime_limits().peer_limit;
    return profile_limit == 0 ? static_cast<int>(Network::maxConnections) : static_cast<int>(profile_limit);
}

std::vector<std::string> NetworkService::active_connection_identifiers() const {
    std::vector<std::string> identifiers;
    const auto               connections_snapshot = connection_snapshot();
    identifiers.reserve(connections_snapshot.size());

    for (const auto &service : connections_snapshot) {
        if (!service || !service->is_active()) {
            continue;
        }

        auto identifier = service->identifier();
        if (!identifier.empty()) {
            identifiers.push_back(std::move(identifier));
        }
    }

    std::sort(identifiers.begin(), identifiers.end());
    identifiers.erase(std::unique(identifiers.begin(), identifiers.end()), identifiers.end());
    return identifiers;
}

std::vector<std::string> NetworkService::active_data_peer_identifiers() const {
    std::vector<std::string> identifiers;
    for (const auto &service : connection_snapshot()) {
        if (service != nullptr && service->is_active() && !service->peer_meta().update_required
            && !service->identifier().empty())
            identifiers.push_back(service->identifier());
    }
    std::ranges::sort(identifiers);
    identifiers.erase(std::unique(identifiers.begin(), identifiers.end()), identifiers.end());
    return identifiers;
}

std::vector<std::string> NetworkService::active_full_peer_identifiers() const {
    std::vector<std::string> identifiers;
    const auto               connections_snapshot = connection_snapshot();
    const auto               network_id           = local_network_id();
    identifiers.reserve(connections_snapshot.size());
    for (const auto &service : connections_snapshot) {
        if (service == nullptr || !service->is_active() || service->mode() != SocketMode::Full
            || !service->keeps_chain() || service->identifier().empty()
            || !peer_matches_network(service->peer_meta(), network_id)) {
            continue;
        }
        identifiers.push_back(service->identifier());
    }
    std::ranges::sort(identifiers);
    identifiers.erase(std::unique(identifiers.begin(), identifiers.end()), identifiers.end());
    return identifiers;
}

std::vector<std::string> NetworkService::restricted_peers() const {
    std::vector<std::string> identifiers;
    for (const auto &service : connection_snapshot()) {
        if (service != nullptr && service->is_active() && service->peer_meta().update_required
            && !service->identifier().empty())
            identifiers.push_back(service->identifier());
    }
    return identifiers;
}

std::vector<std::string> NetworkService::active_full_peers_with_capability(std::string_view capability) const {
    std::vector<std::string> identifiers;
    const auto               connections_snapshot = connection_snapshot();
    const auto               network_id           = local_network_id();
    const bool               start                = capability == SHADOW_START_CAPABILITY;
    identifiers.reserve(connections_snapshot.size());
    for (const auto &service : connections_snapshot) {
        if (service == nullptr || !service->is_active() || !service->keeps_chain()
            || !peer_matches_network(service->peer_meta(), network_id)) {
            continue;
        }
        const auto &meta = service->peer_meta();
        // A light client can use a light link to a peer that holds the full chain.
        if (start ? !meta.supports_shadow_start()
                  : service->mode() != SocketMode::Full || meta.update_required
                        || !meta.capabilities.contains(std::string(capability))) {
            continue;
        }
        if (!service->identifier().empty()) {
            identifiers.push_back(service->identifier());
        }
    }
    std::ranges::sort(identifiers);
    identifiers.erase(std::unique(identifiers.begin(), identifiers.end()), identifiers.end());
    return identifiers;
}

std::int64_t NetworkService::connection_pending_bytes(const std::string &identifier) const {
    auto connections_locked = *connections();
    for (const auto &service : *connections_locked) {
        if (service != nullptr && service->is_active() && service->identifier() == identifier) {
            return service->pending_bytes();
        }
    }
    return 0;
}
bool NetworkService::check_message_count(const std::string &msg) {
    bool        flag_result = true;
    std::string hashMsg     = Utils::calculate_hash(msg);
    auto        it          = msg_hash_list_.find(hashMsg);

    if (it == msg_hash_list_.end()) {
        msg_hash_list_.emplace(hashMsg, std::make_pair(0, std::chrono::steady_clock::now()));
        forget_oldest(msg_hash_list_, msg_hash_order_, hashMsg, node->runtime_limits().cached_transactions);
        schedule_cache_cleanup();
    } else {
        if (connections_->empty() || it->second.first == connections_->size() - 1) {
            msg_hash_list_.erase(it);
            flag_result = false;
        } else {
            it->second.first++;
            flag_result = true;
        }
    }

    return flag_result;
}

std::optional<Actor<KeyPublic>> NetworkService::envelope_actor(const ActorId &actor_id) {
    const auto key = actor_id.to_string();
    {
        std::lock_guard lock(envelope_actors_mutex_);
        if (const auto cached = envelope_actors_.find(key); cached != envelope_actors_.end()) {
            return cached->second;
        }
        // A miss is remembered briefly too: an origin whose actor has not arrived
        // yet would otherwise cost a store lookup on every one of its messages.
        if (const auto missed = envelope_actor_misses_.find(key);
            missed != envelope_actor_misses_.end() && Utils::current_date_ms() - missed->second < 5'000) {
            return std::nullopt;
        }
    }
    auto            actor = node->actor_index()->read_actor(actor_id, ActorGetType::NoRequest);
    std::lock_guard lock(envelope_actors_mutex_);
    if (!actor.has_value()) {
        envelope_actor_misses_[key] = Utils::current_date_ms();
        if (envelope_actor_misses_.size() > 1024) {
            envelope_actor_misses_.clear();
        }
        return std::nullopt;
    }
    if (envelope_actors_.size() > 4096) {
        envelope_actors_.clear();
    }
    envelope_actors_.emplace(key, actor.value());
    return actor.value();
}

void NetworkService::retry_envelopes(const ActorId &actor_id) {
    {
        std::lock_guard lock(envelope_actors_mutex_);
        envelope_actor_misses_.erase(actor_id.to_string());
        envelope_actor_requests_.erase(actor_id.to_string());
        std::erase_if(pending_envelopes_, [&](PendingEnvelope &pending) {
            if (pending.origin != actor_id) {
                return false;
            }
            pending_envelope_bytes_ -= pending.message.size();
            ready_envelopes_.push_back(std::move(pending));
            return true;
        });
    }
    // A waiting envelope can carry the actor that the next one waits for: called from within, 256 of them were as
    // many calls deep
    if (retrying_envelopes_) {
        return;
    }
    retrying_envelopes_ = true;
    try {
        while (true) {
            PendingEnvelope pending;
            {
                std::lock_guard lock(envelope_actors_mutex_);
                if (ready_envelopes_.empty()) {
                    break;
                }
                pending = std::move(ready_envelopes_.front());
                ready_envelopes_.pop_front();
            }
            if (std::chrono::steady_clock::now() - pending.received < std::chrono::seconds(30)) {
                message_received(pending.message, pending.ip, pending.identifier);
            }
        }
    } catch (...) {
        retrying_envelopes_ = false;
        throw;
    }
    retrying_envelopes_ = false;
}

bool NetworkService::verify_envelope(const MessageBody      &message_body,
                                     std::string_view        sign,
                                     const std::string      &identifier,
                                     const Actor<KeyPublic> *handshake_actor) {
    std::optional<Actor<KeyPublic>> origin;
    if (handshake_actor != nullptr) {
        origin = *handshake_actor;
    } else if (message_body.message_type == MessageType::NewActor
               || message_body.message_type == MessageType::Actor) {
        // These carry the actor they are signed with; the id has to match the origin.
        auto carried = MessagePack::deserialize<Actor<KeyPublic>>(message_body.data);
        if (carried.has_value() && carried.value().has_valid_id()
            && carried.value().id() == message_body.init_sender_id) {
            origin = carried.value();
        }
    }
    if (!origin.has_value()) {
        origin = envelope_actor(message_body.init_sender_id);
    }
    if (!origin.has_value()) {
        // Resolve the key before the queued envelope can change local state.
        const auto key = message_body.init_sender_id.to_string();
        bool       ask = false;
        {
            std::lock_guard lock(envelope_actors_mutex_);
            const auto      now = Utils::current_date_ms();
            std::erase_if(envelope_actor_requests_, [now](const auto &entry) {
                return now - entry.second > 30'000;
            });
            if (!envelope_actor_requests_.contains(key) && envelope_actor_requests_.size() < 1024) {
                envelope_actor_requests_.emplace(key, now);
                ask = true;
            }
        }
        if (ask) {
            eDebug("[Network] Envelope from an unknown actor {} ({}) via {}; requesting the actor",
                   message_body.init_sender_id,
                   message_body.message_type,
                   identifier.substr(0, 8));
            static_cast<void>(node->actor_index()->read_actor(message_body.init_sender_id, ActorGetType::Request));
        }
        return false;
    }
    if (!origin.value().has_valid_id() || sign.size() != crypto_sign_BYTES) {
        eWarning("[Network] Dropped a {} envelope with a malformed signature from {}",
                 message_body.message_type,
                 identifier.substr(0, 8));
        return false;
    }
    const auto verified = origin.value().key().verify(ByteArray(message_body.calculate_hash()).toBytes(),
                                                      ByteArray(sign).toArray<crypto_sign_BYTES>());
    if (!verified.has_value() || !verified.value()) {
        eWarning("[Network] Dropped a {} envelope with an invalid signature: origin {} via {}",
                 message_body.message_type,
                 message_body.init_sender_id,
                 identifier.substr(0, 8));
        return false;
    }
    return true;
}

void NetworkService::message_received(const std::string &message,
                                      const std::string &ip,
                                      const std::string &identifier) {
    // eLog("node_enabled {}", node_enabled.load());
    if (!node_enabled.load()) {
        return;
    }

    // A signed frame is a nonempty body followed by the signature. A signature-only frame
    // has nothing to parse and must not reach the duplicate cache.
    if (message.size() <= crypto_sign_BYTES || message.size() > 72 * 1024 * 1024) {
        return;
    }
    const std::string_view msg(message.data(), message.size() - crypto_sign_BYTES);
    const std::string_view sign(message.data() + msg.size(), crypto_sign_BYTES);

    if (!MessagePack::has_bounded_structure(msg, 4096, 1024, 8))
        return;
    auto message_body_expected = MessagePack::deserialize<MessageBody>(msg);
    if (!message_body_expected.has_value()) {
        eWarning("[NetworkService] message_received: can't deserialize message body");
        return;
    }

    MessageBody message_body = std::move(message_body_expected).value();
    const bool  start        = is_shadow_start(message_body.message_type);
    if (!start && node->consensus() != nullptr && node->consensus()->waiting_for_start()) {
        return;
    }
    const auto access = peer_meta_for(identifier);
    if (access.has_value()
        && (!peer_matches_network(access.value(), local_network_id())
            || (access.value().update_required
                && !restricted_message_allowed(message_body.message_type, message_body.status, true)))) {
        return;
    }
    const Actor<KeyPublic> *handshake_actor = nullptr;
    if (start) {
        if (!access.has_value() || !access.value().supports_shadow_start()
            || !access.value().handshake_actor.has_value() || message_body.init_sender_identifier != identifier
            || message_body.init_sender_id != access.value().handshake_actor.value().id()
            || message_body.sender_id != message_body.init_sender_id
            || (message_body.message_type == MessageType::ConsensusStartResponse && !peer_keeps_chain(identifier))
            || (message_body.message_type == MessageType::ConsensusStartRequest && !local_keeps_chain())
            || !valid_shadow_start(message_body.message_type,
                                   message_body.send_type,
                                   message_body.status,
                                   message_body.data)
            || (message_body.status == MessageStatus::Request
                && !broadcast_budget_.accept(identifier, message.size()))) {
            return;
        }
        handshake_actor = &access.value().handshake_actor.value();
    } else if (access.has_value() && access->authenticated && access->handshake_actor.has_value()
               && message_body.init_sender_identifier == identifier
               && message_body.init_sender_id == access->handshake_actor->id()
               && message_body.sender_id == message_body.init_sender_id) {
        // Losing the initial peer can leave both sides without the other's actor record.
        // Verify a direct envelope with its authenticated link key until the index catches up.
        // A forwarded origin still needs its own independent key.
        handshake_actor = &access->handshake_actor.value();
    }
    const auto  bounded_identifier = [](const std::string &value) {
        return value.size() <= 64;
    };
    if (!bounded_identifier(message_body.init_sender_identifier)
        || !std::ranges::all_of(message_body.nodes_identifiers_to_ignore, bounded_identifier)
        || !std::ranges::all_of(message_body.nodes_identifiers_to_ignore_later, bounded_identifier))
        return;
    std::size_t payload_limit = 0;
    switch (message_body.message_type) {
    case MessageType::Custom:
    case MessageType::DfsVectorAdd:
        payload_limit = 1024 * 1024;
        break;
    case MessageType::DfsStoreFile:
        payload_limit = 64 * 1024;
        break;
    case MessageType::ConsensusBaseStateRequest:
    case MessageType::DfsFileRemove:
        payload_limit = 4096;
        break;
    case MessageType::ConsensusStorageReady:
        if (message_body.status != MessageStatus::NoStatus || message_body.send_type != SendMode::Focused
            || !access.has_value() || !access.value().capabilities.contains(std::string(SHADOW_STORAGE_READY_CAPABILITY))
            || message_body.data.size() > ExtraChain::Consensus::PackedReadiness::MaximumBytes
            || !envelope_actor(message_body.init_sender_id).has_value())
            return;
        payload_limit = ExtraChain::Consensus::PackedReadiness::MaximumBytes;
        break;
    case MessageType::ConsensusIntentOffer:
    case MessageType::ConsensusIntentRequest:
    case MessageType::ConsensusRelayOffer:
    case MessageType::ConsensusRelayRequest:
        payload_limit = 8 * 1024;
        break;
    case MessageType::DfsVectorCreation:
        payload_limit = 256 * 1024;
        break;
    default:
        break;
    }
    // A list of empty elements takes 24 times its size once it is read: 72 MB asked for 1.8 GB
    if (!start && payload_limit == 0 && message_body.data.size() > UnboundedPayload) {
        const auto elements = UnboundedPayload + message_body.data.size() / 8;
        if (!MessagePack::has_bounded_structure(message_body.data, elements, elements, 16)) {
            eLog("[NetworkService] A {} of {} bytes is built to fill the memory: dropped",
                 message_body.message_type,
                 message_body.data.size());
            return;
        }
    }
    if (payload_limit != 0
        && (message_body.data.size() > payload_limit
            || !MessagePack::has_bounded_structure(message_body.data, 8192, 2048, 16)
            || !broadcast_budget_.accept(identifier, message.size())))
        return;
    const auto  node_id =
        NodeId { .actor_id = message_body.init_sender_id, .node_identifier = message_body.init_sender_identifier };

    if (message_body.init_sender_id.is_zero() || message_body.message_id.size() != 15
        || !std::ranges::all_of(message_body.message_id, [](char value) {
               return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
           })) {
        return;
    }
    if (message_body.message_type == MessageType::ConsensusRelay && node->consensus() != nullptr
        && node->consensus()->should_drop_duplicate_relay(message_body.data)) {
        return;
    }
    if (!verify_envelope(message_body, sign, identifier, handshake_actor)) {
        if (!start && !envelope_actor(message_body.init_sender_id).has_value()) {
            std::lock_guard lock(envelope_actors_mutex_);
            const auto      now = std::chrono::steady_clock::now();
            std::erase_if(pending_envelopes_, [&](const PendingEnvelope &pending) {
                if (now - pending.received < std::chrono::seconds(30)) {
                    return false;
                }
                pending_envelope_bytes_ -= pending.message.size();
                return true;
            });
            const auto per_origin =
                std::ranges::count(pending_envelopes_, message_body.init_sender_id, &PendingEnvelope::origin);
            if (per_origin < 16 && pending_envelopes_.size() < 256
                && message.size() <= 2 * 1024 * 1024 - pending_envelope_bytes_) {
                pending_envelope_bytes_ += message.size();
                pending_envelopes_.push_back({ message, ip, identifier, message_body.init_sender_id, now });
            }
        }
        return;
    }
    if (!check_message_count(message)) {
        return;
    }

    const MessageType   type         = message_body.message_type;
    const MessageStatus status       = message_body.status;
    const std::string  &serialized   = message_body.data;
    const std::string  &message_id   = message_body.message_id;

    if (status == MessageStatus::Request || status == MessageStatus::NoStatus) {
        bool should_ignore = (type == MessageType::DagTransaction || type == MessageType::NewActor
                              || type == MessageType::CoinReward);

        {
            auto messages_locked = *messages_;
            if (!should_ignore
                && (messages_locked->contains(message_id)
                    || message_body.init_sender_id == node->account_controller()->system_actor().id())) {
                return;
            }

            auto res =
                messages_locked->emplace(message_id, std::make_pair(identifier, std::chrono::steady_clock::now()));
            if (!res.second) {
                return;
            }

            forget_oldest(*messages_locked,
                          messages_order_,
                          message_id,
                          node->runtime_limits().cached_transactions);
        }
        schedule_cache_cleanup();
    } else if (status == MessageStatus::Response && !start) {
        auto network_forwarded_messages_locked = *forwarded_messages_;
        auto searchRes                         = network_forwarded_messages_locked->find(message_id);
        if (searchRes != network_forwarded_messages_locked->end()) {
            MessageBody message_edited = message_body;
            message_edited.sender_id   = node->account_controller()->system_actor().id();
            message_edited.nodes_identifiers_to_ignore.emplace(node->node_identifier());

            auto serialized = message_edited.serialize();
            auto blob       = serialized + std::string(sign);
            send_message_connections(blob, blob, message_edited, SendMode::Focused, searchRes->second.first);
            // eWarning(
            //     "Network Message ignored 3: already achieved such Response with messageId: {} from: {}, type:
            //     {}", messageId, identifier, type);

            return;
        }
    }

    Responder responder(this);
    responder.set_message_id(message_id);
    responder.add_identifier(identifier);
    responder.set_message_type(type);
    responder.set_node_id(node_id);
    responder.set_ip(ip);

    int luminance = node->luminance_manager()->read_luminance(node_id);
    responder.set_luminance(luminance == -1 ? 1 : luminance);

#ifndef NDEBUG
    if (Network::networkDebug) {
        eLog("[Network Message] Received: type {}, status {}, id {}, bytes {}",
             type,
             status,
             message_id,
             serialized.size());
    }
#endif

    calculate_traffic_->add_bytes_received(ip, message.size());

    // timer.start();

    // Inner payloads arrive in the wire format (hex during the legacy-interop
    // transition). Parse every per-type MessagePack::deserialize below under
    // that scope so BigNumber/BigNumberFloat decode correctly regardless of hop.
    // Responses generated inside the switch go through send_message(), which
    // forces its own scope, so leaving this active across the switch is safe.
    WireFormat::Scope wire_scope(WireFormat::wire());

    if (start) {
        // The inner document uses the canonical on-disk encoding on every link.
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        if (node->consensus() != nullptr) {
            node->consensus()->receive_network_message(type, status, serialized, responder, identifier);
        }
        return;
    }

    const NetworkPackageStorage package_data(message_body, identifier, std::string(sign));
    if (type == MessageType::DagTransaction && is_migration_protocol_transaction(serialized)) {
        const auto meta = peer_meta_for(identifier);
        if (!meta.has_value() || !meta->supports_token_migration()) {
            eWarning("[NetworkService] Migration transaction from a peer without negotiated support");
            return;
        }
    }

    // Lifecycle gate: drop DAG traffic while the DAG is stopped. Enforced once
    // here at the dispatch layer instead of per-handler.
    {
        auto type_val = std::to_underlying(type);
        if (type_val >= std::to_underlying(MessageType::DagTransaction)
            && type_val <= std::to_underlying(MessageType::TokenMigrationReadiness)) {
            auto *dag = node->dag();
            if (dag && !dag->is_accepting_messages()) {
                return;
            }
        }
    }

    // try {
    switch (type) {
    case MessageType::ConsensusChallenge:
    case MessageType::ConsensusAuthentication:
    case MessageType::ConsensusRelay:
    case MessageType::ConsensusProposal:
    case MessageType::ConsensusVote:
    case MessageType::ConsensusCertificate:
    case MessageType::ConsensusTimeoutVote:
    case MessageType::ConsensusTimeoutCertificate:
    case MessageType::ConsensusBatchRequest:
    case MessageType::ConsensusBatchData:
    case MessageType::ConsensusSyncRequest:
    case MessageType::ConsensusSyncResponse:
    case MessageType::ConsensusIntent:
    case MessageType::ConsensusBootstrapRequest:
    case MessageType::ConsensusBootstrapResponse:
    case MessageType::ConsensusBaseStateRequest:
    case MessageType::ConsensusBaseStateChunk:
    case MessageType::ConsensusRecovery:
    case MessageType::ConsensusStorageChallenge:
    case MessageType::ConsensusStorageAnswer:
    case MessageType::ConsensusStorageReady:
    case MessageType::ConsensusIntentOffer:
    case MessageType::ConsensusIntentRequest:
    case MessageType::ConsensusRelayOffer:
    case MessageType::ConsensusRelayRequest: {
        if (node->consensus() != nullptr) {
            node->consensus()->receive_network_message(type, status, serialized, responder, identifier);
        }
        break;
    }
    case MessageType::Custom: {
        // eSuccess("Achieved Custom package. MessageID: {} | SenderId: {} | Status: {} | Identifier: {}",
        //          messageId,
        //          message_body.sender_id,
        //          magic_enum::enum_name(status),
        //          identifier);

        const auto custom_deserialize_result = MessagePack::deserialize<CustomMessage>(serialized);

        if (!custom_deserialize_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for custom message", type);
            return;
        }

        if (node->is_custom_app_) {
            custom_message_event_.publish(package_data, custom_deserialize_result.value());
        } else {
            send_broadcast_message_further(package_data);
        }

        break;
    }

    case MessageType::TokenMigrationReadiness: {
        const auto meta = peer_meta_for(identifier);
        if (!meta.has_value() || !meta.value().supports_token_migration()) {
            eWarning("[NetworkService] Token migration message from a peer without negotiated support");
            break;
        }
        if (status == MessageStatus::Request) {
            auto request = MessagePack::deserialize<TokenMigrationReadinessRequest>(serialized);
            if (!request.has_value()) {
                eWarning("[NetworkService] Invalid token migration readiness request");
                break;
            }
            node->token_manager()->handle_migration_readiness_request(request.value(), responder);
        } else if (status == MessageStatus::Response) {
            auto response = MessagePack::deserialize<TokenMigrationReadinessResponse>(serialized);
            if (!response.has_value()) {
                eWarning("[NetworkService] Invalid token migration readiness response");
                break;
            }
            node->token_manager()->handle_migration_readiness_response(response.value(), responder);
        }
        break;
    }

    case MessageType::ChainMode: {
        const auto keeps = MessagePack::deserialize<bool>(serialized);
        if (status != MessageStatus::NoStatus || !keeps.has_value()) {
            break;
        }
        for (const auto &connection : connection_snapshot()) {
            if (connection->identifier() == identifier) {
                connection->set_keeps_chain(keeps.value());
            }
        }
        break;
    }
    case MessageType::ShareConnections: {
        if (status == MessageStatus::Request) {
            eLog("Achieved ShareConnections(Request) {}", message_id);
            std::vector<std::string> available_ips;
            for (const auto &peer : shareable_peers(ip)) {
                available_ips.push_back(peer.ip);
            }

            if (!available_ips.empty()) {
                node->network()->send_message(MessagePack::serialize_container(available_ips),
                                              MessageType::ShareConnections,
                                              SendMode::Focused,
                                              MessageStatus::Response,
                                              responder);
            }
        } else if (status == MessageStatus::Response) {
            eLog("Achieved ShareConnections(Response) {}", message_id);
            auto serialized_ips_result = MessagePack::deserialize<std::vector<std::string>>(serialized);
            if (!serialized_ips_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for ips vector in {} state", type, status);
                return;
            }

            auto deserialized_ips_result =
                MessagePack::deserialize_container<std::string>(serialized_ips_result.value());
            if (!deserialized_ips_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for string container in {} state",
                         type,
                         status);
                return;
            }

            for (const auto &listed : deserialized_ips_result.value() | std::views::take(MaximumSharedAddresses)) {
                learn_address(listed, ip);
            }
            schedule_reconnection(0);
        }
        break;
    }

    case MessageType::ResponseDfsSize: {
        const auto dfs_size_result = MessagePack::deserialize<DfsP::ResponseDfsSize>(serialized);
        if (!dfs_size_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for response dfs size", type);
            return;
        }

        if (Utils::globalVariableOfDfsSize < dfs_size_result.value().size) {
            Utils::globalVariableOfDfsSize = dfs_size_result.value().size;
        }

        break;
    }

    case MessageType::RequestDfsSize: {
        const auto dfs_request_result = MessagePack::deserialize<DfsP::RequestDfsSize>(serialized);
        if (!dfs_request_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for request dfs size", type);
            return;
        }

        node->dfs_service()->sendSizeReponseMsg(dfs_request_result.value(), responder);
        break;
    }

    case MessageType::NewActor: {
        auto new_actor_result = MessagePack::deserialize<Actor<KeyPublic>>(serialized);
        if (!new_actor_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for new actor", type);
            return;
        }

        auto actor_handling_result = node->actor_index()->network_store_new_actor(new_actor_result.value());
        if (actor_handling_result.has_value()) {
            send_broadcast_message_further(package_data);
            retry_envelopes(new_actor_result.value().id());
        }
        break;
    }

    case MessageType::Actor: {
        if (status == MessageStatus::Request) {
            auto actor_id_result = MessagePack::deserialize<ActorId>(serialized);
            if (!actor_id_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for ActorId in {} state", type, status);
                break;
            }

            if (!actor_id_result.value().is_zero()) {
                node->actor_index()->network_actor_request(actor_id_result.value(), responder);
            }
        } else if (status == MessageStatus::Response) {
            auto actor_result = MessagePack::deserialize<Actor<KeyPublic>>(serialized);
            if (!actor_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for Actor in {} state", type, status);
                break;
            }

            auto save_result = node->actor_index()->save_actor(actor_result.value());
            if (!save_result.has_value() && save_result.error() != ActorSaveError::AlreadyExists) {
                eWarning("[NetworkService] Cannot save actor: error {}", static_cast<int>(save_result.error()));
            }
            if (actor_result.value().has_valid_id()
                && (save_result.has_value() || save_result.error() == ActorSaveError::AlreadyExists)) {
                retry_envelopes(actor_result.value().id());
            }
        }

        break;
    }

    case MessageType::Actors: {
        if (status == MessageStatus::Request) {
            auto ignored_actor_id_result = MessagePack::deserialize<std::set<ActorId>>(serialized);
            if (!ignored_actor_id_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for ignored ActorId in {} state",
                         type,
                         status);
                break;
            }

            // node->actorIndex()->network_actors_request(ignored_actor_id_result.value(), responder);
        } else if (status == MessageStatus::Response) {
            auto actors_list_result = MessagePack::deserialize<std::vector<Actor<KeyPublic>>>(serialized);
            if (!actors_list_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for actors vector in {} state", type, status);
                break;
            }

            if (!node->actor_index()->network_actors_response(actors_list_result.value(), identifier)) {
                break;
            }
            for (const auto &actor : actors_list_result.value()) {
                if (actor.has_valid_id()) {
                    retry_envelopes(actor.id());
                }
            }
        }
        break;
    }

    case MessageType::ActorsHash: {
        if (status == MessageStatus::Request) {
            auto actors = MessagePack::deserialize<std::pair<std::uint64_t, std::vector<uint8_t>>>(serialized);
            if (!actors.has_value()) {
                eWarning("[NetworkService] {} deserialization failed in {} state", type, status);
                break;
            }

            node->actor_index()->network_actors_hash_request(actors->first, actors->second, responder);
        } else if (status == MessageStatus::Response) {
            auto actors_list_result = MessagePack::deserialize<std::vector<Actor<KeyPublic>>>(serialized);
            if (!actors_list_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed {} state", type, status);
                break;
            }

            if (!node->actor_index()->network_actors_response(actors_list_result.value(), identifier)) {
                break;
            }
            for (const auto &actor : actors_list_result.value()) {
                if (actor.has_valid_id()) {
                    retry_envelopes(actor.id());
                }
            }
        }
        break;
    }

        // case MessageType::DfsDirData: {
        //     if (status == MessageStatus::Request) {
        //         auto dir_actor_id_result = MessagePack::deserialize<ActorId>(serialized);
        //         if (!dir_actor_id_result.has_value()) {
        //             eWarning("[NetworkService] {} deserialization failed for ActorId in {} state", type,
        //             status); break;
        //         }
        //     } else if (status == MessageStatus::Response) {
        //         auto dir_data_result =
        //             MessagePack::deserialize<std::pair<ActorId, std::vector<Dfs::DirRow>>>(serialized);
        //         if (!dir_data_result.has_value()) {
        //             eWarning("[NetworkService] {} deserialization failed for directory data in {} state",
        //                      type,
        //                      status);
        //             break;
        //         }
        //         const auto &[owner_id, dir_rows] = dir_data_result.value();
        //     }
        //     break;
        // }

    case MessageType::DfsSyncDirs:
    case MessageType::DfsSyncDirsRows:
        break;
    case MessageType::DfsTempSyncAll: {
        if (!access.has_value() || !access.value().update_required || status != MessageStatus::Response
            || serialized.size() > 256 * 1024 || !MessagePack::has_bounded_structure(serialized, 16384, 8192, 8))
            return;
        const auto all = MessagePack::deserialize<bool>(serialized);
        if (all.has_value()) {
            if (all.value())
                node->dfs_service()->dirs_manager().network_request_legacy_files({ }, responder);
            break;
        }
        const auto owners = MessagePack::deserialize<std::vector<ActorId>>(serialized);
        if (owners.has_value())
            node->dfs_service()->dirs_manager().network_request_legacy_files(owners.value(), responder);
        break;
    }
    case MessageType::DfsSyncDirRows: {
        if (status == MessageStatus::Request) {
            if (serialized.size() > 256 * 1024 || !MessagePack::has_bounded_structure(serialized, 16384, 8192, 8))
                return;
            const auto request = MessagePack::deserialize<Dfs::CatalogRowsRequest>(serialized);
            if (request.has_value())
                node->dfs_service()->dirs_manager().network_request_catalog_rows(request.value(), responder);
        } else if (status == MessageStatus::Response) {
            node->dfs_service()->dirs_manager().network_response_dir_rows(serialized, responder);
        }
        break;
    }
    case MessageType::DfsSyncDigest: {
        if (status != MessageStatus::Request || serialized.size() > 1024 * 1024
            || !MessagePack::has_bounded_structure(serialized, 65536, 8192, 8))
            return;
        auto &dirs    = node->dfs_service()->dirs_manager();
        auto  request = MessagePack::deserialize<Dfs::Packets::CatalogDigestRequest>(serialized);
        if (request.has_value()) {
            dirs.network_request_digest(request.value(), responder);
        } else if (auto legacy = MessagePack::deserialize<Dfs::Packets::LegacyCatalogDigestRequest>(serialized);
                   legacy.has_value()) {
            dirs.network_request_digest({ .owners   = std::move(legacy.value().owners),
                                          .allowed  = std::move(legacy.value().allowed),
                                          .complete = legacy.value().complete },
                                        responder);
        }
        break;
    }
    case MessageType::DfsSyncDigestReply:
        if (status == MessageStatus::Response)
            node->dfs_service()->dirs_manager().network_response_digest(serialized, responder);
        break;
    case MessageType::DfsHeldVectors:
        if (status == MessageStatus::Request) {
            node->dfs_service()->dirs_manager().network_request_held_vectors(serialized, responder);
        } else if (status == MessageStatus::Response) {
            node->dfs_service()->dirs_manager().network_response_held_vectors(serialized, responder);
        }
        break;

    case MessageType::DfsStoreFile: {
        auto file_link_result = MessagePack::deserialize<Dfs::FileData>(serialized);
        if (!file_link_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for DirRow", type);
            return;
        }

        node->dfs_service()->network_store_file(file_link_result.value().owner_id,
                                                file_link_result.value().dir_row,
                                                Dfs::NetworkStoreFile::Broadcast,
                                                identifier,
                                                [this, package_data] {
                                                    send_broadcast_message_further(package_data);
                                                });

        break;
    }

    case MessageType::DfsFileExistNotification: {
        auto file_state_result = MessagePack::deserialize<Dfs::Packets::FileState>(serialized);
        if (!file_state_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for file state", type);
            break;
        }

        const auto dfs = node->dfs_service();
        dfs->post_from_peer(responder, [dfs, state = std::move(file_state_result.value()), responder] {
            dfs->network_response_file_state(state, responder);
        });
        break;
    }
    case MessageType::DfsFileFragment: {
        if (serialized.size() > Dfs::Basic::FRAGMENT_SIZE + 2048) {
            return;
        }
        auto fragment = MessagePack::deserialize<Dfs::Packets::FragmentData>(serialized);
        if (!fragment.has_value()) {
            return;
        }
        node->dfs_service()->download_manager().file_fragment_achieved(fragment.value(),
                                                                       identifier,
                                                                       responder.message_id());
        break;
    }

    case MessageType::DfsFileState: {
        if (status == MessageStatus::Request) {
            auto link_result = MessagePack::deserialize<Dfs::FileLink>(serialized);
            if (!link_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for request file state", type);
                return;
            }

            node->dfs_service()->network_request_file_state(link_result->owner_id,
                                                            link_result->file_id,
                                                            responder);
        } else if (status == MessageStatus::Response) {
            auto file_state_result = MessagePack::deserialize<Dfs::Packets::FileState>(serialized);
            if (!file_state_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for response file state", type);
                return;
            }

            const auto dfs = node->dfs_service();
            dfs->post_from_peer(responder, [dfs, state = std::move(file_state_result.value()), responder] {
                dfs->network_response_file_state(state, responder);
            });
        }
        break;
    }

    case MessageType::DfsFileRequest: {
        auto link_result = MessagePack::deserialize<Dfs::FileLinkFragment>(serialized);
        if (!link_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for file request", type);
            return;
        }

        const auto dfs = node->dfs_service();
        dfs->post_from_peer(responder, [dfs, fragments = std::move(link_result.value()), responder] {
            dfs->download_manager().share_stored_file(fragments, responder);
        });

        break;
    }

    case MessageType::DfsFileRequestContinueUpload: {
        auto link_result = MessagePack::deserialize<Dfs::FileLink>(serialized);
        if (!link_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for request file state", type);
            return;
        }

        if (status == MessageStatus::Request)
            node->dfs_service()
                ->post_from_peer(responder, [dfs = node->dfs_service(), link = link_result.value(), responder] {
                    dfs->network_request_file_existance(link, responder);
                });
        else if (status == MessageStatus::Response)
            node->dfs_service()->download_manager().add_node_identifier(link_result.value(), identifier);

        break;
    }

    case MessageType::DfsFileRemove: {
        auto file_remove = MessagePack::deserialize<Dfs::Packets::RemoveFile>(serialized);
        if (!file_remove.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for file remove", type);
            return;
        }

        const auto &remove = file_remove.value();
        node->dfs_service()->network_store_file(remove.owner_id,
                                                Dfs::catalog_tombstone(remove.owner_id,
                                                                       remove.file_id,
                                                                       remove.last_modified,
                                                                       remove.sign),
                                                Dfs::NetworkStoreFile::Broadcast,
                                                identifier,
                                                [this, package_data] {
                                                    send_broadcast_message_further(package_data);
                                                });
        break;
    }

    case MessageType::DfsCollectionRequest: {
        if (status != MessageStatus::Request || serialized.size() > 1024)
            return;
        auto db_request_result =
            MessagePack::deserialize<std::tuple<ActorId, std::string, std::uint64_t>>(serialized);
        if (!db_request_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for collection request", type);
            return;
        }
        const auto &[actor_id, file_id, after] = db_request_result.value();
        node->dfs_service()->network_request_collection(actor_id, file_id, responder, after);

        break;
    }

    case MessageType::DfsCollectionHistory: {
        if (status != MessageStatus::Response || serialized.size() > HistoricalCollection::MaxPageBytes + 4096
            || !MessagePack::has_bounded_structure(serialized, 16384, 128, 8))
            return;
        auto db_history_result =
            MessagePack::deserialize<std::tuple<ActorId, std::string, std::vector<HistoricalCollectionRow>>>(
                serialized);
        if (!db_history_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for collection history", type);
            return;
        }
        const auto &[actor_id, file_id, historical_rows] = db_history_result.value();
        node->dfs_service()->network_response_historical_collection(actor_id, file_id, historical_rows, responder);
        break;
    }

    case MessageType::DfsCollectionContent:
        break;

    case MessageType::DfsCollectionRowChange: {
        if (serialized.size() > HistoricalCollection::MaxEventBytes + 4096
            || !MessagePack::has_bounded_structure(serialized, 256, 128, 8))
            return;
        auto db_add_result =
            MessagePack::deserialize<std::tuple<ActorId, std::string, HistoricalCollectionRow>>(serialized);
        if (!db_add_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for collection change", type);
            return;
        }
        const auto &[actor_id, file_id, historical_row] = db_add_result.value();
        node->dfs_service()->network_change_collection(actor_id, file_id, historical_row, responder);
        break;
    }

    case MessageType::DfsVectorSyncRequest: {
        if (status == MessageStatus::Request)
            node->dfs_service()->vector_sync().receive_request(serialized, responder);
        break;
    }
    case MessageType::DfsVectorSyncReply: {
        if (status == MessageStatus::Response)
            node->dfs_service()->vector_sync().receive_reply(serialized, responder);
        break;
    }
    case MessageType::DfsVectorCreation: {
        if (serialized.size() > 256 * 1024)
            return;
        const auto metadata = MessagePack::deserialize<Dfs::Packets::DfsVectorContentPackage>(serialized);
        if (metadata.has_value() && metadata.value().content.empty())
            node->dfs_service()->request_vector_content(metadata.value().owner_id, metadata.value().file_id);
        break;
    }
    case MessageType::DfsVectorContent:
        break;

    case MessageType::DfsVectorAdd: {
        auto db_content_result = MessagePack::deserialize<Dfs::Packets::VectorRowAdd>(serialized);
        if (!db_content_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for vector add", type);
            return;
        }

        {
            static std::atomic<std::uint64_t> received_rows { 0 };
            const auto count = received_rows.fetch_add(1) + 1;
            if (count % 500 == 0) {
                eLog("[NetworkService] DfsVectorAdd received so far: {}", count);
            }
        }
        const auto relay = std::make_shared<NetworkPackageStorage>(package_data);
        node->dfs_service()->network_vector_add(db_content_result.value().owner_id,
                                                db_content_result.value().file_id,
                                                db_content_result.value().row,
                                                identifier,
                                                [this, relay] {
                                                    send_broadcast_message_further(*relay);
                                                });
        break;
    }

        /*
           case MessageType::DfsVerifyList: {
               switch (status) {
               case MessageStatus::NoStatus:
                   break;
               case MessageStatus::Request: {
                   auto serialized_messages_result =
           MessagePack::deserialize<std::vector<std::string>>(serialized); if
           (!serialized_messages_result.has_value()) { eWarning("[NetworkService] {} deserialization failed for
           list of serialized messages in {} state", type, status); break;
                   }
                   auto verify_files_result =
                       MessagePack::deserialize_container<DfsP::VerifyFileMessage>(serialized_messages_result.value());
                   if (!verify_files_result.has_value()) {
                       eWarning("[NetworkService] {} deserialization failed for list of verify messages in {}
           state", type, status); break;
                   }
                   node->dfs_service()->verifyFiles(verify_files_result.value(), messageId);
                   break;
               }

                 case MessageStatus::Response: {
                     auto serialized_messages_result =
             MessagePack::deserialize<std::vector<std::string>>(serialized); if
             (!serialized_messages_result.has_value()) { eWarning("[NetworkService] {} deserialization failed for
             list of serialized messages in {} state", type, status); break;
                     }
                     auto verify_files_result =
                         MessagePack::deserialize_container<DfsP::VerifyFileMessage>(serialized_messages_result.value());
                     if (!verify_files_result.has_value()) {
                         eWarning("[NetworkService] {} deserialization failed for list of verify messages in {}
             state", type, status); break;
                     }
                     float verify_percent = node->dfs_service()->percentVerified(verify_files_result.value());
                     break;
                 }
                 }
                 break;
             }

                 case MessageStatus::Response: {
                     auto serialized_messages_result =
             MessagePack::deserialize<std::vector<std::string>>(serialized); if
             (!serialized_messages_result.has_value()) { eWarning("[NetworkService] {} deserialization failed for
             list of serialized messages in {} state", type, status); break;
                     }
                     auto verify_files_result =
                         MessagePack::deserialize_container<DfsP::VerifyFileMessage>(serialized_messages_result.value());
                     if (!verify_files_result.has_value()) {
                         eWarning("[NetworkService] {} deserialization failed for list of verify messages in {}
             state", type, status); break;
                     }
                     float verify_percent = node->dfs_service()->percentVerified(verify_files_result.value());
                     break;
                 }
                 }
                 break;
             }
         */

    case MessageType::DagTransaction: {
        if (!node->dag()->should_queue_network_transaction()) {
            break;
        }
        auto transaction_result = MessagePack::deserialize<Transaction>(serialized);
        if (!transaction_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for transaction", type);
            break;
        }

        const auto transaction         = transaction_result.value();
        auto       ignored_identifiers = package_data.msg_body.nodes_identifiers_to_ignore;
        ignored_identifiers.insert(package_data.msg_body.nodes_identifiers_to_ignore_later.begin(),
                                   package_data.msg_body.nodes_identifiers_to_ignore_later.end());
        ignored_identifiers.insert(package_data.prev_identifier);
        node->dag()->submit_network_transaction(transaction,
                                                responder,
                                                [this,
                                                 transaction,
                                                 identifier,
                                                 ignored_identifiers,
                                                 package_data](std::expected<void, TransactionProveError> result,
                                                               bool should_forward) {
                                                    // A committed transaction is forwarded once. Invalid traffic,
                                                    // queue overflow, and idempotent replays stop at this node.
                                                    if (result.has_value() && should_forward) {
                                                        remember_live_dag_hash(transaction.hash());
                                                        queue_live_dag_transaction(transaction,
                                                                                   identifier,
                                                                                   ignored_identifiers);
                                                        send_broadcast_message_further(package_data, true);
                                                    }
                                                });
        break;
    }

    case MessageType::DagTransactionBatch: {
        if (!node->dag()->should_queue_network_transaction() || serialized.size() > LIVE_DAG_BATCH_MAX_BYTES) {
            break;
        }
        const auto meta = peer_meta_for(identifier);
        if (!meta.has_value() || !meta.value().supports_dag_tx_batch()) {
            eWarning("[NetworkService] DAG batch from a peer without negotiated support");
            break;
        }
        WireFormat::Scope batch_scope(WireFormat::Mode::Canonical);
        auto              batch_result = MessagePack::deserialize<DagTransactionBatch>(serialized);
        if (!batch_result.has_value() || batch_result.value().transactions.empty()
            || batch_result.value().transactions.size() > LIVE_DAG_BATCH_MAX_TRANSACTIONS) {
            eWarning("[NetworkService] Invalid DAG transaction batch");
            break;
        }

        auto ignored_identifiers = package_data.msg_body.nodes_identifiers_to_ignore;
        ignored_identifiers.insert(package_data.msg_body.nodes_identifiers_to_ignore_later.begin(),
                                   package_data.msg_body.nodes_identifiers_to_ignore_later.end());
        ignored_identifiers.insert(package_data.prev_identifier);
        for (const auto &transaction : batch_result.value().transactions) {
            if (is_contract_transaction(transaction.type()) || is_token_migration_transaction(transaction.type())
                || transaction.type() == TransactionType::Genesis
                || transaction.type() == TransactionType::Balance) {
                continue;
            }
            const auto hash = transaction.hash();
            if (hash.empty() || !remember_live_dag_hash(hash))
                continue;

            Responder batch_responder;
            batch_responder.set_ip(identifier);
            node->dag()->submit_network_transaction(transaction,
                                                    batch_responder,
                                                    [this,
                                                     transaction,
                                                     identifier,
                                                     ignored_identifiers,
                                                     hash](std::expected<void, TransactionProveError> result,
                                                           bool should_forward) {
                                                        if (!result.has_value() || !should_forward) {
                                                            forget_live_dag_hash(hash);
                                                            return;
                                                        }
                                                        queue_live_dag_transaction(transaction,
                                                                                   identifier,
                                                                                   ignored_identifiers);
                                                        send_live_dag_transaction_to_legacy(transaction);
                                                    });
        }
        break;
    }

    case MessageType::DagTransactionResult: {
        // A result from any peer is advisory: the node admits the transaction again by its own checks.
        if (status != MessageStatus::Response)
            break;

        auto transaction_result = MessagePack::deserialize<TransactionResult>(serialized);
        if (!transaction_result.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for transaction result", type);
            break;
        }

        node->dag()->network_transaction_result(transaction_result.value(), responder);
        break;
    }

    case MessageType::DagSections:
        break;

    case MessageType::DagFileSections: {
        if (status == MessageStatus::Request) {
            auto range = MessagePack::deserialize<SectionRange>(serialized);
            if (!range.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for file sections request", type);
                break;
            }

            // SectionRange ids are wire-format strings (hex during the legacy
            // transition), matching how request_file_sections encodes them.
            const auto base = WireFormat::wire() == WireFormat::Mode::Legacy ? NumeralBase::Hex : NumeralBase::Dec;
            if (range.value().first.empty() || range.value().last.empty()) {
                break;
            }
            const auto first = BigNumber::create(range.value().first, base);
            const auto last  = BigNumber::create(range.value().last, base);
            if (!first.has_value() || !last.has_value()) {
                break;
            }
            node->dag()->network_request_file_sections(first.value(), last.value(), responder);
        } else if (status == MessageStatus::Response) {
            auto data = MessagePack::deserialize<std::string>(serialized);
            if (!data.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for file sections response", type);
                break;
            }

            node->dag()->network_file_sections_response(data.value(), responder);
        }

        break;
    }

    case MessageType::DagHistory: {
        if (serialized.size() > 64 * 1024 || !MessagePack::has_bounded_structure(serialized, 2048, 256, 6)) {
            return;
        }
        if (status == MessageStatus::Request) {
            const auto request = MessagePack::deserialize<WalletHistoryRequest>(serialized);
            if (request.has_value()) {
                node->dag()->transaction_cache().network_request(request.value(), responder);
            }
        }
        break;
    }

    case MessageType::DagTransfers: {
        if (status == MessageStatus::Request) {
            if (serialized.size() > 256 || !MessagePack::has_bounded_structure(serialized, 16, 8, 4)) {
                return;
            }
            const auto request = MessagePack::deserialize<TransferFeedRequest>(serialized);
            if (request.has_value()) {
                node->dag()->transaction_cache().network_transfers_request(request.value(), responder);
            }
        } else if (status == MessageStatus::Response) {
            if (serialized.size() > 4 * 1024 * 1024
                || !MessagePack::has_bounded_structure(serialized, 256 * 1024, 32 * 1024, 6)) {
                return;
            }
            const auto page = MessagePack::deserialize<TransferFeedPage>(serialized);
            if (page.has_value()) {
                node->dag()->transaction_cache().network_transfers_response(page.value(), responder);
            }
        }
        break;
    }

    case MessageType::DagPackList: {
        if (status == MessageStatus::Request) {
            node->dag()->network_pack_list_request(responder);
        } else if (status == MessageStatus::Response) {
            auto list = MessagePack::deserialize<PackList>(serialized);
            if (!list.has_value()) {
                eWarning("[NetworkService] {} deserialization failed", type);
                break;
            }
            node->dag()->network_pack_list_response(list.value(), responder);
        }
        break;
    }

    case MessageType::DagPackRequest: {
        if (status == MessageStatus::Request) {
            auto req = MessagePack::deserialize<PackRequest>(serialized);
            if (!req.has_value()) {
                eWarning("[NetworkService] {} deserialization failed", type);
                break;
            }
            node->dag()->network_pack_request(req.value(), responder);
        }
        break;
    }

    case MessageType::DagPackData: {
        if (status == MessageStatus::Response) {
            auto data = MessagePack::deserialize<PackData>(serialized);
            if (!data.has_value()) {
                eWarning("[NetworkService] {} deserialization failed", type);
                break;
            }
            node->dag()->network_pack_data_response(data.value(), responder);
        }
        break;
    }

    case MessageType::DagCacheSnapshotRequest: {
        if (status == MessageStatus::Request) {
            node->dag()->network_cache_snapshot_request(responder);
        }
        break;
    }

    case MessageType::DagCacheSnapshotData: {
        if (status == MessageStatus::Response) {
            auto data = MessagePack::deserialize<std::string>(serialized);
            if (!data.has_value()) {
                eWarning("[NetworkService] {} deserialization failed", type);
                break;
            }
            node->dag()->network_cache_snapshot_response(data.value(), responder);
        }
        break;
    }

    case MessageType::DagLightData: {
        if (status == MessageStatus::Request) {
#ifdef IS_APP_UI_CLIENT // A UI client does not serve snapshots; full nodes and consoles do
            return;
#endif

            if (serialized.size() > 16 * 1024)
                break;
            const auto request =
                MessagePack::deserialize<ExtraChain::Consensus::LightSnapshotRequestV1>(serialized);
            if (!request.has_value()) {
                if (access.has_value() && access.value().update_required
                    && MessagePack::deserialize<bool>(serialized).has_value())
                    node->dag()->network_request_legacy_light(responder);
                break;
            }
            node->dag()->network_request_light(responder, request.value());
        } else if (status == MessageStatus::Response) {
            node->dag()->network_response_light(serialized, responder);
        }
        break;
    }

    case MessageType::CoinReward:
        // The legacy reward message carries no consensus storage proof.
        break;

    case MessageType::DagSyncLastInfo: {
        // Any peer may answer: the answer is a fetch hint, and the history it leads to is tied to the first block
        // the validators signed (Dag::validate_shadow_batch). Only the network's own node used to be heard here,
        // and a client that did not get a connection to it never synchronized
        eTemp("[NetworkService] DagSyncLastInfo {} arrived from {}", status, identifier.substr(0, 8));

        if (status == MessageStatus::Request) {
            auto last_info_result = MessagePack::deserialize<bool>(serialized);
            if (!last_info_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for dag sync vector", type);
                break;
            }

            node->dag()->network_status_sync_request(responder);
        } else if (status == MessageStatus::Response) {
            auto last_info_result = MessagePack::deserialize<DagLastInfo>(serialized);
            if (!last_info_result.has_value()) {
                eWarning("[NetworkService] {} deserialization failed for dag sync vector", type);
                break;
            }

            node->dag()->network_status_sync_response(last_info_result.value(), responder);
        }
        break;
    }

    case MessageType::DagIntervalHash: {
        auto hash_interval = MessagePack::deserialize<HashInterval>(serialized);
        if (!hash_interval.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for hash interval", type);
            break;
        }

        node->dag()->network_hash_interval(hash_interval.value(), responder);
        break;
    }

    case MessageType::DagControlRangeRequest: {
#ifdef IS_APP_CLIENT // only for not app clients
        return;
#endif

        auto dag_control = MessagePack::deserialize<DagControlRangeRequest>(serialized);
        if (!dag_control.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for dag control", type);
            break;
        }

        node->dag()->network_request_control_section(dag_control.value(), responder);
        break;
    }

    case MessageType::DagControlRangeResponse: {
        // From any peer for the same reason as DagSyncLastInfo: a control only points where to look again
        auto dag_control = MessagePack::deserialize<DagControlRangeResponse>(serialized);
        if (dag_control.has_value()) {
            node->dag()->network_control_range_response(dag_control.value(), responder);
            break;
        }

        auto legacy_control = MessagePack::deserialize<LegacyDagControlRangeResponse>(serialized);
        if (!legacy_control.has_value()) {
            eWarning("[NetworkService] {} deserialization failed for dag control", type);
            break;
        }
        node->dag()->network_control_range_response(DagControlRangeResponse { .from     = legacy_control->from,
                                                                              .to       = legacy_control->to,
                                                                              .controls = std::move(
                                                                                  legacy_control->controls),
                                                                              .complete         = true,
                                                                              .missing_controls = {} },
                                                    responder);
        break;
    }

    default: {
        // A newer peer may know more types than this node
        eLog("[NetworkService/messageReceived] Not supported message type: {} ({})",
             type,
             std::to_underlying(type));
        break;
    }
    }

    // eLog("Timer: {} ms for {}", timer.elapsed(), type);
}

void NetworkService::remove_socket_connection(SocketService::Ptr connection) {
    if (!connection) {
        return;
    }

    {
        auto connections_locked = connections();
        connections_locked->erase(connection);
        eLog("[WS] Removed {}", fmt::ptr(connection.get()));
    }
    //    m_reconnections.remove(NetworkReconnect {
    //        .ip = connection->ip(), .port = connection->port(), .protocol = Network::Protocol::WebSocket
    //        });
    check_connections_status();
    schedule_reconnection(1000);
}

void NetworkService::socket_error(Network::SocketServiceError error,
                                  std::string                 error_data,
                                  std::string                 ip,
                                  std::string                 identifier,
                                  SocketDirection             direction) {
    eLog("[NetworkService] Error socket: {} {} {} {}", direction, error, ip, identifier);

    if (error == Network::SocketServiceError::IncompatibleNetwork
        || error == Network::SocketServiceError::VersionTooOld
        || error == Network::SocketServiceError::VersionTooNew) {
        // Only a peer that this node dialled is what stands at the address: a stranger behind the same address, or
        // one using that node as its way out, had it struck from the book of every other node
        if (direction != SocketDirection::Outgoing) {
            connection_error_event_.publish(error, ip, identifier, error_data);
            return;
        }
        // A version mismatch can pass with an update and a restart, another network never becomes ours
        if (error == Network::SocketServiceError::IncompatibleNetwork) {
            address_book_.forget_host(ip);
            if (failed_ips_.insert(ip).second) {
                eWarning("[Network] {} belongs to another network, it is not dialed again", ip);
            }
        } else {
            failed_ips_.insert(ip);
        }
        connection_error_event_.publish(error, ip, identifier, error_data);
        return;
    }
    if (error == Network::SocketServiceError::PeerUnavailable) {
        // The peer is temporarily at its connection limit. Its address stays in the book and the
        // book waits longer before each new attempt.
        connection_error_event_.publish(error, ip, identifier, error_data);
        schedule_reconnection(5000);
        return;
    }

    schedule_reconnection(5000);
}

void NetworkService::local_inizialization() {
    eLog("Doesn't find service. Start find local service");
    using NetworkStatus        = ExtraChain::Core::NetworkStatus;
    network_status_connection_ = network_status_.subscribe([this](NetworkStatus::Status status) {
        switch (status) {
        case NetworkStatus::Status::Online:
            eInfo("World network is online");
            break;
        case NetworkStatus::Status::Offline: {
            eInfo("Warning: World network is offline");
            std::set<SocketService::Ptr> copied;
            {
                auto connectionsLocked = *connections_;
                copied                 = **connections_;
            }

            for (const auto &connection : copied) {
                connection->flush();
                connection->close_connection();
            }
            break;
        }
        case NetworkStatus::Status::Local:
            eInfo("Warning: Local network only");
            break;
        default:
            break;
        }
    });

    const auto address = ExtraChain::Core::NetworkRuntime::local_address();
    if (!address.has_value()) {
        eWarning("[NetworkService] Local address is unavailable: {}", address.error());
        return;
    }
    local_ip_ = address.value();
    eLog("[NetworkService] Found local IP: {}", local_ip_);
}

const std::string &NetworkService::local_ip_value() const noexcept {
    return local_ip_;
}

bool NetworkService::remove_one_connection() {
    SocketService::Ptr doomed;
    {
        auto connections_locked = *connections_;
        for (const auto &socket : *connections_locked) {
            if (!socket->is_constant()) {
                eLog("[NetworkService] Socket with ip {} was changed to another", socket->ip());
                doomed = socket;
                break;
            }
        }
    }
    if (doomed != nullptr) {
        doomed->close_connection();
    }
    return doomed != nullptr;
}

NetworkPackageStorage::NetworkPackageStorage(const MessageBody &body,
                                             const std::string &identifier,
                                             const std::string &signature)
    : msg_body(body)
    , prev_identifier(identifier)
    , sign(signature) {
}
