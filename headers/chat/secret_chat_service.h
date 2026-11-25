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

#include <QObject>
#include <QTimer>

#include <extrachain_global.h>

#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "chat/secret_route.h"

class ExtraChainNode;
struct NetworkPackageStorage;
struct CustomMessage;

// Secret chats on the network: a full node routes envelopes for the devices connected to it, and
// a signed-in profile can run its own secret chat device. Both talk through Custom messages tagged
// `CustomAppSecretChat`, sent to one connection at a time. Everything lives in memory.
class EXTRACHAIN_EXPORT SecretChatService : public QObject {
    Q_OBJECT

public:
    explicit SecretChatService(ExtraChainNode *node);
    ~SecretChatService() override;

    // The device of the signed-in profile; its identity comes from the profile seed
    bool start_client();
    void stop_client();
    bool client_running() const;

    // Events of the device, on this object's thread
    void set_event_handler(std::function<void(const SecretChat::Event &)> handler);

    // What others need to start a chat with this device, as hex
    std::string bundle_hex() const;
    std::expected<std::string, SecretChat::Error> start_chat(const std::string &bundle_hex, const std::string &text);
    std::expected<std::string, SecretChat::Error> send_text(const std::string &chat_hex, const std::string &text);
    std::vector<std::string>                      chats() const;
    std::optional<std::string>                    safety_number(const std::string &chat_hex) const;
    std::string                                   route() const;
    bool                                          router_running() const;
    SecretChat::RouterStats                       router_stats() const;

    static std::string to_hex(std::span<const std::uint8_t> bytes);
    static std::optional<SecretChat::Bytes> from_hex(const std::string &hex);

private:
    void on_custom(const std::string &connection, const std::string &data);
    void on_socket(const std::string &ip, const std::string &connection);
    void on_timer();
    void send_route(const std::string &connection, const SecretChat::Bytes &data);
    void deliver_local(bool to_router, const SecretChat::Bytes &data);
    void log_abuse(const std::string &connection, std::string_view what);
    void log_event(const SecretChat::Event &event) const;
    static std::uint64_t now_ms();

    ExtraChainNode                                 *node_;
    QTimer                                          timer_;
    std::unique_ptr<SecretChat::Router>             router_;
    std::unique_ptr<SecretChat::Client>             client_;
    std::set<std::string>                           client_links_;
    std::map<std::string, std::uint64_t>            abuse_logged_;
    std::function<void(const SecretChat::Event &)>  event_handler_;
};
