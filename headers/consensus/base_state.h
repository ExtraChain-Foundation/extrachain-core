/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#pragma once

#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "consensus/balance_snapshot.h"
#include "consensus/consensus_protocol.h"
#include "consensus/mining_state.h"

namespace ExtraChain::Consensus {

    inline constexpr std::size_t   MaximumBaseStateBytes = 128 * 1024 * 1024;
    inline constexpr std::uint64_t BaseStateChunkBytes   = 256 * 1024;
    // A request with this offset asks only for the size and the hash
    inline constexpr std::uint64_t BaseStateOffer = UINT64_MAX;
    // A full node takes what a phone cannot
    inline constexpr std::size_t MaximumBaseStateAccounts = 4'000'000;

    // The whole state after the last block of an epoch. A node that has it and the starts of the epochs goes on
    // from the next epoch without the blocks before: each part is checked against a root that the participants of
    // the ended epoch signed. Every full node writes the same bytes.
    struct BaseStateV1 {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::string   start_document_hash;
        // The epoch that goes on from this state
        std::uint64_t epoch = 0;
        // Balances and nonces, as pack_balances writes them
        std::vector<std::uint8_t> accounts;
        // MessagePack of the MiningState
        std::string mining;
        // The first section of the chain without its control: one transaction, which the network signed
        std::string genesis;
        // The last block: the next one continues its sections
        SectionBatchData last_batch;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       start_document_hash,
                       epoch,
                       accounts,
                       mining,
                       genesis,
                       last_batch)
    };

    struct CheckedBaseState {
        AccountBalances  balances;
        AccountNonces    nonces;
        MiningState      mining;
        SectionBatchData last_batch;
        std::string      genesis;
        FinalityProof    end;
    };

    // The root of the contracts or of the tokens of a network that has none
    EXTRACHAIN_EXPORT std::string empty_state_root(std::string_view name);

    EXTRACHAIN_EXPORT std::string encode_base_state(const BaseStateV1& state);
    // Bytes of a peer: their size and structure are bounded before anything is built from them
    EXTRACHAIN_EXPORT std::expected<BaseStateV1, ConsensusError> decode_base_state(std::string_view bytes);

    // Whether the first transaction has the signature of the network account
    using GenesisCheck = std::function<bool(const Transaction& genesis)>;

    // `before` and `start` are the last two starts of an epoch history that was checked from the start document.
    // Nothing here trusts the peer that sent the state.
    EXTRACHAIN_EXPORT std::expected<CheckedBaseState, ConsensusError> verify_base_state(
        const BaseStateV1&     state,
        const StartDocumentV1& document,
        const EpochStartV1&    before,
        const EpochStartV1&    start,
        const GenesisCheck&    signed_by_network);

    // Which file of the history a request names
    enum class HistoryFile : std::uint8_t {
        State = 0,
        // The thinned record of an epoch
        ThinRecord = 1,
        // Balances and request numbers before the first record; its epoch is zero
        ThinOrigin = 2,
    };

    // One part of the bytes. The size and the hash name the whole state, so that parts of two states never mix
    struct BaseStateRequest {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::string   start_document_hash;
        // 0: the newest one that the peer holds
        std::uint64_t epoch  = 0;
        std::uint64_t offset = 0;
        std::uint8_t  file   = 0;

        MSGPACK_DEFINE(protocol_version, network_id, start_document_hash, epoch, offset, file)
    };

    struct BaseStateChunk {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::string   start_document_hash;
        std::uint64_t epoch  = 0;
        std::uint64_t size   = 0;
        std::uint64_t offset = 0;
        std::string   hash;
        std::string   bytes;
        std::uint8_t  file = 0;

        MSGPACK_DEFINE(protocol_version, network_id, start_document_hash, epoch, size, offset, hash, bytes, file)
    };

    // Puts the parts of one peer together, in order, and never holds more than it was promised
    class EXTRACHAIN_EXPORT BaseStateDownload {
    public:
        // False: the part does not continue this state
        bool                        add(const BaseStateChunk& chunk);
        [[nodiscard]] bool          complete() const noexcept;
        [[nodiscard]] std::uint64_t epoch() const noexcept;
        [[nodiscard]] std::uint64_t next_offset() const noexcept;
        // The bytes, if they have the promised hash
        [[nodiscard]] std::optional<std::string> take();

    private:
        std::uint64_t epoch_ = 0;
        std::uint64_t size_  = 0;
        std::string   hash_;
        std::string   bytes_;
    };
} // namespace ExtraChain::Consensus
