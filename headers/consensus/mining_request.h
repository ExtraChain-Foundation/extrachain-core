#pragma once

#include <variant>

#include "consensus/mining_state.h"

namespace ExtraChain::Consensus {
    // One proof per provider and epoch, for every dataset it holds in that epoch.
    struct MiningProofSubmission {
        std::uint64_t epoch = 0;
        StorageProof  proof;

        MSGPACK_DEFINE(epoch, proof)
    };

    // Whether a provider leaves alone a request of its own that the mining state it read does not show. The state
    // is read before the receipt, so one that became final in between is not lost: a second proof of the epoch
    // took a nonce, every node refused it, and the next proofs waited behind that nonce until it expired
    [[nodiscard]] constexpr bool mining_request_stands(IntentStatus status) noexcept {
        return status == IntentStatus::Accepted || status == IntentStatus::Certified
               || status == IntentStatus::Finalized;
    }

    using MiningRequest = std::variant<StorageDataset, std::string, MiningProofSubmission>;

    bool                                         is_mining_operation(IntentOperation operation);
    std::expected<MiningRequest, ConsensusError> decode_mining_request(const IntentEnvelope& envelope);
    // Signature and account nonce admission must succeed before this state transition.
    std::expected<void, ConsensusError> apply_mining_request(MiningState& state, const IntentEnvelope& envelope);
} // namespace ExtraChain::Consensus
