/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <boost/describe.hpp>

enum class DagMode {
    Full,
    Light
};

enum class DfsMode {
    Full,
    Light,
    Selective
};

enum class Force {
    None,
    Active
};

inline constexpr int CURRENT_DAG_VERSION = 100;
inline constexpr int CURRENT_DFS_VERSION = 100;

enum class ChainIndexMode {
    Disabled,
    Enabled
};

struct ExtraChainSettings {
    std::optional<std::string>    gateway;
    std::optional<DagMode>        dag_mode;
    std::optional<DfsMode>        dfs_mode;
    std::optional<std::string>    node_identifier;
    std::optional<std::string>    node_nonce;
    std::optional<int>            dag_version;
    std::optional<int>            dfs_version;
    std::optional<ChainIndexMode> chain_index_mode;
    std::optional<std::string>    dag_audit_cursor;
    // A client application mines by its user's choice, and keeps the full chain only while it does
    std::optional<bool>           mining;
    // Replaces the built-in seed addresses. A node of a private or test network sets an empty list: else an
    // empty address book dialed the hosts of the main network and showed them its network and node identifier
    std::optional<std::vector<std::string>> seeds;
};

BOOST_DESCRIBE_STRUCT(ExtraChainSettings,
                      (),
                      (gateway,
                       dag_mode,
                       dfs_mode,
                       node_identifier,
                       node_nonce,
                       dag_version,
                       dfs_version,
                       chain_index_mode,
                       dag_audit_cursor,
                       mining,
                       seeds))

namespace Network {

    inline bool        isStartedServer = true;
    inline bool        networkDebug    = false;
    inline std::size_t maxConnections =
#if defined(IS_APP_UI_CLIENT) && (defined(__ANDROID__) || defined(EXTRACHAIN_IOS))
        4;
#elif defined(IS_APP_UI_CLIENT)
        5;
#else
        1000;
#endif

    enum class Protocol {
        Undefined = 0,
        Udp       = 1,
        WebSocket = 2
    };

    enum class SocketServiceError {
        Unknown,
        VersionTooOld,
        VersionTooNew,
        IncompatibleNetwork,
        IncompatibleIdentifier,
        DuplicateIdentifier,
        IncorrectPublicKey,
        IncorrectFirstMessage,
        MaxConnections,
        PeerUnavailable,
        EmptyMessage,
        IncorrectMessage,
        CantSend,
        PhysicalKill,
        IncorrectHandshake,
        PongLost,
        Secs10Inactive
    };

} // namespace Network
