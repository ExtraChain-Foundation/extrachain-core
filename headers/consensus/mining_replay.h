#pragma once

#include <map>
#include <string>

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

    // The state at a continuation start: the final state of the stopped chain at the activation section.
    // Its participants must have an active stake there with the same keys and node, and the weight of
    // each is that stake; they are active from the start time. The other stakes keep their last activity,
    // so that offline participants leave the sets after InactiveEpochs epochs.
    EXTRACHAIN_EXPORT std::expected<MiningState, ConsensusError> continued_mining_state(
        const StartDocumentV1& start);

    // A continuation start document after a stop of the chain of `previous`: the same rules, the final
    // state of a stopped node, and the participants that are online, each with its stake as weight. The
    // new chain starts at `activation_dag_section`; the root of the section before it is `boundary_root`.
    EXTRACHAIN_EXPORT std::expected<StartDocumentV1, ConsensusError> make_continuation_start(
        const StartDocumentV1&      previous,
        const ContinuationV1&       final_state,
        const std::vector<ActorId>& participants,
        std::uint64_t               activation_dag_section,
        std::string                 boundary_root,
        std::uint64_t               start_time_ms,
        std::string                 seed);

    // The state at the start of a document, with or without a continuation.
    std::expected<MiningState, ConsensusError> start_mining_state(const StartDocumentV1& start);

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
    // empty. With `refused_proofs` the replay goes on past each storage proof that the state refuses and reports
    // all of them with their errors; the batch still fails.
    std::expected<MiningState, ConsensusError> replay_mining_batch(
        MiningState                                state,
        const std::optional<MiningEmissionPolicy>& policy,
        const SectionBatchData&                    batch,
        const MiningFinalityReader&                read_finality,
        const LightClientVerifier&                 verifier,
        std::string*                               invalid_request,
        std::map<std::string, ConsensusError>*     refused_proofs = nullptr,
        const StakeReleaseCommittees*              committees     = nullptr);
} // namespace ExtraChain::Consensus
