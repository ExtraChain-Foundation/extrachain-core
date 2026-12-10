/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/light_client.h"

#include <algorithm>
#include <limits>
#include <set>

#include "consensus/voting_rules.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {

    LightClientVerifier::LightClientVerifier(ValidatorSetView                trusted_set,
                                             std::optional<EpochBootstrapV1> bootstrap)
        : active_(std::move(trusted_set))
        , active_bootstrap_(std::move(bootstrap))
        , trusted_epoch_(active_.document().epoch) {
    }

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::create(
        ValidatorSet                    trusted_set,
        std::optional<EpochBootstrapV1> bootstrap) {
        auto validators = ValidatorSetView::create(std::move(trusted_set));
        if (!validators.has_value()) {
            return std::unexpected(validators.error());
        }
        if (bootstrap.has_value() && !verify_epoch_bootstrap(bootstrap.value(), validators.value().document())) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        return LightClientVerifier(std::move(validators.value()), std::move(bootstrap));
    }

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::bootstrap(StartDocumentV1 start) {
        const auto sets = start_validator_sets(start);
        if (!sets.has_value()) {
            return std::unexpected(sets.error());
        }
        auto verifier = create(sets.value().first, make_start_bootstrap(start, sets.value().first));
        if (!verifier.has_value()) {
            return std::unexpected(verifier.error());
        }
        verifier.value().epoch_history_.push_back(EpochStartV1 {
            .validators      = sets.value().first,
            .next_validators = sets.value().second,
            .bootstrap       = make_start_bootstrap(start, sets.value().first),
        });
        verifier.value().start_ = std::move(start);
        return verifier;
    }

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::restore(LightClientStateV1 state) {
        if (state.protocol_version != ProtocolVersion || state.network_id != state.active_validators.network_id
            || state.trusted_epoch != state.active_validators.epoch
            || (state.trusted_height == 0) != state.trusted_header_hash.empty()) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
        if (!state.start.has_value()) {
            if (!state.epoch_history.empty() || state.freshness == BootstrapFreshness::Confirmed) {
                return std::unexpected(ConsensusError::InvalidProof);
            }
            auto verifier = create(state.active_validators, state.active_bootstrap);
            if (!verifier.has_value()) {
                return std::unexpected(verifier.error());
            }
            verifier.value().trusted_epoch_       = state.trusted_epoch;
            verifier.value().trusted_height_      = state.trusted_height;
            verifier.value().trusted_header_hash_ = std::move(state.trusted_header_hash);
            return verifier;
        }
        // An anchored client checks its whole history again from the start document.
        auto verifier = bootstrap(state.start.value());
        if (!verifier.has_value()) {
            return std::unexpected(verifier.error());
        }
        for (std::size_t index = 1; index < state.epoch_history.size(); ++index) {
            const auto started = verifier.value().start_epoch(state.epoch_history[index]);
            if (!started.has_value()) {
                return std::unexpected(started.error());
            }
        }
        const bool same_bootstrap =
            state.active_bootstrap.has_value() && verifier.value().active_bootstrap_.has_value()
            && hash_epoch_bootstrap(state.active_bootstrap.value())
                   == hash_epoch_bootstrap(verifier.value().active_bootstrap_.value());
        if (hash_validator_set(state.active_validators) != verifier.value().active_.hash() || !same_bootstrap
            || state.trusted_height < verifier.value().trusted_height_) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
        verifier.value().trusted_epoch_       = state.trusted_epoch;
        verifier.value().trusted_height_      = state.trusted_height;
        verifier.value().trusted_header_hash_ = std::move(state.trusted_header_hash);
        return verifier;
    }

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::load(
        const std::filesystem::path& path) {
        const auto bytes = FileIo::read_all(path);
        if (!bytes.has_value()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        auto state = MessagePack::deserialize<LightClientStateV1>(bytes.value());
        if (!state.has_value()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return restore(std::move(state.value()));
    }

    bool LightClientVerifier::verify_finality_proof(const FinalityProof& proof) const {
        const auto* validators =
            validators_for(proof.finalized_proposal.header.epoch, proof.finalized_proposal.header.height);
        return validators != nullptr
               && Consensus::verify_finality_proof(proof,
                                                   *validators,
                                                   bootstrap_for(proof.finalized_proposal.header.epoch));
    }

    std::expected<void, ConsensusError> LightClientVerifier::advance(const FinalityProof& proof) {
        if (!verify_finality_proof(proof)) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
        const auto height      = proof.finalized_proposal.header.height;
        const auto header_hash = hash_header(proof.finalized_proposal.header);
        if (height < trusted_height_
            || (height == trusted_height_ && !trusted_header_hash_.empty()
                && trusted_header_hash_ != header_hash)) {
            return std::unexpected(ConsensusError::InvalidHeight);
        }
        if (height == trusted_height_ && trusted_header_hash_ == header_hash) {
            return {};
        }
        trusted_epoch_       = proof.finalized_proposal.header.epoch;
        trusted_height_      = height;
        trusted_header_hash_ = header_hash;
        return {};
    }

    bool LightClientVerifier::verify_transaction_proof(const TransactionInclusionProofV1& proof) const {
        const auto* validators = validators_for(proof.epoch, proof.height);
        const auto& proposal   = proof.finality_proof.finalized_proposal;
        return validators != nullptr && proof.protocol_version == ProtocolVersion
               && proof.network_id == validators->document().network_id
               && proof.epoch == validators->document().epoch && proof.height == proposal.header.height
               && !proof.transaction_hash.empty()
               && Consensus::verify_finality_proof(proof.finality_proof, *validators, bootstrap_for(proof.epoch))
               && proposal.header.transaction_root == proposal.batch.transaction_root
               && verify_merkle_proof(proof.transaction_hash, proof.merkle_proof, proposal.batch.transaction_root);
    }

    std::expected<void, ConsensusError> LightClientVerifier::start_epoch(const EpochStartV1& start) {
        if (start.protocol_version != ProtocolVersion || !start.previous_end.has_value()
            || epoch_history_.empty() == start_.has_value()) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        const auto& end  = start.previous_end.value();
        const auto& last = end.finalized_proposal;
        const auto  set  = ValidatorSetView::create(start.validators);
        const auto  start_hash = start_.has_value() ? hash_start_document(start_.value()) : std::string {};
        // The final last block names the participants (make_epoch_bootstrap): the ones this client derived may come
        // from another proposal of the previous last block
        if (!set.has_value() || last.header.epoch != active_.document().epoch
            || !Consensus::verify_finality_proof(end, active_, bootstrap_for(last.header.epoch))
            || last.header.height < trusted_height_
            || (last.header.height == trusted_height_ && !trusted_header_hash_.empty()
                && trusted_header_hash_ != hash_header(last.header))
            || start.next_validators.epoch != start.validators.epoch + 1
            || start.next_validators.seed != next_seed(start_hash, start.validators, last)) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        const auto bootstrap = make_epoch_bootstrap(end, start.validators);
        if (!bootstrap.has_value()
            || hash_epoch_bootstrap(bootstrap.value()) != hash_epoch_bootstrap(start.bootstrap)) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        historical_validators_.insert_or_assign(active_.document().epoch,
                                                HistoricalValidators { active_,
                                                                       active_bootstrap_,
                                                                       last.header.height });
        active_              = set.value();
        active_bootstrap_    = bootstrap.value();
        trusted_epoch_       = active_.document().epoch;
        trusted_height_      = last.header.height;
        trusted_header_hash_ = hash_header(last.header);
        if (start_.has_value()) {
            epoch_history_.push_back(start);
        }
        freshness_ = BootstrapFreshness::Unknown;
        return {};
    }

    const ValidatorSetView& LightClientVerifier::active_validators() const noexcept {
        return active_;
    }

    LightClientStateV1 LightClientVerifier::snapshot() const {
        return LightClientStateV1 {
            .network_id          = active_.document().network_id,
            .active_validators   = active_.document(),
            .active_bootstrap    = active_bootstrap_,
            .trusted_epoch       = trusted_epoch_,
            .trusted_height      = trusted_height_,
            .trusted_header_hash = trusted_header_hash_,
            .start               = start_,
            .epoch_history       = epoch_history_,
            .freshness           = freshness_,
        };
    }

    std::expected<void, ConsensusError> LightClientVerifier::save(const std::filesystem::path& path) const {
        const auto written = FileIo::write_atomic(path, MessagePack::serialize(snapshot()));
        return written.has_value() ? std::expected<void, ConsensusError> {}
                                   : std::unexpected(ConsensusError::StorageFailure);
    }

    std::uint64_t LightClientVerifier::trusted_height() const noexcept {
        return trusted_height_;
    }

    std::expected<void, ConsensusError> LightClientVerifier::apply_history_page(
        const BootstrapHistoryPageV1& page) {
        if (!start_.has_value() || page.protocol_version != ProtocolVersion
            || page.network_id != start_.value().network_id
            || page.start_document_hash != hash_start_document(start_.value())
            || page.after_epoch != active_.document().epoch || page.entries.size() > MaximumBootstrapEntries
            || MessagePack::serialize(page).size() > MaximumBootstrapBytes) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
        auto candidate = *this;
        for (const auto& start : page.entries) {
            const auto started = candidate.start_epoch(start);
            if (!started.has_value()) {
                return std::unexpected(started.error());
            }
        }
        if (page.next_after_epoch.has_value()
            && page.next_after_epoch.value() != candidate.active_.document().epoch) {
            return std::unexpected(ConsensusError::BootstrapIncomplete);
        }
        *this = std::move(candidate);
        return {};
    }

    std::expected<void, ConsensusError> LightClientVerifier::confirm_freshness(
        const std::vector<PeerFreshnessObservation>& observations) {
        std::set<std::string> peers;
        std::size_t           matches = 0;
        for (const auto& observation : observations) {
            if (observation.peer_identifier.empty() || !peers.insert(observation.peer_identifier).second) {
                return std::unexpected(ConsensusError::InvalidProof);
            }
            if (observation.epoch == trusted_epoch_ && observation.height == trusted_height_
                && observation.header_hash == trusted_header_hash_) {
                ++matches;
            }
        }
        if (peers.size() < 3 || matches < 2) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
        freshness_ = BootstrapFreshness::Confirmed;
        return {};
    }

    BootstrapFreshness LightClientVerifier::freshness() const noexcept {
        return freshness_;
    }

    const ValidatorSetView* LightClientVerifier::validators_for(std::uint64_t epoch,
                                                                std::uint64_t height) const noexcept {
        if (epoch == active_.document().epoch
            && (!active_bootstrap_.has_value() || height >= active_bootstrap_.value().activation_height)) {
            return &active_;
        }
        const auto historical = historical_validators_.find(epoch);
        if (historical != historical_validators_.end() && height <= historical->second.finalized_height
            && (!historical->second.bootstrap.has_value()
                || height >= historical->second.bootstrap.value().activation_height))
            return &historical->second.validators;
        return nullptr;
    }

    const EpochBootstrapV1* LightClientVerifier::bootstrap_for(std::uint64_t epoch) const noexcept {
        const auto historical = historical_validators_.find(epoch);
        if (historical != historical_validators_.end() && historical->second.bootstrap.has_value())
            return &historical->second.bootstrap.value();
        return active_bootstrap_.has_value() && active_.document().epoch == epoch ? &active_bootstrap_.value()
                                                                                  : nullptr;
    }

} // namespace ExtraChain::Consensus
