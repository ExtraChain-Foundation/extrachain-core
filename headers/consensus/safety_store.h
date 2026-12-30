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
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

#include "consensus/consensus_types.h"

namespace ExtraChain::Consensus {

    class EXTRACHAIN_EXPORT SafetyStore {
    public:
        explicit SafetyStore(std::filesystem::path database_path);
        ~SafetyStore();

        SafetyStore(const SafetyStore&)            = delete;
        SafetyStore& operator=(const SafetyStore&) = delete;

        std::expected<void, ConsensusError> open();
        // An observer promised nothing with a vote: what a power loss costs it, its peers give again. Each block
        // waits for the disk no more
        void keep_no_votes();
        // A past epoch's store, without the checks of a live one: it was checked while live, and checking each one
        // read every epoch file on each start (2.5 GB on a phone after two days) and on each sync answer
        std::expected<void, ConsensusError>                       open_past();
        std::expected<std::optional<SafetyState>, ConsensusError> load_state();
        std::expected<bool, ConsensusError> persist_vote(const Vote& vote, const SafetyState& state);
        // A vote with a newer highest certificate replaces the stored vote of the same view. One with
        // an older certificate is a conflict.
        std::expected<bool, ConsensusError> persist_timeout_vote(const TimeoutVote& vote,
                                                                 const SafetyState& state);
        std::expected<void, ConsensusError> persist_state(const SafetyState& state);
        std::expected<void, ConsensusError> persist_proposal(const Proposal& proposal);
        std::expected<void, ConsensusError> persist_batch(const SectionBatchData& batch, std::uint64_t height);
        std::expected<void, ConsensusError> persist_proposal_batch(const Proposal&         proposal,
                                                                   const SectionBatchData& batch);
        std::expected<bool, ConsensusError> persist_proposal_batch_vote(const Proposal&         proposal,
                                                                        const SectionBatchData& batch,
                                                                        const Vote&             vote,
                                                                        const SafetyState&      state);
        std::expected<void, ConsensusError> persist_certificate_state(const QuorumCertificate& certificate,
                                                                      const Proposal&          proposal,
                                                                      const SafetyState&       state,
                                                                      const std::vector<FinalityProof>& proofs);
        std::expected<std::vector<Proposal>, ConsensusError> load_proposals(std::uint64_t minimum_height);
        std::expected<std::optional<Proposal>, ConsensusError>         load_proposal(std::string_view header_hash);
        std::expected<std::optional<SectionBatchData>, ConsensusError> load_batch(std::string_view header_hash);
        // Only whether a batch row exists: the payload is not read.
        std::expected<bool, ConsensusError> has_batch(std::string_view header_hash);
        // Replaces stored batches below the height by their manifests, a bounded number per
        // call. The sections stay in the DAG; the manifest keeps what the DAG cannot give back
        // (previous_section_root), so the batch can be rebuilt exactly.
        std::expected<void, ConsensusError> archive_batches_below(std::uint64_t height);
        std::expected<std::optional<SectionBatchManifest>, ConsensusError> load_batch_manifest(
            std::string_view header_hash);
        std::expected<std::vector<QuorumCertificate>, ConsensusError> load_certificates(
            std::uint64_t minimum_height);
        std::expected<std::vector<FinalityProof>, ConsensusError> load_finality_proofs_after(std::uint64_t height,
                                                                                             std::size_t   limit);
        std::expected<std::optional<FinalityProof>, ConsensusError> load_finality_proof_for_section(
            std::uint64_t section);
        std::expected<std::optional<FinalityProof>, ConsensusError> load_finality_proof_for_transaction(
            std::string_view transaction_hash);
        // Leaves a closed epoch its final chain: proofs, their blocks and certificates. A client kept every block
        // offered for a height and the batches a full DAG rebuilds, 61 MB an hour. False when nothing was left
        std::expected<bool, ConsensusError> compact_closed_epoch();

    private:
        [[nodiscard]] static std::string    vote_key(const Vote& vote);
        [[nodiscard]] static std::string    timeout_vote_key(const TimeoutVote& vote);
        std::expected<void, ConsensusError> persist_state_unlocked(const SafetyState& state);

        class Connection;

        std::filesystem::path       database_path_;
        std::unique_ptr<Connection> database_;
        std::mutex                  mutex_;
    };

} // namespace ExtraChain::Consensus
