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

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include <msgpack.hpp>

#include "chain/actor.h"
#include "chain/actor_id.h"
#include "extrachain_global.h"

namespace ExtraChain::Consensus {

    inline constexpr std::uint16_t ProtocolVersion         = 9;
    // The consensus rules that this build knows. A node says it in its StakeActive; when two thirds of the
    // weight of an epoch know a higher version, the epoch after the next one runs it. No one decides by hand,
    // and a network of any size moves by its own weight
    inline constexpr std::uint32_t RulesVersion        = 1;
    inline constexpr std::uint32_t MaximumRulesVersion = 1'000'000;
    inline constexpr std::uint64_t ShadowSectionInterval   = 20;
    inline constexpr std::uint64_t MaximumShadowBatchBytes = 64ULL * 1024ULL * 1024ULL;
    inline constexpr std::uint64_t MaximumShadowSyncBytes  = 32ULL * 1024ULL * 1024ULL;
    inline constexpr std::size_t   MaximumShadowSyncProofs = 8;
    // A voter accepts a block time at most this far from its own clock, in either direction.
    inline constexpr std::uint64_t MaximumBlockClockDriftMs = 5'000;
    /// How far back a staged (certified but not yet finalized) chain may be walked
    /// when rebuilding the state a proposal starts from. Finalization keeps the real
    /// chain far shorter than this; the bound only stops a malformed parent link
    /// from turning the walk into an unbounded loop.
    inline constexpr std::size_t MaximumStagedAncestors = 64;

    enum class ShadowMode : std::uint8_t {
        Observe,
        Finality
    };

    enum class ValidatorStatus : std::uint8_t {
        Active,
        Observer,
        Revoked
    };

    enum class Phase : std::uint8_t {
        Genesis,
        Prepare,
        Timeout
    };

    enum class ConsensusError : std::uint8_t {
        InvalidProtocol,
        InvalidNetwork,
        InvalidEpoch,
        InvalidHeight,
        InvalidView,
        InvalidValidatorSet,
        InvalidValidator,
        InvalidLeader,
        InvalidSignature,
        InvalidCertificate,
        InvalidParent,
        InvalidRoot,
        UnsafeProposal,
        DuplicateVote,
        ConflictingVote,
        StorageUnavailable,
        StorageFailure,
        DataUnavailable,
        DataTooLarge,
        NotValidator,
        NotLeader,
        NotReady,
        Replay,
        InvalidIntent,
        InvalidNonce,
        IntentExpired,
        DuplicateIntent,
        PoolFull,
        InvalidProof,
        // The mining policy is invalid, or a mining request comes to a network without one.
        InvalidPolicy,
        // Not used since protocol 9, which has no recovery. It keeps the codes of the errors after it.
        RemovedRecoveryConflict,
        BootstrapIncomplete,
        InvalidProposalTime,
        ConflictingFinality,
        // The sortition gave this participant no seat in the step.
        NotSelected,
        // The balance of the sender does not cover the transfer.
        InsufficientFunds,
        // A build without RandomX (the mobile applications) cannot pack storage units, so a stake of its
        // node has no weight after the bootstrap epochs.
        StoragePackingUnavailable
    };

    struct SectionBatchManifest {
        std::uint64_t            first_section = 0;
        std::uint64_t            last_section  = 0;
        std::vector<std::string> transaction_hashes;
        std::string              transaction_root;
        std::string              data_root;
        std::string              previous_section_root;
        std::uint64_t            payload_bytes = 0;
        // Time the batch was collected at, in ms: not before the parent block, before its own block (older batches
        // carry the parent's time). Its state transition (mining epochs) and request timestamps follow this one
        std::uint64_t parent_time = 0;

        MSGPACK_DEFINE(first_section,
                       last_section,
                       transaction_hashes,
                       transaction_root,
                       data_root,
                       previous_section_root,
                       payload_bytes,
                       parent_time)
    };

    struct SectionBatchData {
        std::string                                        header_hash;
        SectionBatchManifest                               manifest;
        std::vector<std::pair<std::uint64_t, std::string>> sections;

        MSGPACK_DEFINE(header_hash, manifest, sections)
    };

    struct ValidatorRecord {
        std::uint16_t   protocol_version = ProtocolVersion;
        ActorId         network_id;
        std::uint64_t   epoch = 0;
        std::string     validator_id;
        ActorId         actor_id;
        std::string     actor_public_key;
        std::string     consensus_public_key;
        std::string     node_identifier;
        std::uint64_t   valid_from  = 0;
        std::uint64_t   valid_until = 0;
        ValidatorStatus status      = ValidatorStatus::Active;
        std::string     actor_signature;
        std::string     consensus_signature;
        // The network sets the weight, so the validator's own signatures do not cover it.
        std::uint64_t weight = 1;
        // Base64 of the ECVRF key of RFC 9381 that selects the seats of the participant.
        std::string vrf_public_key;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       validator_id,
                       actor_id,
                       actor_public_key,
                       consensus_public_key,
                       node_identifier,
                       valid_from,
                       valid_until,
                       status,
                       actor_signature,
                       consensus_signature,
                       weight,
                       vrf_public_key)
    };

    struct ValidatorSet {
        std::uint16_t                protocol_version = ProtocolVersion;
        ActorId                      network_id;
        std::uint64_t                epoch = 0;
        std::vector<ValidatorRecord> validators;
        // The random value of the epoch: the VRF input of each step.
        std::string seed;
        // The expected seats of each vote and timeout step, the seats of a quorum, and the expected
        // proposal seats of a view.
        std::uint64_t expected_seats = 0;
        std::uint64_t quorum_seats   = 0;
        std::uint64_t proposal_seats = 0;

        // The epoch ends with the first block at or after its start time plus this duration. Zero leaves
        // the end to the proposer: only tests use that.
        std::uint64_t epoch_duration_ms = 0;

        // The rules of the epoch. A set at version 1 keeps the bytes and the hash it had before versions
        std::uint32_t rules_version = 1;

    private:
        // Defined before its callers: clang refuses a deduced return type that is used before its definition
        template <typename... Extra>
        auto fields(const Extra&... extra) const {
            return msgpack::type::make_define_array(protocol_version,
                                                    network_id,
                                                    epoch,
                                                    validators,
                                                    seed,
                                                    expected_seats,
                                                    quorum_seats,
                                                    proposal_seats,
                                                    epoch_duration_ms,
                                                    extra...);
        }

    public:
        template <typename Packer>
        void msgpack_pack(Packer& packer) const {
            if (rules_version > 1)
                fields(rules_version).msgpack_pack(packer);
            else
                fields().msgpack_pack(packer);
        }

        void msgpack_unpack(const msgpack::object& object) {
            rules_version = 1;
            msgpack::type::make_define_array(protocol_version,
                                             network_id,
                                             epoch,
                                             validators,
                                             seed,
                                             expected_seats,
                                             quorum_seats,
                                             proposal_seats,
                                             epoch_duration_ms,
                                             rules_version)
                .msgpack_unpack(object);
        }
    };

    struct SortitionParameters {
        std::uint64_t expected_seats = 0;
        std::uint64_t quorum_seats   = 0;
        std::uint64_t proposal_seats = 0;

        MSGPACK_DEFINE(expected_seats, quorum_seats, proposal_seats)
    };

    // The rules of the stake. All amounts are base units of the native coin.
    struct StakeParameters {
        std::uint64_t epoch_duration_ms = 60ULL * 60ULL * 1'000ULL;
        // An exit returns the coins after this many epochs, so that evidence of a fault can still come.
        std::uint64_t evidence_epochs = 21;
        // The part of the stake that evidence of a fault removes, in units of 0.01 %.
        std::uint64_t penalty_basis_points = 500;
        std::uint64_t minimum_stake_units  = 0;
        // weight = min(packed storage units, storage_factor * stake) after the bootstrap epochs.
        std::uint64_t storage_factor = 1;
        // During these first epochs the weight is the stake alone.
        std::uint64_t bootstrap_epochs = 0;
        // A packed storage unit: `packing_lanes` RandomX scratchpads of 2 MiB after `packing_programs`
        // programs (consensus/storage_packing.h). The defaults are the test values of stage 4.
        std::uint32_t packing_lanes    = 32;
        std::uint32_t packing_programs = 16'384;
        // Each check round, checkers that the sortition selects for a participant ask it for blocks of
        // one unit. A checker accepts an answer that comes within the answer time and the network
        // allowance; a unit takes longer to make again. Each check makes a whole unit again, so fewer
        // seats make the checks cheaper; the pass rule then counts more rounds (storage_check_rounds).
        // The default 64 is also the value of snapshots without stake rules, so it stays; new start
        // documents use RecommendedCheckerSeats (consensus/storage_checks.h).
        std::uint64_t check_round_ms   = 30ULL * 60ULL * 1'000ULL;
        std::uint64_t check_answer_ms  = 1'000;
        std::uint64_t check_network_ms = 1'000;
        std::uint64_t checker_seats    = 64;
        std::uint32_t check_blocks     = 4;
        // A participant keeps its units only while more than this part of the checker seats, in units of
        // 0.01 %, accept its answers.
        std::uint64_t check_pass_basis_points = 6'667;

        MSGPACK_DEFINE(epoch_duration_ms,
                       evidence_epochs,
                       penalty_basis_points,
                       minimum_stake_units,
                       storage_factor,
                       bootstrap_epochs,
                       packing_lanes,
                       packing_programs,
                       check_round_ms,
                       check_answer_ms,
                       check_network_ms,
                       checker_seats,
                       check_blocks,
                       check_pass_basis_points)
    };

    struct ConsensusHeader {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch       = 0;
        std::uint64_t height      = 0;
        // Views increase through the whole epoch and never start again at a new height.
        std::uint64_t view        = 0;
        std::uint64_t dag_section = 0;
        std::string   parent_certificate_hash;
        std::string   section_root;
        std::string   transaction_root;
        std::string   batch_root;
        std::string   validator_set_hash;
        std::string   state_commitment;
        // Block time in milliseconds since the Unix epoch: set by the leader, later than the parent's,
        // and within MaximumBlockClockDriftMs of every voter's clock.
        std::uint64_t logical_time = 0;
        // Height of the epoch's last block, once the epoch has one. Later blocks of the epoch carry the
        // same value: they only make that block final and are never final themselves.
        std::uint64_t last_height = 0;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       height,
                       view,
                       dag_section,
                       parent_certificate_hash,
                       section_root,
                       transaction_root,
                       batch_root,
                       validator_set_hash,
                       state_commitment,
                       logical_time,
                       last_height)
    };

    struct ProofHistory {
        std::uint64_t            count   = 0;
        std::uint32_t            samples = 0;
        std::vector<std::string> peaks;
        std::string              root;

        bool operator==(const ProofHistory&) const = default;

        MSGPACK_DEFINE(count, samples, peaks, root)
    };

    struct StateCommitmentV2 {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch  = 0;
        std::uint64_t height = 0;
        std::string   previous_state_commitment;
        std::string   section_root;
        std::string   account_state_root;
        std::string   contract_state_root;
        std::string   token_registry_root;
        std::string   mining_state_root;
        std::string   validator_set_hash;
        // The participants of the next epoch. The stake state at the end of the previous epoch fixed them.
        std::string next_validator_set_hash;

        ProofHistory proof_history;

    private:
        template <typename Self, typename... Extra>
        static auto fields(Self& state, Extra&... extra) {
            return msgpack::type::make_define_array(state.protocol_version,
                                                    state.network_id,
                                                    state.epoch,
                                                    state.height,
                                                    state.previous_state_commitment,
                                                    state.section_root,
                                                    state.account_state_root,
                                                    state.contract_state_root,
                                                    state.token_registry_root,
                                                    state.mining_state_root,
                                                    state.validator_set_hash,
                                                    state.next_validator_set_hash,
                                                    extra...);
        }

    public:
        template <typename Packer>
        void msgpack_pack(Packer& packer) const {
            if (proof_history.samples != 0)
                fields(*this, proof_history).msgpack_pack(packer);
            else
                fields(*this).msgpack_pack(packer);
        }

        void msgpack_unpack(const msgpack::object& object) {
            proof_history = {};
            fields(*this, proof_history).msgpack_unpack(object);
        }
    };

    struct QuorumCertificate {
        std::uint16_t             protocol_version = ProtocolVersion;
        ActorId                   network_id;
        std::uint64_t             epoch  = 0;
        std::uint64_t             height = 0;
        std::uint64_t             view   = 0;
        Phase                     phase  = Phase::Prepare;
        std::string               header_hash;
        std::vector<std::uint8_t> signer_bitmap;
        std::vector<std::string>  signatures;
        // The sortition proof and the seats of each signer, in the order of the signatures.
        std::vector<std::string>   sortition_proofs;
        std::vector<std::uint64_t> seats;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       height,
                       view,
                       phase,
                       header_hash,
                       signer_bitmap,
                       signatures,
                       sortition_proofs,
                       seats)
    };

    struct Vote {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch  = 0;
        std::uint64_t height = 0;
        std::uint64_t view   = 0;
        Phase         phase  = Phase::Prepare;
        std::string   header_hash;
        std::string   validator_id;
        std::string   signature;
        std::string   sortition_proof;
        std::uint64_t seats = 0;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       height,
                       view,
                       phase,
                       header_hash,
                       validator_id,
                       signature,
                       sortition_proof,
                       seats)
    };

    // The signature covers the view of the highest certificate and not its signers, so validators
    // that know different certificates can still form one timeout certificate.
    struct TimeoutVote {
        std::uint16_t     protocol_version = ProtocolVersion;
        ActorId           network_id;
        std::uint64_t     epoch = 0;
        std::uint64_t     view  = 0;
        QuorumCertificate highest_certificate;
        std::string       validator_id;
        std::string       signature;
        std::string       sortition_proof;
        std::uint64_t     seats = 0;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       view,
                       highest_certificate,
                       validator_id,
                       signature,
                       sortition_proof,
                       seats)
    };

    struct TimeoutCertificate {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch = 0;
        std::uint64_t view  = 0;
        // The newest certificate of all signers. The next leader must extend it or a newer one.
        QuorumCertificate          highest_certificate;
        std::vector<std::uint8_t>  signer_bitmap;
        std::vector<std::uint64_t> highest_views;
        std::vector<std::string>   signatures;
        std::vector<std::string>   sortition_proofs;
        std::vector<std::uint64_t> seats;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       view,
                       highest_certificate,
                       signer_bitmap,
                       highest_views,
                       signatures,
                       sortition_proofs,
                       seats)
    };

    struct Proposal {
        ConsensusHeader                   header;
        StateCommitmentV2                 state;
        SectionBatchManifest              batch;
        QuorumCertificate                 parent_certificate;
        std::optional<TimeoutCertificate> timeout_certificate;
        std::string                       proposer_id;
        std::string                       signature;
        // The proposal seat of the proposer in this view. Nodes vote for the lowest rank.
        std::string                       sortition_proof;

        MSGPACK_DEFINE(header,
                       state,
                       batch,
                       parent_certificate,
                       timeout_certificate,
                       proposer_id,
                       signature,
                       sortition_proof)
    };

    struct SafetyState {
        std::uint16_t                     protocol_version = ProtocolVersion;
        ActorId                           network_id;
        std::uint64_t                     epoch = 0;
        // Last view with a vote or a timeout vote. No new vote is safe in it or before it.
        std::uint64_t last_voted_view = 0;
        // Empty when the last action was a timeout without a vote.
        std::string                       last_voted_hash;
        std::uint64_t                     locked_view = 0;
        std::optional<QuorumCertificate>  highest_certificate;
        std::uint64_t                     finalized_height = 0;
        std::string                       finalized_hash;
        std::uint64_t                     current_view = 1;
        std::optional<TimeoutCertificate> highest_timeout_certificate;
        std::string                       validator_set_hash;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       last_voted_view,
                       last_voted_hash,
                       locked_view,
                       highest_certificate,
                       finalized_height,
                       finalized_hash,
                       current_view,
                       highest_timeout_certificate,
                       validator_set_hash)
    };

    struct FinalizedCheckpoint {
        std::uint64_t height            = 0;
        std::uint64_t dag_section       = 0;
        std::uint64_t first_dag_section = 0;
        std::string   header_hash;
        std::string   section_root;
        std::string   transaction_root;
        std::string   batch_root;
        std::string   certificate_hash;

        MSGPACK_DEFINE(height,
                       dag_section,
                       first_dag_section,
                       header_hash,
                       section_root,
                       transaction_root,
                       batch_root,
                       certificate_hash)
    };

    // The chain from the final block to the block of the decision certificate. Its last three blocks
    // have consecutive views. A block that is final only with a descendant needs a longer chain.
    struct FinalityProof {
        Proposal              finalized_proposal;
        std::vector<Proposal> descendants;
        QuorumCertificate     decision_certificate;

        MSGPACK_DEFINE(finalized_proposal, descendants, decision_certificate)
    };

    struct ConsensusMetricsSnapshot {
        std::uint64_t proposals_created = 0;
        std::uint64_t batches_staged    = 0;
        std::uint64_t votes_created     = 0;
        std::uint64_t timeout_votes     = 0;
        std::uint64_t certificates      = 0;
        std::uint64_t finalized         = 0;
        std::uint64_t stage_nanoseconds = 0;
    };

    struct ShadowConfiguration {
        std::uint16_t protocol_version       = ProtocolVersion;
        ShadowMode    mode                   = ShadowMode::Observe;
        std::uint64_t activation_height      = 0;
        std::uint64_t activation_dag_section = 0;
        std::uint64_t proposal_timeout_ms    = 4'000;
        std::uint64_t maximum_timeout_ms     = 30'000;
        std::uint64_t maximum_batch_bytes    = 16ULL * 1024ULL * 1024ULL;

        MSGPACK_DEFINE(protocol_version,
                       mode,
                       activation_height,
                       activation_dag_section,
                       proposal_timeout_ms,
                       maximum_timeout_ms,
                       maximum_batch_bytes)
    };

    struct SectionBatchRequest {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch = 0;
        std::string   header_hash;
        // The requests of the block whose metadata the asker has: the answer leaves it out
        std::vector<std::uint32_t> held;

        MSGPACK_DEFINE(protocol_version, network_id, epoch, header_hash, held)
    };

    struct ShadowSyncRequest {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch            = 0;
        std::uint64_t finalized_height = 0;

        MSGPACK_DEFINE(protocol_version, network_id, epoch, finalized_height)
    };

    struct ShadowSyncResponse {
        std::uint16_t                 protocol_version = ProtocolVersion;
        ActorId                       network_id;
        std::uint64_t                 epoch = 0;
        std::vector<FinalityProof>    proofs;
        std::vector<SectionBatchData> batches;
        // Certified blocks above the last final one, oldest first, and the certificate of the newest.
        // Without them, a node that lost such a block could never vote for its children, and the block
        // could not become final without those votes.
        std::vector<Proposal>            certified;
        std::optional<QuorumCertificate> certified_tip;

        MSGPACK_DEFINE(protocol_version, network_id, epoch, proofs, batches, certified, certified_tip)
    };

    struct ShadowBootstrapRequest {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::string   start_document_hash;
        std::uint64_t after_epoch     = 0;
        std::uint16_t maximum_entries = 64;

        MSGPACK_DEFINE(protocol_version, network_id, start_document_hash, after_epoch, maximum_entries)
    };

    struct AuthenticationChallenge {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch = 0;
        std::string   challenge_id;
        std::string   challenger_node_identifier;
        std::string   target_node_identifier;
        std::uint64_t expires_at_millis = 0;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       challenge_id,
                       challenger_node_identifier,
                       target_node_identifier,
                       expires_at_millis)
    };

    struct AuthenticationResponse {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch = 0;
        std::string   challenge_hash;
        std::string   validator_id;
        std::string   node_identifier;
        std::string   signature;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       epoch,
                       challenge_hash,
                       validator_id,
                       node_identifier,
                       signature)
    };

    EXTRACHAIN_EXPORT std::string hash_validator_record(const ValidatorRecord& record);
    EXTRACHAIN_EXPORT std::string hash_validator_set(const ValidatorSet& validators);
    EXTRACHAIN_EXPORT std::string hash_header(const ConsensusHeader& header);
    EXTRACHAIN_EXPORT std::string hash_batch_manifest(const SectionBatchManifest& manifest);
    // The first block after the legacy history continues the root of its last section. A node takes that history
    // from whichever peers answered; this is where it meets the validators' signature. Any later block passes,
    // and so does a network whose legacy history is the genesis section alone
    EXTRACHAIN_EXPORT bool continues_legacy_history(const SectionBatchManifest&       manifest,
                                                    std::uint64_t                     activation_dag_section,
                                                    const std::optional<std::string>& boundary_root);
    // The time a batch collected now carries: the wall clock, never before its parent block. With the parent's
    // time a request after a quiet day was dated by the block before it
    EXTRACHAIN_EXPORT std::uint64_t batch_collection_time(std::uint64_t parent_time);
    // The first block of a chain without a mining policy waits for a request. The first block of a later epoch
    // does not: a node sends StakeActive only after it, so an idle network stopped for good at the epoch start
    EXTRACHAIN_EXPORT bool opens_without_requests(Phase highest_phase, bool mining_policy, std::uint64_t epoch);
    // The last block of an epoch becomes final only with the heights after it, and they carry no requests. The
    // leader makes them until it is final: an idle network stopped for good when the last block itself had no
    // request
    EXTRACHAIN_EXPORT bool last_block_pending(std::uint64_t last_height, std::uint64_t finalized_height);
    EXTRACHAIN_EXPORT std::string calculate_transaction_root(const std::vector<std::string>& hashes);
    EXTRACHAIN_EXPORT std::string calculate_data_root(
        const std::vector<std::pair<std::uint64_t, std::string>>& sections);
    EXTRACHAIN_EXPORT std::string hash_certificate(const QuorumCertificate& certificate);
    EXTRACHAIN_EXPORT std::string hash_timeout_certificate(const TimeoutCertificate& certificate);
    EXTRACHAIN_EXPORT std::string proposal_signing_payload(const Proposal& proposal);
    // The signature also covers the hash of the validator set of the vote: a vote of one chain cannot
    // count as a vote of another chain of the same network and epoch, as after a continuation start.
    EXTRACHAIN_EXPORT std::string vote_signing_payload(const Vote& vote, std::string_view validator_set_hash);
    EXTRACHAIN_EXPORT std::string timeout_vote_signing_payload(const TimeoutVote& vote);
    EXTRACHAIN_EXPORT std::string hash_authentication_challenge(const AuthenticationChallenge& challenge);
    EXTRACHAIN_EXPORT std::string authentication_response_signing_payload(const AuthenticationResponse& response);
    EXTRACHAIN_EXPORT std::string validator_binding_payload(const ValidatorRecord& record);
    EXTRACHAIN_EXPORT std::string validator_set_signing_payload(const ValidatorSet& validators);
    EXTRACHAIN_EXPORT std::string validator_id_for(const PublicKey& public_key);
    EXTRACHAIN_EXPORT std::expected<std::string, ConsensusError> sign_payload(const KeyPrivate&  key,
                                                                              const std::string& payload);
    EXTRACHAIN_EXPORT bool                                       verify_payload(const std::string& public_key,
                                                                                const std::string& payload,
                                                                                const std::string& signature);
    // The key names the account: its BLAKE3, or its SHA3-512 for an account made before 2025-01-06
    EXTRACHAIN_EXPORT bool key_names_actor(std::string_view encoded_public_key, const ActorId& actor_id);

} // namespace ExtraChain::Consensus

MSGPACK_ADD_ENUM(ExtraChain::Consensus::ValidatorStatus)
MSGPACK_ADD_ENUM(ExtraChain::Consensus::Phase)
MSGPACK_ADD_ENUM(ExtraChain::Consensus::ShadowMode)
MSGPACK_ADD_ENUM(ExtraChain::Consensus::ConsensusError)
