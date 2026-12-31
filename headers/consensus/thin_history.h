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

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "chain/transaction.h"
#include "consensus/balance_journal.h"
#include "consensus/consensus_protocol.h"
#include "extrachain_global.h"

struct Section;

namespace ExtraChain::Consensus {
    class LightClientVerifier;

    inline constexpr std::size_t MaximumThinEpochBytes = 128 * 1024 * 1024;
    // Of so many epochs one mining period stays whole
    inline constexpr std::uint64_t ThinSampleEpochs = 6;
    inline constexpr const char*   ThinFolderName   = "thin";
    // Balances and request numbers before the first record, as pack_balances writes them
    inline constexpr const char* ThinOriginName = "state-before.msgpack";

    // What stays of the blocks of an old epoch. Storage proofs are 99 % of the blocks and move no coin: they are
    // summed up to what each account got and the number of its last request. Everything that an account signed and
    // that moves coins stays whole. The end of each epoch is signed in the epoch history, so with the records of
    // all epochs anyone can go from the start of the network to its last epoch and compare every balance on the
    // way.
    struct ThinEpochV1 {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::string   start_document_hash;
        std::uint64_t epoch = 0;
        // The sections of the epoch
        std::uint64_t first_section = 0;
        std::uint64_t last_section  = 0;
        // Those who signed below, by id. An id is the hash of its key
        std::vector<std::pair<ActorId, std::string>> keys;
        // In the order of the chain, the requests of one account by their numbers
        std::vector<Transaction> transactions;
        // Rewards and last request numbers, as pack_balances writes them
        std::vector<std::uint8_t> sums;
        // How many transactions are only in the sums, and the hash of their hashes
        std::uint64_t summed = 0;
        std::string   summed_hash;
        // The settlement of the sample period and the proofs it paid for
        std::vector<Transaction> sample;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       start_document_hash,
                       epoch,
                       first_section,
                       last_section,
                       keys,
                       transactions,
                       sums,
                       summed,
                       summed_hash,
                       sample)
    };

    // Where the records have come to
    struct ThinState {
        std::uint64_t   section = 0;
        AccountBalances balances;
        AccountNonces   nonces;
        // All rewards since the start: the emission rules allow no more
        BigNumberFloat rewarded;
        std::uint64_t  transactions = 0;
        std::uint64_t  summed       = 0;
        std::uint64_t  samples      = 0;
    };

    using ThinSectionReader = std::function<std::optional<Section>(std::uint64_t)>;
    // The raw public key of an account
    using ThinKeyReader = std::function<std::optional<std::string>(const ActorId&)>;

    // Whether only its sum stays
    EXTRACHAIN_EXPORT bool only_summed(const Transaction& transaction);

    // The period of the group of `epoch` that stays whole. `after` is the start of the first epoch after the
    // group: its hash decides, so nobody knows the period while its proofs are made
    EXTRACHAIN_EXPORT std::uint64_t thin_sample_period(const StartDocumentV1& document,
                                                       const EpochStartV1&    group,
                                                       const EpochStartV1&    after);
    EXTRACHAIN_EXPORT std::uint64_t thin_group(std::uint64_t epoch);

    // `start` is the start of the next epoch: it names the last block of this one
    EXTRACHAIN_EXPORT std::expected<ThinEpochV1, ConsensusError> make_thin_epoch(
        const StartDocumentV1&   document,
        const EpochStartV1&      start,
        std::uint64_t            first_section,
        std::uint64_t            sample_period,
        const ThinSectionReader& read_section,
        const ThinKeyReader&     read_key);

    // Goes on from the end of the epoch before to the end of this one. `start` comes from a history that was
    // checked from the start document, and nothing here trusts who sent the record. On an error `state` is not
    // changed
    EXTRACHAIN_EXPORT std::expected<void, ConsensusError> follow_thin_epoch(ThinState&             state,
                                                                            const ThinEpochV1&     record,
                                                                            const StartDocumentV1& document,
                                                                            const EpochStartV1&    start,
                                                                            std::uint64_t          sample_period,
                                                                            const LightClientVerifier& verifier);
    // The state before the first record, from the state after the last one. For a chain whose accounts sent their
    // first requests within the records; the walk forward proves whether that was so
    EXTRACHAIN_EXPORT std::expected<ThinState, ConsensusError> thin_state_before(
        const std::vector<ThinEpochV1>& records,
        AccountBalances                 balances,
        AccountNonces                   nonces);

    EXTRACHAIN_EXPORT std::string thin_record_name(std::uint64_t epoch);
    EXTRACHAIN_EXPORT std::expected<std::string, ConsensusError> encode_thin_epoch(const ThinEpochV1& record);
    EXTRACHAIN_EXPORT std::expected<ThinEpochV1, ConsensusError> decode_thin_epoch(std::string_view bytes);
} // namespace ExtraChain::Consensus
