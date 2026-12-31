#pragma once

#include <span>

#include "consensus/consensus_types.h"

class Transaction;

namespace ExtraChain::Consensus {
    inline constexpr std::uint32_t MaximumProofSamples = 64;
    inline constexpr std::uint64_t MaximumProofLeaves  = 1ULL << 32;

    EXTRACHAIN_EXPORT std::optional<std::string> storage_proof_leaf(const Transaction& transaction);
    EXTRACHAIN_EXPORT std::uint32_t configured_proof_samples(std::uint64_t consensus_epoch);
    EXTRACHAIN_EXPORT bool valid_proof_history(const ProofHistory& history);
    EXTRACHAIN_EXPORT bool          matches_proof_history_policy(const StateCommitmentV2& state);
    EXTRACHAIN_EXPORT std::expected<ProofHistory, ConsensusError> extend_proof_history(
        const ProofHistory&          previous,
        std::uint32_t                samples,
        std::span<const std::string> leaves);
} // namespace ExtraChain::Consensus
