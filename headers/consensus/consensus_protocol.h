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
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "consensus/consensus_types.h"
#include "consensus/mining_policy.h"

class Transaction;

namespace ExtraChain::Consensus {

    // The quorum is a share of the weight, so a set of any size has one. A set of fewer than four equal
    // participants tolerates no fault, but a set from the stake state keeps only the active participants:
    // with a minimum of four, one offline participant of four made the next set invalid and stopped the
    // chain.
    inline constexpr std::size_t MinimumCommitteeSize = 1;
    // The participants of one epoch. Sortition selects the members of each step from them.
    inline constexpr std::size_t   MaximumCommitteeSize       = 4'096;
    inline constexpr std::size_t   DefaultCommitteeSize       = 7;
    inline constexpr std::size_t   MaximumBootstrapEntries    = 64;
    inline constexpr std::size_t   MaximumBootstrapBytes      = 4ULL * 1024ULL * 1024ULL;
    inline constexpr std::size_t   MaximumContractMetadataBytes = 8ULL * 1024ULL * 1024ULL;
    // The contract requests of one sender in one batch.
    inline constexpr std::size_t MaximumSenderContractRequests = 16;
    // A legacy token import carries every balance of the snapshot: 16,384 holders take about
    // 1.9 MB of base64 arguments. Other requests keep the pool limit.
    inline constexpr std::size_t MaximumLegacyImportRequestBytes = 4ULL * 1024ULL * 1024ULL;

    [[nodiscard]] constexpr bool valid_committee_size(std::size_t count) noexcept {
        return count >= MinimumCommitteeSize && count <= MaximumCommitteeSize;
    }

    enum class IntentOperation : std::uint8_t {
        Transfer,
        ContractDeploy,
        ContractCall,
        ContractUpgrade,
        TokenMigration,
        EpochChange,
        StorageRegister,
        StorageUnregister,
        StorageProof,
        Cancel,
        // Locks native coins as the stake of a participant. The metadata is the signed ValidatorRecord.
        StakeDeposit,
        // Ends the stake. The coins come back after the evidence period.
        StakeExit,
        // Two signed votes of one participant for two blocks of one view. The metadata is a DoubleVote.
        StakeEvidence,
        // The packed units that the stake of the sender keeps. The metadata is the decimal count.
        StorageUnits,
        // The result of one storage check of a checker. The metadata is a StorageAttestation.
        StorageAttest,
        // The node of the stake is online. No metadata. A stake without a request for InactiveEpochs
        // epochs has no weight (stake_state.h).
        StakeActive
    };

    enum class IntentStatus : std::uint8_t {
        Accepted,
        Certified,
        Finalized,
        Rejected,
        Expired
    };

    // The requests that the mining state decides; a refused one goes in its batch as MiningRejected
    [[nodiscard]] constexpr bool is_mining_state_operation(IntentOperation operation) noexcept {
        switch (operation) {
        case IntentOperation::StorageRegister:
        case IntentOperation::StorageUnregister:
        case IntentOperation::StorageProof:
        case IntentOperation::StakeDeposit:
        case IntentOperation::StakeExit:
        case IntentOperation::StakeEvidence:
        case IntentOperation::StorageUnits:
        case IntentOperation::StorageAttest:
        case IntentOperation::StakeActive:
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] constexpr bool is_contract_operation(IntentOperation operation) noexcept {
        return operation == IntentOperation::ContractDeploy || operation == IntentOperation::ContractCall
               || operation == IntentOperation::ContractUpgrade;
    }

    struct TransactionIntentV2 {
        std::uint16_t   protocol_version = ProtocolVersion;
        ActorId         network_id;
        ActorId         sender;
        ActorId         receiver;
        ActorId         token;
        std::string     amount;
        IntentOperation operation = IntentOperation::Transfer;
        std::string     metadata_hash;
        std::uint64_t   account_nonce        = 0;
        std::uint64_t   valid_after_height   = 0;
        std::uint64_t   expires_after_height = 0;
        std::string     signature;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       sender,
                       receiver,
                       token,
                       amount,
                       operation,
                       metadata_hash,
                       account_nonce,
                       valid_after_height,
                       expires_after_height,
                       signature)
    };

    struct IntentEnvelope {
        TransactionIntentV2 intent;
        std::string         metadata;

        MSGPACK_DEFINE(intent, metadata)
    };

    struct IntentReceipt {
        std::string    intent_hash;
        IntentStatus   status           = IntentStatus::Accepted;
        std::uint64_t  consensus_height = 0;
        std::uint64_t  dag_section      = 0;
        std::uint32_t  position         = 0;
        ConsensusError error            = ConsensusError::NotReady;

        MSGPACK_DEFINE(intent_hash, status, consensus_height, dag_section, position, error)
    };

    struct MerkleProof {
        std::uint64_t            leaf_index = 0;
        std::uint64_t            leaf_count = 0;
        std::string              leaf_hash;
        std::vector<std::string> siblings;

        MSGPACK_DEFINE(leaf_index, leaf_count, leaf_hash, siblings)
    };

    inline constexpr std::size_t MaximumStateProofLeaves = 4096;

    struct StateEntryProofV1 {
        std::uint16_t            bucket   = 0;
        std::uint32_t            position = 0;
        std::vector<std::string> leaves;
        std::vector<std::string> bucket_roots;

        MSGPACK_DEFINE(bucket, position, leaves, bucket_roots)
    };

    struct EpochBootstrapV1 {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t previous_epoch            = 0;
        std::uint64_t epoch                     = 0;
        std::uint64_t activation_height         = 0;
        std::uint64_t previous_finalized_height = 0;
        std::uint64_t first_dag_section         = 0;
        std::string   previous_section_root;
        std::string   previous_state_commitment;
        std::string   previous_header_hash;
        std::string   validator_set_hash;
        // The block time when the epoch starts: the time of the last block of the previous epoch.
        std::uint64_t start_time_ms = 0;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       previous_epoch,
                       epoch,
                       activation_height,
                       previous_finalized_height,
                       first_dag_section,
                       previous_section_root,
                       previous_state_commitment,
                       previous_header_hash,
                       validator_set_hash,
                       start_time_ms)
    };

    // The last final state of a chain that stopped: more than one third of the weight stayed offline. A
    // node writes it into `consensus/final-state.msgpack` when it stops. A continuation start document
    // carries it, so that the stakes, the proven units, and the mining state go on.
    inline constexpr std::string_view FinalStateFile = "final-state.msgpack";

    struct ContinuationV1 {
        std::string previous_start_document_hash;
        // The header hash of the last final block of the stopped chain.
        std::string previous_final_header_hash;
        // The MessagePack bytes of the MiningState after that block.
        std::string state;

        std::map<ActorId, std::uint64_t> nonces;

        template <typename Packer>
        void msgpack_pack(Packer& packer) const {
            if (nonces.empty())
                msgpack::type::make_define_array(previous_start_document_hash, previous_final_header_hash, state)
                    .msgpack_pack(packer);
            else
                msgpack::type::make_define_array(previous_start_document_hash, previous_final_header_hash, state, nonces)
                    .msgpack_pack(packer);
        }

        void msgpack_unpack(const msgpack::object& object) {
            nonces.clear();
            msgpack::type::make_define_array(previous_start_document_hash, previous_final_header_hash, state, nonces)
                .msgpack_unpack(object);
        }
    };

    // The start of the open consensus of a network. Core contains it, so a node needs no documents.
    // The chain continues: the sections before the activation section stay as they are, and the root
    // of the last of them is the control hash of that history.
    struct StartDocumentV1 {
        std::uint16_t                       protocol_version = ProtocolVersion;
        ActorId                             network_id;
        std::uint64_t                       activation_height      = 1;
        std::uint64_t                       activation_dag_section = 0;
        std::string                         boundary_section_root;
        std::uint64_t                       start_time_ms = 0;
        std::uint64_t                       proposal_timeout_ms = 4'000;
        std::uint64_t                       maximum_timeout_ms  = 30'000;
        std::uint64_t                       maximum_batch_bytes = 16ULL * 1024ULL * 1024ULL;
        SortitionParameters                 sortition;
        StakeParameters                     stake;
        std::string                         seed;
        // The participants of the first two epochs. The weight of each record is the stake it declares in
        // base units, at least the minimum stake. This stake is in the stake state from the start, as a
        // deposit; it is part of the ExC distribution. Later epochs take their participants from the
        // stake state.
        std::vector<ValidatorRecord>        participants;
        std::optional<MiningEmissionPolicy> mining_policy;
        // A continuation start: its participants already have their stake in the continued state, and
        // the weight of each record is that stake. A document without it keeps its old bytes and hash.
        std::optional<ContinuationV1> continuation;

    private:
        // Defined before its callers: clang refuses a deduced return type that is used before its definition
        template <typename... Extra>
        auto fields(const Extra&... extra) const {
            return msgpack::type::make_define_array(protocol_version,
                                                    network_id,
                                                    activation_height,
                                                    activation_dag_section,
                                                    boundary_section_root,
                                                    start_time_ms,
                                                    proposal_timeout_ms,
                                                    maximum_timeout_ms,
                                                    maximum_batch_bytes,
                                                    sortition,
                                                    stake,
                                                    seed,
                                                    participants,
                                                    mining_policy,
                                                    extra...);
        }

    public:
        template <typename Packer>
        void msgpack_pack(Packer& packer) const {
            if (continuation.has_value())
                fields(continuation).msgpack_pack(packer);
            else
                fields().msgpack_pack(packer);
        }

        void msgpack_unpack(const msgpack::object& object) {
            msgpack::type::make_define_array(protocol_version,
                                             network_id,
                                             activation_height,
                                             activation_dag_section,
                                             boundary_section_root,
                                             start_time_ms,
                                             proposal_timeout_ms,
                                             maximum_timeout_ms,
                                             maximum_batch_bytes,
                                             sortition,
                                             stake,
                                             seed,
                                             participants,
                                             mining_policy,
                                             continuation)
                .msgpack_unpack(object);
        }

    };

    struct TransactionInclusionProofV1 {
        std::uint16_t protocol_version = ProtocolVersion;
        ActorId       network_id;
        std::uint64_t epoch  = 0;
        std::uint64_t height = 0;
        std::string   transaction_hash;
        MerkleProof   merkle_proof;
        FinalityProof finality_proof;

        MSGPACK_DEFINE(protocol_version, network_id, epoch, height, transaction_hash, merkle_proof, finality_proof)
    };

    struct EpochStartV1 {
        std::uint16_t protocol_version = ProtocolVersion;
        ValidatorSet  validators;
        // The participants of the next epoch. The state commitment of each block names their hash.
        ValidatorSet     next_validators;
        EpochBootstrapV1 bootstrap;
        // The last block of the previous epoch is final. Not set for the first epoch.
        std::optional<FinalityProof> previous_end;

        MSGPACK_DEFINE(protocol_version, validators, next_validators, bootstrap, previous_end)
    };

    struct BootstrapHistoryPageV1 {
        std::uint16_t                protocol_version = ProtocolVersion;
        ActorId                      network_id;
        std::string                  start_document_hash;
        std::uint64_t                after_epoch = 0;
        std::vector<EpochStartV1>    entries;
        std::optional<std::uint64_t> next_after_epoch;

        MSGPACK_DEFINE(protocol_version, network_id, start_document_hash, after_epoch, entries, next_after_epoch)
    };

    struct ShadowBootstrapResponse {
        std::uint16_t          protocol_version = ProtocolVersion;
        ActorId                network_id;
        BootstrapHistoryPageV1 page;
        std::uint64_t          latest_epoch            = 0;
        std::uint64_t          latest_finalized_height = 0;
        std::string            latest_finalized_header_hash;

        MSGPACK_DEFINE(protocol_version,
                       network_id,
                       page,
                       latest_epoch,
                       latest_finalized_height,
                       latest_finalized_header_hash)
    };

    // A request may ask to stay for longer, but no pool keeps it: a day or so at a height every two seconds
    inline constexpr std::uint64_t MaximumPooledLifetime = 50'000;

    struct IntentPoolLimits {
        std::size_t   maximum_intents        = 16'384;
        std::size_t   maximum_bytes          = 64ULL * 1024ULL * 1024ULL;
        std::size_t   maximum_sender_intents = 64;
        std::uint64_t maximum_nonce_gap      = 64;
        std::size_t   maximum_metadata_bytes = 256ULL * 1024ULL;
    };

    // The request limit for this metadata: MaximumLegacyImportRequestBytes for a legacy token
    // import, otherwise `pool_limit`.
    [[nodiscard]] EXTRACHAIN_EXPORT std::size_t maximum_request_metadata_bytes(IntentOperation  operation,
                                                                               std::string_view metadata,
                                                                               std::size_t      pool_limit);

    class EXTRACHAIN_EXPORT IntentPool {
    public:
        explicit IntentPool(IntentPoolLimits limits = {});

        std::expected<std::string, ConsensusError> submit(const IntentEnvelope& envelope,
                                                          std::string_view      sender_public_key,
                                                          std::uint64_t         committed_nonce,
                                                          std::uint64_t         current_height);
        [[nodiscard]] std::vector<IntentEnvelope>  ready(const std::map<ActorId, std::uint64_t>& committed_nonces,
                                                         std::uint64_t                           current_height,
                                                         std::size_t                             maximum_count,
                                                         std::size_t                             maximum_bytes,
                                                         const std::set<std::string>& excluded = {}) const;
        std::vector<std::string>                   expire(std::uint64_t current_height);
        void                                       erase(const std::vector<std::string>& intent_hashes);

        [[nodiscard]] std::expected<std::uint64_t, ConsensusError> next_nonce(
            const ActorId& sender,
            std::uint64_t  committed_nonce,
            std::uint64_t  certified_nonce = 0) const;
        [[nodiscard]] std::vector<std::string>                     expired_uncommitted(
            std::uint64_t                           height,
            const std::map<ActorId, std::uint64_t>& nonces) const;
        void                      discard_committed(const std::map<ActorId, std::uint64_t>& nonces);
        [[nodiscard]] bool        has_pending_after(const ActorId& sender, std::uint64_t nonce) const;
        // Valid until the pool changes
        [[nodiscard]] const IntentEnvelope* find(const std::string& hash) const;
        // Valid until the pool changes
        [[nodiscard]] std::vector<const IntentEnvelope*> pending_after(const ActorId& sender,
                                                                       std::uint64_t  nonce) const;
        [[nodiscard]] std::size_t size() const noexcept;
        [[nodiscard]] std::size_t bytes() const noexcept;

    private:
        struct Entry {
            IntentEnvelope envelope;
            std::size_t    bytes = 0;
        };

        IntentPoolLimits               limits_;
        std::map<std::string, Entry>   entries_;
        std::map<ActorId, std::size_t> sender_counts_;
        std::size_t                    bytes_ = 0;
    };

    EXTRACHAIN_EXPORT std::expected<std::string, ConsensusError> contract_intent_request_metadata(
        std::string_view metadata);
    EXTRACHAIN_EXPORT std::string intent_metadata_hash(std::string_view metadata,
                                                       IntentOperation  operation = IntentOperation::Transfer);
    EXTRACHAIN_EXPORT std::string intent_signing_payload(const TransactionIntentV2& intent);
    EXTRACHAIN_EXPORT std::string hash_intent(const TransactionIntentV2& intent);
    EXTRACHAIN_EXPORT std::expected<TransactionIntentV2, ConsensusError> make_intent(
        TransactionIntentV2      intent,
        std::string_view         metadata,
        const Actor<KeyPrivate>& sender);
    EXTRACHAIN_EXPORT bool verify_intent(const IntentEnvelope& envelope, std::string_view sender_public_key);
    EXTRACHAIN_EXPORT std::expected<Transaction, ConsensusError> materialize_intent(
        const IntentEnvelope&        envelope,
        std::uint64_t                section,
        std::uint64_t                logical_time,
        const std::set<std::string>& previous_hashes);
    EXTRACHAIN_EXPORT std::expected<IntentEnvelope, ConsensusError> intent_from_transaction(
        const Transaction& transaction);
    // History finalized under an earlier protocol keeps its intents: they verify under the version they signed
    EXTRACHAIN_EXPORT bool verify_materialized_intent(const Transaction& transaction,
                                                      std::string_view   sender_public_key,
                                                      bool               earlier_protocols = false);
    EXTRACHAIN_EXPORT std::string consensus_transaction_hash(const Transaction& transaction);
    // The batch leaf of a refused transfer: a proof of it tells a light client the refusal from a final transfer
    EXTRACHAIN_EXPORT std::string rejected_intent_leaf(std::string_view intent_hash);

    EXTRACHAIN_EXPORT std::string merkle_root(const std::vector<std::string>& values);
    EXTRACHAIN_EXPORT std::expected<MerkleProof, ConsensusError> make_merkle_proof(
        const std::vector<std::string>& values,
        std::size_t                     index);
    struct MerkleTreeResult {
        std::string              root;
        std::vector<MerkleProof> proofs;
    };
    // The reader supplies one value at a time. The optional sink receives each
    // complete subtree for a persistent index; incomplete padding is not emitted.
    using MerkleValueReader = std::function<std::expected<std::string, ConsensusError>(std::uint64_t)>;
    using MerkleNodeSink    = std::function<bool(std::uint64_t, std::uint32_t, std::string_view)>;
    using MerkleNodeReader =
        std::function<std::expected<std::string, ConsensusError>(std::uint64_t, std::uint32_t)>;
    EXTRACHAIN_EXPORT std::expected<MerkleProof, ConsensusError> make_indexed_merkle_proof(
        std::uint64_t           leaves,
        std::uint64_t           index,
        const MerkleNodeReader& reader);
    EXTRACHAIN_EXPORT std::expected<MerkleTreeResult, ConsensusError> build_merkle_tree(
        std::uint64_t                     leaves,
        const MerkleValueReader&          reader,
        const std::vector<std::uint64_t>& targets = { },
        const MerkleNodeSink&             sink    = { });
    EXTRACHAIN_EXPORT bool verify_merkle_proof(std::string_view   value,
                                               const MerkleProof& proof,
                                               std::string_view   expected_root);

    EXTRACHAIN_EXPORT std::string hash_epoch_bootstrap(const EpochBootstrapV1& bootstrap);
    EXTRACHAIN_EXPORT bool        verify_epoch_bootstrap(const EpochBootstrapV1& bootstrap,
                                                         const ValidatorSet&     validators);
    // The bootstrap of the next epoch from the finality proof of the last block of an epoch.
    EXTRACHAIN_EXPORT std::expected<EpochBootstrapV1, ConsensusError> make_epoch_bootstrap(
        const FinalityProof& end,
        const ValidatorSet&  next_validators);
    EXTRACHAIN_EXPORT std::string hash_start_document(const StartDocumentV1& start);
    EXTRACHAIN_EXPORT bool        verify_start_document(const StartDocumentV1& start);
    EXTRACHAIN_EXPORT std::string hash_state_commitment(const StateCommitmentV2& commitment);
    // The hash of protocol 8 and earlier, whose commitment had no next participants. Settlements in the
    // history before the start document use it.
    EXTRACHAIN_EXPORT std::string hash_legacy_state_commitment(const StateCommitmentV2& commitment);
    EXTRACHAIN_EXPORT std::string segmented_state_root(
        std::string_view                                        domain,
        const std::vector<std::pair<std::string, std::string>>& entries);
    EXTRACHAIN_EXPORT std::expected<StateEntryProofV1, ConsensusError> make_state_entry_proof(
        std::string_view                                        domain,
        const std::vector<std::pair<std::string, std::string>>& entries,
        std::string_view                                        key);
    EXTRACHAIN_EXPORT bool verify_state_entry_proof(std::string_view         domain,
                                                    std::string_view         key,
                                                    std::string_view         value,
                                                    const StateEntryProofV1& proof,
                                                    std::string_view         root);

} // namespace ExtraChain::Consensus

MSGPACK_ADD_ENUM(ExtraChain::Consensus::IntentOperation)
MSGPACK_ADD_ENUM(ExtraChain::Consensus::IntentStatus)
