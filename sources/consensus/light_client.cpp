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
#include <mutex>
#include <set>
#include <utility>

#include "consensus/voting_rules.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {

    struct LightClientVerifier::ProofCache {
        static constexpr std::size_t MaximumEntries = 64;
        std::mutex                   mutex;
        std::set<std::string>        proofs;
        // The ended epoch whose checked seats are kept
        std::uint64_t ended_epoch = 0;
    };

    LightClientVerifier::LightClientVerifier(ValidatorSetView                trusted_set,
                                             std::optional<EpochBootstrapV1> bootstrap)
        : proof_cache_(std::make_shared<ProofCache>())
        , active_(std::move(trusted_set))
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

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::bootstrap(StartDocumentV1 start,
                                                                                      LightHistory    history) {
        const auto sets = start_validator_sets(start);
        if (!sets.has_value()) {
            return std::unexpected(sets.error());
        }
        auto verifier = create(sets.value().first, make_start_bootstrap(start, sets.value().first));
        if (!verifier.has_value()) {
            return std::unexpected(verifier.error());
        }
        verifier.value().history_ = history;
        verifier.value().start_   = std::move(start);
        return verifier;
    }

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::from_checked_history(
        StartDocumentV1                     start,
        std::shared_ptr<const EpochHistory> epochs) {
        const auto& current  = epochs->current();
        auto        verifier = create(current.validators, current.bootstrap);
        if (!verifier.has_value()) {
            return std::unexpected(verifier.error());
        }
        auto& value = verifier.value();
        if (current.previous_end.has_value()) {
            const auto& last           = current.previous_end.value().finalized_proposal.header;
            value.trusted_height_      = last.height;
            value.trusted_header_hash_ = hash_header(last);
        }
        value.history_ = LightHistory::Recent;
        value.start_   = std::move(start);
        value.epochs_  = std::move(epochs);
        return verifier;
    }

    std::expected<void, ConsensusError> LightClientVerifier::follow_checked_history() {
        if (epochs_ == nullptr) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        const auto entries = epochs_->after(active_.document().epoch, epochs_->size());
        if (!entries.has_value()) {
            return std::unexpected(entries.error());
        }
        auto candidate = *this;
        for (const auto& entry : entries.value()) {
            const auto started = candidate.start_epoch(entry, true);
            if (!started.has_value()) {
                return std::unexpected(started.error());
            }
        }
        *this = std::move(candidate);
        return {};
    }

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::restore(LightClientStateV2 state) {
        if (state.protocol_version != ProtocolVersion || state.network_id != state.active_validators.network_id
            || state.trusted_epoch != state.active_validators.epoch
            || (state.trusted_height == 0) != state.trusted_header_hash.empty()
            || state.recent_epochs.size() > LightKeptEpochs
            || (state.start.has_value() && state.start.value().network_id != state.network_id)) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
        if (state.start.has_value()) {
            const auto& stake = state.start.value().stake;
            if (!valid_reserve_committee_size(state.active_validators, stake)
                || !std::ranges::all_of(state.recent_epochs, [&](const auto& epoch) {
                       return valid_reserve_committee_size(epoch.validators, stake);
                   }))
                return std::unexpected(ConsensusError::InvalidProof);
        }
#endif
        auto verifier = create(std::move(state.active_validators), std::move(state.active_bootstrap));
        if (!verifier.has_value()) {
            return std::unexpected(verifier.error());
        }
        auto& value = verifier.value();
        for (auto& recent : state.recent_epochs) {
            auto view = ValidatorSetView::create(std::move(recent.validators));
            if (!view.has_value() || view.value().document().network_id != state.network_id
                || view.value().document().epoch >= state.trusted_epoch
                || recent.finalized_height > state.trusted_height
                || (recent.bootstrap.has_value()
                    && !verify_epoch_bootstrap(recent.bootstrap.value(), view.value().document()))) {
                return std::unexpected(ConsensusError::InvalidProof);
            }
            const auto epoch = view.value().document().epoch;
            value.historical_validators_.insert_or_assign(epoch,
                                                          HistoricalValidators { std::move(view.value()),
                                                                                 std::move(recent.bootstrap),
                                                                                 recent.finalized_height });
        }
        value.history_             = LightHistory::Recent;
        value.trusted_height_      = state.trusted_height;
        value.trusted_header_hash_ = std::move(state.trusted_header_hash);
        value.start_               = std::move(state.start);
        return verifier;
    }

    std::expected<LightClientVerifier, ConsensusError> LightClientVerifier::load(
        const std::filesystem::path& path) {
        const auto bytes = FileIo::read_all(path);
        if (!bytes.has_value()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        auto state = MessagePack::deserialize<LightClientStateV2>(bytes.value());
        if (!state.has_value()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return restore(std::move(state.value()));
    }

    bool LightClientVerifier::verify_finality_proof(const FinalityProof& proof) const {
        const auto* validators =
            validators_for(proof.finalized_proposal.header.epoch, proof.finalized_proposal.header.height);
        return validators != nullptr
               && checked_finality(proof, *validators, bootstrap_for(proof.finalized_proposal.header.epoch));
    }

    bool LightClientVerifier::checked_finality(const FinalityProof&    proof,
                                               const ValidatorSetView& validators,
                                               const EpochBootstrapV1* bootstrap) const {
        auto key = Utils::calculate_hash(MessagePack::serialize(proof), Utils::HashAlgorithm::Blake3);
        key.append(1, ':').append(validators.hash()).append(1, ':');
        if (bootstrap != nullptr)
            key.append(hash_epoch_bootstrap(*bootstrap));
        {
            std::lock_guard lock(proof_cache_->mutex);
            if (proof_cache_->proofs.contains(key))
                return true;
        }
        const auto valid = Consensus::verify_finality_proof(proof, validators, bootstrap);
        // The active epoch and the ended one checked last keep their seats. With those of each epoch a node grew
        // by 0.9 MB an hour, and without them a replay checked each certificate for three proofs in a row
        if (&validators != &active_) {
            std::lock_guard lock(proof_cache_->mutex);
            const auto      epoch = validators.document().epoch;
            const auto      last  = std::exchange(proof_cache_->ended_epoch, epoch);
            if (const auto before = historical_validators_.find(last);
                last != epoch && before != historical_validators_.end())
                before->second.validators.forget_seats();
        }
        if (!valid)
            return false;
        std::lock_guard lock(proof_cache_->mutex);
        if (proof_cache_->proofs.size() >= ProofCache::MaximumEntries)
            proof_cache_->proofs.clear();
        proof_cache_->proofs.insert(std::move(key));
        return true;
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
               && checked_finality(proof.finality_proof, *validators, bootstrap_for(proof.epoch))
               && proposal.header.transaction_root == proposal.batch.transaction_root
               && verify_merkle_proof(proof.transaction_hash, proof.merkle_proof, proposal.batch.transaction_root);
    }

    std::expected<void, ConsensusError> LightClientVerifier::start_epoch(const EpochStartV1& start) {
        return start_epoch(start, false);
    }

    std::expected<void, ConsensusError> LightClientVerifier::start_epoch(const EpochStartV1& start,
                                                                         bool                end_checked) {
        if (start.protocol_version != ProtocolVersion || !start.previous_end.has_value()) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        // The hash of a set leaves its duration out, and a client that took another one never left the epoch again
        if (start_.has_value()
            && (start.validators.epoch_duration_ms != start_.value().stake.epoch_duration_ms
                || start.next_validators.epoch_duration_ms != start_.value().stake.epoch_duration_ms))
            return std::unexpected(ConsensusError::InvalidEpoch);
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
        if (start_.has_value()
            && (!valid_reserve_committee_size(start.validators, start_.value().stake)
                || !valid_reserve_committee_size(start.next_validators, start_.value().stake)))
            return std::unexpected(ConsensusError::InvalidEpoch);
#endif
        const auto& end  = start.previous_end.value();
        const auto& last = end.finalized_proposal;
        const auto  set  = ValidatorSetView::create(start.validators);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        if (!ValidatorSetView::create(start.next_validators).has_value()
            || start.next_validators.network_id != active_.document().network_id
            || start.next_validators.expected_seats != active_.document().expected_seats
            || start.next_validators.quorum_seats != active_.document().quorum_seats
            || start.next_validators.proposal_seats != active_.document().proposal_seats)
            return std::unexpected(ConsensusError::InvalidEpoch);
#endif
        const auto  start_hash = start_.has_value() ? hash_start_document(start_.value()) : std::string {};
        // The final last block names the participants (make_epoch_bootstrap): the ones this client derived may come
        // from another proposal of the previous last block
        if (!set.has_value() || last.header.epoch != active_.document().epoch
            || (!end_checked && !checked_finality(end, active_, bootstrap_for(last.header.epoch)))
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
        while (history_ == LightHistory::Recent && historical_validators_.size() > LightKeptEpochs)
            historical_validators_.erase(historical_validators_.begin());
        active_.forget_seats();
        active_              = set.value();
        active_bootstrap_    = bootstrap.value();
        trusted_epoch_       = active_.document().epoch;
        trusted_height_      = last.header.height;
        trusted_header_hash_ = hash_header(last.header);
        freshness_           = BootstrapFreshness::Unknown;
        return {};
    }

    const ValidatorSetView& LightClientVerifier::active_validators() const noexcept {
        return active_;
    }

    std::size_t LightClientVerifier::kept_epochs() const noexcept {
        return historical_validators_.size();
    }

    std::size_t LightClientVerifier::remembered_seats(std::uint64_t ended_epoch) const {
        const auto found = historical_validators_.find(ended_epoch);
        return found == historical_validators_.end() ? 0 : found->second.validators.remembered_seats();
    }

    LightClientStateV2 LightClientVerifier::snapshot() const {
        LightClientStateV2 state {
            .network_id          = active_.document().network_id,
            .active_validators   = active_.document(),
            .active_bootstrap    = active_bootstrap_,
            .trusted_epoch       = trusted_epoch_,
            .trusted_height      = trusted_height_,
            .trusted_header_hash = trusted_header_hash_,
            .start               = start_,
        };
        // The last epochs only: a node with the whole history does not save it.
        for (auto entry = historical_validators_.rbegin();
             entry != historical_validators_.rend() && state.recent_epochs.size() < LightKeptEpochs;
             ++entry)
            state.recent_epochs.insert(state.recent_epochs.begin(),
                                       LightEpochV1 { entry->second.validators.document(),
                                                      entry->second.bootstrap,
                                                      entry->second.finalized_height });
        return state;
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

    const LightClientVerifier::HistoricalValidators* LightClientVerifier::ended_epoch(std::uint64_t epoch) const {
        const auto kept = historical_validators_.find(epoch);
        if (kept != historical_validators_.end())
            return &kept->second;
        if (epochs_ == nullptr || epoch == 0 || epoch >= active_.document().epoch)
            return nullptr;
        // The start of the next epoch has the last block of this one
        const auto starts = epochs_->after(epoch - 1, 2);
        if (!starts.has_value() || starts.value().size() != 2 || starts.value()[0].validators.epoch != epoch
            || !starts.value()[1].previous_end.has_value())
            return nullptr;
        auto view = ValidatorSetView::create(starts.value()[0].validators);
        if (!view.has_value())
            return nullptr;
        // A replay walks from the first epoch up: the lowest one is the one it left
        if (historical_validators_.size() >= 2 * LightKeptEpochs)
            historical_validators_.erase(historical_validators_.begin());
        const auto& last = starts.value()[1].previous_end.value().finalized_proposal.header;
        return &historical_validators_
                    .insert_or_assign(epoch,
                                      HistoricalValidators { std::move(view.value()),
                                                             starts.value()[0].bootstrap,
                                                             last.height })
                    .first->second;
    }

    const ValidatorSetView* LightClientVerifier::validators_for(std::uint64_t epoch, std::uint64_t height) const {
        if (epoch == active_.document().epoch
            && (!active_bootstrap_.has_value() || height >= active_bootstrap_.value().activation_height)) {
            return &active_;
        }
        const auto* ended = ended_epoch(epoch);
        if (ended != nullptr && height <= ended->finalized_height
            && (!ended->bootstrap.has_value() || height >= ended->bootstrap.value().activation_height))
            return &ended->validators;
        return nullptr;
    }

    const EpochBootstrapV1* LightClientVerifier::bootstrap_for(std::uint64_t epoch) const {
        if (epoch == active_.document().epoch)
            return active_bootstrap_.has_value() ? &active_bootstrap_.value() : nullptr;
        const auto* ended = ended_epoch(epoch);
        return ended != nullptr && ended->bootstrap.has_value() ? &ended->bootstrap.value() : nullptr;
    }

} // namespace ExtraChain::Consensus
