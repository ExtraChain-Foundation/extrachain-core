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

#include <optional>
#include <vector>

#include "consensus/consensus_protocol.h"
#include "consensus/validator_set.h"

// Checks of signed consensus messages that need only the validator set. The engine, the light
// client, and the fault evidence use the same rules.
namespace ExtraChain::Consensus {

    // The epoch starts from the bootstrap, or from the network genesis when there is none.
    EXTRACHAIN_EXPORT bool verify_vote(const Vote& vote, const ValidatorSetView& validators);
    EXTRACHAIN_EXPORT bool verify_timeout_vote(const TimeoutVote&      vote,
                                               const ValidatorSetView& validators,
                                               const EpochBootstrapV1* bootstrap = nullptr);
    EXTRACHAIN_EXPORT bool verify_certificate(const QuorumCertificate& certificate,
                                              const ValidatorSetView&  validators,
                                              const EpochBootstrapV1*  bootstrap = nullptr);
    EXTRACHAIN_EXPORT bool verify_timeout_certificate(const TimeoutCertificate& certificate,
                                                      const ValidatorSetView&   validators,
                                                      const EpochBootstrapV1*   bootstrap = nullptr);
    EXTRACHAIN_EXPORT bool verify_proposal(const Proposal&         proposal,
                                           const ValidatorSetView& validators,
                                           const EpochBootstrapV1* bootstrap = nullptr);
    // Whether a block with this time ends its epoch; nothing when the epoch has no duration and the
    // proposer decides.
    EXTRACHAIN_EXPORT std::optional<bool> epoch_end_due(const ValidatorSetView& validators,
                                                        const EpochBootstrapV1* bootstrap,
                                                        std::uint64_t           block_time);
    // Whether the child directly continues the parent: its certificate, state, sections, and epoch end.
    EXTRACHAIN_EXPORT bool extends_proposal(const Proposal& parent, const Proposal& child);
    // Three directly linked, certified blocks with these views make the first one final.
    EXTRACHAIN_EXPORT bool consecutive_views(const Proposal& first, const Proposal& second, const Proposal& third);
    // False for a block after the last block of its epoch. Such a block is never final.
    EXTRACHAIN_EXPORT bool belongs_to_ledger(const Proposal& proposal);
    EXTRACHAIN_EXPORT bool verify_finality_proof(const FinalityProof&    proof,
                                                 const ValidatorSetView& validators,
                                                 const EpochBootstrapV1* bootstrap = nullptr);
    // The votes that the certificate contains. Verify the certificate first.
    EXTRACHAIN_EXPORT std::vector<Vote> certificate_votes(const QuorumCertificate& certificate,
                                                          const ValidatorSetView&  validators);

} // namespace ExtraChain::Consensus
