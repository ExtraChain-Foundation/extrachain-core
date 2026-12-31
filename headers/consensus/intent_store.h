/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#pragma once

#include <compare>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "consensus/consensus_protocol.h"

class DbConnector;

namespace ExtraChain::Consensus {

    struct AppliedCheckpoint {
        std::uint64_t height = 0;
        std::string   header_hash;

        auto operator<=>(const AppliedCheckpoint&) const = default;
    };

    // A transfer of this device whose nonce another request of the sender took is signed again so many times
    inline constexpr std::uint64_t MaximumIntentReplacements = 8;

    class EXTRACHAIN_EXPORT IntentStore {
    public:
        // A request this device signed; a replacement names the displaced request it signs again
        struct LocalIntent {
            std::string replaces;
        };

        struct DisplacedIntent {
            IntentEnvelope envelope;
            std::uint64_t  generation = 0;
        };

        explicit IntentStore(std::filesystem::path database_path);
        ~IntentStore();

        IntentStore(const IntentStore&)            = delete;
        IntentStore& operator=(const IntentStore&) = delete;

        std::expected<void, ConsensusError> open();
        std::expected<void, ConsensusError> put(const IntentEnvelope&      envelope,
                                                std::optional<LocalIntent> local = std::nullopt);
        std::expected<void, ConsensusError> erase(const std::vector<std::string>& intent_hashes);
        std::expected<void, ConsensusError> expire(const std::vector<std::string>& intent_hashes);
        std::expected<void, ConsensusError> reject(const std::vector<std::string>& intent_hashes,
                                                   ConsensusError                  error);
        std::expected<std::vector<IntentEnvelope>, ConsensusError>      load_pending();
        std::expected<std::map<ActorId, std::uint64_t>, ConsensusError> load_committed_nonces();
        // A node that starts from a signed state: its nonces and its last block, in place of whatever is here
        std::expected<void, ConsensusError> adopt_state(const std::map<ActorId, std::uint64_t>& nonces,
                                                        const AppliedCheckpoint&                checkpoint);
        std::expected<void, ConsensusError> initialize_continuation_nonces(
            const std::map<ActorId, std::uint64_t>& nonces);
        std::expected<std::optional<AppliedCheckpoint>, ConsensusError> load_applied_checkpoint();
        // Call only after consensus validation. Finality can include requests never held in the local pool.
        std::expected<void, ConsensusError> commit_finalized(
            const std::vector<std::pair<IntentEnvelope, IntentReceipt>>& finalized,
            std::optional<AppliedCheckpoint>                             checkpoint = std::nullopt,
            bool                                                         synced     = true);
        // Removes some answers of requests that were final before this height and says how many: zero when none is left.
        // A network of 12 participants adds 6 GB of them a year
        std::expected<std::uint64_t, ConsensusError>                forget_receipts_before(std::uint64_t height);
        std::expected<std::optional<IntentReceipt>, ConsensusError> receipt(std::string_view intent_hash);
        // The request that took over from this one in the end, or the request itself
        std::expected<std::string, ConsensusError> resolve(std::string_view intent_hash);
        // The transfers of this device that lost their nonce and wait to be signed again
        std::expected<std::vector<DisplacedIntent>, ConsensusError> displaced();
        // The caller must verify the finalized snapshot and every inclusion proof first.
        // A holder took the nonce of a request of this client; its proof must be among the receipts
        // The nonces are those of the chain of one start document (`chain`, its hash): another one replaces them
        std::expected<void, ConsensusError> apply_verified_light_state(
            const std::map<ActorId, std::uint64_t>&         nonces,
            const std::vector<TransactionInclusionProofV1>& receipts,
            const std::vector<TransactionIntentV2>&         holders = {},
            std::string_view                                chain   = {});
        // The final request with this nonce of the sender, kept for the light clients a while
        std::expected<std::optional<TransactionIntentV2>, ConsensusError> nonce_holder(const ActorId& sender,
                                                                                         std::uint64_t  nonce);
        std::expected<std::optional<TransactionInclusionProofV1>, ConsensusError> receipt_proof(
            std::string_view intent_hash);
        // A full state replayed again from the activation: committed nonces and the applied checkpoint go
        std::expected<void, ConsensusError> reset_finalized_state();
        // A full node that ran light kept the nonces of its last snapshot: they go back to its applied height.
        // Returns the number of senders set back
        std::expected<std::size_t, ConsensusError> drop_light_nonces();

    private:
        std::filesystem::path        database_path_;
        std::unique_ptr<DbConnector> database_;
        std::mutex                   mutex_;
    };

} // namespace ExtraChain::Consensus
