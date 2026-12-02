/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/voting_evidence.h"

#include <algorithm>
#include <optional>

#include "consensus/voting_rules.h"

namespace ExtraChain::Consensus {
    namespace {
        struct CertifiedProposal {
            const Proposal*          proposal    = nullptr;
            const QuorumCertificate* certificate = nullptr;

            [[nodiscard]] std::uint64_t view() const {
                return proposal->header.view;
            }
        };

        std::vector<CertifiedProposal> certified_branch(const std::vector<Proposal>& branch,
                                                        const QuorumCertificate&     decision) {
            std::vector<CertifiedProposal> result;
            for (std::size_t index = 0; index < branch.size(); ++index) {
                result.push_back(
                    { &branch[index],
                      index + 1 < branch.size() ? &branch[index + 1].parent_certificate : &decision });
            }
            return result;
        }

        // The position of the first three blocks with consecutive views.
        std::optional<std::size_t> decided_position(const std::vector<CertifiedProposal>& branch) {
            for (std::size_t index = 0; index + 2 < branch.size(); ++index) {
                if (consecutive_views(*branch[index].proposal,
                                      *branch[index + 1].proposal,
                                      *branch[index + 2].proposal)) {
                    return index;
                }
            }
            return std::nullopt;
        }

        VoteContext vote_context(const Vote& vote, const Proposal& proposal) {
            return { .vote = vote, .header = proposal.header, .parent_certificate = proposal.parent_certificate };
        }

        bool valid_context(const VoteContext& context, const ValidatorSetView& validators) {
            return verify_vote(context.vote, validators) && context.vote.header_hash == hash_header(context.header)
                   && context.vote.epoch == context.header.epoch && context.vote.height == context.header.height
                   && context.vote.view == context.header.view
                   && context.header.parent_certificate_hash == hash_certificate(context.parent_certificate);
        }
    } // namespace

    bool verify_double_vote(const DoubleVote& fault, const ValidatorSetView& validators) {
        return fault.first.validator_id == fault.second.validator_id && fault.first.view == fault.second.view
               && fault.first.header_hash != fault.second.header_hash && verify_vote(fault.first, validators)
               && verify_vote(fault.second, validators);
    }

    bool verify_lock_violation(const LockViolation& fault, const ValidatorSetView& validators) {
        const auto& parent = fault.earlier.parent_certificate;
        return fault.earlier.vote.validator_id == fault.later.vote.validator_id
               && fault.earlier.vote.view < fault.later.vote.view && valid_context(fault.earlier, validators)
               && valid_context(fault.later, validators) && parent.phase == Phase::Prepare
               && parent.header_hash == hash_header(fault.earlier_parent)
               && fault.earlier_parent.parent_certificate_hash == hash_certificate(fault.locked_certificate)
               && fault.later.parent_certificate.view < fault.locked_certificate.view;
    }

    std::set<std::string> ConflictEvidence::validators() const {
        std::set<std::string> result;
        for (const auto& fault : double_votes) {
            result.insert(fault.first.validator_id);
        }
        for (const auto& fault : lock_violations) {
            result.insert(fault.later.vote.validator_id);
        }
        return result;
    }

    ConflictEvidence conflict_evidence(const std::vector<Proposal>& first_branch,
                                       const QuorumCertificate&     first_decision,
                                       const std::vector<Proposal>& second_branch,
                                       const QuorumCertificate&     second_decision,
                                       const ValidatorSetView&      validators) {
        ConflictEvidence result;
        auto             decided        = certified_branch(first_branch, first_decision);
        auto             other          = certified_branch(second_branch, second_decision);
        auto             position       = decided_position(decided);
        const auto       other_position = decided_position(other);
        if (!position.has_value() || !other_position.has_value()) {
            return result;
        }
        if (decided[position.value()].view() > other[other_position.value()].view()) {
            std::swap(decided, other);
            position = other_position;
        }
        const auto start    = decided[position.value()].view();
        const auto conflict = std::ranges::find_if(other, [start](const auto& block) {
            return block.view() >= start;
        });
        if (conflict == other.end()) {
            return result;
        }

        const bool same_view = conflict->view() <= start + 2;
        const auto earlier   = position.value() + (same_view ? conflict->view() - start : 2);
        const auto votes     = certificate_votes(*decided[earlier].certificate, validators);
        for (const auto& later : certificate_votes(*conflict->certificate, validators)) {
            const auto vote = std::ranges::find(votes, later.validator_id, &Vote::validator_id);
            if (vote == votes.end()) {
                continue;
            }
            if (same_view) {
                DoubleVote fault { .first = *vote, .second = later };
                if (verify_double_vote(fault, validators)) {
                    result.double_votes.push_back(std::move(fault));
                }
                continue;
            }
            const auto&   parent = *decided[earlier - 1].proposal;
            LockViolation fault { .earlier            = vote_context(*vote, *decided[earlier].proposal),
                                  .earlier_parent     = parent.header,
                                  .locked_certificate = parent.parent_certificate,
                                  .later              = vote_context(later, *conflict->proposal) };
            if (verify_lock_violation(fault, validators)) {
                result.lock_violations.push_back(std::move(fault));
            }
        }
        return result;
    }

} // namespace ExtraChain::Consensus
