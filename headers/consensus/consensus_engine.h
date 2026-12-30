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
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>

#include "consensus/consensus_protocol.h"
#include "consensus/safety_store.h"
#include "consensus/validator_set.h"
#include "consensus/voting_evidence.h"

namespace ExtraChain::Consensus {

    class VotingGuard;

    struct ValidatorIdentity {
        std::string  validator_id;
        KeyPrivate   key;
        Vrf::KeyPair vrf;
    };

    struct CertificateAcceptance {
        // The checkpoints that became final, oldest first. A block makes its ancestors final too.
        std::vector<FinalizedCheckpoint> finalized;
        // More checkpoints are final, but data for them is missing. See resume_deferred_finalization.
        bool deferred = false;
    };

    struct VoteAcceptance {
        std::optional<QuorumCertificate> certificate;
        std::optional<DoubleVote>        double_vote;
    };

    class EXTRACHAIN_EXPORT ConsensusEngine {
        friend class ConsensusStateTestFixture;
        friend class ShadowConsensus;

        // Before each signature that leaves this node, and only there: an older copy of the folder that lacks a
        // certificate is a node that has not received it yet. Each call waits for the disk several times, and one
        // per certificate cost a network on slow disks some 4% of its pace
        bool advance_guard();
        void protect_voting(const std::filesystem::path& directory,
                            const std::string&           start_hash,
                            const std::string&           previous_start,
                            const ConsensusEngine*       previous = nullptr);

        std::shared_ptr<VotingGuard> guard_;
        std::atomic<bool>            guard_failed_ { false };

    public:
        using ProposalValidator = std::function<std::expected<void, ConsensusError>(const Proposal&)>;

        ConsensusEngine(ValidatorSetView                 validators,
                        std::optional<ValidatorIdentity> identity,
                        std::unique_ptr<SafetyStore>     store,
                        ProposalValidator                proposal_validator = {},
                        std::optional<EpochBootstrapV1>  epoch_bootstrap    = std::nullopt);

        std::expected<void, ConsensusError>           initialize();
        // Proposes a block of the current view. `ends_epoch` makes it the last block of the epoch.
        std::expected<Proposal, ConsensusError> make_proposal(SectionBatchManifest batch,
                                                              StateCommitmentV2    state,
                                                              bool                 ends_epoch = false);
        // Times out the current view. After this call, no new vote is possible in that view.
        std::expected<TimeoutVote, ConsensusError>    make_timeout_vote();
        std::expected<void, ConsensusError>           observe_proposal(const Proposal& proposal);
        /// A proposal carried by a verified finality proof: checked structurally and
        /// stored, without the live-proposal validator (its batch is validated by the
        /// sync path itself, and its certificates were verified with the proof).
        std::expected<void, ConsensusError>              observe_certified_proposal(const Proposal& proposal);
        std::expected<void, ConsensusError>           stage_batch(SectionBatchData batch);
        std::expected<void, ConsensusError>           stage_batch_for_vote(SectionBatchData batch);
        std::expected<Vote, ConsensusError>           accept_proposal(const Proposal& proposal);
        std::expected<VoteAcceptance, ConsensusError> accept_vote(const Vote& vote);
        // Returns a certificate when the votes of a view that is not over yet reach a quorum.
        std::expected<std::optional<TimeoutCertificate>, ConsensusError> accept_timeout_vote(
            const TimeoutVote& vote);
        std::expected<void, ConsensusError> accept_timeout_certificate(const TimeoutCertificate& certificate);
        // ConflictingFinality means that a quorum certified a chain without this node's final block.
        std::expected<CertificateAcceptance, ConsensusError> accept_certificate(
            const QuorumCertificate& certificate);
        /// Finalize checkpoints that were held back earlier because their payload or
        /// a lower height was still missing. Returns them oldest first; empty when
        /// there is nothing left to catch up on.
        std::vector<FinalizedCheckpoint> resume_deferred_finalization();

        /// True once a quorum has certified this header — voting on it is settled.
        [[nodiscard]] bool certified(const std::string& header_hash) const;
        [[nodiscard]] bool verify_certificate(const QuorumCertificate& certificate) const;
        [[nodiscard]] bool verify_timeout_certificate(const TimeoutCertificate& certificate) const;
        [[nodiscard]] bool verify_finality_proof(const FinalityProof& proof) const;
        [[nodiscard]] std::expected<std::vector<FinalityProof>, ConsensusError> finality_proofs_after(
            std::uint64_t height,
            std::size_t   limit) const;
        [[nodiscard]] std::expected<std::optional<FinalityProof>, ConsensusError> finality_proof_for_section(
            std::uint64_t section) const;
        [[nodiscard]] std::expected<std::optional<TransactionInclusionProofV1>, ConsensusError>
                           transaction_inclusion_proof(std::string_view transaction_hash) const;
        [[nodiscard]] bool verify_transaction_inclusion_proof(const TransactionInclusionProofV1& proof) const;
        [[nodiscard]] QuorumCertificate                       genesis_certificate() const;
        [[nodiscard]] const ValidatorSetView&                 validators() const noexcept;
        [[nodiscard]] const SafetyState&                      safety_state() const noexcept;
        [[nodiscard]] const std::optional<ValidatorIdentity>& identity() const noexcept;
        [[nodiscard]] const std::optional<EpochBootstrapV1>&  epoch_bootstrap() const noexcept;
        // How many times the view timer must double: the failed views after the highest certificate, and
        // one for each gap between the certified blocks above the last final one. Without the gaps,
        // each second view could fail for a short timer, and no three views would be consecutive.
        [[nodiscard]] std::uint64_t timer_doublings() const;
        // Whether the sortition gives this participant a proposal seat in the current view.
        [[nodiscard]] bool                            has_proposal_seat() const;
        // The rank of a proposal; a lower rank wins. Empty for a proposer without a proposal seat.
        [[nodiscard]] std::string                     proposal_rank(const Proposal& proposal) const;
        [[nodiscard]] std::optional<Proposal> proposal_for(std::string_view header_hash) const;
        [[nodiscard]] std::optional<SectionBatchData> batch_for(std::string_view header_hash) const;
        // Whether batch_for would return the batch, without copying it out of memory.
        [[nodiscard]] bool has_batch(std::string_view header_hash) const;
        std::expected<void, ConsensusError>           prune_stored_batches(std::uint64_t below_height);
        [[nodiscard]] std::optional<SectionBatchManifest> archived_manifest_for(std::string_view header_hash) const;
        [[nodiscard]] ConsensusMetricsSnapshot        metrics() const noexcept;

    private:
        // New final blocks, oldest first. `deferred` means that data for more of them is missing.
        struct Finalization {
            std::vector<FinalityProof> proofs;
            bool                       deferred = false;
        };

        [[nodiscard]] const EpochBootstrapV1* bootstrap() const noexcept;
        [[nodiscard]] bool                    verify_known_proposal(const Proposal& proposal) const;
        [[nodiscard]] bool                    safe_to_vote(const Proposal& proposal) const;
        [[nodiscard]] std::expected<Finalization, ConsensusError> finalization_for(
            const QuorumCertificate& certificate) const;
        // Signs the vote. The signature and the proof are deterministic, so a repeated vote is identical.
        // NotSelected when the sortition gives this participant no vote seat in the view.
        [[nodiscard]] std::expected<Vote, ConsensusError> sign_vote(const Proposal& proposal) const;
        [[nodiscard]] std::optional<SortitionTicket> draw(std::uint64_t view, Sortition::Step step) const;
        std::expected<void, ConsensusError> stage_batch_unlocked(SectionBatchData batch, bool persist);
        std::expected<void, ConsensusError> persist_staged_batch(const Proposal& proposal);
        std::expected<std::vector<FinalizedCheckpoint>, ConsensusError> commit_certificate(
            const QuorumCertificate&   certificate,
            const Proposal&            proposal,
            SafetyState                state,
            std::vector<FinalityProof> proofs);
        void remember_certificate(const QuorumCertificate& certificate);
        void prune_memory(std::uint64_t finalized_height);

        ValidatorSetView                                          validators_;
        std::optional<ValidatorIdentity>                          identity_;
        std::unique_ptr<SafetyStore>                              store_;
        ProposalValidator                                         proposal_validator_;
        std::optional<EpochBootstrapV1>                           epoch_bootstrap_;
        SafetyState                                               safety_state_;
        std::map<std::string, Proposal>                           proposals_;
        // Wall-clock ms when a live proposal first reached this validator; a vote can come
        // much later, once the batch is fetched and validated, so freshness is judged here.
        std::map<std::string, std::uint64_t>                      proposal_arrivals_;
        std::map<std::string, SectionBatchData>                   batches_;
        std::map<std::string, QuorumCertificate>                  certificates_;
        std::map<std::string, std::map<std::string, Vote>>        votes_;
        std::map<std::string, Vote>                               observed_vote_slots_;
        // The newest timeout vote of each validator.
        std::map<std::string, TimeoutVote>                        timeout_votes_;
        std::unordered_set<std::string>                           certified_headers_;
        mutable std::recursive_mutex                              mutex_;
        bool                                                      initialized_ = false;
        std::atomic<std::uint64_t>                                proposals_created_ { 0 };
        std::atomic<std::uint64_t>                                batches_staged_ { 0 };
        std::atomic<std::uint64_t>                                votes_created_ { 0 };
        std::atomic<std::uint64_t>                                timeout_votes_created_ { 0 };
        std::atomic<std::uint64_t>                                certificates_accepted_ { 0 };
        std::atomic<std::uint64_t>                                checkpoints_finalized_ { 0 };
        std::atomic<std::uint64_t>                                stage_nanoseconds_ { 0 };
    };

} // namespace ExtraChain::Consensus
