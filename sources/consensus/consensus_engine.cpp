/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/consensus_engine.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <tuple>

#include <fmt/format.h>

#include "consensus/voting_rules.h"
#include "consensus/voting_guard.h"
#include "utils/exc_logs.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"

namespace ExtraChain::Consensus {
    namespace {
        // A node that restarts can meet the process that it replaces, on its way out
        constexpr auto VotingRecordWait = std::chrono::seconds(10);

        std::string vote_slot(const Vote& vote) {
            return fmt::format("{}:{}", vote.view, vote.validator_id);
        }

        void set_bit(std::vector<std::uint8_t>& bitmap, std::size_t index) {
            bitmap[index / 8] |= static_cast<std::uint8_t>(1U << (index % 8));
        }

        // Records a certificate of a known block: its view is over, and the parent certificate of the
        // block becomes the lock.
        void adopt_certificate(SafetyState&             state,
                               const QuorumCertificate& certificate,
                               const Proposal&          proposal) {
            if (!state.highest_certificate.has_value()
                || certificate.view > state.highest_certificate.value().view) {
                state.highest_certificate = certificate;
            }
            state.locked_view  = std::max(state.locked_view, proposal.parent_certificate.view);
            state.current_view = std::max(state.current_view, certificate.view + 1);
        }

        FinalizedCheckpoint checkpoint_for(const FinalityProof& proof) {
            const auto& proposal = proof.finalized_proposal;
            return FinalizedCheckpoint {
                .height            = proposal.header.height,
                .dag_section       = proposal.header.dag_section,
                .first_dag_section = proposal.batch.first_section,
                .header_hash       = hash_header(proposal.header),
                .section_root      = proposal.header.section_root,
                .transaction_root  = proposal.header.transaction_root,
                .batch_root        = proposal.header.batch_root,
                .certificate_hash  = hash_certificate(proof.decision_certificate),
            };
        }
    } // namespace

    ConsensusEngine::ConsensusEngine(ValidatorSetView                 validators,
                                     std::optional<ValidatorIdentity> identity,
                                     std::unique_ptr<SafetyStore>     store,
                                     ProposalValidator                proposal_validator,
                                     std::optional<EpochBootstrapV1>  epoch_bootstrap)
        : validators_(std::move(validators))
        , identity_(std::move(identity))
        , store_(std::move(store))
        , proposal_validator_(std::move(proposal_validator))
        , epoch_bootstrap_(std::move(epoch_bootstrap)) {
    }

    void ConsensusEngine::protect_voting(const std::filesystem::path& directory,
                                         const std::string&           start_hash,
                                         const std::string&           previous_start,
                                         const ConsensusEngine*       previous) {
        if (previous != nullptr) {
            guard_ = previous->guard_;
            guard_failed_.store(previous->guard_failed_.load());
        }
        if (!identity_.has_value())
            return;
        if (!guard_ && !guard_failed_.load()) {
            guard_ = VotingGuard::open(directory,
                                       validators_.document().network_id.to_string(),
                                       identity_.value().validator_id,
                                       start_hash,
                                       previous_start,
                                       previous == nullptr ? std::chrono::milliseconds(VotingRecordWait)
                                                           : std::chrono::milliseconds(0));
        }
        if (!guard_ || guard_failed_.load()) {
            guard_failed_.store(true);
            identity_.reset();
            eWarning("[Shadow] Voting disabled: this node follows the network and signs nothing");
        }
    }

    bool ConsensusEngine::advance_guard() {
        if (guard_failed_.load())
            return false;
        if (!guard_ || guard_->advance())
            return true;
        guard_failed_.store(true);
        eWarning("[Shadow] Voting disabled: failed to persist the external voting record");
        return false;
    }

    std::expected<void, ConsensusError> ConsensusEngine::initialize() {
        std::lock_guard lock(mutex_);
        if (initialized_) {
            return {};
        }
        if (!store_) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (identity_.has_value()) {
            const auto* record = validators_.find(identity_.value().validator_id);
            if (record == nullptr
                || validator_id_for(identity_.value().key.public_key()) != record->validator_id
                || Utils::to_base64(identity_.value().vrf.public_key) != record->vrf_public_key) {
                return std::unexpected(ConsensusError::NotValidator);
            }
        }
        if (epoch_bootstrap_.has_value()
            && !verify_epoch_bootstrap(epoch_bootstrap_.value(), validators_.document())) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        const auto opened = store_->open();
        if (!opened.has_value()) {
            return std::unexpected(opened.error());
        }
        if (!identity_.has_value()) {
            store_->keep_no_votes();
        }
        const auto stored = store_->load_state();
        if (!stored.has_value()) {
            return std::unexpected(stored.error());
        }
        if (stored.value().has_value()) {
            safety_state_ = stored.value().value();
            if (safety_state_.protocol_version != ProtocolVersion
                || safety_state_.network_id != validators_.document().network_id
                || safety_state_.epoch != validators_.document().epoch
                || safety_state_.validator_set_hash != validators_.hash()) {
                return std::unexpected(ConsensusError::InvalidValidatorSet);
            }
        } else {
            const auto genesis = genesis_certificate();
            safety_state_      = SafetyState {
                     .protocol_version    = ProtocolVersion,
                     .network_id          = validators_.document().network_id,
                     .epoch               = validators_.document().epoch,
                     .highest_certificate = genesis,
                     .finalized_height    = genesis.height,
                     .finalized_hash      = genesis.header_hash,
                     .validator_set_hash  = validators_.hash(),
            };
            const auto persisted = store_->persist_state(safety_state_);
            if (!persisted.has_value()) {
                return std::unexpected(persisted.error());
            }
        }
        if (safety_state_.highest_certificate.has_value()) {
            remember_certificate(safety_state_.highest_certificate.value());
        }
        const auto retained_height  = safety_state_.finalized_height > 2 ? safety_state_.finalized_height - 2 : 0;
        const auto stored_proposals = store_->load_proposals(retained_height);
        const auto stored_certificates = store_->load_certificates(retained_height);
        if (!stored_proposals.has_value() || !stored_certificates.has_value()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        for (const auto& proposal : stored_proposals.value()) {
            if (!verify_known_proposal(proposal)) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            proposals_.insert_or_assign(hash_header(proposal.header), proposal);
            const auto batch = store_->load_batch(hash_header(proposal.header));
            if (!batch.has_value()) {
                return std::unexpected(batch.error());
            }
            if (batch.value().has_value()) {
                batches_.insert_or_assign(hash_header(proposal.header), batch.value().value());
            }
        }
        for (const auto& certificate : stored_certificates.value()) {
            if (!verify_certificate(certificate)) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            remember_certificate(certificate);
        }
        initialized_ = true;
        return {};
    }

    namespace {
        std::uint64_t wall_clock_ms() {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::system_clock::now().time_since_epoch())
                                                  .count());
        }
    } // namespace

    std::expected<Proposal, ConsensusError> ConsensusEngine::make_proposal(SectionBatchManifest batch,
                                                                           StateCommitmentV2    state,
                                                                           bool                 ends_epoch) {
        std::lock_guard lock(mutex_);
        if (!initialized_ || !identity().has_value() || !safety_state_.highest_certificate.has_value()) {
            return std::unexpected(ConsensusError::NotReady);
        }
        const auto& parent = safety_state_.highest_certificate.value();
        const auto  height = parent.height + 1;
        const auto  view   = safety_state_.current_view;
        const auto ticket = draw(view, Sortition::Step::Proposal);
        if (!ticket.has_value()) {
            return std::unexpected(ConsensusError::NotSelected);
        }
        if (state.protocol_version != ProtocolVersion || state.network_id != validators_.document().network_id
            || state.epoch != validators_.document().epoch || state.height != height || state.section_root.empty()
            || state.account_state_root.empty() || state.contract_state_root.empty()
            || state.token_registry_root.empty() || state.validator_set_hash != validators_.hash()
            || batch.first_section > batch.last_section || batch.last_section == 0
            || batch.transaction_root.empty() || batch.data_root.empty() || batch.payload_bytes == 0
            || batch.transaction_root != calculate_transaction_root(batch.transaction_hashes)) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        if (parent.phase == Phase::Genesis) {
            if (epoch_bootstrap_.has_value()
                && (batch.first_section != epoch_bootstrap_.value().first_dag_section
                    || batch.previous_section_root != epoch_bootstrap_.value().previous_section_root)) {
                return std::unexpected(ConsensusError::InvalidParent);
            }
            if (!epoch_bootstrap_.has_value() && batch.first_section != 0 && batch.previous_section_root.empty()) {
                return std::unexpected(ConsensusError::InvalidParent);
            }
            const auto expected_previous =
                epoch_bootstrap_.has_value() ? epoch_bootstrap_.value().previous_state_commitment : std::string {};
            if (state.previous_state_commitment != expected_previous) {
                return std::unexpected(ConsensusError::InvalidRoot);
            }
        } else {
            const auto parent_proposal = proposals_.find(parent.header_hash);
            if (parent_proposal == proposals_.end()
                || parent_proposal->second.batch.last_section == std::numeric_limits<std::uint64_t>::max()
                || parent_proposal->second.batch.last_section + 1 != batch.first_section
                || parent_proposal->second.header.section_root != batch.previous_section_root
                || state.previous_state_commitment != parent_proposal->second.header.state_commitment) {
                return std::unexpected(ConsensusError::InvalidParent);
            }
        }
        std::uint64_t parent_time = 0;
        std::uint64_t last_height = 0;
        if (parent.phase != Phase::Genesis) {
            parent_time = proposals_.at(parent.header_hash).header.logical_time;
            last_height = proposals_.at(parent.header_hash).header.last_height;
        }
        // A block time that only the proposer's clock decides must not move the end of the epoch, so
        // the time is known before the end is.
        const auto block_time_value = std::max(wall_clock_ms(), std::max(batch.parent_time, parent_time) + 1);
        const auto due              = epoch_end_due(validators_, bootstrap(), block_time_value);
        if (due.has_value() ? last_height == 0 && due.value() : ends_epoch) {
            if (last_height != 0)
                return std::unexpected(ConsensusError::InvalidEpoch);
            last_height = height;
        }
        if (parent_time == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(ConsensusError::InvalidParent);
        // The caller built the batch's state with the time it collected it at; a batch without one takes the parent's
        if (batch.parent_time == 0)
            batch.parent_time = parent_time;
        if (batch.parent_time < parent_time || batch.parent_time == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(ConsensusError::InvalidProposalTime);
        // A clock behind the batch time still yields a later time.
        const auto                        block_time = block_time_value;
        const auto                        batch_root = hash_batch_manifest(batch);
        const auto                        commitment = hash_state_commitment(state);
        std::optional<TimeoutCertificate> timeout_certificate;
        if (view != parent.view + 1) {
            timeout_certificate = safety_state_.highest_timeout_certificate;
            if (!timeout_certificate.has_value() || timeout_certificate.value().view + 1 != view) {
                return std::unexpected(ConsensusError::InvalidView);
            }
            // The block of the newest certificate is not here yet, so validators would refuse this one.
            if (timeout_certificate.value().highest_certificate.view > parent.view) {
                return std::unexpected(ConsensusError::DataUnavailable);
            }
        }
        Proposal proposal {
            .header =
                ConsensusHeader {
                    .protocol_version        = ProtocolVersion,
                    .network_id              = validators_.document().network_id,
                    .epoch                   = validators_.document().epoch,
                    .height                  = height,
                    .view                    = view,
                    .dag_section             = batch.last_section,
                    .parent_certificate_hash = hash_certificate(parent),
                    .section_root            = state.section_root,
                    .transaction_root        = batch.transaction_root,
                    .batch_root              = batch_root,
                    .validator_set_hash      = validators_.hash(),
                    .state_commitment        = commitment,
                    .logical_time            = block_time,
                    .last_height             = last_height,
                },
            .state               = std::move(state),
            .batch               = std::move(batch),
            .parent_certificate  = parent,
            .timeout_certificate = std::move(timeout_certificate),
            .proposer_id         = identity_.value().validator_id,
            .sortition_proof     = ticket.value().proof,
        };
        if (!advance_guard())
            return std::unexpected(ConsensusError::StorageFailure);
        const auto signature = sign_payload(identity_.value().key, proposal_signing_payload(proposal));
        if (!signature.has_value()) {
            return std::unexpected(signature.error());
        }
        proposal.signature = signature.value();
        proposals_.insert_or_assign(hash_header(proposal.header), proposal);
        // The proposer checks its own block time when its vote is ready, as each voter does. The vote can wait
        // in the proposal window longer than the clock drift, and without this record the proposer refused its
        // own block (InvalidProposalTime): the view lost one vote.
        proposal_arrivals_.insert_or_assign(hash_header(proposal.header), wall_clock_ms());
        proposals_created_.fetch_add(1, std::memory_order_relaxed);
        return proposal;
    }

    std::expected<TimeoutVote, ConsensusError> ConsensusEngine::make_timeout_vote() {
        std::lock_guard lock(mutex_);
        if (!initialized_ || !identity().has_value() || !safety_state_.highest_certificate.has_value()) {
            return std::unexpected(ConsensusError::NotReady);
        }
        // A vote after the timeout could lock a certificate that this timeout does not show. The next
        // proposer would then build on an older one, and this participant would refuse its block.
        const auto view       = safety_state_.current_view;
        auto       next_state = safety_state_;
        if (next_state.last_voted_view < view) {
            next_state.last_voted_view = view;
            next_state.last_voted_hash.clear();
        }
        const auto ticket = draw(view, Sortition::Step::TimeoutVote);
        if (!ticket.has_value()) {
            // Without a seat there is no vote, but this participant still votes in the view no more.
            const auto persisted = store_->persist_state(next_state);
            if (!persisted.has_value()) {
                return std::unexpected(persisted.error());
            }
            safety_state_ = std::move(next_state);
            return std::unexpected(ConsensusError::NotSelected);
        }
        TimeoutVote vote {
            .protocol_version    = ProtocolVersion,
            .network_id          = validators_.document().network_id,
            .epoch               = validators_.document().epoch,
            .view                = view,
            .highest_certificate = safety_state_.highest_certificate.value(),
            .validator_id        = identity_.value().validator_id,
            .sortition_proof     = ticket.value().proof,
            .seats               = ticket.value().seats,
        };
        const auto signature = sign_payload(identity_.value().key, timeout_vote_signing_payload(vote));
        if (!signature.has_value()) {
            return std::unexpected(signature.error());
        }
        vote.signature = signature.value();
        const auto persisted = store_->persist_timeout_vote(vote, next_state);
        if (!persisted.has_value()) {
            return std::unexpected(persisted.error());
        }
        safety_state_ = std::move(next_state);
        if (!advance_guard())
            return std::unexpected(ConsensusError::StorageFailure);
        timeout_votes_created_.fetch_add(1, std::memory_order_relaxed);
        return vote;
    }

    std::optional<SortitionTicket> ConsensusEngine::draw(std::uint64_t view, Sortition::Step step) const {
        const auto* record = validators_.find(identity_.value().validator_id);
        return record == nullptr ? std::nullopt
                                 : draw_seats(validators_, *record, identity_.value().vrf, view, step);
    }

    std::expected<Vote, ConsensusError> ConsensusEngine::sign_vote(const Proposal& proposal) const {
        const auto ticket = draw(proposal.header.view, Sortition::Step::Vote);
        if (!ticket.has_value()) {
            return std::unexpected(ConsensusError::NotSelected);
        }
        Vote vote {
            .protocol_version = ProtocolVersion,
            .network_id       = proposal.header.network_id,
            .epoch            = proposal.header.epoch,
            .height           = proposal.header.height,
            .view             = proposal.header.view,
            .phase            = Phase::Prepare,
            .header_hash      = hash_header(proposal.header),
            .validator_id     = identity_.value().validator_id,
            .sortition_proof  = ticket.value().proof,
            .seats            = ticket.value().seats,
        };
        auto signature = sign_payload(identity_.value().key, vote_signing_payload(vote, validators_.hash()));
        if (!signature.has_value()) {
            return std::unexpected(signature.error());
        }
        vote.signature = std::move(signature.value());
        return vote;
    }

    std::expected<Vote, ConsensusError> ConsensusEngine::accept_proposal(const Proposal& proposal) {
        std::unique_lock lock(mutex_);
        if (!initialized_ || !identity().has_value()) {
            return std::unexpected(ConsensusError::NotValidator);
        }
        // Live validation uses the current ledger. Finalized history belongs to
        // the verified proof path and must not be checked against a newer state.
        if (proposal.header.height <= safety_state_.finalized_height) {
            return std::unexpected(ConsensusError::Replay);
        }
        if (!verify_known_proposal(proposal)) {
            return std::unexpected(ConsensusError::InvalidSignature);
        }
        if ((proposal.parent_certificate.phase != Phase::Genesis
             && !proposals_.contains(proposal.parent_certificate.header_hash))
            || !batches_.contains(hash_header(proposal.header))) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
        if (proposal_validator_) {
            lock.unlock();
            const auto validated = proposal_validator_(proposal);
            if (!validated.has_value()) {
                return std::unexpected(validated.error());
            }
            lock.lock();
            if (proposal.header.height <= safety_state_.finalized_height) {
                return std::unexpected(ConsensusError::Replay);
            }
            if (!initialized_ || !identity().has_value() || !verify_known_proposal(proposal)) {
                return std::unexpected(ConsensusError::NotValidator);
            }
            if ((proposal.parent_certificate.phase != Phase::Genesis
                 && !proposals_.contains(proposal.parent_certificate.header_hash))
                || !batches_.contains(hash_header(proposal.header))) {
                return std::unexpected(ConsensusError::DataUnavailable);
            }
        }
        // This vote is already on disk. The leader may have lost it.
        if (safety_state_.last_voted_view == proposal.header.view
            && safety_state_.last_voted_hash == hash_header(proposal.header)) {
            if (!advance_guard())
                return std::unexpected(ConsensusError::StorageFailure);
            return sign_vote(proposal);
        }
        if (!safe_to_vote(proposal)) {
            return std::unexpected(ConsensusError::UnsafeProposal);
        }
        // Block time only moves forward and stays near the voter's clock, so a leader can shift it
        // by at most MaximumBlockClockDriftMs. It must be fresh when the proposal arrived, not when
        // the vote is ready: under load validation alone can outlast the drift.
        const auto parent_time = proposal.parent_certificate.phase == Phase::Genesis
                                     ? 0
                                     : proposals_.at(proposal.parent_certificate.header_hash).header.logical_time;
        const auto now         = wall_clock_ms();
        const auto arrival     = proposal_arrivals_.find(hash_header(proposal.header));
        const auto arrived     = arrival == proposal_arrivals_.end() ? now : arrival->second;
        if (proposal.header.logical_time <= parent_time || proposal.batch.parent_time < parent_time
            || proposal.batch.parent_time >= proposal.header.logical_time
            || proposal.header.logical_time > now + MaximumBlockClockDriftMs
            || proposal.header.logical_time + MaximumBlockClockDriftMs < arrived) {
            return std::unexpected(ConsensusError::InvalidProposalTime);
        }

        auto        next_state = safety_state_;
        const auto& parent     = proposal.parent_certificate;
        if (parent.phase != Phase::Genesis) {
            adopt_certificate(next_state, parent, proposals_.at(parent.header_hash));
        }
        next_state.current_view = std::max(next_state.current_view, proposal.header.view);
        auto signed_vote        = sign_vote(proposal);
        if (!signed_vote.has_value() && signed_vote.error() == ConsensusError::NotSelected) {
            // Each participant with weight checks the block and keeps the lock, also without a seat in
            // this view: it can have seats in the next views.
            const auto batch = batches_.find(hash_header(proposal.header));
            if (batch == batches_.end()) {
                return std::unexpected(ConsensusError::DataUnavailable);
            }
            auto persisted = store_->persist_proposal_batch(proposal, batch->second);
            if (persisted.has_value()) {
                persisted = store_->persist_state(next_state);
            }
            if (!persisted.has_value()) {
                return std::unexpected(persisted.error());
            }
            safety_state_ = std::move(next_state);
            proposals_.insert_or_assign(hash_header(proposal.header), proposal);
            remember_certificate(parent);
            return std::unexpected(ConsensusError::NotSelected);
        }
        if (!signed_vote.has_value()) {
            return std::unexpected(signed_vote.error());
        }
        auto vote = std::move(signed_vote.value());

        // The vote and the lock of its parent certificate are one durable step. Without the lock, a
        // participant could later vote for an older branch and nothing would prove that fault.
        next_state.last_voted_view = vote.view;
        next_state.last_voted_hash = vote.header_hash;
        const auto batch           = batches_.find(vote.header_hash);
        if (batch == batches_.end()) {
            return std::unexpected(ConsensusError::DataUnavailable);
        }
        const auto persisted = store_->persist_proposal_batch_vote(proposal, batch->second, vote, next_state);
        if (!persisted.has_value()) {
            return std::unexpected(persisted.error());
        }
        safety_state_ = std::move(next_state);
        if (!advance_guard())
            return std::unexpected(ConsensusError::StorageFailure);
        proposals_.insert_or_assign(vote.header_hash, proposal);
        remember_certificate(parent);
        votes_created_.fetch_add(1, std::memory_order_relaxed);
        return vote;
    }

    std::expected<void, ConsensusError> ConsensusEngine::observe_proposal(const Proposal& proposal) {
        std::unique_lock lock(mutex_);
        if (!initialized_) {
            return std::unexpected(ConsensusError::NotReady);
        }
        // Live validation uses the current ledger. Finalized history belongs to
        // the verified proof path and must not be checked against a newer state.
        if (proposal.header.height <= safety_state_.finalized_height) {
            return std::unexpected(ConsensusError::Replay);
        }
        if (!verify_known_proposal(proposal)) {
            return std::unexpected(ConsensusError::InvalidSignature);
        }
        if (proposal_validator_) {
            lock.unlock();
            const auto validated = proposal_validator_(proposal);
            if (!validated.has_value() && validated.error() != ConsensusError::DataUnavailable) {
                return std::unexpected(validated.error());
            }
            lock.lock();
            if (proposal.header.height <= safety_state_.finalized_height) {
                return std::unexpected(ConsensusError::Replay);
            }
            if (!initialized_ || !verify_known_proposal(proposal)) {
                return std::unexpected(ConsensusError::NotReady);
            }
        }
        if (proposal.parent_certificate.phase != Phase::Genesis) {
            const auto parent = proposals_.find(proposal.parent_certificate.header_hash);
            if (parent != proposals_.end()
                && (proposal.header.logical_time <= parent->second.header.logical_time
                    || proposal.batch.parent_time < parent->second.header.logical_time
                    || proposal.batch.parent_time >= proposal.header.logical_time))
                return std::unexpected(ConsensusError::InvalidProposalTime);
        }
        const auto header_hash = hash_header(proposal.header);
        proposal_arrivals_.try_emplace(header_hash, wall_clock_ms());
        // One header can come with different timeout certificates. The first copy may be on disk, and a
        // certificate of this block is accepted only with the same copy.
        proposals_.try_emplace(header_hash, proposal);
        return {};
    }

    std::expected<void, ConsensusError> ConsensusEngine::observe_certified_proposal(const Proposal& proposal) {
        std::lock_guard lock(mutex_);
        if (!initialized_) {
            return std::unexpected(ConsensusError::NotReady);
        }
        if (!verify_known_proposal(proposal)) {
            return std::unexpected(ConsensusError::InvalidSignature);
        }
        proposals_.try_emplace(hash_header(proposal.header), proposal);
        return {};
    }

    std::expected<void, ConsensusError> ConsensusEngine::stage_batch(SectionBatchData batch) {
        std::lock_guard lock(mutex_);
        return stage_batch_unlocked(std::move(batch), true);
    }

    std::expected<void, ConsensusError> ConsensusEngine::stage_batch_for_vote(SectionBatchData batch) {
        std::lock_guard lock(mutex_);
        return stage_batch_unlocked(std::move(batch), false);
    }

    std::expected<void, ConsensusError> ConsensusEngine::stage_batch_unlocked(SectionBatchData batch,
                                                                              bool             persist) {
        const auto started = std::chrono::steady_clock::now();
        if (!initialized_) {
            return std::unexpected(ConsensusError::NotReady);
        }
        const auto proposal = proposals_.find(batch.header_hash);
        if (proposal == proposals_.end()) {
            return std::unexpected(ConsensusError::InvalidParent);
        }
        if (hash_batch_manifest(batch.manifest) != proposal->second.header.batch_root
            || hash_batch_manifest(batch.manifest) != hash_batch_manifest(proposal->second.batch)
            || batch.manifest.first_section > batch.manifest.last_section || batch.sections.empty()
            || batch.sections.size() != batch.manifest.last_section - batch.manifest.first_section + 1
            || batch.manifest.transaction_root != calculate_transaction_root(batch.manifest.transaction_hashes)) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        std::uint64_t payload_bytes = 0;
        std::uint64_t expected      = batch.manifest.first_section;
        for (const auto& [section, bytes] : batch.sections) {
            if (section != expected || bytes.size() > std::numeric_limits<std::uint64_t>::max() - payload_bytes) {
                return std::unexpected(ConsensusError::InvalidRoot);
            }
            payload_bytes += bytes.size();
            ++expected;
        }
        if (payload_bytes != batch.manifest.payload_bytes
            || calculate_data_root(batch.sections) != batch.manifest.data_root) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        if (persist) {
            const auto stored = store_->persist_proposal_batch(proposal->second, batch);
            if (!stored.has_value()) {
                return std::unexpected(stored.error());
            }
        }
        batches_.insert_or_assign(batch.header_hash, std::move(batch));
        batches_staged_.fetch_add(1, std::memory_order_relaxed);
        stage_nanoseconds_.fetch_add(static_cast<std::uint64_t>(
                                         std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - started)
                                             .count()),
                                     std::memory_order_relaxed);
        return {};
    }

    std::expected<VoteAcceptance, ConsensusError> ConsensusEngine::accept_vote(const Vote& vote) {
        std::lock_guard lock(mutex_);
        if (!initialized_ || !verify_vote(vote, validators_)) {
            return std::unexpected(ConsensusError::InvalidSignature);
        }
        VoteAcceptance result;
        const auto     slot  = vote_slot(vote);
        const auto     prior = observed_vote_slots_.find(slot);
        if (prior != observed_vote_slots_.end() && prior->second.header_hash != vote.header_hash) {
            result.double_vote = DoubleVote { .first = prior->second, .second = vote };
            return result;
        }
        observed_vote_slots_.insert_or_assign(slot, vote);

        const auto proposal = proposals_.find(vote.header_hash);
        if (proposal == proposals_.end()) {
            return std::unexpected(ConsensusError::InvalidParent);
        }
        // Its signature would make the certificate of all other votes invalid.
        if (vote.height != proposal->second.header.height || vote.view != proposal->second.header.view) {
            return std::unexpected(ConsensusError::InvalidView);
        }
        if (certified_headers_.contains(vote.header_hash)) {
            return result;
        }
        auto& votes = votes_[vote.header_hash];
        votes.insert_or_assign(vote.validator_id, vote);
        if (!identity_.has_value() || proposal->second.proposer_id != identity_.value().validator_id) {
            return result;
        }
        std::uint64_t seats = 0;
        for (const auto& [_, counted] : votes) {
            seats += counted.seats;
        }
#ifndef EXTRACHAIN_EXPERIMENTAL_PREAPPROVED
        if (!validators_.has_quorum(seats)) {
            return result;
        }
#endif

        QuorumCertificate certificate {
            .protocol_version = ProtocolVersion,
            .network_id       = vote.network_id,
            .epoch            = vote.epoch,
            .height           = vote.height,
            .view             = vote.view,
            .phase            = Phase::Prepare,
            .header_hash      = vote.header_hash,
            .signer_bitmap    = std::vector<std::uint8_t>((validators_.active().size() + 7) / 8, 0),
        };
        for (std::size_t index = 0; index < validators_.active().size(); ++index) {
            const auto found = votes.find(validators_.active()[index].validator_id);
            if (found == votes.end()) {
                continue;
            }
            set_bit(certificate.signer_bitmap, index);
            certificate.signatures.push_back(found->second.signature);
            certificate.sortition_proofs.push_back(found->second.sortition_proof);
            certificate.seats.push_back(found->second.seats);
        }
        if (!validators_.has_quorum(seats, certificate.signer_bitmap)) {
            return result;
        }
        if (!verify_certificate(certificate)) {
            return std::unexpected(ConsensusError::InvalidCertificate);
        }
        result.certificate = std::move(certificate);
        return result;
    }

    std::expected<std::optional<TimeoutCertificate>, ConsensusError> ConsensusEngine::accept_timeout_vote(
        const TimeoutVote& vote) {
        std::lock_guard lock(mutex_);
        if (!initialized_ || !verify_timeout_vote(vote, validators_, bootstrap())) {
            return std::unexpected(ConsensusError::InvalidSignature);
        }
        // A validator can time out one view again with a newer certificate.
        auto& newest = timeout_votes_[vote.validator_id];
        if (std::tie(vote.view, vote.highest_certificate.view)
            >= std::tie(newest.view, newest.highest_certificate.view)) {
            newest = vote;
        }
        if (vote.view < safety_state_.current_view) {
            return std::optional<TimeoutCertificate> {};
        }

        TimeoutCertificate certificate {
            .protocol_version = ProtocolVersion,
            .network_id       = vote.network_id,
            .epoch            = vote.epoch,
            .view             = vote.view,
            .signer_bitmap    = std::vector<std::uint8_t>((validators_.active().size() + 7) / 8, 0),
        };
        std::uint64_t seats = 0;
        for (std::size_t index = 0; index < validators_.active().size(); ++index) {
            const auto& validator = validators_.active()[index];
            const auto  found     = timeout_votes_.find(validator.validator_id);
            if (found == timeout_votes_.end() || found->second.view != vote.view) {
                continue;
            }
            const auto& highest = found->second.highest_certificate;
            if (certificate.signatures.empty() || highest.view > certificate.highest_certificate.view) {
                certificate.highest_certificate = highest;
            }
            set_bit(certificate.signer_bitmap, index);
            certificate.highest_views.push_back(highest.view);
            certificate.signatures.push_back(found->second.signature);
            certificate.sortition_proofs.push_back(found->second.sortition_proof);
            certificate.seats.push_back(found->second.seats);
            seats += found->second.seats;
        }
        return validators_.has_quorum(seats, certificate.signer_bitmap)
                   ? std::optional<TimeoutCertificate>(std::move(certificate))
                   : std::nullopt;
    }

    std::expected<void, ConsensusError> ConsensusEngine::accept_timeout_certificate(
        const TimeoutCertificate& certificate) {
        std::lock_guard lock(mutex_);
        if (!initialized_ || !verify_timeout_certificate(certificate)) {
            return std::unexpected(ConsensusError::InvalidCertificate);
        }
        // Without the block of its highest certificate, a timeout certificate still ends its view. The
        // certificate itself counts only after the block arrives, because the lock needs the block.
        const auto& highest = certificate.highest_certificate;
        const auto  block   = proposals_.find(highest.header_hash);
        if (safety_state_.highest_timeout_certificate.has_value()
            && certificate.view <= safety_state_.highest_timeout_certificate.value().view
            && (block == proposals_.end() || certified_headers_.contains(highest.header_hash))) {
            return {};
        }
        auto next_state = safety_state_;
        if (block != proposals_.end()) {
            if (!identity().has_value()) {
                const auto stored = persist_staged_batch(block->second);
                if (!stored.has_value()) {
                    return stored;
                }
            }
            adopt_certificate(next_state, highest, block->second);
        }
        next_state.current_view = std::max(next_state.current_view, certificate.view + 1);
        if (!next_state.highest_timeout_certificate.has_value()
            || certificate.view > next_state.highest_timeout_certificate.value().view) {
            next_state.highest_timeout_certificate = certificate;
        }
        const auto stored = store_->persist_state(next_state);
        if (!stored.has_value()) {
            return std::unexpected(stored.error());
        }
        if (block != proposals_.end()) {
            remember_certificate(highest);
        }
        safety_state_ = std::move(next_state);
        return {};
    }

    std::expected<CertificateAcceptance, ConsensusError> ConsensusEngine::accept_certificate(
        const QuorumCertificate& certificate) {
        std::lock_guard lock(mutex_);
        if (!initialized_ || !verify_certificate(certificate)) {
            return std::unexpected(ConsensusError::InvalidCertificate);
        }
        // No proposal is ever stored for the genesis header, and its certificate has nothing new.
        const auto proposal = proposals_.find(certificate.header_hash);
        if (proposal == proposals_.end() || proposal->second.header.height != certificate.height
            || proposal->second.header.view != certificate.view) {
            return std::unexpected(ConsensusError::InvalidParent);
        }
        auto finalization = finalization_for(certificate);
        if (!finalization.has_value()) {
            return std::unexpected(finalization.error());
        }
        auto next_state = safety_state_;
        adopt_certificate(next_state, certificate, proposal->second);
        auto finalized = commit_certificate(certificate,
                                            proposal->second,
                                            std::move(next_state),
                                            std::move(finalization.value().proofs));
        if (!finalized.has_value()) {
            return std::unexpected(finalized.error());
        }
        certificates_accepted_.fetch_add(1, std::memory_order_relaxed);
        prune_memory(safety_state_.finalized_height);
        // Finalizing out of order, or without the payload, is not allowed. That is a reason to defer a
        // checkpoint, not to forget a certificate a quorum already signed.
        return CertificateAcceptance { .finalized = std::move(finalized.value()),
                                       .deferred  = finalization.value().deferred };
    }

    std::expected<void, ConsensusError> ConsensusEngine::persist_staged_batch(const Proposal& proposal) {
        const auto header_hash = hash_header(proposal.header);
        const auto batch       = batches_.find(header_hash);
        if (batch == batches_.end()) {
            return {};
        }
        const auto on_disk = store_->has_batch(header_hash);
        if (!on_disk.has_value()) {
            return std::unexpected(on_disk.error());
        }
        if (on_disk.value()) {
            return {};
        }
        return store_->persist_proposal_batch(proposal, batch->second);
    }

    std::expected<std::vector<FinalizedCheckpoint>, ConsensusError> ConsensusEngine::commit_certificate(
        const QuorumCertificate&   certificate,
        const Proposal&            proposal,
        SafetyState                state,
        std::vector<FinalityProof> proofs) {
        // An observer can restart between certification and finalization. Keep the payload of its certified tip.
        if (!identity().has_value()) {
            const auto stored = persist_staged_batch(proposal);
            if (!stored.has_value()) {
                return std::unexpected(stored.error());
            }
        }
        std::vector<FinalizedCheckpoint> finalized;
        for (const auto& proof : proofs) {
            finalized.push_back(checkpoint_for(proof));
            // A batch staged without a vote of this node is only in memory. One certificate can finalize many
            // heights, and prune_memory then drops the lower batches before the node applies them: the node
            // stopped for good, because a final height cannot be staged again.
            const auto stored = persist_staged_batch(proof.finalized_proposal);
            if (!stored.has_value()) {
                return std::unexpected(stored.error());
            }
        }
        if (!finalized.empty()) {
            state.finalized_height = finalized.back().height;
            state.finalized_hash   = finalized.back().header_hash;
        }
        const auto stored = store_->persist_certificate_state(certificate, proposal, state, proofs);
        if (!stored.has_value()) {
            return std::unexpected(stored.error());
        }
        remember_certificate(certificate);
        votes_.erase(certificate.header_hash);
        safety_state_ = std::move(state);
        checkpoints_finalized_.fetch_add(finalized.size(), std::memory_order_relaxed);
        return finalized;
    }

    void ConsensusEngine::remember_certificate(const QuorumCertificate& certificate) {
        if (certificate.phase != Phase::Genesis) {
            certificates_.insert_or_assign(hash_certificate(certificate), certificate);
            certified_headers_.insert(certificate.header_hash);
        }
    }

    std::vector<FinalizedCheckpoint> ConsensusEngine::resume_deferred_finalization() {
        std::lock_guard                  lock(mutex_);
        std::vector<FinalizedCheckpoint> caught_up;
        if (!initialized_) {
            return caught_up;
        }
        // A certificate we already hold may have been unfinalizable only because data below it was
        // missing, so every success can unlock the next one.
        for (bool progressed = true; progressed;) {
            progressed = false;
            for (const auto& [_, certificate] : certificates_) {
                const auto proposal     = proposals_.find(certificate.header_hash);
                auto       finalization = finalization_for(certificate);
                if (proposal == proposals_.end() || !finalization.has_value()
                    || finalization.value().proofs.empty()) {
                    continue;
                }
                const auto finalized = commit_certificate(certificate,
                                                          proposal->second,
                                                          safety_state_,
                                                          std::move(finalization.value().proofs));
                if (!finalized.has_value()) {
                    continue;
                }
                caught_up.insert(caught_up.end(), finalized.value().begin(), finalized.value().end());
                progressed = true;
                break;
            }
        }
        if (!caught_up.empty()) {
            prune_memory(safety_state_.finalized_height);
        }
        return caught_up;
    }

    bool ConsensusEngine::certified(const std::string& header_hash) const {
        std::lock_guard lock(mutex_);
        return certified_headers_.contains(header_hash);
    }

    bool ConsensusEngine::verify_certificate(const QuorumCertificate& certificate) const {
        return Consensus::verify_certificate(certificate, validators_, bootstrap());
    }

    bool ConsensusEngine::verify_timeout_certificate(const TimeoutCertificate& certificate) const {
        return Consensus::verify_timeout_certificate(certificate, validators_, bootstrap());
    }

    bool ConsensusEngine::verify_finality_proof(const FinalityProof& proof) const {
        return Consensus::verify_finality_proof(proof, validators_, bootstrap());
    }

    std::expected<std::vector<FinalityProof>, ConsensusError> ConsensusEngine::finality_proofs_after(
        std::uint64_t height,
        std::size_t   limit) const {
        std::lock_guard lock(mutex_);
        const auto      stored = store_->load_finality_proofs_after(height, limit);
        if (!stored.has_value()) {
            return std::unexpected(stored.error());
        }
        for (const auto& proof : stored.value()) {
            if (!verify_finality_proof(proof)) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
        }
        return stored.value();
    }

    std::expected<std::optional<FinalityProof>, ConsensusError> ConsensusEngine::finality_proof_for_section(
        std::uint64_t section) const {
        std::lock_guard lock(mutex_);
        const auto      stored = store_->load_finality_proof_for_section(section);
        if (!stored.has_value()) {
            return std::unexpected(stored.error());
        }
        if (stored.value().has_value() && !verify_finality_proof(stored.value().value())) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return stored.value();
    }

    std::expected<std::optional<TransactionInclusionProofV1>, ConsensusError> ConsensusEngine::
        transaction_inclusion_proof(std::string_view transaction_hash) const {
        std::lock_guard lock(mutex_);
        if (transaction_hash.empty()) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
        // Light peers ask for unfinalized hashes too: a lookup costs one indexed read, not a history scan.
        const auto stored = store_->load_finality_proof_for_transaction(transaction_hash);
        if (!stored.has_value()) {
            return std::unexpected(stored.error());
        }
        if (!stored.value().has_value()) {
            return std::optional<TransactionInclusionProofV1> {};
        }
        const auto& finality_proof = stored.value().value();
        if (!verify_finality_proof(finality_proof)) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto& hashes = finality_proof.finalized_proposal.batch.transaction_hashes;
        const auto  found  = std::ranges::find(hashes, transaction_hash);
        if (found == hashes.end()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto index = static_cast<std::size_t>(std::distance(hashes.begin(), found));
        const auto proof = make_merkle_proof(hashes, index);
        if (!proof.has_value()) {
            return std::unexpected(proof.error());
        }
        return TransactionInclusionProofV1 {
            .protocol_version = ProtocolVersion,
            .network_id       = validators_.document().network_id,
            .epoch            = validators_.document().epoch,
            .height           = finality_proof.finalized_proposal.header.height,
            .transaction_hash = std::string(transaction_hash),
            .merkle_proof     = proof.value(),
            .finality_proof   = finality_proof,
        };
    }

    bool ConsensusEngine::verify_transaction_inclusion_proof(const TransactionInclusionProofV1& proof) const {
        std::lock_guard lock(mutex_);
        const auto&     proposal = proof.finality_proof.finalized_proposal;
        if (proof.protocol_version != ProtocolVersion || proof.network_id != validators_.document().network_id
            || proof.epoch != validators_.document().epoch || proof.height != proposal.header.height
            || proof.transaction_hash.empty()) {
            return false;
        }
        return verify_finality_proof(proof.finality_proof)
               && proposal.header.transaction_root == proposal.batch.transaction_root
               && verify_merkle_proof(proof.transaction_hash, proof.merkle_proof, proposal.batch.transaction_root);
    }

    QuorumCertificate ConsensusEngine::genesis_certificate() const {
        return epoch_bootstrap_.has_value() ? make_epoch_genesis_certificate(validators_, epoch_bootstrap_.value())
                                            : make_genesis_certificate(validators_);
    }

    const ValidatorSetView& ConsensusEngine::validators() const noexcept {
        return validators_;
    }

    const SafetyState& ConsensusEngine::safety_state() const noexcept {
        return safety_state_;
    }

    const std::optional<ValidatorIdentity>& ConsensusEngine::identity() const noexcept {
        static const std::optional<ValidatorIdentity> observer;
        return guard_failed_.load() ? observer : identity_;
    }

    const std::optional<EpochBootstrapV1>& ConsensusEngine::epoch_bootstrap() const noexcept {
        return epoch_bootstrap_;
    }

    const EpochBootstrapV1* ConsensusEngine::bootstrap() const noexcept {
        return epoch_bootstrap_.has_value() ? &epoch_bootstrap_.value() : nullptr;
    }

    std::uint64_t ConsensusEngine::timer_doublings() const {
        std::lock_guard lock(mutex_);
        if (!safety_state_.highest_certificate.has_value()) {
            return 0;
        }
        const auto& highest   = safety_state_.highest_certificate.value();
        auto        doublings = safety_state_.current_view - 1 - highest.view;
        for (auto block = proposals_.find(highest.header_hash);
             block != proposals_.end() && block->second.header.height > safety_state_.finalized_height;
             block = proposals_.find(block->second.parent_certificate.header_hash)) {
            if (block->second.header.view != block->second.parent_certificate.view + 1) {
                ++doublings;
            }
        }
        return doublings;
    }

    bool ConsensusEngine::has_proposal_seat() const {
        std::lock_guard lock(mutex_);
        return identity().has_value() && draw(safety_state_.current_view, Sortition::Step::Proposal).has_value();
    }

    std::string ConsensusEngine::proposal_rank(const Proposal& proposal) const {
        const auto* proposer = validators_.find(proposal.proposer_id);
        return proposer == nullptr
                   ? std::string {}
                   : validators_.proposal_rank(*proposer, proposal.header.view, proposal.sortition_proof);
    }

    std::optional<Proposal> ConsensusEngine::proposal_for(std::string_view header_hash) const {
        std::lock_guard lock(mutex_);
        const auto      proposal = proposals_.find(std::string(header_hash));
        if (proposal != proposals_.end()) {
            return proposal->second;
        }
        // One certificate can make many blocks final. The service applies them one by one, after the
        // engine has removed the oldest of them from memory.
        const auto stored = store_->load_proposal(header_hash);
        return stored.has_value() ? stored.value() : std::nullopt;
    }

    std::optional<SectionBatchData> ConsensusEngine::batch_for(std::string_view header_hash) const {
        std::lock_guard lock(mutex_);
        const auto      batch = batches_.find(std::string(header_hash));
        if (batch != batches_.end()) {
            return batch->second;
        }
        const auto stored = store_->load_batch(header_hash);
        return stored.has_value() ? stored.value() : std::nullopt;
    }

    bool ConsensusEngine::has_batch(std::string_view header_hash) const {
        std::lock_guard lock(mutex_);
        if (batches_.contains(std::string(header_hash))) {
            return true;
        }
        // A stored row still has to decode, as in batch_for: a duplicate copy repairs a broken one.
        const auto stored = store_->load_batch(header_hash);
        return stored.has_value() && stored.value().has_value();
    }

    std::expected<void, ConsensusError> ConsensusEngine::prune_stored_batches(std::uint64_t below_height) {
        std::lock_guard lock(mutex_);
        return store_->archive_batches_below(below_height);
    }

    std::optional<SectionBatchManifest> ConsensusEngine::archived_manifest_for(std::string_view header_hash) const {
        std::lock_guard lock(mutex_);
        const auto      stored = store_->load_batch_manifest(header_hash);
        return stored.has_value() ? stored.value() : std::nullopt;
    }

    ConsensusMetricsSnapshot ConsensusEngine::metrics() const noexcept {
        return ConsensusMetricsSnapshot {
            .proposals_created = proposals_created_.load(std::memory_order_relaxed),
            .batches_staged    = batches_staged_.load(std::memory_order_relaxed),
            .votes_created     = votes_created_.load(std::memory_order_relaxed),
            .timeout_votes     = timeout_votes_created_.load(std::memory_order_relaxed),
            .certificates      = certificates_accepted_.load(std::memory_order_relaxed),
            .finalized         = checkpoints_finalized_.load(std::memory_order_relaxed),
            .stage_nanoseconds = stage_nanoseconds_.load(std::memory_order_relaxed),
        };
    }

    bool ConsensusEngine::verify_known_proposal(const Proposal& proposal) const {
        const auto parent = proposals_.find(proposal.parent_certificate.header_hash);
        return (parent == proposals_.end() || extends_proposal(parent->second, proposal))
               && verify_proposal(proposal, validators_, bootstrap());
    }

    bool ConsensusEngine::safe_to_vote(const Proposal& proposal) const {
        return proposal.header.view >= safety_state_.current_view
               && proposal.header.view > safety_state_.last_voted_view
               && proposal.parent_certificate.view >= safety_state_.locked_view;
    }

    std::expected<ConsensusEngine::Finalization, ConsensusError> ConsensusEngine::finalization_for(
        const QuorumCertificate& certificate) const {
        const auto find = [this](const std::string& header_hash) -> const Proposal* {
            const auto found = proposals_.find(header_hash);
            return found == proposals_.end() ? nullptr : &found->second;
        };
        Finalization result;
        const auto*  third  = find(certificate.header_hash);
        const auto*  second = third == nullptr ? nullptr : find(third->parent_certificate.header_hash);
        const auto*  first  = second == nullptr ? nullptr : find(second->parent_certificate.header_hash);
        if (first == nullptr || !consecutive_views(*first, *second, *third)) {
            return result;
        }
        if (first->header.height <= safety_state_.finalized_height) {
            if (first->header.height == safety_state_.finalized_height
                && hash_header(first->header) != safety_state_.finalized_hash) {
                return std::unexpected(ConsensusError::ConflictingFinality);
            }
            return result;
        }

        // The new final blocks and then the two blocks above them, newest first.
        std::vector<const Proposal*> chain { third, second };
        for (const auto* block = first;; block = find(block->parent_certificate.header_hash)) {
            if (block == nullptr) {
                result.deferred = true;
                return result;
            }
            chain.push_back(block);
            if (block->header.height == safety_state_.finalized_height + 1) {
                break;
            }
        }
        if (chain.back()->parent_certificate.header_hash != safety_state_.finalized_hash) {
            return std::unexpected(ConsensusError::ConflictingFinality);
        }
        for (std::size_t index = chain.size(); index-- > 2 && belongs_to_ledger(*chain[index]);) {
            if (index > MaximumStagedAncestors || !batches_.contains(hash_header(chain[index]->header))) {
                result.deferred = true;
                break;
            }
            FinalityProof proof { .finalized_proposal = *chain[index], .decision_certificate = certificate };
            for (std::size_t child = index; child-- > 0;) {
                proof.descendants.push_back(*chain[child]);
            }
            result.proofs.push_back(std::move(proof));
        }
        return result;
    }

    void ConsensusEngine::prune_memory(std::uint64_t finalized_height) {
        if (finalized_height <= 2) {
            return;
        }
        const auto minimum_height = finalized_height - 2;
        std::erase_if(proposals_, [minimum_height](const auto& item) {
            return item.second.header.height < minimum_height;
        });
        std::erase_if(proposal_arrivals_, [this](const auto& item) {
            return !proposals_.contains(item.first);
        });
        std::erase_if(batches_, [minimum_height, this](const auto& item) {
            const auto proposal = proposals_.find(item.first);
            return proposal == proposals_.end() || proposal->second.header.height < minimum_height;
        });
        std::erase_if(certificates_, [minimum_height](const auto& item) {
            return item.second.height < minimum_height;
        });
        certified_headers_.clear();
        for (const auto& [_, certificate] : certificates_) {
            certified_headers_.insert(certificate.header_hash);
        }
        std::erase_if(votes_, [minimum_height, this](const auto& item) {
            const auto proposal = proposals_.find(item.first);
            return proposal == proposals_.end() || proposal->second.header.height < minimum_height;
        });
        std::erase_if(observed_vote_slots_, [minimum_height](const auto& item) {
            return item.second.height < minimum_height;
        });
    }

} // namespace ExtraChain::Consensus
