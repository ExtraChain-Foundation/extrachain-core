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
#include <optional>
#include <string>
#include <vector>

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

    struct LightClientStateV1 {
        std::uint16_t                   protocol_version = ProtocolVersion;
        ActorId                         network_id;
        ValidatorSet                    active_validators;
        std::optional<EpochBootstrapV1> active_bootstrap;
        std::uint64_t                   trusted_epoch  = 0;
        std::uint64_t                   trusted_height = 0;
        std::string                     trusted_header_hash;
        std::optional<StartDocumentV1>  start;
        std::vector<EpochStartV1>       epoch_history;
        BootstrapFreshness              freshness = BootstrapFreshness::Unknown;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       active_validators,
                       active_bootstrap,
                       trusted_epoch,
                       trusted_height,
                       trusted_header_hash,
                       start,
                       epoch_history,
                       freshness)
    };

    class EXTRACHAIN_EXPORT LightClientVerifier {
    public:
        static std::expected<LightClientVerifier, ConsensusError> create(
            ValidatorSet                    trusted_set,
            std::optional<EpochBootstrapV1> bootstrap = std::nullopt);
        // A client that trusts only the start document of the network.
        static std::expected<LightClientVerifier, ConsensusError> bootstrap(StartDocumentV1 start);
        static std::expected<LightClientVerifier, ConsensusError> restore(LightClientStateV1 state);
        static std::expected<LightClientVerifier, ConsensusError> load(const std::filesystem::path& path);

        [[nodiscard]] bool                  verify_finality_proof(const FinalityProof& proof) const;
        std::expected<void, ConsensusError> advance(const FinalityProof& proof);
        [[nodiscard]] bool verify_transaction_proof(const TransactionInclusionProofV1& proof) const;
        // The next epoch: the final last block of the active epoch names the hash of its participants.
        std::expected<void, ConsensusError>   start_epoch(const EpochStartV1& start);
        [[nodiscard]] const ValidatorSetView& active_validators() const noexcept;
        [[nodiscard]] LightClientStateV1      snapshot() const;
        std::expected<void, ConsensusError>   save(const std::filesystem::path& path) const;
        [[nodiscard]] std::uint64_t           trusted_height() const noexcept;
        std::expected<void, ConsensusError>   apply_history_page(const BootstrapHistoryPageV1& page);
        std::expected<void, ConsensusError>   confirm_freshness(
              const std::vector<PeerFreshnessObservation>& observations);
        [[nodiscard]] BootstrapFreshness freshness() const noexcept;

    private:
        explicit LightClientVerifier(ValidatorSetView trusted_set, std::optional<EpochBootstrapV1> bootstrap);
        [[nodiscard]] const ValidatorSetView* validators_for(std::uint64_t epoch,
                                                             std::uint64_t height) const noexcept;
        [[nodiscard]] const EpochBootstrapV1* bootstrap_for(std::uint64_t epoch) const noexcept;

        struct HistoricalValidators {
            ValidatorSetView                validators;
            std::optional<EpochBootstrapV1> bootstrap;
            std::uint64_t                   finalized_height;
        };
        std::map<std::uint64_t, HistoricalValidators> historical_validators_;

        ValidatorSetView                active_;
        std::optional<EpochBootstrapV1> active_bootstrap_;
        std::uint64_t                   trusted_epoch_  = 0;
        std::uint64_t                   trusted_height_ = 0;
        std::string                     trusted_header_hash_;
        std::optional<StartDocumentV1>  start_;
        std::vector<EpochStartV1>       epoch_history_;
        BootstrapFreshness              freshness_ = BootstrapFreshness::Unknown;
    };

} // namespace ExtraChain::Consensus

MSGPACK_ADD_ENUM(ExtraChain::Consensus::BootstrapFreshness)
