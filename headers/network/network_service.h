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

#pragma once

#include "network/address_book.h"
#include "network/broadcast_budget.h"
#include "runtime/work_budget.h"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>

#include "core/extrachain_node.h"
#include "dfs/dfs_utils.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/message_body.h"
#include "network/network_runtime.h"
#include "network/responder.h"
#include "network/network_status.h"
#include "network/traffic_meter.h"
#include "network/wire_format.h"
#include "runtime/deadline_task.h"
#include "runtime/event.h"
#include "utils/exc_utils.h"
#include "utils/safeptr.h"

class SocketService;
class WebSocketService;
using CalculateTraffic = ExtraChain::Core::TrafficMeter;

struct NetworkReconnect {
    std::string       ip;
    std::uint16_t     port;
    Network::Protocol protocol;

    auto operator==(const NetworkReconnect& reconnect) const {
        return ip == reconnect.ip && port == reconnect.port && protocol == reconnect.protocol;
    }

    bool operator<(const NetworkReconnect& other) const {
        if (ip < other.ip)
            return true;
        if (ip == other.ip) {
            if (port < other.port)
                return true;
            if (port == other.port)
                return protocol < other.protocol;
        }

        return false;
    }

    static NetworkReconnect fromWsConnection(const DfsP::WSConnection& wsConnection) {
        return NetworkReconnect { .ip       = wsConnection.address,
                                  .port     = static_cast<std::uint16_t>(wsConnection.port),
                                  .protocol = Network::Protocol::WebSocket };
    }

    void print() const {
        eLog("[NetworkReconnect] ip: {}, port: {}", ip, port);
    }
};

inline constexpr char NetworkCacheFile[] = "tmp/network.cache";

/**
 * @brief The NetworkManager class
 * Creates Discovery, Server and Sockets services
 */
class EXTRACHAIN_EXPORT NetworkService : public PeerContext, public ResponseSender {

public:
    // Queue priority for messages this thread sends while the scope lives. A relay envelope
    // carries every consensus message type, and its type alone put 180 KB storage proofs in
    // the lane of votes, proposals and pack chunks.
    class EXTRACHAIN_EXPORT PriorityScope {
    public:
        explicit PriorityScope(SocketService::Priority priority);
        ~PriorityScope();
        PriorityScope(const PriorityScope&)            = delete;
        PriorityScope& operator=(const PriorityScope&) = delete;

    private:
        std::optional<SocketService::Priority> previous_;
    };

    using SocketActivatedEvent = ExtraChain::Core::Event<const std::string&, const std::string&>;
    using ConnectionStateEvent = ExtraChain::Core::Event<bool, int>;
    using ConnectionErrorEvent = ExtraChain::Core::
        Event<Network::SocketServiceError, const std::string&, const std::string&, const std::string&>;
    using CustomMessageEvent = ExtraChain::Core::Event<const NetworkPackageStorage&, const CustomMessage&>;

private:
    using CacheTime = std::chrono::steady_clock::time_point;

    enum class PeerSelection {
        All,
        LegacyDag
    };

    struct LiveDagQueueEntry {
        Transaction transaction;
        std::size_t serialized_size = 0;
    };

    struct LiveDagPeerQueue {
        std::deque<LiveDagQueueEntry> entries;
        std::size_t                   bytes = 0;
    };

    bool                                                       active_ = false;
    std::set<std::string>                                      failed_ips_;
    mutable std::mutex                                         avoided_peers_mutex_;
    std::set<std::string>                                      avoided_peers_;
    std::unordered_map<std::string, std::pair<int, CacheTime>> msg_hash_list_;
    std::deque<std::string>                                    msg_hash_order_;
    std::deque<std::string>                                    messages_order_;
    std::deque<std::string>                                    forwarded_order_;

    ExtraChain::Core::ExtraChainNode*                         node;
    std::string                                               local_ip_;
    ExtraChain::Core::NetworkRuntime*                         network_runtime_ = nullptr;
    boost::asio::any_io_executor                              serial_executor_;
    std::atomic_bool                                          stopping_ { false };
    SafePtr<std::set<SocketService::Ptr>>                     connections_;
    SafePtr<std::map<NetworkReconnect, std::string>>          reconnections_to_identifier_;
    ExtraChain::Core::NetworkStatus                           network_status_;
    ExtraChain::Core::NetworkStatus::ChangedEvent::Connection network_status_connection_;
    ExtraChain::Core::Event<RuntimeActivity>::Connection      runtime_activity_connection_;

    mutable Network::AddressBook address_book_ { ".address_book" };
    // The last look found no connected peer
    bool alone_ = false;

    SafePtr<std::map<std::string, std::pair<std::string, CacheTime>>>           messages_;
    std::shared_ptr<ExtraChain::Core::DeadlineTask>                             reconnect_timer_;
    std::atomic_bool                                                            offline_ { false };
    std::atomic_bool                                                            restricted_custom_ { false };
    std::shared_ptr<ExtraChain::Core::DeadlineTask>                             clear_network_caches_timer_;
    std::shared_ptr<ExtraChain::Core::DeadlineTask>                             live_dag_batch_timer_;
    CalculateTraffic*                                                           calculate_traffic_;
    SafePtr<std::unordered_map<std::string, std::pair<std::string, CacheTime>>> forwarded_messages_;
    std::unordered_map<std::string, LiveDagPeerQueue>                           live_dag_peer_queues_;
    std::mutex                                                                  recent_dag_hashes_mutex_;
    std::unordered_set<std::string>                                             recent_dag_hashes_;
    std::deque<std::string>                                                     recent_dag_hash_order_;
    SocketActivatedEvent                                                        socket_activated_event_;
    ExtraChain::Core::Event<>                                                   socket_ready_event_;
    ConnectionStateEvent                                                        connection_state_event_;
    ConnectionErrorEvent                                                        connection_error_event_;
    CustomMessageEvent                                                          custom_message_event_;

    // One line per kind of message in 10 s: a peer that left took a burst of 206 probes with it, a line each
    std::mutex                                                                           unreached_mutex_;
    std::map<MessageType, std::pair<std::chrono::steady_clock::time_point, std::size_t>> unreached_;

    mutable std::mutex                           public_ip_mutex_;
    std::string                                  public_ip_;
    std::map<std::string, std::set<std::string>> public_ip_reporters_;
    [[nodiscard]] bool                           is_confirmed_public_ip(const std::string& host) const;
    // Only an empty address book uses these addresses; they get no other right
    std::vector<std::string> seed_addresses_ =
#if defined(EXTRACHAIN_NO_SEEDS)
        {};
#elif !defined(NDEBUG) || defined(EXTRACHAIN_TEST_NETWORK)
        { "57.128.191.73", "57.128.191.74", "57.128.200.221" };
#else
        { "51.68.181.52", "149.33.19.250" };
#endif
    // Envelope verification: actors of message origins, misses and pending
    // actor requests, all keyed by actor id (see verify_envelope).
    ExtraChain::Core::WorkBudget incoming_budget_ { { 128 * 1024 * 1024, 4096, 96 * 1024 * 1024, 512 } };
    Network::BroadcastBudget                broadcast_budget_;
    std::mutex                              envelope_actors_mutex_;
    std::map<std::string, Actor<KeyPublic>> envelope_actors_;
    std::map<std::string, std::int64_t>     envelope_actor_misses_;
    std::map<std::string, std::int64_t>     envelope_actor_requests_;
    struct PendingEnvelope {
        std::string                           message;
        std::string                           ip;
        std::string                           identifier;
        ActorId                               origin;
        std::chrono::steady_clock::time_point received;
    };
    std::vector<PendingEnvelope> pending_envelopes_;
    std::deque<PendingEnvelope>  ready_envelopes_;
    bool                         retrying_envelopes_     = false;
    std::size_t                  pending_envelope_bytes_ = 0;
    void                         retry_envelopes(const ActorId& actor_id);

public:
    explicit NetworkService(ExtraChain::Core::ExtraChainNode* node,
                            ExtraChain::Core::NetworkRuntime& runtime,
                            std::uint16_t                     port);
    virtual ~NetworkService();
    void                                prepare_shutdown();
    void                                local_inizialization();

    bool                                           remove_one_connection();
    [[nodiscard]] SocketActivatedEvent&            socket_activated_event() noexcept;
    [[nodiscard]] ExtraChain::Core::Event<>&       socket_ready_event() noexcept;
    [[nodiscard]] ConnectionStateEvent&            connection_state_event() noexcept;
    [[nodiscard]] ConnectionErrorEvent&            connection_error_event() noexcept;
    [[nodiscard]] CustomMessageEvent&              custom_message_event() noexcept;
    [[nodiscard]] ExtraChain::Core::NetworkStatus& network_status() noexcept;

private:
    std::uint16_t ws_port_ = ExtraChain::Core::DefaultPeerPort;

    void connectWsService(const std::shared_ptr<WebSocketService>& service, bool requestListNodes = false);
    boost::asio::awaitable<void> connect_websocket(std::string   ip,
                                                   std::uint16_t port,
                                                   bool          request_list_nodes,
                                                   bool          is_constant,
                                                   bool          is_light);

    void send_message_connections(const std::string& serialized_message,
                                  const std::string& serialized_message_legacy,
                                  const MessageBody& non_serialized_message,
                                  SendMode           send_mode,
                                  const std::string& receiver_identifier,
                                  MessageType        message_type   = MessageType::Unknown,
                                  MessageStatus      status_info    = MessageStatus::NoStatus,
                                  PeerSelection      peer_selection = PeerSelection::All);

    void queue_live_dag_transaction(const Transaction&                     transaction,
                                    const std::string&                     source_identifier,
                                    const std::unordered_set<std::string>& ignored_identifiers);
    void flush_live_dag_batches();
    void send_live_dag_batch(const std::string& peer_identifier, DagTransactionBatch batch);
    void send_live_dag_transaction_to_legacy(const Transaction& transaction);
    bool remember_live_dag_hash(const std::string& hash);
    void forget_live_dag_hash(const std::string& hash);

    void clear_network_caches();
    void schedule_cache_cleanup();
    void schedule_reconnection(int delay_ms);
    void dispatch_serial(std::function<void()> handler);
    void queue_live_dag_transaction_serial(Transaction                     transaction,
                                           std::string                     source_identifier,
                                           std::unordered_set<std::string> ignored_identifiers);

    void add_all_services_identifiers_to_message(MessageBody& msg);

public:
    SafePtr<std::set<SocketService::Ptr>> connections() const;

    // Look up an active connection's peer_meta by its node identifier (the
    // string carried by Responder). Returns nullopt when the peer is not
    // currently connected. Response handlers must reject data when metadata is
    // absent; request handlers may use the legacy format for old peers.
    std::optional<PeerMeta> peer_meta_for(const std::string& identifier) const;
    // Whether this node and the peer compare their catalogs without the contents of vectors: one of the two does
    // not keep them all. Both sides see the same, it follows from the handshake
    bool compares_catalog_rows(const std::string& identifier) const;
    bool peer_keeps_chain(const std::string& identifier) const;
    // Who opened the link to this peer: only a peer this node dialled is known to listen at its address
    std::optional<SocketDirection> peer_direction(const std::string& identifier) const;
    bool                    server_status(Network::Protocol protocol = Network::Protocol::WebSocket) const;
    // Dials the due addresses of the book now
    void                    connect_network();
    // The built-in addresses an empty book starts from: a host shows by them which network this build enters
    const std::vector<std::string>& seed_addresses() const {
        return seed_addresses_;
    }
    void                    request_connection(std::string       ip,
                                               Network::Protocol protocol    = Network::Protocol::WebSocket,
                                               bool              request     = false,
                                               bool              is_constant = false,
                                               bool              is_light    = false);
    void                    request_endpoint(std::string   ip,
                                             std::uint16_t port,
                                             bool          request_list_nodes = false,
                                             bool          is_constant        = false,
                                             bool          is_light           = false);
    void                    disconnect_peer(std::string identifier);
    bool                    is_own_address(const std::string& ip) const;

protected:
    /**
     * @brief NetworkManager::check_message_count
     * @param msg
     * @return
     */
    bool check_message_count(const std::string& msg);

public:
    std::size_t msg_hash_list_size() const {
        return msg_hash_list_.size();
    }
    std::size_t messages_size() {
        return messages_->size();
    }
    std::size_t forwarded_messages_size() {
        return forwarded_messages_->size();
    }
    std::size_t connections_size() {
        return connections_->size();
    }

protected:
    virtual void check_connections_status();

public:
    void start_network();
    // Permanent offline for a revoked client: closes every socket, stops the
    // reconnect timer and refuses any new connections until process exit.
    void go_offline();
    void process();
    void reconnection();
    // The network of the device has just changed or the user waits: without a peer no address keeps its pause
    void reconnect_now();
    // Addresses this node keeps away from: no dial or reconnection goes there and a link to one is dropped
    void set_avoided_peers(const std::set<std::string>& ips);
    bool is_avoided_peer(const std::string& ip) const;
    // Custom messages are the host's own protocol, so the host decides whether peers awaiting an update keep them
    void allow_custom_for_restricted_peers(bool allowed);

private:
    [[nodiscard]] bool restricted_message_allowed(MessageType type, MessageStatus status, bool incoming) const;
    // A peer can list a loopback address only when it is on this host too
    void learn_address(std::string_view listed, std::string_view sender_ip);

    void check_port(std::string ip, Network::Protocol protocol, bool request, bool is_constant, bool is_light);
    void connect_node(std::string ip, Network::Protocol protocol, bool request, bool is_constant, bool is_light);
    void connect_to_websocket(std::string   ip,
                              std::uint16_t port,
                              bool          request_list_nodes,
                              bool          is_constant,
                              bool          is_light);
    [[nodiscard]] std::vector<SocketService::Ptr> connection_snapshot() const;
    void                                          remove_socket_connection(SocketService::Ptr connection);
    void                                          socket_error(Network::SocketServiceError error,
                                                               std::string                 error_data,
                                                               std::string                 ip,
                                                               std::string                 identifier,
                                                               SocketDirection             direction);

public:
    [[nodiscard]] const std::string& local_ip_value() const noexcept;


    void send_broadcast_message_further(const NetworkPackageStorage& package_data, bool legacy_dag_only = false);

    void                     save_to_cache(const std::string& serialized_message,
                                           SendMode           send_mode,
                                           const std::string& receiver_identifier);
    void                     send_from_cache();
    bool                     is_connection_exists(const std::string& identifier);
    bool                     is_active_connection_exists();
    int                      active_connections_count();
    int                      max_connections() const;
    std::vector<std::string> active_connection_identifiers() const;
    // Active peers that answer data requests: a peer awaiting an update only reads
    std::vector<std::string> active_data_peer_identifiers() const;
    std::vector<std::string> active_full_peer_identifiers() const;
    // Tells each peer once that this node began or stopped to keep the chain
    void announce_chain_mode();
    // Messages waiting in the outbound queue to this peer, or nothing when it is not connected
    std::optional<std::size_t> queued_messages(std::string_view identifier) const;
    std::vector<std::string> active_full_peers_with_capability(std::string_view capability) const;
    // Connected peers of the old network: they obtain data and updates, and change nothing
    std::vector<std::string> restricted_peers() const;
    std::int64_t             connection_pending_bytes(const std::string& identifier) const;

    std::optional<Actor<KeyPublic>> envelope_actor(const ActorId& actor_id);

    bool verify_envelope(const MessageBody&      message_body,
                         std::string_view        sign,
                         const std::string&      identifier,
                         const Actor<KeyPublic>* handshake_actor = nullptr);

    void message_received(const std::string& message, const std::string& ip, const std::string& identifier);

    bool        send_message_checker(MessageType      type,
                                     SendMode         send_mode,
                                     MessageStatus    status,
                                     const Responder& responder);
    std::string send_message_send(const std::string& data_serialized,
                                  const std::string& data_serialized_legacy,
                                  MessageType        type,
                                  SendMode           send_mode,
                                  MessageStatus      status,
                                  const Responder&   responder);
    std::string send_response(const std::string& data_serialized,
                              MessageType        type,
                              SendMode           send_mode,
                              MessageStatus      status,
                              const Responder&   responder) override;
    bool        needs_legacy_payload(SendMode send_mode, const Responder& responder) const;

    // Backward-compat overload for Responder::send_response in message_body.cpp.
    std::string send_message_send(const std::string& data_serialized,
                                  MessageType        type,
                                  SendMode           send_mode,
                                  MessageStatus      status,
                                  const Responder&   responder) {
        return send_message_send(data_serialized, {}, type, send_mode, status, responder);
    }

    template <class T>
    std::string send_message(const T&         data,
                             MessageType      type,
                             SendMode         send_mode,
                             MessageStatus    status    = MessageStatus::NoStatus,
                             const Responder& responder = Responder(nullptr)) {
        bool check = send_message_checker(type, send_mode, status, responder);
        if (!check) {
            return "";
        }

        // Serialize the payload in the current wire format (see WireFormat::wire()).
        // Forced via an explicit scope so it never depends on whatever ambient
        // scope a receive handler may have left active on this thread.
        std::string data_serialized;
        {
            WireFormat::Scope scope(WireFormat::wire());
            data_serialized = MessagePack::serialize(data);
        }
        // TEMPORARY 0.26 legacy compat: hex variant for pre-0.26 peers, picked
        // per-peer by send_message_connections. Drop with the wire() shim.
        std::string data_serialized_legacy;
        if (needs_legacy_payload(send_mode, responder)) {
            WireFormat::Scope scope(WireFormat::Mode::Legacy);
            data_serialized_legacy = MessagePack::serialize(data);
        }
        auto message_id =
            send_message_send(data_serialized, data_serialized_legacy, type, send_mode, status, responder);
        return message_id;
    }

    template <class T>
    std::string send_broadcast(const T& data, MessageType type, MessageStatus status = MessageStatus::NoStatus) {
        auto message_id = send_message(data, type, SendMode::Broadcast, status);
        return message_id;
    }

    SafePtr<std::map<NetworkReconnect, std::string>> reconnections();

    CalculateTraffic* calculate_traffic() const;
    std::string       public_ip() const;
    void              set_public_ip(const std::string& newPublic_ip, const std::string& reporter = {});

    [[nodiscard]] ActorId     local_network_id() const override;
    [[nodiscard]] bool                                  defer_network_id_adoption() const override;
    void                      adopt_network_id(const ActorId& network_id) override;
    [[nodiscard]] std::string local_node_identifier() const override;
    [[nodiscard]] DfsMode     local_dfs_mode() const override;
    [[nodiscard]] bool                                  local_keeps_chain() const override;
    [[nodiscard]] std::optional<Actor<KeyPublic>>       local_system_actor() const override;
    [[nodiscard]] std::string                           local_node_nonce() const override;
    std::expected<Signature, Cryptography::CryptoError> sign_handshake(const Bytes& transcript) const override;
    [[nodiscard]] bool has_active_duplicate(std::string_view identifier, const SocketService* candidate) override;
    [[nodiscard]] int  active_peer_count() const override;
    [[nodiscard]] int  peer_limit() const override;
    [[nodiscard]] std::set<PeerConnection> shareable_peers(std::string_view remote_ip) const override;
    void peer_authenticated(std::string_view identifier, std::string_view public_ip) override;
    [[nodiscard]] std::uint16_t local_server_port() const override;
    [[nodiscard]] bool          peer_processing_enabled() const override;
};
