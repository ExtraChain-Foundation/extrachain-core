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

#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "consensus/consensus_engine.h"
#include "consensus/epoch_history.h"

namespace ExtraChain::Consensus {
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    struct MiningState;
#endif

    // The keys of a participant: the consensus key signs, and the VRF seed draws the seats.
    struct IdentityDocument {
        std::uint16_t protocol_version = ProtocolVersion;
        std::string   validator_id;
        KeyPrivate    key;
        std::string   vrf_seed;

        MSGPACK_DEFINE(protocol_version, validator_id, key, vrf_seed)
    };

    struct ShadowCheckpoint {
        SectionBatchManifest batch;
        StateCommitmentV2    state;
        bool                 ends_epoch = false;
        // The certified block the batch and its state were built on
        std::string          parent_hash;
        // The requests in the batch, for a leader that cannot prove it
        std::vector<std::string> requests;
    };

    // The start document that Core contains for a network.
    EXTRACHAIN_EXPORT std::optional<StartDocumentV1> builtin_start_document(const ActorId& network_id);

    // Empty in builds that carry no public network pin.
    [[nodiscard]] EXTRACHAIN_EXPORT std::string_view pinned_start_hash();
    [[nodiscard]] EXTRACHAIN_EXPORT std::expected<StartDocumentV1, ConsensusError> verify_pinned_start(
        std::string_view bytes,
        const ActorId&   network_id);

    // The starts of all epochs that a node takes from peers it does not trust, each one proven by the one before it.
    // They wait in a file beside the consensus files until the state is in.
    class EXTRACHAIN_EXPORT StagedHistory {
    public:
        enum class Step : std::uint8_t {
            Nothing,
            // The same last start as here, and no later one
            Same,
            // Another version of the last start. Only a later start or the state can tell which one is true
            Disputed,
            Extended,
            // A later start proves that the last one here was false
            Replaced
        };

        // From the epochs this node checked itself, or from the start document
        static std::expected<StagedHistory, ConsensusError> begin(const std::filesystem::path& directory,
                                                                  const StartDocumentV1&       start);
        [[nodiscard]] const EpochStartV1&                current() const noexcept;
        // Nothing while there is only the first epoch
        [[nodiscard]] const std::optional<EpochStartV1>& before() const noexcept;
        [[nodiscard]] std::size_t                        size() const noexcept;
        [[nodiscard]] bool                               has_checkpoint() const noexcept;
        // Nobody proves the participants of the next epoch in the last start, so a page brings that start once more
        [[nodiscard]] std::uint64_t                      ask_after() const noexcept;
        // An error: the page contradicts itself or what is proven here
        std::expected<Step, ConsensusError>              take(const StartDocumentV1&    start,
                                                              std::vector<EpochStartV1> entries);
        // From here on ShadowConsensus::load() goes on with the last start
        std::expected<void, ConsensusError>              adopt(std::uint64_t began_ms);

    private:
        StagedHistory() = default;
        std::expected<void, ConsensusError> write(const std::vector<EpochStartV1>& entries, bool replace_current);

        std::filesystem::path       directory_;
        std::optional<EpochStartV1> before_;
        EpochStartV1                current_;
        std::size_t                 count_ = 0;
        bool                        checkpoint_verified_ = false;
        // Where the last start begins in the file, and where the file ends
        std::uint64_t               last_offset_ = 0;
        std::uint64_t               end_         = 0;
    };

    class EXTRACHAIN_EXPORT ShadowConsensus {
    public:
        // The start document of the network, from Core or the profile's start.msgpack.
        static std::optional<StartDocumentV1> start_document(const std::filesystem::path& directory,
                                                             const ActorId&               network_id);
        static std::expected<std::unique_ptr<ShadowConsensus>, ConsensusError> load(
            const std::filesystem::path&       directory,
            const ActorId&                     network_id,
            ConsensusEngine::ProposalValidator proposal_validator = {});
        [[nodiscard]] static bool          has_history(const std::filesystem::path& directory);
        [[nodiscard]] static std::filesystem::path history_path(const std::filesystem::path& directory);
        // After a start from a signed state the node does not know what it signed before: it votes only in epochs that
        // begin while it follows the live network
        [[nodiscard]] static bool follows_live(const std::filesystem::path& directory);
        static void               mark_live(const std::filesystem::path& directory);
        // A pinned start whose network and commitment match any existing profile state.
        static std::expected<StartDocumentV1, ConsensusError> pinned_profile_start(
            const std::filesystem::path& directory, const ActorId& network_id);
        // The network of the installed or carried start document, before the node learns its genesis.
        static std::expected<ActorId, ConsensusError> installed_network(const std::filesystem::path& directory);

        static std::expected<void, ConsensusError> write_identity(const std::filesystem::path& directory,
                                                                  const IdentityDocument&      identity);
        // New keys of a participant: a vote key and a VRF key that only this node has.
        static IdentityDocument make_identity();
        // Installs an authenticated pinned document or an explicitly configured local test document.
        static std::expected<void, ConsensusError> write_start_document(const std::filesystem::path& directory,
                                                                        const StartDocumentV1&       start);

        // Nothing when this participant has no proposal seat in the current view.
        std::expected<std::optional<Proposal>, ConsensusError> make_checkpoint_proposal(
            ShadowCheckpoint checkpoint);
        // Nothing when this node only checks the block: it has no identity, or no vote seat in the view.
        std::expected<std::optional<Vote>, ConsensusError> receive_proposal(const Proposal&  proposal,
                                                                            std::string_view peer_identifier);
        std::expected<VoteAcceptance, ConsensusError>      receive_vote(const Vote&      vote,
                                                                        std::string_view peer_identifier);
        // Nothing when this participant has no timeout seat in the view; it still votes in it no more.
        std::expected<std::optional<TimeoutVote>, ConsensusError>        make_timeout_vote();
        std::expected<std::optional<TimeoutCertificate>, ConsensusError> receive_timeout_vote(
            const TimeoutVote& vote,
            std::string_view   peer_identifier);
        std::expected<void, ConsensusError> receive_timeout_certificate(const TimeoutCertificate& certificate);
        std::expected<CertificateAcceptance, ConsensusError> receive_certificate(
            const QuorumCertificate& certificate);

        // The last block of the epoch is final: the next epoch starts. `after_next` are the participants
        // of the epoch after it, from the stake state of that last block. False while the last block is
        // not final.
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        std::expected<bool, ConsensusError> start_next_epoch(ValidatorSet        after_next,
                                                             const MiningState* state = nullptr);
        // Whether this node derived the participants of every recorded epoch from its own states. A proof of an
        // epoch end names the hash of a set and not the stake behind it
        [[nodiscard]] bool rotations_derived() const noexcept;
        [[nodiscard]] bool saved_rotations_derived() const;
        // After a replay that derived them all; each next epoch of this node keeps it
        void mark_rotations_derived();
#else
        std::expected<bool, ConsensusError> start_next_epoch(ValidatorSet after_next);
#endif
        // The hash of the next participants that the final blocks of this epoch name, when this node took others:
        // it holds another proposal of the last block of the previous epoch, and the next epoch cannot start.
        [[nodiscard]] std::optional<std::string> disputed_next_validators() const;
        // Takes the start of the current epoch from a peer: the same participants and the same last block of the
        // previous epoch, with the next participants that the final blocks name.
        std::expected<void, ConsensusError> replace_current_start(const EpochStartV1& start);

        [[nodiscard]] const ConsensusEngine&                     engine() const noexcept;
        [[nodiscard]] ConsensusEngine&                           engine() noexcept;
        [[nodiscard]] const ShadowConfiguration&                 configuration() const noexcept;
        [[nodiscard]] const StartDocumentV1&                     start() const noexcept;
        [[nodiscard]] const std::optional<MiningEmissionPolicy>& mining_policy() const noexcept;
        // The participants of the next epoch.
        [[nodiscard]] const ValidatorSet&                        next_validators() const noexcept;
        // All of them, read from the disk; empty when that fails
        [[nodiscard]] std::vector<EpochStartV1>                  epoch_starts() const;
        // Of the epochs after this one, not more than `maximum`
        [[nodiscard]] std::vector<EpochStartV1> epoch_starts_after(std::uint64_t epoch, std::size_t maximum) const;
        [[nodiscard]] std::size_t               epoch_count() const noexcept;
        [[nodiscard]] std::shared_ptr<const EpochHistory> epochs() const noexcept;
        // The last epoch that has started at this section, or zero before activation.
        [[nodiscard]] std::uint64_t epoch_at_section(std::uint64_t section) const noexcept;
        // The keys of this node, also while no epoch has it as a participant.
        [[nodiscard]] const std::optional<IdentityDocument>& identity() const noexcept;
        // Writes the keys of this node. They are used from the first epoch that has the node as a
        // participant. A node keeps its first keys.
        std::expected<void, ConsensusError> adopt_identity(const IdentityDocument& identity);

    private:
        ShadowConsensus(std::filesystem::path              directory,
                        StartDocumentV1                    start,
                        std::unique_ptr<ConsensusEngine>   engine,
                        std::shared_ptr<EpochHistory>      epochs,
                        std::optional<IdentityDocument>    identity,
                        ConsensusEngine::ProposalValidator proposal_validator);
        [[nodiscard]] bool peer_matches_validator(std::string_view validator_id,
                                                  std::string_view peer_identifier) const;

        std::filesystem::path              directory_;
        StartDocumentV1                    start_;
        ShadowConfiguration                configuration_;
        std::unique_ptr<ConsensusEngine>   engine_;
        std::shared_ptr<EpochHistory>      epochs_;
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        bool rotations_derived_ = false;
#endif
        std::optional<IdentityDocument>    identity_;
        ConsensusEngine::ProposalValidator proposal_validator_;
    };

} // namespace ExtraChain::Consensus
