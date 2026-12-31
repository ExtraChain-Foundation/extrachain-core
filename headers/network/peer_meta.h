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

#include <array>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include "chain/actor.h"

inline constexpr std::string_view DAG_TX_BATCH_CAPABILITY     = "dag_tx_batch_v1";
inline constexpr std::string_view TOKEN_MIGRATION_CAPABILITY  = "contract_token_migration_v1";
inline constexpr std::string_view DAG_REPAIR_CAPABILITY       = "dag_repair_v1";
inline constexpr std::string_view SHADOW_RELAY_CAPABILITY     = "shadow_relay_v1";
inline constexpr std::string_view SHADOW_START_CAPABILITY         = "shadow_start_v1";
inline constexpr std::string_view SHADOW_STORAGE_READY_CAPABILITY = "shadow_storage_ready_v1";
inline constexpr std::string_view WALLET_HISTORY_CAPABILITY   = "wallet_history_v1";
inline constexpr std::string_view TRANSFER_FEED_CAPABILITY       = "transfer_feed_v1";
inline constexpr std::string_view SHADOW_INTENT_OFFER_CAPABILITY = "shadow_intent_offer_v1";
inline constexpr std::string_view SHADOW_RELAY_OFFER_CAPABILITY   = "shadow_relay_offer_v1";
inline constexpr std::string_view DFS_CATALOG_ROOT_CAPABILITY    = "dfs_catalog_root_v1";
inline constexpr std::string_view BASE_STATE_CAPABILITY           = "base_state_v1";
// With a peer that does not keep every vector the catalogs are compared without their contents, and it names
// the vectors that it holds, see Dfs::Packets::HeldVector
inline constexpr std::string_view DFS_HELD_VECTORS_CAPABILITY = "dfs_held_vectors_v1";
// The peer reads ChainMode. LIGHT_CHAIN comes from one that keeps no chain: it can neither use nor answer
// the traffic of the consensus
inline constexpr std::string_view CHAIN_MODE_CAPABILITY  = "chain_mode_v1";
inline constexpr std::string_view LIGHT_CHAIN_CAPABILITY = "light_chain_v1";
// The peer reads messages packed by zstd, see packet_compression.h
inline constexpr std::string_view PACKET_COMPRESSION_CAPABILITY = "packet_zstd_v1";
// v5 also shipped a nine-field mining epoch; v6 kept ten fields and counted mining epochs in heights.
// v7 batches carry their parent block time and mining epochs follow it. v8 votes have a weight and one
// view number for the whole epoch, and a block is final after three consecutive views. v9 has no
// committee: the start document and the stake state give the participants, and votes have VRF seats.
inline constexpr std::string_view SHADOW_CONSENSUS_CAPABILITY = "shadow_consensus_v9";
// Old v5 to v8 peers require these advertisements before they can request update files.
// They never grant Shadow access in a current node.
inline constexpr std::array<std::string_view, 4> SHADOW_OLD_DATA_CAPABILITIES { "shadow_consensus_v5",
                                                                                "shadow_consensus_v6",
                                                                                "shadow_consensus_v7",
                                                                                "shadow_consensus_v8" };

#include "core/types.h"

/**
 * Snapshot of what we know about a peer after handshake.
 * Populated once in SocketService::check_first_message(), then consumed by
 * send and receive handlers to pick a compatible wire format or feature set.
 *
 * Add fields here (plus matching predicates) as new protocol features land —
 * handlers should never branch on raw version numbers directly.
 */
struct PeerMeta {
    std::string                version;      // frozen 0.25.0 protocol-compat anchor
    std::optional<std::string> node_version; // real release version, e.g. "0.26.0"; nullopt = pre-0.26 peer
    std::optional<int>         dag_version;  // storage schema; nullopt = pre-versioning peer
    std::optional<int>         dfs_version;  // placeholder, filled once DFS adds the field
    std::set<std::string>      capabilities;
    DfsMode                    dfs_mode = DfsMode::Full;
    bool                       authenticated   = false;
    bool                       update_required = false;
    std::optional<Actor<KeyPublic>> handshake_actor;
    ActorId                         handshake_network_id;
    // socket_mode lives on SocketService itself — not duplicated here to avoid
    // dragging the Qt-heavy isocket_service.h into every handler that reads PeerMeta.

    // Capability predicates — defined next to the data so handlers don't
    // encode version arithmetic in ad-hoc checks.

    // TEMPORARY 0.26 legacy compat: pre-0.26 peer (no pack-sync/snapshots, hex
    // wire) drives the file-sync fallback. Always false once all nodes >= 0.26.
    bool is_legacy_dag() const {
        return !dag_version.has_value() || *dag_version < CURRENT_DAG_VERSION;
    }

    // Peer understands whole-pack transfer messages (Phase 13).
    bool supports_pack_sync() const {
        return dag_version.value_or(0) >= CURRENT_DAG_VERSION;
    }

    // Peer advertised a real release version (>= 0.26); pre-0.26 peers omit it.
    bool is_new_node() const {
        return node_version.has_value();
    }

    bool supports_dag_tx_batch() const {
        return capabilities.contains(std::string(DAG_TX_BATCH_CAPABILITY));
    }

    bool supports_token_migration() const {
        return capabilities.contains(std::string(TOKEN_MIGRATION_CAPABILITY));
    }

    bool supports_dag_repair() const {
        return capabilities.contains(std::string(DAG_REPAIR_CAPABILITY));
    }

    bool supports_chain_mode() const {
        return capabilities.contains(std::string(CHAIN_MODE_CAPABILITY));
    }

    bool reads_packed_messages() const {
        return capabilities.contains(std::string(PACKET_COMPRESSION_CAPABILITY));
    }

    bool supports_shadow_consensus() const {
        return !update_required && capabilities.contains(std::string(SHADOW_CONSENSUS_CAPABILITY));
    }

    bool supports_shadow_start() const {
        return authenticated && supports_shadow_consensus()
               && capabilities.contains(std::string(SHADOW_START_CAPABILITY));
    }
};
