#pragma once

#include <expected>
#include <map>
#include <string>
#include <vector>

#include "chain/transaction.h"
#include "consensus/consensus_protocol.h"
#include "consensus/consensus_types.h"
#include "consensus/storage_checks.h"

namespace ExtraChain::Consensus {
    struct MiningState;

    // The stake of one account. A deposit burns native coins; the state keeps them until the exit.
    struct StakeEntry {
        // The record of the last deposit: the keys and the node of the participant.
        ValidatorRecord record;
        std::uint64_t   units = 0;
        // Zero while the stake is active. After an exit or a fault, the block time at which the
        // remaining stake goes back to the account.
        std::uint64_t release_time = 0;
        bool          penalized    = false;
        // The packed units that the participant declared, and the checks of the last rounds by round.
        std::uint64_t                             storage_units = 0;
        std::map<std::uint64_t, PackedCheckRound> storage_checks;

        MSGPACK_DEFINE(record, units, release_time, penalized, storage_units, storage_checks)
    };

    // Two votes of one participant for different blocks in the same view and step.
    struct DoubleVoteEvidence {
        Vote first;
        Vote second;

        MSGPACK_DEFINE(first, second)
    };

    using StakeReleases = std::map<std::string, std::uint64_t>;

    [[nodiscard]] bool is_stake_operation(IntentOperation operation);
    // The base units of a decimal amount of the native coin, or nothing for more than eight decimals.
    [[nodiscard]] std::optional<std::uint64_t> native_units(std::string_view amount);

    // The metadata of a deposit: the record of the participant, signed by its account. It names the vote
    // key, the VRF key, and the node of the participant.
    std::expected<std::string, ConsensusError> stake_deposit_metadata(const ActorId&           network,
                                                                      const Actor<KeyPrivate>& account,
                                                                      const KeyPrivate&        vote_key,
                                                                      std::string_view         vrf_public_key,
                                                                      std::string              node_identifier);

    // A deposit: the Burn transaction of a StakeDeposit intent.
    std::expected<void, ConsensusError> apply_stake_deposit(MiningState& state, const IntentEnvelope& envelope);
    // An exit or evidence of a fault; `parent_time` is the block time that the batch carries.
    std::expected<void, ConsensusError> apply_stake_request(MiningState&          state,
                                                            const IntentEnvelope& envelope,
                                                            std::uint64_t         parent_time);
    // Removes the stakes whose release time came, and gives the units that go back to each account.
    StakeReleases release_stakes(MiningState& state, std::uint64_t parent_time);

    // The participants of an epoch from the stake state: weight = min(proven packed units,
    // storage_factor * stake coins) after the bootstrap epochs, the stake coins alone before them. Empty
    // when nobody qualifies.
    std::vector<ValidatorRecord> stake_participants(const MiningState& state, std::uint64_t epoch);

    std::string stake_release_identity(const ActorId& network, const SectionId& section);
    std::expected<Transaction, ConsensusError>   make_stake_release_transaction(const ActorId&       network,
                                                                                std::uint64_t        section,
                                                                                const StakeReleases& releases);
    std::expected<StakeReleases, ConsensusError> decode_stake_release_transaction(const Transaction& transaction);
    // The credits of a release for the ledger.
    std::expected<std::map<ActorId, BigNumberFloat>, ConsensusError> stake_release_deltas(
        const Transaction& transaction);
} // namespace ExtraChain::Consensus
