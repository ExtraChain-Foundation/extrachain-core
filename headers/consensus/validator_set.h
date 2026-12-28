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

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <string>
#include <vector>

#include "consensus/consensus_protocol.h"
#include "consensus/consensus_types.h"
#include "consensus/sortition.h"
#include "consensus/vrf.h"

namespace ExtraChain::Consensus {
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
    #if defined(EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION)
    inline constexpr std::size_t MinimumTwoFaultCommittee       = 7;
    inline constexpr std::size_t MaximumReserveRotationCommittee = 11;
    #elif defined(EXTRACHAIN_EXPERIMENTAL_PREAPPROVED)
    inline constexpr std::size_t MaximumReserveRotationCommittee = 10;
    #else
    inline constexpr std::size_t MaximumReserveRotationCommittee = 7;
    #endif

    [[nodiscard]] constexpr bool reserve_rotation_applies(const StakeParameters& stake,
                                                           std::uint64_t          epoch) noexcept {
        return epoch > 2 && epoch > stake.bootstrap_epochs;
    }

    [[nodiscard]] constexpr bool valid_reserve_committee_size(const ValidatorSet&    set,
                                                              const StakeParameters& stake) noexcept {
        return !reserve_rotation_applies(stake, set.epoch) || set.validators.size() <= MaximumReserveRotationCommittee;
    }
#endif

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    [[nodiscard]] EXTRACHAIN_EXPORT bool safe_rotation_weights(const std::vector<ValidatorRecord>& records,
                                                               std::uint64_t                       expected_seats,
                                                               std::uint64_t                       quorum_seats,
                                                               std::uint64_t                       weight_unit = 1);
#endif

    // The participants of one epoch. Nobody signs the set: each node calculates it from the final
    // stake state, and the state commitment of each block names its hash.
    class EXTRACHAIN_EXPORT ValidatorSetView {
    public:
        static std::expected<ValidatorSetView, ConsensusError> create(ValidatorSet validators);

        [[nodiscard]] const ValidatorSet&                 document() const noexcept;
        [[nodiscard]] const std::vector<ValidatorRecord>& active() const noexcept;
        [[nodiscard]] const ValidatorRecord*              find(std::string_view validator_id) const noexcept;
        [[nodiscard]] std::optional<std::size_t>          index_of(std::string_view validator_id) const noexcept;
        [[nodiscard]] std::uint64_t                       total_weight() const noexcept;
        [[nodiscard]] const std::string&                  hash() const noexcept;

        [[nodiscard]] std::string   sortition_input(std::uint64_t view, Sortition::Step step) const;
        [[nodiscard]] std::uint64_t expected_seats(Sortition::Step step) const noexcept;
        // The seats of a participant in a step, or zero for a proof that is not valid.
        [[nodiscard]] std::uint64_t seats(const ValidatorRecord& validator,
                                          std::uint64_t          view,
                                          Sortition::Step        step,
                                          std::string_view       proof) const;
        // The rank of a proposal; empty when the proposer has no proposal seat.
        [[nodiscard]] std::string proposal_rank(const ValidatorRecord& validator,
                                                std::uint64_t          view,
                                                std::string_view       proof) const;
        // Below the expected seats each unit of weight is a seat, so the quorum is the same share of the weight.
        [[nodiscard]] bool has_quorum(std::uint64_t seats) const noexcept;
        [[nodiscard]] bool has_quorum(std::uint64_t                 seats,
                                      std::span<const std::uint8_t> signer_bitmap) const noexcept;
        // Drops the checked proofs of this view and of its copies: the epoch is over
        void                      forget_seats() const;
        [[nodiscard]] std::size_t remembered_seats() const;

    private:
        struct SeatCache;

        ValidatorSetView(ValidatorSet validators, std::vector<ValidatorRecord> active, std::string hash);

        ValidatorSet                 validators_;
        std::vector<ValidatorRecord> active_;
        std::uint64_t                total_weight_ = 0;
        std::uint64_t                quorum_seats_ = 0;
        std::string                  hash_;
        // Each certificate repeats the proofs of its signers. A proof is checked once; the copies of a
        // view share the results.
        std::shared_ptr<SeatCache> seat_cache_;
    };

    // The seats and the proof of a participant that has a VRF key.
    struct SortitionTicket {
        std::string   proof;
        std::uint64_t seats = 0;
    };

    EXTRACHAIN_EXPORT std::optional<SortitionTicket> draw_seats(const ValidatorSetView& validators,
                                                                 const ValidatorRecord&  validator,
                                                                 const Vrf::KeyPair&     key,
                                                                 std::uint64_t           view,
                                                                 Sortition::Step         step);

    // The record that a participant signs with its account and its consensus key.
    EXTRACHAIN_EXPORT std::expected<ValidatorRecord, ConsensusError> make_validator_record(
        const ActorId&           network_id,
        const Actor<KeyPrivate>& actor,
        const KeyPrivate&        consensus_key,
        std::string_view         vrf_public_key,
        std::string              node_identifier);

    EXTRACHAIN_EXPORT bool verify_validator_record(const ValidatorRecord& record, const ActorId& network_id);

    EXTRACHAIN_EXPORT ValidatorSet make_validator_set(const ActorId&               network_id,
                                                      std::uint64_t                epoch,
                                                      std::vector<ValidatorRecord> validators,
                                                      std::string                  seed,
                                                      const SortitionParameters&   parameters,
                                                      std::uint64_t                epoch_duration_ms = 0);

    // The seed of the epoch after `validators`, R(e + 1) = H(R(e) || h), where h is the hash of the header of
    // the last block of epoch e - 1. Two proposers of that block send one header, each with its own VRF proof:
    // the test network took the VRF output and split on such a block, so it keeps it for its earlier epochs.
    // The hash of the start document names that network: the main network has the same network actor
    EXTRACHAIN_EXPORT std::string next_seed(std::string_view    start_document_hash,
                                            const ValidatorSet& validators,
                                            const Proposal&     last);

    // The bootstrap of the first epoch: it continues the history at the activation section.
    EXTRACHAIN_EXPORT EpochBootstrapV1 make_start_bootstrap(const StartDocumentV1& start,
                                                            const ValidatorSet&    validators);

    // The participants of the first two epochs.
    EXTRACHAIN_EXPORT std::expected<std::pair<ValidatorSet, ValidatorSet>, ConsensusError> start_validator_sets(
        const StartDocumentV1& start);

    EXTRACHAIN_EXPORT QuorumCertificate make_genesis_certificate(const ValidatorSetView& validators);
    EXTRACHAIN_EXPORT QuorumCertificate make_epoch_genesis_certificate(const ValidatorSetView& validators,
                                                                       const EpochBootstrapV1& bootstrap);
} // namespace ExtraChain::Consensus
