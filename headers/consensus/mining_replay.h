#pragma once

#include "consensus/mining_request.h"
#include "consensus/mining_transaction.h"
#include "consensus/stake_state.h"

namespace ExtraChain::Consensus {
    // The state at the start. The first participants of the start document have the stake that they
    // declare: without it, the first deposit after the start would replace all of them. They are active
    // from `start_time`.
    std::expected<MiningState, ConsensusError> configure_mining_state(
        const ActorId&                             network,
        std::uint64_t                              boundary,
        const std::optional<MiningEmissionPolicy>& policy,
        const StakeParameters&                     stake        = {},
        const std::vector<ValidatorRecord>&        participants = {},
        std::uint64_t                              start_time   = 0);

    // One mining or stake request on the state, at the time of its batch.
    std::expected<void, ConsensusError> apply_mining_state_request(MiningState&                               state,
                                                                   const std::optional<MiningEmissionPolicy>& policy,
                                                                   const IntentEnvelope& envelope,
                                                                   std::uint64_t         parent_time);

    // The caller verifies transaction signatures and account nonces before accepting the batch.
    std::expected<MiningState, ConsensusError> replay_mining_batch(
        MiningState                                state,
        const std::optional<MiningEmissionPolicy>& policy,
        const SectionBatchData&                    batch,
        const MiningFinalityReader&                read_finality,
        const LightClientVerifier&                 verifier);
    // Reports a request that cannot apply at its assigned section. Consensus or missing-data errors leave it
    // empty.
    std::expected<MiningState, ConsensusError> replay_mining_batch(
        MiningState                                state,
        const std::optional<MiningEmissionPolicy>& policy,
        const SectionBatchData&                    batch,
        const MiningFinalityReader&                read_finality,
        const LightClientVerifier&                 verifier,
        std::string*                               invalid_request);
} // namespace ExtraChain::Consensus
