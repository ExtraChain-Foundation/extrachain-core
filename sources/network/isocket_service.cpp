/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "network/isocket_service.h"

#include "encryption/box_session.h"
#include "network/packet_compression.h"
#include "network/peer_identity.h"

#include "extrachain_version.h"
#include "utils/exc_logs.h"
#include "utils/serialization.h"
#include "utils/version.h"

namespace {
    Bytes handshake_transcript(SocketService::HandshakeMessage message) {
        message.signature = { };
        return ByteArray("extrachain-peer-handshake-v1:" + Json::serialize(message)).toBytes();
    }
} // namespace

SocketService::SocketService(PeerContext& context)
    : context_(context) {
    private_key_.generate_random();
}

SocketService::~SocketService() = default;

bool SocketService::set_peer_key(const PublicKey& key) {
    auto session = Cryptography::BoxSession::create(private_key_.secret_key(), key);
    if (!session.has_value()) {
        box_session_.reset();
        return false;
    }
    public_key_  = KeyPublic(key);
    box_session_ = std::move(session.value());
    return true;
}

const std::string& SocketService::identifier() const noexcept {
    return identifier_;
}

const std::string& SocketService::ip() const noexcept {
    return ip_;
}

DfsMode SocketService::dfs_mode_socket() const noexcept {
    return dfs_mode_socket_;
}

std::int64_t SocketService::bytes_compressed() const noexcept {
    return bytes_compressed_.load(std::memory_order_relaxed);
}

std::int64_t SocketService::bytes_outgoing() const noexcept {
    return bytes_outgoing_.load(std::memory_order_relaxed);
}

std::int64_t SocketService::bytes_incoming() const noexcept {
    return bytes_incoming_.load(std::memory_order_relaxed);
}

std::int64_t SocketService::last_incoming_ms() const noexcept {
    return last_incoming_ms_.load(std::memory_order_relaxed);
}

std::int64_t SocketService::steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool SocketService::is_constant() const noexcept {
    return constant_.load(std::memory_order_acquire);
}

SocketMode SocketService::mode() const noexcept {
    return mode_;
}

SocketDirection SocketService::direction() const noexcept {
    return direction_;
}

std::uint64_t SocketService::timestamp() const noexcept {
    return timestamp_;
}

const PeerMeta& SocketService::peer_meta() const noexcept {
    return peer_meta_;
}

bool SocketService::is_closed() const noexcept {
    return closed_.load(std::memory_order_acquire);
}

bool SocketService::keeps_chain() const noexcept {
    return keeps_chain_.load(std::memory_order_acquire);
}

void SocketService::set_keeps_chain(bool value) noexcept {
    keeps_chain_.store(value, std::memory_order_release);
}

bool SocketService::told_keeps_chain() const noexcept {
    return told_keeps_.load(std::memory_order_acquire);
}

void SocketService::set_told_keeps_chain(bool value) noexcept {
    told_keeps_.store(value, std::memory_order_release);
}

DfsMode SocketService::told_dfs_mode() const noexcept {
    return told_dfs_mode_.load(std::memory_order_acquire);
}

void SocketService::set_told_dfs_mode(DfsMode mode) noexcept {
    told_dfs_mode_.store(mode, std::memory_order_release);
}

std::size_t SocketService::queue_size() const {
    std::scoped_lock lock(queue_mutex_);
    return high_queue_.size() + normal_queue_.size() + low_queue_.size();
}

void SocketService::set_constant(bool constant) noexcept {
    constant_.store(constant, std::memory_order_release);
}

void SocketService::set_direction(SocketDirection direction) noexcept {
    direction_ = direction;
}

std::int64_t SocketService::pending_bytes() const noexcept {
    return queued_bytes_.load(std::memory_order_relaxed);
}

bool SocketService::check_first_message(const HandshakeMessage& handshake) {
    eLog("[Socket] First message: {} | IP: {} | network id: {}", direction_, ip_, context_.local_network_id());

    const bool legacy = handshake.system_actor.id().is_zero()
                        && handshake.system_actor.key().public_key() == PublicKey { }
                        && handshake.node_nonce.empty() && handshake.session_key == PublicKey { }
                        && handshake.peer_session_key == PublicKey { } && handshake.signature == Signature { };
    if (!legacy) {
        if (handshake.system_actor.empty() || !handshake.system_actor.has_valid_id()) {
            eWarning("[Socket] First message from {} refused: system actor {} is {}",
                     ip_,
                     handshake.system_actor.id(),
                     handshake.system_actor.empty() ? "empty" : "not derived from its key");
            return false;
        }
        if (handshake.session_key != public_key_.public_key()
            || handshake.peer_session_key != private_key_.public_key()) {
            eWarning("[Socket] First message from {} refused: its session keys belong to another link", ip_);
            return false;
        }
        const auto claimed =
            Network::peer_identifier(handshake.system_actor.key().public_key(), handshake.node_nonce);
        if (!claimed.has_value() || claimed.value() != handshake.identifier) {
            eWarning("[Socket] First message from {} refused: identifier {} does not match its key and nonce",
                     ip_,
                     handshake.identifier);
            return false;
        }
        const auto verified =
            handshake.system_actor.key().verify(handshake_transcript(handshake), handshake.signature);
        if (!verified.has_value() || !verified.value()) {
            eWarning("[Socket] First message from {} refused: bad signature", ip_);
            return false;
        }
    } else if (public_key_.public_key() == PublicKey { }) {
        eWarning("[Socket] First message from {} refused: a legacy peer without a session key", ip_);
        return false;
    }

    identifier_      = legacy ? Utils::calculate_hash("extrachain-restricted-peer-v1:"
                                                          + ByteArray(public_key_.public_key()).toString()
                                                          + ByteArray(private_key_.public_key()).toString(),
                                                      Utils::HashAlgorithm::Blake3)
                              : handshake.identifier;
    dfs_mode_socket_ = handshake.dfs_mode;
    peer_meta_       = PeerMeta {
              .version         = handshake.version,
              .node_version    = handshake.node_version,
              .dag_version     = handshake.dag_version,
              .dfs_version     = std::nullopt,
              .capabilities    = handshake.capabilities.value_or(std::set<std::string> {}),
              .dfs_mode        = handshake.dfs_mode,
              .authenticated   = !legacy,
              .update_required = legacy || !handshake.capabilities.has_value()
                           || !handshake.capabilities.value().contains(std::string(SHADOW_CONSENSUS_CAPABILITY)),
              .handshake_actor = legacy ? std::nullopt : std::optional(handshake.system_actor),
    };

    if (peer_meta_.update_required) {
        peer_meta_.capabilities.clear();
        eInfo("[Socket] Peer {} requires an update to {}: restricted data access; Shadow and rewards disabled",
                 identifier_,
                 extrachain_node_version);
    }
    set_keeps_chain(!peer_meta_.capabilities.contains(std::string(LIGHT_CHAIN_CAPABILITY)));
    if (handshake.socket_mode == SocketMode::Light || peer_meta_.update_required) {
        mode_ = SocketMode::Light;
    }

    if (const auto result = Utils::compare_versions(extrachain_version, handshake.version);
        result != Utils::VersionCompareResult::Same) {
        const auto error = result == Utils::VersionCompareResult::Newer
                               ? Network::SocketServiceError::VersionTooNew
                               : Network::SocketServiceError::VersionTooOld;
        if (on_error) {
            on_error(shared_from_this(), error, handshake.version, ip_, identifier_, direction_);
        }
        return false;
    }

    const auto remote_network = ActorId::create(handshake.network_id);
    if (!remote_network.has_value()) {
        return false;
    }

    peer_meta_.handshake_network_id = remote_network.value();
    const auto local_network = context_.local_network_id();
    if (!legacy && !context_.defer_network_id_adoption() && local_network.is_zero()
        && !remote_network.value().is_zero()) {
        context_.adopt_network_id(remote_network.value());
    }
    if (!local_network.is_zero() && !remote_network.value().is_zero() && local_network != remote_network.value()) {
        if (on_error) {
            on_error(shared_from_this(),
                     Network::SocketServiceError::IncompatibleNetwork,
                     handshake.network_id,
                     ip_,
                     identifier_,
                     direction_);
        }
        return false;
    }

    if (identifier_ == context_.local_node_identifier()) {
        if (on_error) {
            on_error(shared_from_this(),
                     Network::SocketServiceError::IncompatibleIdentifier,
                     {},
                     ip_,
                     identifier_,
                     direction_);
        }
        return false;
    }

    if (context_.has_active_duplicate(identifier_, this)) {
        if (on_error) {
            on_error(shared_from_this(),
                     Network::SocketServiceError::DuplicateIdentifier,
                     {},
                     ip_,
                     identifier_,
                     direction_);
        }
        return false;
    }

    if (disconnected_.load(std::memory_order_acquire)) {
        // A peer that starts dials several links at once and closes the spare ones
        eInfo("[Socket] First message from {} dropped: the link is already closed", ip_);
        return false;
    }
    if (context_.active_peer_count() >= context_.peer_limit()) {
        if (on_error) {
            on_error(shared_from_this(),
                     Network::SocketServiceError::MaxConnections,
                     {},
                     ip_,
                     identifier_,
                     direction_);
        }
        return false;
    }
    if (!handshake.is_available) {
        if (on_error) {
            on_error(shared_from_this(),
                     Network::SocketServiceError::PeerUnavailable,
                     {},
                     ip_,
                     identifier_,
                     direction_);
        }
        if (!peer_meta_.update_required && on_share_connections) {
            on_share_connections(shared_from_this(), handshake.connections);
        }
        return false;
    }

    activated_.store(true, std::memory_order_release);
    if (!legacy)
        context_.peer_authenticated(identifier_, handshake.your_ip);
    if (on_activated) {
        on_activated(shared_from_this());
    }
    if (!peer_meta_.update_required && on_share_connections) {
        on_share_connections(shared_from_this(), handshake.connections);
    }
    return true;
}

void SocketService::close_connection() {
    activated_.store(false, std::memory_order_release);
    closed_.store(true, std::memory_order_release);
    if (!disconnected_.exchange(true, std::memory_order_acq_rel) && on_disconnected) {
        on_disconnected(shared_from_this());
    }
}

bool SocketService::wait_closed(std::chrono::milliseconds) {
    return is_closed();
}

SocketService::Data SocketService::generate_first_message() {
    HandshakeMessage message {
        .network_id   = context_.local_network_id().to_string(),
        .version      = extrachain_version,
        .identifier   = context_.local_node_identifier(),
        .your_ip      = ip_,
        .connections  = {},
        .is_available = true,
        .is_constant  = is_constant(),
        .socket_mode  = mode_,
        .dfs_mode     = context_.local_dfs_mode(),
        .dag_version  = CURRENT_DAG_VERSION,
        .node_version = extrachain_node_version,
        .capabilities = std::set<std::string> { std::string(DAG_TX_BATCH_CAPABILITY),
                                                std::string(TOKEN_MIGRATION_CAPABILITY),
                                                std::string(DAG_REPAIR_CAPABILITY),
                                                std::string(SHADOW_CONSENSUS_CAPABILITY),
                                                std::string(SHADOW_RELAY_CAPABILITY),
                                                std::string(SHADOW_START_CAPABILITY),
                                                std::string(SHADOW_STORAGE_READY_CAPABILITY),
                                                std::string(WALLET_HISTORY_CAPABILITY),
                                                std::string(TRANSFER_FEED_CAPABILITY),
                                                std::string(SHADOW_INTENT_OFFER_CAPABILITY),
                                                std::string(SHADOW_RELAY_OFFER_CAPABILITY),
                                                std::string(BASE_STATE_CAPABILITY),
                                                std::string(DFS_CATALOG_ROOT_CAPABILITY),
                                                std::string(DFS_HELD_VECTORS_CAPABILITY),
                                                std::string(CHAIN_MODE_CAPABILITY),
                                                std::string(PACKET_COMPRESSION_CAPABILITY) },
    };
    set_told_dfs_mode(message.dfs_mode);
    set_told_keeps_chain(context_.local_keeps_chain());
    if (!told_keeps_chain()) {
        message.capabilities.value().emplace(LIGHT_CHAIN_CAPABILITY);
    }
    for (const auto capability : SHADOW_OLD_DATA_CAPABILITIES) {
        message.capabilities.value().emplace(capability);
    }

    for (const auto& peer : context_.shareable_peers(ip_)) {
        if (peer.ip.size() > 253 || peer.identifier.size() != 64) {
            continue;
        }
        message.connections.insert(peer);
        if (message.connections.size() == 8) {
            break;
        }
    }

    const auto actor = context_.local_system_actor();
    if (!actor.has_value()) {
        return { };
    }
    message.system_actor     = actor.value();
    message.node_nonce       = context_.local_node_nonce();
    message.session_key      = private_key_.public_key();
    message.peer_session_key = public_key_.public_key();
    message.is_available     = context_.active_peer_count() < context_.peer_limit();
    const auto signature     = context_.sign_handshake(handshake_transcript(message));
    if (!signature.has_value()) {
        return { };
    }
    message.signature     = signature.value();
    const auto serialized = Json::serialize(message);
    return { serialized.begin(), serialized.end() };
}

SocketService::Data SocketService::prepare_send_message(const Data& message) {
    return prepare_send_message(std::span<const std::uint8_t>(message));
}

SocketService::Data SocketService::prepare_send_message(std::span<const std::uint8_t> message) {
    if (!box_session_) {
        return {};
    }
    auto encrypted = box_session_->encrypt(message);
    if (!encrypted.has_value()) {
        return {};
    }
    bytes_outgoing_.fetch_add(static_cast<std::int64_t>(encrypted.value().size()), std::memory_order_relaxed);
    return std::move(encrypted.value());
}

SocketService::Data SocketService::prepare_packable_message(const Data& message) {
    const auto packed = peer_meta_.reads_packed_messages() ? Network::pack_message(message) : std::nullopt;
    if (!packed.has_value()) {
        return prepare_send_message(message);
    }
    bytes_compressed_.fetch_add(static_cast<std::int64_t>(message.size() - packed.value().size()),
                                std::memory_order_relaxed);
    return prepare_send_message(packed.value());
}

SocketService::Data SocketService::prepare_receive_message(const Data& message) {
    return prepare_receive_message(std::span<const std::uint8_t>(message));
}

SocketService::Data SocketService::prepare_receive_message(std::span<const std::uint8_t> message) {
    if (!box_session_) {
        return {};
    }
    auto decrypted = box_session_->decrypt(message);
    if (!decrypted.has_value() || decrypted.value().empty()) {
        return {};
    }
    bytes_incoming_.fetch_add(static_cast<std::int64_t>(message.size()), std::memory_order_relaxed);
    last_incoming_ms_.store(steady_now_ms(), std::memory_order_relaxed);
    return std::move(decrypted.value());
}
