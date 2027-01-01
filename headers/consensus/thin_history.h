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
#include <map>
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
    // So many proofs of an epoch stay, each of another period, and the start of a later epoch chooses them
    inline constexpr std::uint64_t ThinSamples     = 2;
    inline constexpr std::uint64_t ThinChoiceDelay = 1;
    inline constexpr const char*   ThinFolderName  = "thin";
    // Balances and request numbers before the first record, as pack_balances writes them
    inline constexpr const char* ThinOriginName = "state-before.msgpack";
    // The state after the newest record of this node; only for itself
    inline constexpr const char* ThinTipName = "state-after.msgpack";

    // One proof with the settlement that paid for it: the settlement names the files and the challenge, and its
    // own end is signed. Whose proof of the period stays is chosen too
    struct ThinSample {
        Transaction                settlement;
        Transaction                proof;
        std::optional<MerkleProof> membership;

    private:
        template <typename Self, typename... Extra>
        static auto fields(Self& self, Extra&... extra) {
            return msgpack::type::make_define_array(self.settlement, self.proof, extra...);
        }

    public:
        template <typename Packer>
        void msgpack_pack(Packer& packer) const {
            if (membership.has_value())
                fields(*this, membership).msgpack_pack(packer);
            else
                fields(*this).msgpack_pack(packer);
        }

        void msgpack_unpack(const msgpack::object& object) {
            membership.reset();
            fields(*this, membership).msgpack_unpack(object);
        }
    };

    // Two blocks in a row with whole mining periods between their times: the network stood still, and these
    // periods never began. The second one is final and names the first
    struct ThinPause {
        Proposal      before;
        FinalityProof after;

        MSGPACK_DEFINE(before, after)
    };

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
        // In how many mining periods the network ran, and in how many of them each account proved its files
        std::uint64_t                                  periods = 0;
        std::vector<std::pair<ActorId, std::uint64_t>> proven;
        std::vector<ThinPause>                         pauses;
        std::vector<ThinSample>                        samples;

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
                       periods,
                       proven,
                       pauses,
                       samples)
    };

    // Optional archive evidence kept locally. It is not part of a thin record.
    inline constexpr const char* ThinStartupEvidenceName = "startup-finality.msgpack";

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
        // Chosen periods without a settlement: within a proven pause, and without a reason
        std::uint64_t paused  = 0;
        std::uint64_t missing = 0;
        std::uint64_t startup_unconfirmed = 0;
        // Periods within the proven pauses
        std::uint64_t skipped = 0;
        std::uint64_t periods = 0;
        // The first period that these counts are about. Zero: the one in which the next record begins
        std::uint64_t opened = 0;
        // Periods proven by each account since the start
        std::map<ActorId, std::uint64_t> proven;
    };

    using ThinSectionReader = std::function<std::optional<Section>(std::uint64_t)>;
    // The finality proofs of an epoch after a height, not more than asked for
    using ThinProofReader =
        std::function<std::expected<std::vector<FinalityProof>,
                                    ConsensusError>(std::uint64_t epoch, std::uint64_t height, std::size_t)>;
    // The raw public key of an account
    using ThinKeyReader = std::function<std::optional<std::string>(const ActorId&)>;

    // Whether only its sum stays
    EXTRACHAIN_EXPORT bool only_summed(const Transaction& transaction);

    // The epochs around one: its own start, the start of the next one, which names its last block, and the later
    // one that chooses the samples. Nobody knows the choice while the proofs are made
    struct ThinEpochStarts {
        EpochStartV1                 own;
        EpochStartV1                 next;
        EpochStartV1                 choice;
        std::optional<std::uint64_t> previous_first_section;
    };
    using ThinStartReader = std::function<std::optional<EpochStartV1>(std::uint64_t)>;
    EXTRACHAIN_EXPORT std::optional<ThinEpochStarts> thin_epoch_starts(const ThinStartReader& read,
                                                                       std::uint64_t          epoch);
    EXTRACHAIN_EXPORT std::uint64_t thin_candidate_periods(const StartDocumentV1& document,
                                                           const ThinEpochStarts& starts);
    // The chosen periods, and for each a number that chooses one of the accounts it paid
    EXTRACHAIN_EXPORT std::vector<std::pair<std::uint64_t, std::uint64_t>> thin_choice(
        const StartDocumentV1& document,
        const ThinEpochStarts& starts);

    EXTRACHAIN_EXPORT std::optional<std::uint64_t> thin_startup_period(const StartDocumentV1& document,
                                                                       const ThinEpochStarts& starts);
    EXTRACHAIN_EXPORT bool thin_startup_sample_missing(const StartDocumentV1&     document,
                                                       const ThinEpochStarts&     starts,
                                                       const ThinEpochV1&         record,
                                                       const LightClientVerifier& verifier);
    EXTRACHAIN_EXPORT std::optional<std::string> make_thin_startup_evidence(const StartDocumentV1&     document,
                                                                            const ThinEpochStarts&     starts,
                                                                            const ThinProofReader&     read_proofs,
                                                                            const LightClientVerifier& verifier);
    EXTRACHAIN_EXPORT std::optional<std::uint64_t> check_thin_startup_evidence(
        const StartDocumentV1&     document,
        const ThinEpochStarts&     starts,
        std::string_view           bytes,
        const LightClientVerifier& verifier);

    EXTRACHAIN_EXPORT std::expected<ThinEpochV1, ConsensusError> make_thin_epoch(
        const StartDocumentV1&   document,
        const ThinEpochStarts&   starts,
        const ThinSectionReader& read_section,
        const ThinKeyReader&     read_key,
        const ThinProofReader&   read_proofs);

    // Goes on from the end of the epoch before to the end of this one. The starts come from a history that was
    // checked from the start document, and nothing here trusts who sent the record. On an error `state` is not
    // changed
    EXTRACHAIN_EXPORT std::expected<void, ConsensusError> follow_thin_epoch(ThinState&                 state,
                                                                            const ThinEpochV1&         record,
                                                                            const StartDocumentV1&     document,
                                                                            const ThinEpochStarts&     starts,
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
