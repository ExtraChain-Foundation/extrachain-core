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

#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "consensus/epoch_history.h"
#include "consensus/validator_set.h"

namespace ExtraChain::Consensus {

    enum class BootstrapFreshness : std::uint8_t {
        Unknown,
        Confirmed
    };

    struct PeerFreshnessObservation {
        std::string   peer_identifier;
        std::uint64_t epoch  = 0;
        std::uint64_t height = 0;
        std::string   header_hash;
    };

    // A light client keeps the participants of the active epoch and of this count of earlier epochs, so that
    // it checks proofs of the last blocks of an epoch that a peer sends late. The whole history grew by two
    // participant sets and a finality proof each epoch, and each start checked all of it again: with 64
    // participants, about 0.9 GB and an hour of a phone CPU after one year.
    inline constexpr std::size_t LightKeptEpochs = 2;

    enum class LightHistory : std::uint8_t {
        // A phone: the active epoch and LightKeptEpochs earlier epochs.
        Recent,
        // All epochs stay in memory
        All
    };

    struct LightEpochV1 {
        ValidatorSet                    validators;
        std::optional<EpochBootstrapV1> bootstrap;
        std::uint64_t                   finalized_height = 0;

        MSGPACK_DEFINE(validators, bootstrap, finalized_height)
    };

    // The state that a light client saves after its checks. It does not check the epochs before the saved
    // ones again: a program that can change this file can also change the client.
    struct LightClientStateV2 {
        std::uint16_t                   protocol_version = ProtocolVersion;
        ActorId                         network_id;
        ValidatorSet                    active_validators;
        std::optional<EpochBootstrapV1> active_bootstrap;
        std::uint64_t                   trusted_epoch  = 0;
        std::uint64_t                   trusted_height = 0;
        std::string                     trusted_header_hash;
        std::optional<StartDocumentV1>  start;
        std::vector<LightEpochV1>       recent_epochs;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       active_validators,
                       active_bootstrap,
                       trusted_epoch,
                       trusted_height,
                       trusted_header_hash,
                       start,
                       recent_epochs)
    };

    class EXTRACHAIN_EXPORT LightClientVerifier {
    public:
        static std::expected<LightClientVerifier, ConsensusError> create(
            ValidatorSet                    trusted_set,
            std::optional<EpochBootstrapV1> bootstrap = std::nullopt);
        // A client that trusts only the start document of the network.
        static std::expected<LightClientVerifier, ConsensusError> bootstrap(
            StartDocumentV1 start,
            LightHistory    history = LightHistory::All);
        // A phone client from its saved state, with LightHistory::Recent.
        static std::expected<LightClientVerifier, ConsensusError> restore(LightClientStateV2 state);
        static std::expected<LightClientVerifier, ConsensusError> load(const std::filesystem::path& path);
        // A node that replays the mining state from the start, from the epoch history that its ShadowConsensus
        // checked: the proofs of the epoch ends are not checked a second time. Memory has the last epochs; an
        // earlier one comes from the disk for the proofs that need it
        static std::expected<LightClientVerifier, ConsensusError> from_checked_history(
            StartDocumentV1                     start,
            std::shared_ptr<const EpochHistory> epochs);
        // The epochs of its history after the active one
        std::expected<void, ConsensusError> follow_checked_history();

        [[nodiscard]] bool                  verify_finality_proof(const FinalityProof& proof) const;
        std::expected<void, ConsensusError> advance(const FinalityProof& proof);
        [[nodiscard]] bool verify_transaction_proof(const TransactionInclusionProofV1& proof) const;
        // The next epoch: the final last block of the active epoch names the hash of its participants.
        std::expected<void, ConsensusError>   start_epoch(const EpochStartV1& start);
        [[nodiscard]] const ValidatorSetView& active_validators() const noexcept;
        // How many checked seats of an ended epoch are kept
        [[nodiscard]] std::size_t             remembered_seats(std::uint64_t ended_epoch) const;
        // How many ended epochs are in memory
        [[nodiscard]] std::size_t             kept_epochs() const noexcept;
        [[nodiscard]] LightClientStateV2      snapshot() const;
        std::expected<void, ConsensusError>   save(const std::filesystem::path& path) const;
        [[nodiscard]] std::uint64_t           trusted_height() const noexcept;
        std::expected<void, ConsensusError>   apply_history_page(const BootstrapHistoryPageV1& page);
        std::expected<void, ConsensusError>   confirm_freshness(
              const std::vector<PeerFreshnessObservation>& observations);
        [[nodiscard]] BootstrapFreshness freshness() const noexcept;

    private:
        explicit LightClientVerifier(ValidatorSetView trusted_set, std::optional<EpochBootstrapV1> bootstrap);
        std::expected<void, ConsensusError> start_epoch(const EpochStartV1& start, bool end_checked);
        // Both hold until another ended epoch is asked for
        [[nodiscard]] const ValidatorSetView* validators_for(std::uint64_t epoch, std::uint64_t height) const;
        [[nodiscard]] const EpochBootstrapV1* bootstrap_for(std::uint64_t epoch) const;
        // A proof that this client checked with the same participants is not checked again: a balance snapshot
        // and its receipts often carry one proof, and advance follows the check of the snapshot.
        [[nodiscard]] bool checked_finality(const FinalityProof&    proof,
                                            const ValidatorSetView& validators,
                                            const EpochBootstrapV1* bootstrap) const;

        struct HistoricalValidators {
            ValidatorSetView                validators;
            std::optional<EpochBootstrapV1> bootstrap;
            std::uint64_t                   finalized_height;
        };
        [[nodiscard]] const HistoricalValidators* ended_epoch(std::uint64_t epoch) const;

        // With epochs_ also those that came from the disk for a proof
        mutable std::map<std::uint64_t, HistoricalValidators> historical_validators_;
        LightHistory                                          history_ = LightHistory::All;
        std::shared_ptr<const EpochHistory>                   epochs_;

        struct ProofCache;
        std::shared_ptr<ProofCache> proof_cache_;

        ValidatorSetView                active_;
        std::optional<EpochBootstrapV1> active_bootstrap_;
        std::uint64_t                   trusted_epoch_  = 0;
        std::uint64_t                   trusted_height_ = 0;
        std::string                     trusted_header_hash_;
        std::optional<StartDocumentV1>  start_;
        BootstrapFreshness              freshness_ = BootstrapFreshness::Unknown;
    };

} // namespace ExtraChain::Consensus

MSGPACK_ADD_ENUM(ExtraChain::Consensus::BootstrapFreshness)
