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

#include <cstdint>
#include <expected>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "chain/actor_id.h"
#include "consensus/consensus_protocol.h"
#include "consensus/consensus_types.h"
#include "extrachain_global.h"

// Checks of the packed storage units (consensus/storage_packing.h) that give the weight of a participant.
//
// A participant declares its units with a StorageUnits request. In each check round, each other active
// participant calculates a VRF of the round and the participant; the VRF output gives its checker seats
// (sortition by stake) and the unit and the blocks to ask. The checker sends the challenge, measures the
// answer time, makes the unit again, and records the result with a StorageAttest request. The units count
// for the weight while the accepted seats of the last check rounds are at least `check_pass_basis_points`
// of the checked seats.
namespace ExtraChain::Consensus {
    struct MiningState;
    struct StakeEntry;

    // The checker seats that the pass rule of a participant counts: with fewer seats a few lying checkers
    // remove the weight of an honest participant too often. With 20 % lying weight and 256 seats an
    // honest participant fails a round with a probability of about 4e-7.
    inline constexpr std::uint64_t StorageCheckSeats = 256;
    // The rounds of the shortest check window.
    inline constexpr std::uint64_t MinimumStorageCheckRounds = 4;
    // The checker seats of new start documents: four times fewer checks than 64 seats, with 16 rounds.
    inline constexpr std::uint64_t RecommendedCheckerSeats = 16;
    // The units that one participant can declare: 64 PiB with units of 64 MiB.
    inline constexpr std::uint64_t MaximumStorageUnits = 1ULL << 30;

    // The checks of one participant in one round.
    struct PackedCheckRound {
        std::uint64_t checked = 0;
        std::uint64_t passed  = 0;
        // The validator identifiers of the checkers: each counts once in a round.
        std::set<std::string> checkers;

        MSGPACK_DEFINE(checked, passed, checkers)
        bool operator==(const PackedCheckRound&) const = default;
    };

    // What a checker asks: blocks of BlockBytes of one unit.
    struct PackedTarget {
        std::uint64_t              unit = 0;
        std::vector<std::uint64_t> blocks;

        MSGPACK_DEFINE(unit, blocks)
        bool operator==(const PackedTarget&) const = default;
    };

    // The network messages. The request identifier is random and connects the answer to its challenge.
    struct PackedChallenge {
        std::string  request_id;
        ActorId      participant;
        PackedTarget target;

        MSGPACK_DEFINE(request_id, participant, target)
    };

    struct PackedAnswer {
        std::string              request_id;
        std::vector<std::string> blocks;

        MSGPACK_DEFINE(request_id, blocks)
    };

    struct PackedReadiness {
        static constexpr std::size_t MaximumBytes = 256;

        ActorId       network;
        ActorId       participant;
        std::uint64_t units = 0;
        std::uint64_t round = 0;

        MSGPACK_DEFINE(network, participant, units, round)
    };

    // The metadata of a StorageAttest request. The sender is the stake account of the checker.
    struct PackedAttestation {
        ActorId       participant;
        std::uint64_t round = 0;
        std::string   vrf_proof;
        bool          passed = false;

        MSGPACK_DEFINE(participant, round, vrf_proof, passed)
    };

    [[nodiscard]] EXTRACHAIN_EXPORT bool is_storage_operation(IntentOperation operation);

    // The check round of a block time.
    [[nodiscard]] EXTRACHAIN_EXPORT std::uint64_t storage_round(const StakeParameters& stake,
                                                                std::uint64_t          time_ms);

    // The VRF input of the checks of one participant in one round.
    [[nodiscard]] EXTRACHAIN_EXPORT std::string storage_check_input(const ActorId& network,
                                                                    const ActorId& participant,
                                                                    std::uint64_t  round);

    // The coins of a stake that takes part, or zero for a stake that exits, has a fault, or is too small.
    [[nodiscard]] EXTRACHAIN_EXPORT std::uint64_t active_stake_coins(const MiningState& state,
                                                                     const StakeEntry&  entry);
    [[nodiscard]] EXTRACHAIN_EXPORT std::uint64_t total_stake_coins(const MiningState& state);

    // The checker seats of a VRF output: sortition by the coins of the checker.
    [[nodiscard]] EXTRACHAIN_EXPORT std::uint64_t storage_checker_seats(const MiningState& state,
                                                                        const StakeEntry&  checker,
                                                                        std::string_view   output);

    // The unit and the blocks that a VRF output asks from a participant with `units` units.
    [[nodiscard]] EXTRACHAIN_EXPORT PackedTarget packed_target(const StakeParameters& stake,
                                                               std::string_view       output,
                                                               std::uint64_t          units);

    // The blocks of a target from the bytes of its unit, or nothing when the unit is too short.
    [[nodiscard]] EXTRACHAIN_EXPORT std::expected<std::vector<std::string>, ConsensusError> packed_blocks(
        std::string_view    unit,
        const PackedTarget& target);

    // The checks that a checker does in one round when one unit takes `unit_ms` to make: a check makes the
    // whole unit again, and a checker with much stake is selected for almost each participant. The checks
    // take at most a quarter of one core; at least one check.
    [[nodiscard]] EXTRACHAIN_EXPORT std::size_t storage_check_budget(const StakeParameters& stake,
                                                                     std::uint64_t          unit_ms);

    // The units of a participant that count for its weight.
    [[nodiscard]] EXTRACHAIN_EXPORT std::uint64_t proven_storage_units(const StakeEntry&      entry,
                                                                       const StakeParameters& stake);

    // A StorageUnits or StorageAttest request; `parent_time` is the block time that the batch carries.
    EXTRACHAIN_EXPORT std::expected<void, ConsensusError> apply_storage_request(MiningState&          state,
                                                                                const IntentEnvelope& envelope,
                                                                                std::uint64_t         parent_time);

    // The check rounds that the state keeps for each participant: enough rounds for StorageCheckSeats
    // expected seats, at least MinimumStorageCheckRounds (4 rounds with 64 seats, 16 with 16 seats).
    [[nodiscard]] EXTRACHAIN_EXPORT std::uint64_t storage_check_rounds(const StakeParameters& stake);

    // Removes the check rounds that are older than storage_check_rounds().
    EXTRACHAIN_EXPORT void expire_storage_checks(MiningState& state, std::uint64_t parent_time);
} // namespace ExtraChain::Consensus
