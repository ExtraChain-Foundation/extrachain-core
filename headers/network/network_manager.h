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

#include <QTimer>
#include <QtCore/QMutex>
#include <QtCore/QRandomGenerator>
#include <QtNetwork/QNetworkAddressEntry>
#include <QtNetwork/QNetworkInterface>
#include <QtNetwork/QNetworkProxy>
#include <QtWebSockets/QWebSocketServer>
#include <mutex>
#include <set>
#include <string>
#include <shared_mutex>
#include <vector>

#include "managers/account_controller.h"
#include "managers/extrachain_node.h"
#include "network/isocket_service.h"
#include "network/message_body.h"
#include "network/network_status.h"
#include "dfs/dfs_utils.h"
#include "utils/exc_utils.h"
#include "utils/safeptr.h"

class SocketService;
class WebSocketService;
class UPNPConnection;
class UPnPConnector;
class NetworkReceiveQueue;
class NetworkReceiveMetrics;
struct NetworkReceivedMessage;

class CalculateTraffic {
private:
    struct TrafficStats {
        std::uint64_t bytesSent     = 0;
        std::uint64_t bytesReceived = 0;
    };

    std::unordered_map<std::string, TrafficStats>
                      m_trafficStats; // Container for storing traffic of each connection
    std::shared_mutex m_mutex;        // Mutex for thread safety in Singleton instance access

    // Private constructor to prevent instantiation
    CalculateTraffic() {
    }

    static CalculateTraffic* calculateTraffic_;

public:
    // Deleted copy constructor and assignment operator to prevent copying
    CalculateTraffic(const CalculateTraffic&)            = delete;
    CalculateTraffic& operator=(const CalculateTraffic&) = delete;

    // Static method to access the Singleton instance
    static CalculateTraffic* get_instance();

    // Method for adding sent bytes data for a specific connection
    void add_bytes_sent(const std::string& ip, qint64 bytes);

    // Method for adding received bytes data for a specific connection
    void add_bytes_received(const std::string& connectionId, qint64 bytes);

    // Method for getting the total number of sent bytes data for a specific connection
    qint64 total_bytes_sent_from_connection(const std::string& ip);

    // Method for getting the total number of received bytes data for a specific connection
    qint64 total_bytes_received_from_connection(const std::string& ip);

    // Method for gettint pair of sent and recieved bytes from all connections
    std::pair<uint64_t, uint64_t> total_bytes();
};

struct NetworkReconnect {
    QString           ip;
    quint16           port;
    Network::Protocol protocol;
    // quint64 lastTry;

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
        return NetworkReconnect { .ip       = QString::fromStdString(wsConnection.address),
                                  .port     = static_cast<quint16>(wsConnection.port),
                                  .protocol = Network::Protocol::WebSocket };
    }

    void print() const {
        eLog("[NetworkReconnect] ip: {}, port: {}", ip, port);
    }
};

inline size_t qHash(const NetworkReconnect& reconnect) {
    return qHash(reconnect.ip) + qHash(reconnect.port) + qHash(int(reconnect.protocol));
}

struct MessageIdDataWaiting {
    std::string identifier;
    qint64      time;
    std::string cached_message;
    // msg type
};

struct MessageIdDataReceived {
    std::string identifier;
    qint64      time;
};

static const std::string NetworkCacheFile = "tmp/network.cache";

class Responder {
public:
    Responder(NetworkManager* manager = nullptr)
        : network_manager(manager) {
    }

    Responder(const Responder&) = default;

    template <class T>
    std::string send_response(const T& data, MessageType type, SendMode send_mode, MessageStatus status) const {
        if (network_manager == nullptr) {
            return "";
        }

        auto data_serialized = MessagePack::serialize(data);
        auto send_result     = send_response_impl(data_serialized, type, send_mode, status);
        return send_result;
    }

    const std::string& message_id() const {
        return message_id_;
    }

    const std::string& ip() const {
        return ip_;
    }

    const std::unordered_set<std::string>& identifiers() const {
        return identifiers_;
    }

    const NodeId& node_id() const {
        return node_id_;
    }

    int luminance() const {
        return luminance_;
    }

    bool add_identifier(const std::string& identifier) {
        if (identifier.empty()) {
            return false;
        }

        return identifiers_.insert(identifier).second;
    }

    bool remove_identifier(const std::string& identifier) {
        if (identifier.empty()) {
            return false;
        }

        return identifiers_.erase(identifier) != 0;
    }

    void set_ip(const std::string& ip) {
        ip_ = ip;
    }

    void set_message_id(const std::string& message_id) {
        message_id_ = message_id;
    }

    void set_message_type(MessageType type) {
        message_type_ = type;
    }

    void set_node_id(const NodeId& node_id) {
        node_id_ = node_id;
    }

    void set_luminance(int luminance) {
        luminance_ = luminance;
    }

    Responder with_new_message_id() const {
        Responder responder   = *this;
        responder.message_id_ = generate_message_id();
        return responder;
    }

    bool empty() const {
        return identifiers_.empty() && message_id_.empty();
    }

    Responder& operator=(const Responder&) = default;

private:
    std::string send_response_impl(const std::string& data_serialized,
                                   MessageType        type,
                                   SendMode           send_mode,
                                   MessageStatus      status) const;

    MessageType message_type_;
    // MessageStatus                   message_status_;
    std::string                     ip_;
    std::unordered_set<std::string> identifiers_;
    std::string                     message_id_;
    NodeId                          node_id_;
    int                             luminance_      = 0;
    NetworkManager*                 network_manager = nullptr;
};

/**
 * @brief The NetworkManager class
 * Creates Discovery, Server and Sockets services
 */
class EXTRACHAIN_EXPORT NetworkManager : public QObject {
    Q_OBJECT

private:
    bool                            active_ = false;
    std::set<std::string>           failed_ips_;
    // Port probes in flight: each one turns into a socket, so they count against the limit
    int                             pending_port_checks_ = 0;
    std::unique_ptr<UPNPConnection> upnp_dis_;
    std::unique_ptr<UPNPConnection> upnp_net_;
    std::unique_ptr<UPnPConnector>  upnp_connector_;
    QMap<std::string, std::pair<int, qint64>> msg_hash_list_ = {};

    ExtraChainNode*                       node;
    std::unique_ptr<NetworkReceiveQueue> receive_queue_;
    std::shared_ptr<QNetworkAddressEntry> local_;
    QWebSocketServer*                     ws_server_ = nullptr;

    SafePtr<std::set<SocketService*>>            connections_;
    SafePtr<std::map<NetworkReconnect, QString>> reconnections_to_identifier_;
    NetworkStatus                                network_status_;

    struct ReconnEntry {
        uint64_t attempts       = 0;
        qint64   next_attempt_ms = 0;
    };
    std::map<std::string, ReconnEntry> reconn_;
    mutable std::mutex                 avoided_peers_mutex_;
    std::set<std::string>              avoided_peers_;

    mutable std::mutex           custom_apps_mutex_;
    std::map<std::string, bool>  custom_apps_;
    // Empty when the tag is not claimed here, otherwise whether the node relays it as well
    std::optional<bool> custom_app_claim(const std::string& app) const;

    SafePtr<std::map<std::string, std::pair<std::string, QDateTime>>>           messages_;
    std::map<std::string, MessageIdDataWaiting>                                 messages_waiting_;
    std::map<std::string, MessageIdDataReceived>                                messages_received_;
    QTimer*                                                                     reconnect_timer_;
    std::atomic_bool                                                            offline_ { false };
    QTimer*                                                                     clear_network_caches_timer_;
    CalculateTraffic*                                                           calculate_traffic_;
    SafePtr<std::unordered_map<std::string, std::pair<std::string, QDateTime>>> forwarded_messages_;

    std::string              public_ip_;
    std::vector<std::string> first_nodes_ =
#ifdef QT_DEBUG
        {
            "57.128.191.73", // test node 1
            "57.128.191.74", // test node 2
            "57.128.200.221" // test node 3
        };
#else
        {
            "51.68.181.52", // release node 1
            "149.33.19.250" // release node 2
        };
#endif
    std::string first_node_;

public:
    explicit NetworkManager(ExtraChainNode* node, std::uint16_t port);
    ~NetworkManager();
    void                        local_inizialization();
    std::pair<QString, QString> search_public_ip_and_country_(const QString& ip = "", bool alt = false);

    bool remove_one_connection();

    // protected:
    // std::uint16_t tcp_port = 17593;
    std::uint16_t ws_port = 17593;

private:
    void connectWsService(WebSocketService* ws, bool requestListNodes = false);
    struct PendingReceive;
    void prepare_received(const NetworkReceivedMessage& incoming);
    void resume_received(const std::shared_ptr<PendingReceive>& pending);
    void dispatch_received(const PendingReceive& pending);

    void send_message_connections(const std::string& serialized_message,
                                  const MessageBody& non_serialized_message,
                                  SendMode           send_mode,
                                  const std::string& receiver_identifier,
                                  MessageType        message_type = MessageType::Unknown,
                                  MessageStatus      status_info  = MessageStatus::NoStatus);

    void clear_network_caches();

    void add_all_services_identifiers_to_message(MessageBody& msg);

public:
    bool is_first_node(const std::string& identifier); // detect for safety
    SafePtr<std::set<SocketService*>> connections() const;
    bool server_status(Network::Protocol protocol = Network::Protocol::WebSocket) const;
    void connect_network();
    // True if `ip` is one of this host's own (non-loopback) interface addresses,
    // i.e. this node is the network seed and must not re-dial itself.
    bool is_own_address(const std::string& ip) const;

public slots:
    void remove_connection(const QString& identifier);
    void check_port(const QString ip, Network::Protocol protocol, const bool request, const bool isConstant);
    bool check_port_sync(const QString& ip, Network::Protocol protocol, const bool request, const bool isConstant);

signals:
    void finished(); // ThreadPool
    void connect_to_node(const QString&    ip,
                         Network::Protocol protocol,
                         const bool        request    = false,
                         const bool        isConstant = false,
                         const bool        is_light   = false);

protected:
    void connect_to_websocket(const QString& ip,
                              quint16        port,
                              bool           requestListNodes = false,
                              const bool     isConstant       = false,
                              const bool     is_light         = false);

    /**
     * @brief NetworkManager::check_message_count
     * @param msg
     * @return
     */
    bool check_message_count(const std::string& msg);

public:
    size_t msg_hash_list_size() const { return msg_hash_list_.size(); }
    size_t messages_size() { return messages_->size(); }
    size_t forwarded_messages_size() { return forwarded_messages_->size(); }
    size_t connections_size() { return connections_->size(); }

private slots:
    void onNewWsConnection();

protected slots:
    virtual void check_connections_status();
    void         start_discovery();

public slots:
    void start_network();
    // Permanent offline for a revoked client: closes every socket, stops the
    // reconnect timer and refuses any new connections until process exit.
    void go_offline();
    void connect_to_node_slot(const QString&    ip,
                              Network::Protocol protocol,
                              const bool        request    = false,
                              bool              isConstant = false,
                              const bool        is_light   = false);
    void process();
    void reconnection();
    void setup_proxy(QNetworkProxy::ProxyType type,
                     const QString&           hostName,
                     quint16                  port,
                     const QString&           user,
                     const QString&           password);

private slots:
    void remove_socket_connection();
    void socket_error(Network::SocketServiceError error,
                      QString                     errorData,
                      std::string                 ip,
                      std::string                 identifier,
                      SocketDirection             direction);

public:
    QString local_ip(); // TODO: remove

    void        initialize_first_node();
    std::string first_node();
    bool        save_first_node(const std::string_view first_node);

    void send_broadcast_message_further(const NetworkPackageStorage& package_data);

    // An application claims a tag of Custom messages. A message with a claimed tag is handed to
    // customMessageReceived, and when `relay` is set the node also passes it on. A message with a
    // tag nobody here claimed is passed on untouched and never reaches another application's
    // handler, so two applications on one network cannot swallow each other's traffic.
    void register_custom_app(const std::string& app, bool relay);

    void save_to_cache(const std::string& serialized_message,
                       SendMode           send_mode,
                       const std::string& receiver_identifier);
    void send_from_cache();
    bool is_connection_exists(const std::string& identifier);
    bool is_active_connection_exists();
    int  active_connections_count();
    std::vector<std::string> active_connection_identifiers() const;
    // Address of an active connection; empty when there is none
    std::string connection_ip(const std::string& identifier) const;
    // Sockets not closed yet, handshaken or still opening
    int  open_connections_count();

    void message_received(const std::string& message, const std::string& ip, const std::string& identifier);
    void queue_luminance_cleanup();
    void stop_receive();
    std::shared_ptr<const NetworkReceiveMetrics> receive_metrics() const;

    QString found_current_identifier(QString ip, quint16 port);

    bool        send_message_checker(MessageType      type,
                                     SendMode         send_mode,
                                     MessageStatus    status,
                                     const Responder& responder);
    std::string send_anonymous_serialized(const std::string& data_serialized, MessageType type);
    std::string send_message_send(const std::string& data_serialized,
                                  MessageType        type,
                                  SendMode           send_mode,
                                  MessageStatus      status,
                                  const Responder&   responder);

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

        auto data_serialized = MessagePack::serialize(data);
        auto message_id      = send_message_send(data_serialized, type, send_mode, status, responder);
        return message_id;
    }

    // Broadcasts without naming this device or its profile: every message gets a new sender id, node
    // identifier and signing key. Relays pass a message on without checking its sender (see
    // message_received), so it travels like any other. Only for traffic that authenticates itself
    // inside, such as secret chats; the first node still sees the connection it came on.
    template <class T>
    std::string send_anonymous_broadcast(const T& data, MessageType type) {
        if (!send_message_checker(type, SendMode::Broadcast, MessageStatus::NoStatus, Responder(nullptr))) {
            return "";
        }
        return send_anonymous_serialized(MessagePack::serialize(data), type);
    }

    template <class T>
    std::string send_broadcast(const T& data, MessageType type, MessageStatus status = MessageStatus::NoStatus) {
        auto message_id = send_message(data, type, SendMode::Broadcast, status);
        return message_id;
    }

    // Addresses this node keeps away from: no dial or reconnection goes there and a link to one is dropped;
    // the first nodes never are
    void set_avoided_peers(const std::set<std::string>& ips);
    bool is_avoided_peer(const std::string& ip) const;

    SafePtr<std::map<NetworkReconnect, QString>> reconnections();

    CalculateTraffic* calculate_traffic() const;

    std::string public_ip() const;
    void        set_public_ip(const std::string& newPublic_ip);

signals:
    void newSocketActivated();
    void newSocketActivatedWithParams(const std::string ip, const std::string identifier);
    void connectionStatusChanged(bool status);
    void connectionsCountChanged(int socketsCount);
    void connectionError(Network::SocketServiceError error, QString ip, QString identifier, QString errorData);
    void messageCountReceived(SectionId count);
    void customMessageReceived(const NetworkPackageStorage packageData, const CustomMessage customPackage);
    void messageReceivedSignal(const std::string& message, const std::string& ip, const std::string& identifier);
};
