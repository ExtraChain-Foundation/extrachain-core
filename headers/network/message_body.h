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

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>

#include <msgpack.hpp>
#include <sodium.h>

#include "chain/actor_id.h"
#include "utils/hash.h"
#include "utils/serialization.h"

enum class MessageType {
    Custom     = 0,
    NewActor   = 1,
    Actor      = 2,
    Actors     = 15,
    ActorsHash = 16,

    CoinReward = 19,

    DagTransaction       = 30,
    DagTransactionResult = 31,
    DagSections          = 32,
    DagLightData         = 33,
    DagIntervalHash      = 34,
    DagHistory           = 35, // a wallet's page of transactions, asked only by the clients before DagTransfers
    DagTransfers         = 36, // the transfers of the whole network after a section: they name no wallet

    DagSyncLastInfo = 39,

    DagControlRangeRequest  = 40,
    DagControlRangeResponse = 41,

    DagFileSections = 42, // File-based sync for Full mode

    // Pack-level sync between dag_version >= 100 peers. Whole .pack files are
    // transferred verbatim (1 round-trip per 10k sections instead of 10k).
    DagPackList    = 43, // empty req -> response with vector<PackInfo>
    DagPackRequest = 44, // req: { pack_id }
    DagPackData    = 45, // resp: { pack_id, raw_bytes }

    DagCacheSnapshotRequest = 46, // empty req -> prebuilt balance-cache snapshot
    DagCacheSnapshotData    = 47, // resp: { section, balances } (skips local rebuild)
    DagTransactionBatch     = 48, // negotiated live relay batch
    TokenMigrationReadiness = 49, // exact legacy-token snapshot agreement

    DfsStoreFile = 50,
    // DfsSyncSearchFile   = 51, // parent for now
    // DfsSyncSearchResult = 52, // true or false
    DfsSyncDirs     = 53,
    DfsSyncDirsRows = 54,
    DfsSyncDirRows  = 55,

    DfsFileState = 56,
    // DfsFileWant      = 57,
    DfsFileExistNotification = 58,
    DfsFileRequest           = 59,
    DfsFileFragment          = 60,
    // DfsFileThanks   = 61,
    DfsFileRemove                = 62,
    DfsFileRequestContinueUpload = 63,
    // Catalog reconciliation by content (#75): the requester sends one digest per owner,
    // the responder answers with rows (DfsSyncDirRows) only for owners that differ.
    DfsSyncDigest      = 64, // CatalogDigestRequest
    DfsSyncDigestReply = 65, // CatalogDigestReply

    DfsCollectionRequest   = 70,
    DfsCollectionContent   = 71,
    DfsCollectionHistory   = 72,
    DfsCollectionRowChange = 73,
    DfsVectorCreation      = 74,
    DfsVectorContent       = 75,
    DfsVectorAdd           = 76,
    DfsDictionaryContent   = 77,
    DfsDictionaryAdd       = 78,
    DfsDictionaryRemove    = 79,
    DfsVectorSyncRequest   = 80,
    DfsVectorSyncReply     = 81,
    // Request: the vectors that the sender holds. Response: those that the peer holds with another content
    DfsHeldVectors = 82, // vector<HeldVector>

    DfsTempSyncAll = 89,

    RequestDfsSize  = 90,
    ResponseDfsSize = 91,
    // DfsState = 92,

    NewListConnections    = 100,
    GetListConnections    = 101,
    ProcessNewConnections = 102,

    NewNodeConnected     = 110,
    SpreadNodeConnection = 111,
    RequestListNodes     = 112,

    ShareConnections = 113,
    ChainMode        = 114, // bool: the sender keeps the chain

    ConsensusChallenge          = 120,
    ConsensusAuthentication     = 121,
    ConsensusProposal           = 122,
    ConsensusVote               = 123,
    ConsensusCertificate        = 124,
    ConsensusTimeoutVote        = 125,
    ConsensusTimeoutCertificate = 126,
    ConsensusBatchRequest       = 127,
    ConsensusBatchData          = 128,
    ConsensusSyncRequest        = 129,
    ConsensusSyncResponse       = 130,
    ConsensusIntent             = 131,
    ConsensusBootstrapRequest   = 132,
    ConsensusBootstrapResponse  = 133,
    ConsensusRecovery           = 134,
    ConsensusRelay              = 135,
    ConsensusStorageChallenge   = 136,
    ConsensusStorageAnswer      = 137,
    ConsensusIntentOffer        = 138, // NoStatus: hashes of the large intents that the sender holds
    ConsensusIntentRequest      = 139, // Request: those of them that the receiver lacks

    ConsensusStorageReady        = 140,
    ConsensusStartRequest        = 141,
    ConsensusStartResponse       = 142,
    ConsensusRelayOffer          = 143, // NoStatus: a relayed envelope that the sender holds
    ConsensusRelayRequest        = 144, // Request: those of them that the receiver lacks
    ConsensusBaseStateRequest    = 145,
    ConsensusBaseStateChunk      = 146,

    Unknown = 250
};
MSGPACK_ADD_ENUM(MessageType)
// FORMAT_ENUM(MessageType)

enum class MessageStatus {
    NoStatus,
    Request,
    Response
};
MSGPACK_ADD_ENUM(MessageStatus)
// FORMAT_ENUM(MessageStatus)

enum class SendMode {
    Neighbours,
    NeighboursRandom,
    OneNeighbourRandom,
    Broadcast,
    Except,
    Focused
};
MSGPACK_ADD_ENUM(SendMode)

struct MessageBody {
    SendMode                        send_type;
    MessageType                     message_type;
    MessageStatus                   status;
    std::string                     message_id;
    ActorId                         sender_id;
    ActorId                         init_sender_id;
    std::string                     init_sender_identifier;
    std::unordered_set<std::string> nodes_identifiers_to_ignore;
    std::unordered_set<std::string> nodes_identifiers_to_ignore_later;
    std::string                     data;

    std::string calculate_hash() const {
        blake3_hasher hasher;
        blake3_hasher_init(&hasher);

        auto send_type_val = std::to_underlying(send_type);
        blake3_hasher_update(&hasher, &send_type_val, sizeof(send_type_val));

        auto message_type_val = std::to_underlying(message_type);
        blake3_hasher_update(&hasher, &message_type_val, sizeof(message_type_val));

        auto status_val = std::to_underlying(status);
        blake3_hasher_update(&hasher, &status_val, sizeof(status_val));

        blake3_hasher_update(&hasher, message_id.data(), message_id.size());

        std::string init_sender_str = init_sender_id.to_string();
        blake3_hasher_update(&hasher, init_sender_str.data(), init_sender_str.size());

        blake3_hasher_update(&hasher, data.data(), data.size());

        return Utils::finished_hash(hasher);
    }

    std::string serialize() const {
        return MessagePack::serialize(*this);
    }

    MSGPACK_DEFINE(send_type,
                   message_type,
                   status,
                   message_id,
                   sender_id,
                   init_sender_id,
                   init_sender_identifier,
                   nodes_identifiers_to_ignore,
                   nodes_identifiers_to_ignore_later,
                   data)
};

struct NetworkPackageStorage {
    NetworkPackageStorage(const MessageBody& msg_body,
                          const std::string& prev_identifier,
                          const std::string& sign);

    const MessageBody msg_body;
    const std::string prev_identifier;
    const std::string sign;
};

struct SocketIdentifier {
    std::string socketIdentifier;
    std::string messageId;
};

struct CustomMessage {
    ActorId     owner;
    std::string data;

    MSGPACK_DEFINE(owner, data)
};

inline std::string generate_message_id(const std::string& body = std::string()) {
    // Seconds + bounded(100000) gave only 100k distinct ids per second NETWORK-WIDE;
    // two different messages colliding meant the second one was silently dropped by
    // the receive dedup on every node (lost transactions under load). The message
    // body, millisecond time, and 128 random bits reduce this collision risk. The
    // wire format stays the same 15-hex id.
    const auto timestamp =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    std::string random_bytes(16, '\0');
    randombytes_buf(random_bytes.data(), random_bytes.size());
    return Utils::calculate_hash(body + std::to_string(timestamp) + random_bytes).substr(0, 15);
}

inline MessageBody make_init_message(const std::string& data,
                                     SendMode           send_type,
                                     MessageType        type,
                                     MessageStatus      status,
                                     const ActorId&     sender,
                                     std::string        to_message_id,
                                     std::string        sender_identifier) {
    const auto valid_response_id =
        to_message_id.empty()
        || (to_message_id.length() == 15 && std::ranges::all_of(to_message_id, [](char character) {
                return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
            }));
    if (!valid_response_id) {
        throw std::invalid_argument("Response message ID must contain 15 hexadecimal characters");
    }

    MessageBody message = { .send_type      = send_type,
                            .message_type   = type,
                            .status         = status,
                            .message_id     = !to_message_id.empty() ? to_message_id : generate_message_id(data),
                            .sender_id      = sender,
                            .init_sender_id = sender,
                            .init_sender_identifier = sender_identifier,
                            .data                   = data };

    return message;
}
