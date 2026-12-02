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

#include <set>
#include <string>
#include <vector>

#include "consensus/validator_set.h"

namespace ExtraChain::Consensus {

    // Two votes of one validator for different blocks in one view.
    struct DoubleVote {
        Vote first;
        Vote second;

        MSGPACK_DEFINE(first, second)
    };

    // A vote with the block's header and the parent certificate that the header names.
    struct VoteContext {
        Vote              vote;
        ConsensusHeader   header;
        QuorumCertificate parent_certificate;

        MSGPACK_DEFINE(vote, header, parent_certificate)
    };

    // The earlier vote locked the view of `locked_certificate`, which the header of its parent names.
    // The later vote is for a block with an older parent certificate.
    struct LockViolation {
        VoteContext       earlier;
        ConsensusHeader   earlier_parent;
        QuorumCertificate locked_certificate;
        VoteContext       later;

        MSGPACK_DEFINE(earlier, earlier_parent, locked_certificate, later)
    };

    // Only the validator's own signatures prove a fault. A correct validator checks the certificates
    // in a block before its vote, so these certificates need no check here.
    EXTRACHAIN_EXPORT bool verify_double_vote(const DoubleVote& fault, const ValidatorSetView& validators);
    EXTRACHAIN_EXPORT bool verify_lock_violation(const LockViolation& fault, const ValidatorSetView& validators);

    struct ConflictEvidence {
        std::vector<DoubleVote>    double_votes;
        std::vector<LockViolation> lock_violations;

        [[nodiscard]] EXTRACHAIN_EXPORT std::set<std::string> validators() const;
    };

    // Two branches of one parent, from their first different blocks to the block of the decision
    // certificate. If both decisions are valid, the evidence always covers more than one third of the
    // weight:
    // - Let the first three blocks with consecutive views start at view v. Let c be the first block of
    //   the other branch with a view of v or later.
    // - If the view of c is at most v + 2, the voters of c and of the block in that view voted twice.
    // - If it is later, the parent of c is older than v, but the voters of the third block locked v.
    // Two quorums always have more than one third of the weight in common.
    EXTRACHAIN_EXPORT ConflictEvidence conflict_evidence(const std::vector<Proposal>& first_branch,
                                                         const QuorumCertificate&     first_decision,
                                                         const std::vector<Proposal>& second_branch,
                                                         const QuorumCertificate&     second_decision,
                                                         const ValidatorSetView&      validators);

} // namespace ExtraChain::Consensus
