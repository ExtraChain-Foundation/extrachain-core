/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/voting_rules.h"

#include "consensus/proof_history.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <optional>

namespace ExtraChain::Consensus {
    namespace {
        bool same_epoch(const auto& message, const ValidatorSetView& validators) {
            return message.protocol_version == ProtocolVersion
                   && message.network_id == validators.document().network_id
                   && message.epoch == validators.document().epoch;
        }

        // The signers in validator order, or nothing when the bitmap does not match the signatures, a
        // sortition proof does not give the claimed seats, or the seats are not a quorum.
        std::optional<std::vector<const ValidatorRecord*>> quorum_signers(const std::vector<std::uint8_t>&  bitmap,
                                                                          std::size_t                       signatures,
                                                                          const std::vector<std::string>&   proofs,
                                                                          const std::vector<std::uint64_t>& seats,
                                                                          std::uint64_t                     view,
                                                                          Sortition::Step                   step,
                                                                          const ValidatorSetView& validators) {
            const auto& active = validators.active();
            if (bitmap.size() != (active.size() + 7) / 8 || proofs.size() != signatures
                || seats.size() != signatures) {
                return std::nullopt;
            }
            std::size_t set_bits = 0;
            for (const auto byte : bitmap) {
                set_bits += static_cast<std::size_t>(std::popcount(byte));
            }
            std::vector<const ValidatorRecord*> signers;
            for (std::size_t index = 0; index < active.size(); ++index) {
                if ((bitmap[index / 8] & static_cast<std::uint8_t>(1U << (index % 8))) != 0) {
                    signers.push_back(&active[index]);
                }
            }
            // A set bit past the last validator makes the two counts different.
            if (signers.size() != set_bits || signers.size() != signatures) {
                return std::nullopt;
            }
            std::uint64_t total = 0;
            for (std::size_t index = 0; index < signers.size(); ++index) {
                if (seats[index] == 0 || validators.seats(*signers[index], view, step, proofs[index]) != seats[index]) {
                    return std::nullopt;
                }
                total += seats[index];
            }
            if (!validators.has_quorum(total, bitmap)) {
                return std::nullopt;
            }
            return signers;
        }

        Vote certificate_vote(const QuorumCertificate& certificate,
                              const ValidatorRecord&   signer,
                              std::size_t              index) {
            return Vote {
                .protocol_version = certificate.protocol_version,
                .network_id       = certificate.network_id,
                .epoch            = certificate.epoch,
                .height           = certificate.height,
                .view             = certificate.view,
                .phase            = certificate.phase,
                .header_hash      = certificate.header_hash,
                .validator_id     = signer.validator_id,
                .signature        = certificate.signatures[index],
                .sortition_proof  = certificate.sortition_proofs[index],
                .seats            = certificate.seats[index],
            };
        }

        bool verify_timeout_signature(const TimeoutVote& vote, const ValidatorSetView& validators) {
            const auto* validator = validators.find(vote.validator_id);
            return validator != nullptr && vote.seats != 0
                   && verify_payload(validator->consensus_public_key,
                                     timeout_vote_signing_payload(vote),
                                     vote.signature);
        }

        bool verify_vote_signature(const Vote& vote, const ValidatorSetView& validators) {
            const auto* validator = validators.find(vote.validator_id);
            return same_epoch(vote, validators) && vote.height != 0 && vote.view != 0
                   && vote.phase == Phase::Prepare && !vote.header_hash.empty() && validator != nullptr
                   && vote.seats != 0
                   && verify_payload(validator->consensus_public_key,
                                     vote_signing_payload(vote, validators.hash()),
                                     vote.signature);
        }
    } // namespace

    bool verify_vote(const Vote& vote, const ValidatorSetView& validators) {
        const auto* validator = validators.find(vote.validator_id);
        return verify_vote_signature(vote, validators)
               && validators.seats(*validator, vote.view, Sortition::Step::Vote, vote.sortition_proof) == vote.seats;
    }

    bool verify_certificate(const QuorumCertificate& certificate,
                            const ValidatorSetView&  validators,
                            const EpochBootstrapV1*  bootstrap) {
        if (!same_epoch(certificate, validators)) {
            return false;
        }
        if (certificate.phase == Phase::Genesis) {
            const auto expected = bootstrap == nullptr ? make_genesis_certificate(validators)
                                                       : make_epoch_genesis_certificate(validators, *bootstrap);
            return !certificate.header_hash.empty() && hash_certificate(certificate) == hash_certificate(expected);
        }
        if (!quorum_signers(certificate.signer_bitmap,
                            certificate.signatures.size(),
                            certificate.sortition_proofs,
                            certificate.seats,
                            certificate.view,
                            Sortition::Step::Vote,
                            validators)
                 .has_value()) {
            return false;
        }
        // quorum_signers checked the seats of each signer.
        return std::ranges::all_of(certificate_votes(certificate, validators), [&](const auto& vote) {
            return verify_vote_signature(vote, validators);
        });
    }

    bool verify_timeout_vote(const TimeoutVote&      vote,
                             const ValidatorSetView& validators,
                             const EpochBootstrapV1* bootstrap) {
        const auto* validator = validators.find(vote.validator_id);
        return same_epoch(vote, validators) && vote.highest_certificate.view < vote.view
               && verify_timeout_signature(vote, validators)
               && validators.seats(*validator, vote.view, Sortition::Step::TimeoutVote, vote.sortition_proof)
                      == vote.seats
               && verify_certificate(vote.highest_certificate, validators, bootstrap);
    }

    bool verify_timeout_certificate(const TimeoutCertificate& certificate,
                                    const ValidatorSetView&   validators,
                                    const EpochBootstrapV1*   bootstrap) {
        const auto& views = certificate.highest_views;
        if (!same_epoch(certificate, validators) || views.empty() || views.size() != certificate.signatures.size()
            || std::ranges::max(views) != certificate.highest_certificate.view
            || certificate.highest_certificate.view >= certificate.view
            || !verify_certificate(certificate.highest_certificate, validators, bootstrap)) {
            return false;
        }
        const auto signers = quorum_signers(certificate.signer_bitmap,
                                            certificate.signatures.size(),
                                            certificate.sortition_proofs,
                                            certificate.seats,
                                            certificate.view,
                                            Sortition::Step::TimeoutVote,
                                            validators);
        if (!signers.has_value()) {
            return false;
        }
        for (std::size_t index = 0; index < signers.value().size(); ++index) {
            // The signature covers only the view of the signer's certificate.
            TimeoutVote vote {
                .protocol_version = certificate.protocol_version,
                .network_id       = certificate.network_id,
                .epoch            = certificate.epoch,
                .view             = certificate.view,
                .validator_id     = signers.value()[index]->validator_id,
                .signature        = certificate.signatures[index],
                .sortition_proof  = certificate.sortition_proofs[index],
                .seats            = certificate.seats[index],
            };
            vote.highest_certificate.view = views[index];
            if (!verify_timeout_signature(vote, validators)) {
                return false;
            }
        }
        return true;
    }

    // Without parent_signatures, only the hash and the place of the parent certificate are checked.
    static bool check_proposal(const Proposal&         proposal,
                               const ValidatorSetView& validators,
                               const EpochBootstrapV1* bootstrap,
                               bool                    parent_signatures);

    bool verify_proposal(const Proposal&         proposal,
                         const ValidatorSetView& validators,
                         const EpochBootstrapV1* bootstrap) {
        return check_proposal(proposal, validators, bootstrap, true);
    }

    static bool check_proposal(const Proposal&         proposal,
                               const ValidatorSetView& validators,
                               const EpochBootstrapV1* bootstrap,
                               bool                    parent_signatures) {
        const auto& header = proposal.header;
        const auto& parent = proposal.parent_certificate;
        const auto& batch  = proposal.batch;
        const auto& state  = proposal.state;
        if (!same_epoch(header, validators) || header.validator_set_hash != validators.hash()
            || header.parent_certificate_hash != hash_certificate(parent)
            || parent.height == std::numeric_limits<std::uint64_t>::max() || header.height != parent.height + 1
            || header.last_height > header.height || header.section_root.empty() || header.transaction_root.empty()
            || batch.first_section > batch.last_section || batch.last_section != header.dag_section
            || batch.transaction_root != header.transaction_root
            || batch.transaction_root != calculate_transaction_root(batch.transaction_hashes)
            || header.batch_root != hash_batch_manifest(batch) || batch.data_root.empty()
            || batch.payload_bytes == 0 || !same_epoch(state, validators) || state.height != header.height
            || state.section_root != header.section_root || state.validator_set_hash != validators.hash()
            || state.account_state_root.empty() || state.contract_state_root.empty()
            || state.token_registry_root.empty() || !valid_proof_history(state.proof_history)
            || header.state_commitment != hash_state_commitment(state)
            || ((parent_signatures || parent.phase == Phase::Genesis)
                && !verify_certificate(parent, validators, bootstrap))) {
            return false;
        }

        // A block follows its parent's view directly. Any other block must show that the previous view
        // timed out and must not ignore a newer certificate of that timeout.
        if (header.view <= parent.view
            || (header.view == parent.view + 1) == proposal.timeout_certificate.has_value()) {
            return false;
        }
        if (proposal.timeout_certificate.has_value()) {
            const auto& timeout = proposal.timeout_certificate.value();
            if (timeout.view != header.view - 1 || parent.view < timeout.highest_certificate.view
                || !verify_timeout_certificate(timeout, validators, bootstrap)) {
                return false;
            }
        }

        // The first block at or after the end time of the epoch is its last block.
        const auto due = epoch_end_due(validators, bootstrap, header.logical_time);
        if (due.has_value()
            && ((header.last_height == 0 && due.value()) || (header.last_height == header.height && !due.value()))) {
            return false;
        }

        if (parent.phase == Phase::Genesis) {
            if ((header.last_height != 0 && header.last_height != header.height)
                || state.previous_state_commitment
                       != (bootstrap == nullptr ? std::string {} : bootstrap->previous_state_commitment)) {
                return false;
            }
            if (bootstrap != nullptr ? batch.first_section != bootstrap->first_dag_section
                                           || batch.previous_section_root != bootstrap->previous_section_root
                                     : batch.first_section == 0 && !batch.previous_section_root.empty()) {
                return false;
            }
        }
        // Each participant with a proposal seat may propose; nodes vote for the lowest rank.
        const auto* proposer = validators.find(proposal.proposer_id);
        return proposer != nullptr && !validators.proposal_rank(*proposer, header.view, proposal.sortition_proof).empty()
               && verify_payload(proposer->consensus_public_key,
                                 proposal_signing_payload(proposal),
                                 proposal.signature);
    }

    std::optional<bool> epoch_end_due(const ValidatorSetView& validators,
                                      const EpochBootstrapV1* bootstrap,
                                      std::uint64_t           block_time) {
        const auto duration = validators.document().epoch_duration_ms;
        if (duration == 0) {
            return std::nullopt;
        }
        const auto start = bootstrap == nullptr ? 0 : bootstrap->start_time_ms;
        return block_time >= start && block_time - start >= duration;
    }

    bool extends_proposal(const Proposal& parent, const Proposal& child) {
        const bool same_end =
            parent.header.last_height != 0
                ? child.header.last_height == parent.header.last_height
                : child.header.last_height == 0 || child.header.last_height == child.header.height;
        return same_end && child.parent_certificate.phase == Phase::Prepare
               && child.parent_certificate.header_hash == hash_header(parent.header)
               && child.parent_certificate.height == parent.header.height
               && child.parent_certificate.view == parent.header.view
               && child.state.previous_state_commitment == parent.header.state_commitment
               && parent.batch.last_section != std::numeric_limits<std::uint64_t>::max()
               && parent.batch.last_section + 1 == child.batch.first_section
               && parent.header.section_root == child.batch.previous_section_root;
    }

    bool consecutive_views(const Proposal& first, const Proposal& second, const Proposal& third) {
        return first.header.view + 1 == second.header.view && second.header.view + 1 == third.header.view;
    }

    bool belongs_to_ledger(const Proposal& proposal) {
        return proposal.header.last_height == 0 || proposal.header.height <= proposal.header.last_height;
    }

    bool verify_finality_proof(const FinalityProof&    proof,
                               const ValidatorSetView& validators,
                               const EpochBootstrapV1* bootstrap) {
        const auto& descendants = proof.descendants;
        if (descendants.size() < 2 || descendants.size() > MaximumStagedAncestors
            || !belongs_to_ledger(proof.finalized_proposal)
            // The final block needs the certificates of its descendants only. The certificate of its parent
            // was a fourth quorum of signatures and VRF proofs to check, the most costly part on a phone.
            || !check_proposal(proof.finalized_proposal, validators, bootstrap, false)) {
            return false;
        }
        const auto* parent = &proof.finalized_proposal;
        for (const auto& descendant : descendants) {
            if (!extends_proposal(*parent, descendant) || !verify_proposal(descendant, validators, bootstrap)) {
                return false;
            }
            parent = &descendant;
        }
        const auto& third  = descendants.back();
        const auto& second = descendants[descendants.size() - 2];
        const auto& first =
            descendants.size() == 2 ? proof.finalized_proposal : descendants[descendants.size() - 3];
        const auto& decision = proof.decision_certificate;
        return consecutive_views(first, second, third) && decision.phase == Phase::Prepare
               && decision.header_hash == hash_header(third.header) && decision.height == third.header.height
               && decision.view == third.header.view && verify_certificate(decision, validators, bootstrap);
    }

    std::vector<Vote> certificate_votes(const QuorumCertificate& certificate, const ValidatorSetView& validators) {
        std::vector<Vote> votes;
        const auto signers = quorum_signers(certificate.signer_bitmap,
                                            certificate.signatures.size(),
                                            certificate.sortition_proofs,
                                            certificate.seats,
                                            certificate.view,
                                            Sortition::Step::Vote,
                                            validators);
        if (signers.has_value()) {
            for (std::size_t index = 0; index < signers.value().size(); ++index) {
                votes.push_back(certificate_vote(certificate, *signers.value()[index], index));
            }
        }
        return votes;
    }

} // namespace ExtraChain::Consensus
