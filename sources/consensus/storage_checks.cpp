/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/storage_checks.h"

#include <algorithm>
#include <array>
#include <tuple>

#include "blake3.h"
#include "consensus/mining_state.h"
#include "consensus/sortition.h"
#include "consensus/stake_state.h"
#include "consensus/storage_packing.h"
#include "consensus/vrf.h"
#include "utils/exc_utils.h"
#include "utils/msgpack_limits.h"
#include "utils/serialization.h"
#include "utils/uint128.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view CheckDomain             = "EXC_STORAGE_CHECK_V1";
        constexpr const char*      TargetContext           = "ExtraChain storage check v1 target";
        constexpr std::size_t      MaximumAttestationBytes = 1024;

        std::expected<PackedAttestation, ConsensusError> decode_attestation(const std::string& metadata) {
            if (metadata.size() > 4 * ((MaximumAttestationBytes + 2) / 3))
                return std::unexpected(ConsensusError::DataTooLarge);
            const auto bytes = Utils::from_base64(metadata);
            if (!bytes.has_value() || !MessagePack::has_bounded_structure(bytes.value(), 64, 16, 4))
                return std::unexpected(ConsensusError::InvalidIntent);
            const auto value = MessagePack::deserialize<PackedAttestation>(bytes.value());
            if (!value.has_value() || MessagePack::serialize(value.value()) != bytes.value())
                return std::unexpected(ConsensusError::InvalidIntent);
            return value.value();
        }

        // A decimal count without leading zeros.
        std::optional<std::uint64_t> decode_units(std::string_view text) {
            if (text.empty() || text.size() > 10 || (text.size() > 1 && text.front() == '0')
                || !std::ranges::all_of(text, [](char c) {
                       return c >= '0' && c <= '9';
                   }))
                return std::nullopt;
            std::uint64_t units = 0;
            for (const auto c : text)
                units = units * 10 + static_cast<std::uint64_t>(c - '0');
            return units;
        }

        bool takes_part(const StakeEntry& entry) {
            return entry.release_time == 0 && !entry.penalized;
        }

        std::uint64_t lane_blocks(const StakeParameters& stake) {
            return static_cast<std::uint64_t>(stake.packing_lanes) * (Packing::LaneBytes / Packing::BlockBytes);
        }
    } // namespace

    bool is_storage_operation(IntentOperation operation) {
        return operation == IntentOperation::StorageUnits || operation == IntentOperation::StorageAttest;
    }

    std::uint64_t storage_round(const StakeParameters& stake, std::uint64_t time_ms) {
        return time_ms / std::max<std::uint64_t>(stake.check_round_ms, 1);
    }

    std::string storage_check_input(const ActorId& network, const ActorId& participant, std::uint64_t round) {
        return std::string(CheckDomain)
               + MessagePack::serialize(std::tuple { network.to_string(), participant.to_string(), round });
    }

    std::uint64_t active_stake_coins(const MiningState& state, const StakeEntry& entry) {
        const auto minimum = std::max<std::uint64_t>(state.stake.minimum_stake_units, 1);
        return takes_part(entry) && entry.units >= minimum ? entry.units / NativeCoinUnits : 0;
    }

    std::uint64_t total_stake_coins(const MiningState& state) {
        std::uint64_t total = 0;
        for (const auto& [_, entry] : state.stakes) {
            const auto coins = active_stake_coins(state, entry);
            total            = coins > std::numeric_limits<std::uint64_t>::max() - total
                                   ? std::numeric_limits<std::uint64_t>::max()
                                   : total + coins;
        }
        return total;
    }

    std::uint64_t storage_checker_seats(const MiningState& state,
                                        const StakeEntry&  checker,
                                        std::string_view   output) {
        const auto coins = active_stake_coins(state, checker);
        const auto total = total_stake_coins(state);
        if (coins == 0 || total == 0)
            return 0;
        return Sortition::seats(output, coins, total, state.stake.checker_seats);
    }

    PackedTarget packed_target(const StakeParameters& stake, std::string_view output, std::uint64_t units) {
        PackedTarget target;
        const auto   blocks = lane_blocks(stake);
        if (units == 0 || blocks == 0)
            return target;
        std::vector<std::uint64_t> values(std::size_t(stake.check_blocks) + 1);
        blake3_hasher              hasher;
        blake3_hasher_init_derive_key(&hasher, TargetContext);
        blake3_hasher_update(&hasher, output.data(), output.size());
        std::vector<std::uint8_t> bytes(values.size() * 8);
        blake3_hasher_finalize(&hasher, bytes.data(), bytes.size());
        for (std::size_t index = 0; index < values.size(); ++index)
            for (std::size_t shift = 0; shift < 8; ++shift)
                values[index] |= std::uint64_t(bytes[index * 8 + shift]) << (8 * shift);
        target.unit = values.front() % units;
        for (std::size_t index = 1; index < values.size(); ++index)
            target.blocks.push_back(values[index] % blocks);
        return target;
    }

    std::expected<std::vector<std::string>, ConsensusError> packed_blocks(std::string_view    unit,
                                                                          const PackedTarget& target) {
        std::vector<std::string> blocks;
        blocks.reserve(target.blocks.size());
        for (const auto block : target.blocks) {
            if (block >= unit.size() / Packing::BlockBytes)
                return std::unexpected(ConsensusError::InvalidProof);
            blocks.emplace_back(unit.substr(block * Packing::BlockBytes, Packing::BlockBytes));
        }
        return blocks;
    }

    std::size_t storage_check_budget(const StakeParameters& stake, std::uint64_t unit_ms) {
        return static_cast<std::size_t>(
            std::max<std::uint64_t>(1, stake.check_round_ms / 4 / std::max<std::uint64_t>(unit_ms, 1)));
    }

    std::uint64_t proven_storage_units(const StakeEntry& entry, const StakeParameters& stake) {
        if (entry.storage_units == 0)
            return 0;
        UInt128 checked = 0;
        UInt128 passed  = 0;
        for (const auto& [_, round] : entry.storage_checks) {
            checked += round.checked;
            passed += round.passed;
        }
        return checked != 0 && passed * 10'000 >= checked * stake.check_pass_basis_points ? entry.storage_units
                                                                                          : 0;
    }

    std::expected<void, ConsensusError> apply_storage_request(MiningState&          state,
                                                              const IntentEnvelope& envelope,
                                                              std::uint64_t         parent_time) {
        const auto& intent = envelope.intent;
        if (!is_storage_operation(intent.operation) || intent.network_id != state.network
            || intent.receiver != state.network || !intent.token.is_zero() || intent.amount != "0")
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto sender = state.stakes.find(intent.sender.to_string());
        if (sender == state.stakes.end() || !takes_part(sender->second))
            return std::unexpected(ConsensusError::InvalidValidator);

        if (intent.operation == IntentOperation::StorageUnits) {
            const auto units = decode_units(envelope.metadata);
            if (!units.has_value() || units.value() > MaximumStorageUnits
                || units.value() == sender->second.storage_units)
                return std::unexpected(ConsensusError::InvalidIntent);
            // Checks of the earlier units do not prove the new ones.
            sender->second.storage_units = units.value();
            sender->second.storage_checks.clear();
            return {};
        }

        const auto attestation = decode_attestation(envelope.metadata);
        if (!attestation.has_value())
            return std::unexpected(attestation.error());
        const auto& value   = attestation.value();
        const auto  current = storage_round(state.stake, parent_time);
        // A result goes into its round or into the next one.
        if (value.round != current && value.round + 1 != current)
            return std::unexpected(ConsensusError::InvalidHeight);
        const auto participant = state.stakes.find(value.participant.to_string());
        if (participant == state.stakes.end() || participant == sender || !takes_part(participant->second)
            || participant->second.storage_units == 0)
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto& checker = sender->second.record;
        // The record keeps the VRF key in Base64.
        const auto key = Utils::from_base64(checker.vrf_public_key);
        if (!key.has_value() || key.value().size() != Vrf::PublicKeyBytes)
            return std::unexpected(ConsensusError::InvalidValidator);
        const auto output = Vrf::verify(key.value(),
                                        storage_check_input(state.network, value.participant, value.round),
                                        value.vrf_proof);
        if (!output.has_value())
            return std::unexpected(ConsensusError::InvalidProof);
        const auto seats = storage_checker_seats(state, sender->second, output.value());
        if (seats == 0)
            return std::unexpected(ConsensusError::InvalidProof);
        auto&      round   = participant->second.storage_checks[value.round];
        const auto maximum = std::max<std::uint64_t>(4 * state.stake.checker_seats, 16);
        if (round.checkers.contains(checker.validator_id) || round.checkers.size() >= maximum
            || round.checked > std::numeric_limits<std::uint64_t>::max() - seats)
            return std::unexpected(ConsensusError::InvalidIntent);
        round.checkers.insert(checker.validator_id);
        round.checked += seats;
        if (value.passed)
            round.passed += seats;
        return {};
    }

    std::uint64_t storage_check_rounds(const StakeParameters& stake) {
        const auto seats = std::max<std::uint64_t>(stake.checker_seats, 1);
        return std::max(MinimumStorageCheckRounds, (StorageCheckSeats + seats - 1) / seats);
    }

    void expire_storage_checks(MiningState& state, std::uint64_t parent_time) {
        const auto current = storage_round(state.stake, parent_time);
        const auto rounds  = storage_check_rounds(state.stake);
        if (current < rounds)
            return;
        const auto first = current - rounds + 1;
        for (auto& [_, entry] : state.stakes)
            std::erase_if(entry.storage_checks, [&](const auto& item) {
                return item.first < first;
            });
    }
} // namespace ExtraChain::Consensus
