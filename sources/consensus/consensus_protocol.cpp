/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/consensus_protocol.h"
#include "consensus/proof_history.h"
#include "consensus/state_root_cache.h"

#include <sodium.h>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <limits>
#include <queue>
#include <set>
#include <tuple>

#include "chain/transaction.h"
#include "contracts/contract_transaction.h"
#include "consensus/mining_replay.h"
#include "consensus/validator_set.h"
#include "core/byte_array.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view IntentMetadataDomain = "EXC_INTENT_METADATA_V2";
        constexpr std::string_view IntentDomain         = "EXC_TRANSACTION_INTENT_V2";
        constexpr std::string_view MerkleLeafDomain     = "EXC_SHADOW_TRANSACTION_LEAF_V2";
        constexpr std::string_view MerkleNodeDomain     = "EXC_SHADOW_TRANSACTION_NODE_V2";
        constexpr std::string_view EpochBootstrapDomain = "EXC_EPOCH_BOOTSTRAP_V2";
        constexpr std::string_view StartDocumentDomain  = "EXC_CONSENSUS_START_V1";
        constexpr std::string_view StateDomain          = "EXC_STATE_COMMITMENT_V2";
        constexpr std::string_view StateKeyDomain       = "EXC_STATE_KEY_V1";
        constexpr std::string_view StateLeafDomain      = "EXC_STATE_LEAF_V1";
        constexpr std::string_view StateBucketDomain    = "EXC_STATE_BUCKET_V1";
        constexpr std::string_view StateRootDomain      = "EXC_SEGMENTED_STATE_ROOT_V1";
        constexpr std::uint64_t    MaximumStoredHeight =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

        template <typename T>
        std::string domain_hash(std::string_view domain, const T& value) {
            return Utils::calculate_hash(std::string(domain) + MessagePack::serialize(value),
                                         Utils::HashAlgorithm::Blake3);
        }

        std::string merkle_leaf(std::string_view value) {
            return Utils::calculate_hash(std::string(MerkleLeafDomain) + std::string(value),
                                         Utils::HashAlgorithm::Blake3);
        }

        std::string merkle_parent(std::string_view left, std::string_view right) {
            return Utils::calculate_hash(std::string(MerkleNodeDomain) + std::string(left) + std::string(right),
                                         Utils::HashAlgorithm::Blake3);
        }

        std::vector<std::string> next_merkle_level(const std::vector<std::string>& level) {
            std::vector<std::string> next;
            next.reserve((level.size() + 1) / 2);
            for (std::size_t index = 0; index < level.size(); index += 2) {
                const auto& right = index + 1 < level.size() ? level[index + 1] : level[index];
                next.push_back(merkle_parent(level[index], right));
            }
            return next;
        }

        bool valid_amount(std::string_view amount) {
            if (amount.empty() || amount.size() > 128 || amount.front() == '-' || amount.front() == '+'
                || amount.front() == '.' || amount.back() == '.') {
                return false;
            }
            const auto decimal = amount.find('.');
            if (decimal != std::string_view::npos && amount.find('.', decimal + 1) != std::string_view::npos) {
                return false;
            }
            const auto integer_digits = decimal == std::string_view::npos ? amount.size() : decimal;
            if (integer_digits > 1 && amount.front() == '0') {
                return false;
            }
            return std::ranges::all_of(amount, [](char value) {
                return value == '.' || (value >= '0' && value <= '9');
            });
        }

        bool valid_operation(IntentOperation operation) {
            switch (operation) {
            case IntentOperation::Transfer:
            case IntentOperation::ContractDeploy:
            case IntentOperation::ContractCall:
            case IntentOperation::ContractUpgrade:
            case IntentOperation::TokenMigration:
            case IntentOperation::StorageRegister:
            case IntentOperation::StorageUnregister:
            case IntentOperation::StorageProof:
            case IntentOperation::Cancel:
            case IntentOperation::StakeDeposit:
            case IntentOperation::StakeExit:
            case IntentOperation::StakeEvidence:
            case IntentOperation::StorageUnits:
            case IntentOperation::StorageAttest:
            case IntentOperation::StakeActive:
                return true;
            case IntentOperation::EpochChange:
                return false;
            }
            return false;
        }

        // A deposit burns native coins and has no receiver. The other stake requests move nothing and
        // go to the network.
        bool valid_stake_shape(const TransactionIntentV2& intent) {
            switch (intent.operation) {
            case IntentOperation::StakeDeposit:
                return intent.receiver.is_zero() && intent.token.is_zero();
            case IntentOperation::StakeExit:
            case IntentOperation::StakeEvidence:
            case IntentOperation::StorageUnits:
            case IntentOperation::StorageAttest:
            case IntentOperation::StakeActive:
                return intent.receiver == intent.network_id && intent.token.is_zero() && intent.amount == "0";
            default:
                return !intent.receiver.is_zero();
            }
        }

        bool valid_cancel(const TransactionIntentV2& intent, std::string_view metadata) {
            return intent.operation != IntentOperation::Cancel
                   || (intent.receiver == intent.sender && intent.token.is_zero() && intent.amount == "0"
                       && metadata.empty());
        }

        bool positive_amount(std::string_view amount) {
            return valid_amount(amount) && std::ranges::any_of(amount, [](char value) {
                       return value >= '1' && value <= '9';
                   });
        }

        std::optional<TransactionType> transaction_type(IntentOperation operation) {
            switch (operation) {
            case IntentOperation::Transfer:
                return TransactionType::Regular;
            case IntentOperation::ContractDeploy:
                return TransactionType::ContractDeploy;
            case IntentOperation::ContractCall:
                return TransactionType::ContractCall;
            case IntentOperation::ContractUpgrade:
                return TransactionType::ContractUpgrade;
            case IntentOperation::TokenMigration:
                return TransactionType::TokenMigration;
            case IntentOperation::EpochChange:
                return TransactionType::EpochChange;
            case IntentOperation::StorageRegister:
                return TransactionType::StorageRegister;
            case IntentOperation::StorageUnregister:
                return TransactionType::StorageUnregister;
            case IntentOperation::StorageProof:
                return TransactionType::StorageProof;
            case IntentOperation::Cancel:
                return TransactionType::IntentCancel;
            case IntentOperation::StakeDeposit:
                return TransactionType::Burn;
            case IntentOperation::StakeExit:
            case IntentOperation::StakeEvidence:
            case IntentOperation::StorageUnits:
            case IntentOperation::StorageAttest:
            case IntentOperation::StakeActive:
                return TransactionType::StakeRequest;
            }
            return std::nullopt;
        }

    } // namespace

    std::expected<std::string, ConsensusError> contract_intent_request_metadata(std::string_view metadata) {
        if (metadata.size() > MaximumContractMetadataBytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        auto parsed = Json::deserialize<ContractTransactionData>(metadata);
        if (!parsed.has_value() || parsed.value().schema != 4)
            return std::unexpected(ConsensusError::InvalidIntent);
        auto& input = parsed.value();
        // The committee orders the calls: it writes the state that a call continues.
        input.previous_state_hash.clear();
        input.revision = 1;
        input.sequence = 0;
        input.state_hash.clear();
        input.effects_hash.clear();
        input.effects_base64.clear();
        input.checkpoint          = false;
        input.checkpoint_revision = 0;
        input.checkpoint_state_base64.reset();
        input.transitions.clear();
        if (input.requested_inputs.has_value())
            input.verified_inputs = input.requested_inputs.value();
        input.requested_inputs.reset();
        const auto request = Json::serialize(input);
        const auto maximum = input.method == "import_legacy" && input.legacy_migration.has_value()
                                 ? MaximumLegacyImportRequestBytes
                                 : IntentPoolLimits {}.maximum_metadata_bytes;
        if (request.size() > maximum)
            return std::unexpected(ConsensusError::DataTooLarge);
        return request;
    }

    std::size_t maximum_request_metadata_bytes(IntentOperation  operation,
                                               std::string_view metadata,
                                               std::size_t      pool_limit) {
        if (operation != IntentOperation::ContractCall || metadata.size() <= pool_limit
            || metadata.size() > MaximumLegacyImportRequestBytes) {
            return pool_limit;
        }
        const auto request = Json::deserialize<ContractTransactionData>(metadata);
        return request.has_value() && request->method == "import_legacy" && request->legacy_migration.has_value()
                   ? MaximumLegacyImportRequestBytes
                   : pool_limit;
    }

    std::string intent_metadata_hash(std::string_view metadata, IntentOperation operation) {
        std::string request;
        if (is_contract_operation(operation)) {
            const auto parsed = contract_intent_request_metadata(metadata);
            if (!parsed.has_value())
                return {};
            request  = parsed.value();
            metadata = request;
        }
        return Utils::calculate_hash(std::string(IntentMetadataDomain) + std::string(metadata),
                                     Utils::HashAlgorithm::Blake3);
    }

    std::string intent_signing_payload(const TransactionIntentV2& intent) {
        return std::string(IntentDomain)
               + MessagePack::serialize(std::tuple { intent.protocol_version,
                                                     intent.network_id,
                                                     intent.sender,
                                                     intent.receiver,
                                                     intent.token,
                                                     intent.amount,
                                                     intent.operation,
                                                     intent.metadata_hash,
                                                     intent.account_nonce,
                                                     intent.valid_after_height,
                                                     intent.expires_after_height });
    }

    std::string hash_intent(const TransactionIntentV2& intent) {
        return Utils::calculate_hash(intent_signing_payload(intent), Utils::HashAlgorithm::Blake3);
    }

    std::expected<TransactionIntentV2, ConsensusError> make_intent(TransactionIntentV2      intent,
                                                                   std::string_view         metadata,
                                                                   const Actor<KeyPrivate>& sender) {
        if (intent.protocol_version != ProtocolVersion || intent.network_id.is_zero() || sender.empty()
            || intent.sender != sender.id() || !valid_amount(intent.amount) || !valid_operation(intent.operation)
            || !valid_cancel(intent, metadata) || !valid_stake_shape(intent)
            || ((intent.operation == IntentOperation::Transfer
                 || intent.operation == IntentOperation::StakeDeposit)
                && !positive_amount(intent.amount))
            || intent.account_nonce == 0 || intent.account_nonce > MaximumStoredHeight
            || intent.valid_after_height > MaximumStoredHeight || intent.expires_after_height > MaximumStoredHeight
            || intent.expires_after_height <= intent.valid_after_height) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        intent.metadata_hash = intent_metadata_hash(metadata, intent.operation);
        if (intent.metadata_hash.empty())
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto signature = sign_payload(sender.key(), intent_signing_payload(intent));
        if (!signature.has_value()) {
            return std::unexpected(signature.error());
        }
        intent.signature = signature.value();
        return intent;
    }

    // The hash of a request leaves its signature out, and base64 has several spellings of the same bytes: a copy
    // of a request spelled differently was another request for the store of a validator
    static bool canonical_signature(const std::string& signature) {
        const auto decoded = Utils::from_base64(signature);
        return decoded.has_value() && decoded.value().size() == crypto_sign_BYTES
               && Utils::to_base64(decoded.value()) == signature;
    }

    static bool verify_intent_of(const IntentEnvelope& envelope,
                                 std::string_view      sender_public_key,
                                 bool                  earlier_protocols) {
        const auto& intent = envelope.intent;
        // The signed payload carries the version, so an earlier one cannot pass for the current one
        const bool version = intent.protocol_version == ProtocolVersion
                             || (earlier_protocols && intent.protocol_version != 0
                                 && intent.protocol_version < ProtocolVersion);
        // An epoch change of the committee era stays valid in the history it is part of.
        const bool operation = valid_operation(intent.operation)
                               || (earlier_protocols && intent.operation == IntentOperation::EpochChange);
        return version && !intent.network_id.is_zero() && key_names_actor(sender_public_key, intent.sender)
               && valid_stake_shape(intent) && valid_amount(intent.amount) && operation
               && valid_cancel(intent, envelope.metadata)
               && ((intent.operation != IntentOperation::Transfer
                    && intent.operation != IntentOperation::StakeDeposit)
                   || positive_amount(intent.amount))
               && intent.account_nonce != 0 && intent.expires_after_height > intent.valid_after_height
               && intent.account_nonce <= MaximumStoredHeight && intent.valid_after_height <= MaximumStoredHeight
               && intent.expires_after_height <= MaximumStoredHeight && !intent.metadata_hash.empty()
               && intent.metadata_hash == intent_metadata_hash(envelope.metadata, intent.operation)
               && (earlier_protocols
                   || (canonical_signature(intent.signature) && Utils::is_utf8(envelope.metadata)))
               && verify_payload(std::string(sender_public_key), intent_signing_payload(intent), intent.signature);
    }

    bool verify_intent(const IntentEnvelope& envelope, std::string_view sender_public_key) {
        return verify_intent_of(envelope, sender_public_key, false);
    }

    std::expected<Transaction, ConsensusError> materialize_intent(const IntentEnvelope&        envelope,
                                                                  std::uint64_t                section,
                                                                  std::uint64_t                logical_time,
                                                                  const std::set<std::string>& previous_hashes) {
        const auto type      = transaction_type(envelope.intent.operation);
        const auto amount    = BigNumberFloat::create(envelope.intent.amount);
        const auto signature = ByteArray::fromBase64(envelope.intent.signature);
        if (!type.has_value() || !amount.has_value() || !signature.has_value()
            || signature.value().size() != crypto_sign_BYTES) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }

        Transaction transaction;
        transaction.set_type(type.value());
        transaction.set_sender(envelope.intent.sender);
        transaction.set_receiver(envelope.intent.receiver);
        transaction.set_token(envelope.intent.token);
        transaction.set_amount(amount.value());
        transaction.set_section(SectionId(section));
        transaction.set_timestamp(logical_time);
        transaction.set_meta(envelope.metadata);
        transaction.set_prev_hashs(previous_hashes);
        // The metadata is already the transaction's meta. A second copy inside the encoded intent
        // doubled every storage proof in batches, packs and relays; the signed hash still binds it.
        auto carried = envelope;
        carried.metadata.clear();
        transaction.set_consensus_intent(Utils::to_base64(MessagePack::serialize(carried)),
                                         signature.value().toArray<crypto_sign_BYTES>());
        transaction.update_hash();
        return transaction;
    }

    std::expected<IntentEnvelope, ConsensusError> intent_from_transaction(const Transaction& transaction) {
        if (!transaction.consensus_intent().has_value()) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        const auto bytes = Utils::from_base64(transaction.consensus_intent().value());
        if (!bytes.has_value()) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        auto envelope = MessagePack::deserialize<IntentEnvelope>(bytes.value());
        if (!envelope.has_value()) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        // Older transactions carry the metadata in both places.
        if (envelope.value().metadata.empty())
            envelope.value().metadata = transaction.meta().value_or("");
        return envelope.value();
    }

    bool verify_materialized_intent(const Transaction& transaction,
                                    std::string_view   sender_public_key,
                                    bool               earlier_protocols) {
        const auto envelope = intent_from_transaction(transaction);
        if (!envelope.has_value() || !verify_intent_of(envelope.value(), sender_public_key, earlier_protocols)) {
            return false;
        }
        const auto type      = transaction_type(envelope.value().intent.operation);
        const auto amount    = BigNumberFloat::create(envelope.value().intent.amount);
        const auto signature = ByteArray::fromBase64(envelope.value().intent.signature);
        return type.has_value() && amount.has_value() && signature.has_value()
               && signature.value().size() == crypto_sign_BYTES
               && (transaction.type() == type.value()
                   || (transaction.type() == TransactionType::ContractRejected
                       && is_contract_operation(envelope.value().intent.operation))
                   || (transaction.type() == TransactionType::TransferRejected
                       && envelope.value().intent.operation == IntentOperation::Transfer)
                   || (transaction.type() == TransactionType::MiningRejected
                       && is_mining_state_operation(envelope.value().intent.operation)))
               && transaction.sender() == envelope.value().intent.sender
               && transaction.receiver() == envelope.value().intent.receiver
               && transaction.token() == envelope.value().intent.token && transaction.amount() == amount.value()
               && transaction.meta().value_or("") == envelope.value().metadata
               && transaction.signature() == signature.value().toArray<crypto_sign_BYTES>();
    }

    std::string consensus_transaction_hash(const Transaction& transaction) {
        const auto envelope = intent_from_transaction(transaction);
        if (!envelope.has_value()) {
            return transaction.hash();
        }
        const auto hash = hash_intent(envelope.value().intent);
        return is_rejection(transaction.type()) ? rejected_intent_leaf(hash) : hash;
    }

    std::string rejected_intent_leaf(std::string_view intent_hash) {
        return Utils::calculate_hash("extrachain-rejected-intent:" + std::string(intent_hash),
                                     Utils::HashAlgorithm::Blake3);
    }

    IntentPool::IntentPool(IntentPoolLimits limits)
        : limits_(limits) {
    }

    std::expected<std::string, ConsensusError> IntentPool::submit(const IntentEnvelope& envelope,
                                                                  std::string_view      sender_public_key,
                                                                  std::uint64_t         committed_nonce,
                                                                  std::uint64_t         current_height) {
        if (!verify_intent(envelope, sender_public_key)) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        const auto& intent = envelope.intent;
        if (current_height > intent.expires_after_height) {
            return std::unexpected(ConsensusError::IntentExpired);
        }
        if (intent.account_nonce <= committed_nonce
            || intent.account_nonce - committed_nonce > limits_.maximum_nonce_gap) {
            return std::unexpected(ConsensusError::InvalidNonce);
        }
        if (envelope.metadata.size() > maximum_request_metadata_bytes(intent.operation,
                                                                      envelope.metadata,
                                                                      limits_.maximum_metadata_bytes)) {
            return std::unexpected(ConsensusError::DataTooLarge);
        }
        const auto hash = hash_intent(intent);
        if (entries_.contains(hash)) {
            return std::unexpected(ConsensusError::DuplicateIntent);
        }
        // Free requests that never expire, or wait for a nonce that never comes, filled every pool for good
        if (intent.expires_after_height - current_height > MaximumPooledLifetime
            && intent.expires_after_height > current_height) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        if (entries_.size() >= limits_.maximum_intents - limits_.maximum_intents / 4) {
            std::uint64_t before = 0;
            for (const auto& [_, entry] : entries_)
                before += entry.envelope.intent.sender == intent.sender
                          && entry.envelope.intent.account_nonce > committed_nonce
                          && entry.envelope.intent.account_nonce < intent.account_nonce;
            if (before < intent.account_nonce - committed_nonce - 1)
                return std::unexpected(ConsensusError::PoolFull);
        }
        const auto bytes        = MessagePack::serialize(envelope).size();
        const auto sender_count = sender_counts_.contains(intent.sender) ? sender_counts_.at(intent.sender) : 0;
        if (entries_.size() >= limits_.maximum_intents || sender_count >= limits_.maximum_sender_intents
            || bytes > limits_.maximum_bytes - std::min(bytes_, limits_.maximum_bytes)) {
            return std::unexpected(ConsensusError::PoolFull);
        }
        entries_.emplace(hash, Entry { .envelope = envelope, .bytes = bytes });
        ++sender_counts_[intent.sender];
        bytes_ += bytes;
        return hash;
    }

    std::expected<std::uint64_t, ConsensusError> IntentPool::next_nonce(const ActorId& sender,
                                                                        std::uint64_t  committed_nonce,
                                                                        std::uint64_t  certified_nonce) const {
        std::set<std::uint64_t> used;
        for (const auto& [_, entry] : entries_)
            if (entry.envelope.intent.sender == sender)
                used.insert(entry.envelope.intent.account_nonce);
        for (std::uint64_t offset = 1; offset <= limits_.maximum_nonce_gap; ++offset) {
            if (offset > UINT64_MAX - committed_nonce)
                return std::unexpected(ConsensusError::InvalidNonce);
            const auto nonce = committed_nonce + offset;
            if (nonce > certified_nonce && !used.contains(nonce))
                return nonce;
        }
        return std::unexpected(ConsensusError::PoolFull);
    }

    void IntentPool::discard_committed(const std::map<ActorId, std::uint64_t>& nonces) {
        std::vector<std::string> obsolete;
        for (const auto& [hash, entry] : entries_) {
            const auto found = nonces.find(entry.envelope.intent.sender);
            if (found != nonces.end() && entry.envelope.intent.account_nonce <= found->second)
                obsolete.push_back(hash);
        }
        erase(obsolete);
    }

    std::vector<std::string> IntentPool::expired_uncommitted(
        std::uint64_t                           height,
        const std::map<ActorId, std::uint64_t>& nonces) const {
        std::vector<std::string> result;
        for (const auto& [hash, entry] : entries_) {
            const auto& intent = entry.envelope.intent;
            const auto  found  = nonces.find(intent.sender);
            if (intent.expires_after_height < height
                && (found == nonces.end() || intent.account_nonce > found->second))
                result.push_back(hash);
        }
        return result;
    }

    bool IntentPool::has_pending_after(const ActorId& sender, std::uint64_t nonce) const {
        return std::ranges::any_of(entries_, [&](const auto& entry) {
            const auto& intent = entry.second.envelope.intent;
            return intent.sender == sender && intent.account_nonce > nonce;
        });
    }

    std::vector<const IntentEnvelope*> IntentPool::pending_after(const ActorId& sender, std::uint64_t nonce) const {
        std::vector<const IntentEnvelope*> result;
        for (const auto& [_, entry] : entries_) {
            const auto& intent = entry.envelope.intent;
            if (intent.sender == sender && intent.account_nonce > nonce)
                result.push_back(&entry.envelope);
        }
        return result;
    }

    std::vector<IntentEnvelope> IntentPool::ready(const std::map<ActorId, std::uint64_t>& committed_nonces,
                                                  std::uint64_t                           current_height,
                                                  std::size_t                             maximum_count,
                                                  std::size_t                             maximum_bytes,
                                                  const std::set<std::string>&            excluded) const {
        using SenderQueue = std::map<std::uint64_t, const Entry*>;
        std::map<ActorId, SenderQueue> by_sender;
        for (const auto& [_, entry] : entries_) {
            const auto& intent = entry.envelope.intent;
            if (current_height < intent.valid_after_height || current_height > intent.expires_after_height) {
                continue;
            }
            by_sender[intent.sender].emplace(intent.account_nonce, &entry);
        }

        struct Candidate {
            std::string   hash;
            ActorId       sender;
            std::uint64_t nonce = 0;
            const Entry*  entry = nullptr;
        };
        const auto later = [](const Candidate& left, const Candidate& right) {
            return left.hash > right.hash;
        };
        std::priority_queue<Candidate, std::vector<Candidate>, decltype(later)> candidates(later);
        for (const auto& [sender, queue] : by_sender) {
            const auto committed = committed_nonces.contains(sender) ? committed_nonces.at(sender) : 0;
            const auto next      = committed + 1;
            const auto found     = queue.find(next);
            if (found != queue.end()) {
                candidates.push(Candidate { .hash   = hash_intent(found->second->envelope.intent),
                                            .sender = sender,
                                            .nonce  = next,
                                            .entry  = found->second });
            }
        }

        std::vector<IntentEnvelope> result;
        const auto                  can_bundle = [](IntentOperation operation) {
            return operation == IntentOperation::Transfer || operation == IntentOperation::StorageRegister
                   || operation == IntentOperation::StorageUnregister || operation == IntentOperation::StorageProof
                   || operation == IntentOperation::Cancel || operation == IntentOperation::StakeDeposit
                   || operation == IntentOperation::StakeExit || operation == IntentOperation::StakeEvidence
                   || operation == IntentOperation::StorageUnits || operation == IntentOperation::StorageAttest
                   || operation == IntentOperation::StakeActive || is_contract_operation(operation);
        };
        std::size_t                    selected_bytes     = 0;
        bool                           contract_selected  = false;
        bool                           migration_selected = false;
        std::map<ActorId, std::size_t> contract_requests;
        while (!candidates.empty() && result.size() < maximum_count) {
            auto candidate = candidates.top();
            candidates.pop();
            if (excluded.contains(candidate.hash))
                continue;
            if (candidate.entry->bytes > maximum_bytes - std::min(selected_bytes, maximum_bytes)) {
                continue;
            }
            const auto& intent    = candidate.entry->envelope.intent;
            const bool  contract  = is_contract_operation(intent.operation);
            const bool  migration = intent.operation == IntentOperation::TokenMigration;
            // A migration plan reads the applied state of its target contract.
            if ((contract
                 && (migration_selected || contract_requests[candidate.sender] >= MaximumSenderContractRequests))
                || (migration && (migration_selected || contract_selected))) {
                continue;
            }
            result.push_back(candidate.entry->envelope);
            selected_bytes += candidate.entry->bytes;
            if (contract) {
                contract_selected = true;
                ++contract_requests[candidate.sender];
            }
            migration_selected = migration_selected || migration;
            if (can_bundle(intent.operation) && candidate.nonce < std::numeric_limits<std::uint64_t>::max()) {
                const auto& queue = by_sender.at(candidate.sender);
                const auto  next  = queue.find(candidate.nonce + 1);
                if (next != queue.end() && can_bundle(next->second->envelope.intent.operation)) {
                    candidates.push(Candidate { .hash   = hash_intent(next->second->envelope.intent),
                                                .sender = candidate.sender,
                                                .nonce  = candidate.nonce + 1,
                                                .entry  = next->second });
                }
            }
        }
        return result;
    }

    std::vector<std::string> IntentPool::expire(std::uint64_t current_height) {
        std::vector<std::string> expired;
        for (auto iterator = entries_.begin(); iterator != entries_.end();) {
            if (iterator->second.envelope.intent.expires_after_height >= current_height) {
                ++iterator;
                continue;
            }
            expired.push_back(iterator->first);
            bytes_ -= iterator->second.bytes;
            const auto sender = iterator->second.envelope.intent.sender;
            if (--sender_counts_[sender] == 0) {
                sender_counts_.erase(sender);
            }
            iterator = entries_.erase(iterator);
        }
        return expired;
    }

    void IntentPool::erase(const std::vector<std::string>& intent_hashes) {
        for (const auto& hash : intent_hashes) {
            const auto found = entries_.find(hash);
            if (found == entries_.end()) {
                continue;
            }
            bytes_ -= found->second.bytes;
            const auto sender = found->second.envelope.intent.sender;
            if (--sender_counts_[sender] == 0) {
                sender_counts_.erase(sender);
            }
            entries_.erase(found);
        }
    }

    const IntentEnvelope* IntentPool::find(const std::string& hash) const {
        const auto found = entries_.find(hash);
        return found == entries_.end() ? nullptr : &found->second.envelope;
    }

    std::size_t IntentPool::size() const noexcept {
        return entries_.size();
    }

    std::size_t IntentPool::bytes() const noexcept {
        return bytes_;
    }

    std::string merkle_root(const std::vector<std::string>& values) {
        return calculate_transaction_root(values);
    }

    std::optional<std::string> storage_proof_leaf(const Transaction& transaction) {
        if (transaction.type() != TransactionType::StorageProof || !transaction.consensus_intent().has_value())
            return std::nullopt;
        return fmt::format("EXC_STORAGE_PROOF_HISTORY_V1:{}:{}", transaction.section().to_string(), transaction.hash());
    }

    std::uint32_t configured_proof_samples([[maybe_unused]] std::uint64_t consensus_epoch) {
#ifdef EXTRACHAIN_EXPERIMENTAL_PROOF_ROOT
        if (consensus_epoch >= EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH)
            return EXTRACHAIN_PROOF_SAMPLES;
#endif
        return 0;
    }

    namespace {
        std::string proof_history_root(const ProofHistory& history) {
            if (history.count == 0)
                return merkle_root({});

            auto remaining = history.count;
            auto level     = std::countr_zero(remaining);
            auto position  = history.peaks.size() - 1;
            auto root      = history.peaks[position];
            // Odd nodes duplicate themselves at each level, just as in the transaction tree.
            while ((remaining &= remaining - 1) != 0) {
                const auto next_level = std::countr_zero(remaining);
                while (level < next_level) {
                    root = merkle_parent(root, root);
                    ++level;
                }
                root  = merkle_parent(history.peaks[--position], root);
                level = next_level + 1;
            }
            return root;
        }
    } // namespace

    bool valid_proof_history(const ProofHistory& history) {
        if (history.samples == 0)
            return history.count == 0 && history.peaks.empty() && history.root.empty();
        const auto valid_hash = [](std::string_view hash) {
            return hash.size() == 64 && std::ranges::all_of(hash, [](char value) {
                       return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
                   });
        };
        return history.samples <= MaximumProofSamples && history.count <= MaximumProofLeaves
               && history.peaks.size() == static_cast<std::size_t>(std::popcount(history.count))
               && std::ranges::all_of(history.peaks, valid_hash) && history.root == proof_history_root(history);
    }

    bool matches_proof_history_policy(const StateCommitmentV2& state) {
        return state.proof_history.samples == configured_proof_samples(state.epoch)
               && valid_proof_history(state.proof_history);
    }

    std::expected<ProofHistory, ConsensusError> extend_proof_history(const ProofHistory&          previous,
                                                                    std::uint32_t                samples,
                                                                    std::span<const std::string> leaves) {
        if (!valid_proof_history(previous) || samples == 0 || samples > MaximumProofSamples
            || (previous.samples != 0 && previous.samples != samples)
            || leaves.size() > MaximumProofLeaves - previous.count)
            return std::unexpected(ConsensusError::InvalidProof);
        auto next    = previous;
        next.samples = samples;
        for (const auto& leaf : leaves) {
            auto current = merkle_leaf(leaf);
            for (auto bits = next.count; (bits & 1) != 0; bits >>= 1) {
                current = merkle_parent(next.peaks.back(), current);
                next.peaks.pop_back();
            }
            next.peaks.push_back(std::move(current));
            ++next.count;
        }
        next.root = proof_history_root(next);
        return next;
    }

    std::expected<MerkleProof, ConsensusError> make_merkle_proof(const std::vector<std::string>& values,
                                                                 std::size_t                     index) {
        if (values.empty() || index >= values.size()) {
            return std::unexpected(ConsensusError::InvalidProof);
        }
        MerkleProof proof {
            .leaf_index = index,
            .leaf_count = values.size(),
            .leaf_hash  = merkle_leaf(values[index]),
        };
        std::vector<std::string> level;
        level.reserve(values.size());
        std::ranges::transform(values, std::back_inserter(level), merkle_leaf);
        auto position = index;
        while (level.size() > 1) {
            auto sibling = position % 2 == 0 ? position + 1 : position - 1;
            if (sibling >= level.size()) {
                sibling = position;
            }
            proof.siblings.push_back(level[sibling]);
            level = next_merkle_level(level);
            position /= 2;
        }
        return proof;
    }

    std::expected<MerkleTreeResult, ConsensusError> build_merkle_tree(std::uint64_t                     leaves,
                                                                      const MerkleValueReader&          reader,
                                                                      const std::vector<std::uint64_t>& targets,
                                                                      const MerkleNodeSink&             sink) {
        if (leaves == 0 || leaves > (std::uint64_t(1) << 32) || !reader || targets.size() > 16
            || std::set<std::uint64_t>(targets.begin(), targets.end()).size() != targets.size()
            || std::ranges::any_of(targets, [leaves](auto index) {
                   return index >= leaves;
               }))
            return std::unexpected(ConsensusError::InvalidProof);
        struct TreeNode {
            std::string   hash;
            std::uint64_t begin;
            std::uint64_t count;
            std::uint32_t height;
        };
        MerkleTreeResult result;
        for (auto target : targets)
            result.proofs.push_back(MerkleProof { .leaf_index = target, .leaf_count = leaves });
        std::array<std::optional<TreeNode>, 33> frontier;
        bool                                    stored = true;
        const auto                              emit   = [&](const TreeNode& node) {
            if (sink && node.count == (std::uint64_t(1) << node.height))
                stored = stored && sink(node.begin, node.height, node.hash);
        };
        const auto join = [&](const TreeNode& left, const TreeNode& right, bool duplicate) {
            for (auto& proof : result.proofs) {
                if (proof.leaf_index >= left.begin && proof.leaf_index - left.begin < left.count)
                    proof.siblings.push_back(right.hash);
                else if (!duplicate && proof.leaf_index >= right.begin
                         && proof.leaf_index - right.begin < right.count)
                    proof.siblings.push_back(left.hash);
            }
            TreeNode parent { merkle_parent(left.hash, right.hash),
                              left.begin,
                              duplicate ? left.count : left.count + right.count,
                              left.height + 1 };
            emit(parent);
            return parent;
        };
        for (std::uint64_t index = 0; index < leaves; ++index) {
            const auto value = reader(index);
            if (!value.has_value())
                return std::unexpected(value.error());
            if (value.value().size() > 1024 * 1024)
                return std::unexpected(ConsensusError::DataTooLarge);
            TreeNode current { merkle_leaf(value.value()), index, 1, 0 };
            emit(current);
            for (auto& proof : result.proofs)
                if (proof.leaf_index == index)
                    proof.leaf_hash = current.hash;
            while (frontier[current.height].has_value()) {
                const auto height = current.height;
                current           = join(frontier[height].value(), current, false);
                frontier[height].reset();
            }
            if (!stored)
                return std::unexpected(ConsensusError::StorageFailure);
            frontier[current.height] = std::move(current);
        }
        std::optional<TreeNode> root;
        for (std::uint32_t height = 0; height < frontier.size(); ++height) {
            if (!frontier[height].has_value())
                continue;
            if (!root.has_value())
                root = std::move(frontier[height].value());
            else {
                while (root.value().height < height)
                    root = join(root.value(), root.value(), true);
                root = join(frontier[height].value(), root.value(), false);
            }
        }
        if (!stored || !root.has_value())
            return std::unexpected(ConsensusError::StorageFailure);
        result.root = root.value().hash;
        return result;
    }

    std::expected<MerkleProof, ConsensusError> make_indexed_merkle_proof(std::uint64_t           leaves,
                                                                         std::uint64_t           index,
                                                                         const MerkleNodeReader& reader) {
        if (leaves == 0 || leaves > (std::uint64_t(1) << 32) || index >= leaves || !reader)
            return std::unexpected(ConsensusError::InvalidProof);
        const auto subtree = [&](auto&&        self,
                                 std::uint64_t begin,
                                 std::uint32_t height) -> std::expected<std::string, ConsensusError> {
            if (begin + (std::uint64_t(1) << height) <= leaves) {
                const auto hash = reader(begin, height);
                if (!hash.has_value())
                    return std::unexpected(hash.error());
                if (hash.value().size() != 64 || !std::ranges::all_of(hash.value(), [](char value) {
                        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
                    }))
                    return std::unexpected(ConsensusError::InvalidProof);
                return hash;
            }
            const auto left = self(self, begin, height - 1);
            if (!left.has_value())
                return std::unexpected(left.error());
            const auto right_begin = begin + (std::uint64_t(1) << (height - 1));
            const auto right       = right_begin < leaves ? self(self, right_begin, height - 1) : left;
            if (!right.has_value())
                return std::unexpected(right.error());
            return merkle_parent(left.value(), right.value());
        };
        auto leaf = subtree(subtree, index, 0);
        if (!leaf.has_value())
            return std::unexpected(leaf.error());
        MerkleProof   result { .leaf_index = index, .leaf_count = leaves, .leaf_hash = leaf.value() };
        auto          current  = leaf.value();
        auto          position = index;
        std::uint32_t height   = 0;
        for (auto width = leaves; width > 1; width = width / 2 + width % 2, position /= 2, ++height) {
            const auto sibling_position = position ^ 1;
            const auto sibling = sibling_position < width ? subtree(subtree, sibling_position << height, height)
                                                          : std::expected<std::string, ConsensusError>(current);
            if (!sibling.has_value())
                return std::unexpected(sibling.error());
            result.siblings.push_back(sibling.value());
            current = position % 2 == 0 ? merkle_parent(current, sibling.value())
                                        : merkle_parent(sibling.value(), current);
        }
        return result;
    }

    bool verify_merkle_proof(std::string_view value, const MerkleProof& proof, std::string_view expected_root) {
        if (proof.leaf_count == 0 || proof.leaf_index >= proof.leaf_count || proof.siblings.size() > 64
            || expected_root.size() != 64 || proof.leaf_hash.size() != 64
            || std::ranges::any_of(proof.siblings, [](const auto& hash) { return hash.size() != 64; })
            || proof.leaf_hash != merkle_leaf(value)) {
            return false;
        }
        auto        hash          = proof.leaf_hash;
        auto        position      = proof.leaf_index;
        auto        width         = proof.leaf_count;
        std::size_t sibling_index = 0;
        while (width > 1) {
            if (sibling_index >= proof.siblings.size()) {
                return false;
            }
            if (position % 2 == 0 && position + 1 == width && proof.siblings[sibling_index] != hash)
                return false;
            hash = position % 2 == 0 ? merkle_parent(hash, proof.siblings[sibling_index])
                                     : merkle_parent(proof.siblings[sibling_index], hash);
            position /= 2;
            width = width / 2 + width % 2;
            ++sibling_index;
        }
        return sibling_index == proof.siblings.size() && hash == expected_root;
    }

    std::expected<EpochBootstrapV1, ConsensusError> make_epoch_bootstrap(const FinalityProof& end,
                                                                         const ValidatorSet&  next_validators) {
        const auto& last = end.finalized_proposal;
        if (last.header.last_height != last.header.height
            || last.batch.last_section == std::numeric_limits<std::uint64_t>::max()
            || last.header.height == std::numeric_limits<std::uint64_t>::max()
            || next_validators.network_id != last.header.network_id
            || next_validators.epoch != last.header.epoch + 1
            || last.state.next_validator_set_hash != hash_validator_set(next_validators)) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        return EpochBootstrapV1 {
            .network_id                = last.header.network_id,
            .previous_epoch            = last.header.epoch,
            .epoch                     = next_validators.epoch,
            .activation_height         = last.header.height + 1,
            .previous_finalized_height = last.header.height,
            .first_dag_section         = last.batch.last_section + 1,
            .previous_section_root     = last.header.section_root,
            .previous_state_commitment = last.header.state_commitment,
            .previous_header_hash      = hash_header(last.header),
            .validator_set_hash        = hash_validator_set(next_validators),
            .start_time_ms             = last.header.logical_time,
        };
    }

    std::string hash_epoch_bootstrap(const EpochBootstrapV1& bootstrap) {
        return domain_hash(EpochBootstrapDomain, bootstrap);
    }

    bool verify_epoch_bootstrap(const EpochBootstrapV1& bootstrap, const ValidatorSet& validators) {
        // The first epoch starts from the start document: no block comes before it, and a network
        // that starts at its first section has no section before it either.
        const bool first    = bootstrap.previous_epoch == 0;
        const bool previous = first ? bootstrap.previous_state_commitment.empty()
                                          && bootstrap.previous_header_hash.empty()
                                          && (bootstrap.first_dag_section == 0)
                                                 == bootstrap.previous_section_root.empty()
                                    : bootstrap.first_dag_section != 0 && !bootstrap.previous_section_root.empty()
                                          && !bootstrap.previous_state_commitment.empty()
                                          && !bootstrap.previous_header_hash.empty();
        return bootstrap.protocol_version == ProtocolVersion && !bootstrap.network_id.is_zero()
               && bootstrap.epoch == bootstrap.previous_epoch + 1 && previous
               && bootstrap.previous_finalized_height < bootstrap.activation_height
               && bootstrap.activation_height - bootstrap.previous_finalized_height == 1
               && validators.protocol_version == ProtocolVersion && validators.network_id == bootstrap.network_id
               && validators.epoch == bootstrap.epoch
               && bootstrap.validator_set_hash == hash_validator_set(validators);
    }

    std::string hash_start_document(const StartDocumentV1& start) {
        return domain_hash(StartDocumentDomain, start);
    }

    bool verify_start_document(const StartDocumentV1& start) {
        const auto& sortition = start.sortition;
        const auto& stake     = start.stake;
        if (start.protocol_version != ProtocolVersion || start.network_id.is_zero() || start.activation_height == 0
            || start.activation_dag_section < ShadowSectionInterval
            || start.activation_dag_section % ShadowSectionInterval != 0 || start.boundary_section_root.empty()
            || start.seed.size() != 64 || start.proposal_timeout_ms == 0
            || start.maximum_timeout_ms < start.proposal_timeout_ms || start.maximum_batch_bytes == 0
            || start.maximum_batch_bytes > MaximumShadowBatchBytes || sortition.expected_seats == 0
            || sortition.proposal_seats == 0 || 2 * sortition.quorum_seats <= sortition.expected_seats
            || sortition.quorum_seats > sortition.expected_seats || stake.epoch_duration_ms == 0
            || stake.penalty_basis_points > 10'000 || stake.storage_factor == 0
            || !valid_committee_size(start.participants.size())
            || (start.mining_policy.has_value()
                && !mining_policy_total(start.mining_policy.value()).has_value())) {
            return false;
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        if (!safe_rotation_weights(start.participants,
                                   sortition.expected_seats,
                                   sortition.quorum_seats,
                                   NativeCoinUnits))
            return false;
        // Apply the same binding and key uniqueness rules during discovery as during activation.
        auto voters = start.participants;
        for (auto& voter : voters) {
            if (voter.weight < stake.minimum_stake_units)
                return false;
            voter.weight /= NativeCoinUnits;
        }
        const bool records = ValidatorSetView::create(make_validator_set(start.network_id,
                                                                         1,
                                                                         std::move(voters),
                                                                         start.seed,
                                                                         sortition,
                                                                         stake.epoch_duration_ms))
                                 .has_value();
#else
        std::set<ActorId> actors;
        const bool        records = std::ranges::all_of(start.participants, [&](const ValidatorRecord& record) {
            return record.weight >= std::max<std::uint64_t>(stake.minimum_stake_units, 1)
                   && actors.insert(record.actor_id).second && verify_validator_record(record, start.network_id);
        });
#endif
        return records && (!start.continuation.has_value() || continued_mining_state(start).has_value());
    }

    std::string hash_state_commitment(const StateCommitmentV2& commitment) {
        return domain_hash(StateDomain, commitment);
    }

    std::string hash_legacy_state_commitment(const StateCommitmentV2& commitment) {
        return domain_hash(StateDomain,
                           std::tuple { commitment.protocol_version,
                                        commitment.network_id,
                                        commitment.epoch,
                                        commitment.height,
                                        commitment.previous_state_commitment,
                                        commitment.section_root,
                                        commitment.account_state_root,
                                        commitment.contract_state_root,
                                        commitment.token_registry_root,
                                        commitment.mining_state_root,
                                        commitment.validator_set_hash });
    }

    namespace {
        using StateBuckets = std::array<std::vector<std::pair<std::string, std::string>>, 256>;

        std::optional<std::uint16_t> state_bucket(std::string_view domain, std::string_view key) {
            if (domain.empty() || key.empty())
                return std::nullopt;
            const auto   hash = domain_hash(StateKeyDomain, std::tuple { std::string(domain), std::string(key) });
            unsigned int bucket = 0;
            const auto   parsed = std::from_chars(hash.data(), hash.data() + 2, bucket, 16);
            if (parsed.ec != std::errc {} || parsed.ptr != hash.data() + 2)
                return std::nullopt;
            return static_cast<std::uint16_t>(bucket);
        }

        std::optional<StateBuckets> state_buckets(
            std::string_view                                        domain,
            const std::vector<std::pair<std::string, std::string>>& entries) {
            if (domain.empty())
                return std::nullopt;
            StateBuckets buckets;
            for (const auto& entry : entries) {
                const auto index = state_bucket(domain, entry.first);
                if (!index.has_value())
                    return std::nullopt;
                buckets[index.value()].push_back(entry);
            }
            for (auto& bucket : buckets) {
                std::ranges::sort(bucket);
                if (std::adjacent_find(bucket.begin(),
                                       bucket.end(),
                                       [](const auto& left, const auto& right) {
                                           return left.first == right.first;
                                       })
                    != bucket.end())
                    return std::nullopt;
            }
            return buckets;
        }

        std::vector<std::string> state_leaves(std::string_view                                        domain,
                                              const std::vector<std::pair<std::string, std::string>>& entries) {
            std::vector<std::string> leaves;
            leaves.reserve(entries.size());
            for (const auto& [key, value] : entries)
                leaves.push_back(domain_hash(StateLeafDomain, std::tuple { std::string(domain), key, value }));
            return leaves;
        }

        bool state_hash_shape(std::string_view hash) {
            return hash.size() == 64 && std::ranges::all_of(hash, [](char value) {
                       return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
                   });
        }
    } // namespace

    std::string segmented_state_root(std::string_view                                        domain,
                                     const std::vector<std::pair<std::string, std::string>>& entries) {
        const auto buckets = state_buckets(domain, entries);
        if (!buckets.has_value())
            return {};
        std::vector<std::string> roots;
        roots.reserve(256);
        for (std::size_t index = 0; index < 256; ++index)
            roots.push_back(domain_hash(StateBucketDomain,
                                        std::tuple { std::string(domain),
                                                     index,
                                                     state_leaves(domain, buckets.value()[index]) }));
        return domain_hash(StateRootDomain, std::tuple { std::string(domain), roots });
    }

    StateRootCache::StateRootCache(std::string domain)
        : domain_(std::move(domain)) {
        randombytes_buf(secret_.data(), secret_.size());
    }

    StateRootCache::Mark StateRootCache::mark(const std::string& text) const {
        static_assert(sizeof(Mark) == crypto_shorthash_siphashx24_BYTES
                      && std::tuple_size_v<decltype(secret_)> == crypto_shorthash_siphashx24_KEYBYTES);
        Mark result {};
        crypto_shorthash_siphashx24(reinterpret_cast<unsigned char*>(result.data()),
                                    reinterpret_cast<const unsigned char*>(text.data()),
                                    text.size(),
                                    secret_.data());
        return result;
    }

    std::string StateRootCache::root(const std::vector<std::pair<std::string, std::string>>& entries) {
        std::lock_guard       lock(mutex_);
        std::array<bool, 256> changed {};
        const bool            first = generation_ == 0;
        // The marks of a state that is gone take no more room than the ones of this state
        if (++generation_ == 0 || entries_.size() > 2 * entries.size() + 1024) {
            entries_.clear();
            generation_ = 1;
        }
        std::array<std::uint32_t, 256> counts {};
        std::vector<const Entry*>      ordered;
        ordered.reserve(entries.size());
        entries_.reserve(entries.size());
        const std::string* previous = nullptr;
        for (const auto& [key, value] : entries) {
            // The caller keeps its entries in a map. Any other order, and two keys with one mark, take the long
            // way
            if (previous != nullptr && !(*previous < key)) {
                generation_ = 0;
                entries_.clear();
                return segmented_state_root(domain_, entries);
            }
            previous               = &key;
            const auto value_mark  = mark(value);
            auto [place, inserted] = entries_.try_emplace(mark(key));
            auto& entry            = place->second;
            if (inserted) {
                const auto bucket = state_bucket(domain_, key);
                if (!bucket.has_value()) {
                    generation_ = 0;
                    entries_.clear();
                    return {};
                }
                entry.bucket = static_cast<std::uint8_t>(bucket.value());
            } else if (entry.generation == generation_) {
                generation_ = 0;
                entries_.clear();
                return segmented_state_root(domain_, entries);
            }
            // One that was away for a block is back: its bucket was hashed without it
            if (inserted || entry.value != value_mark || entry.generation + 1 != generation_)
                changed[entry.bucket] = true;
            if (inserted || entry.value != value_mark) {
                const auto leaf = domain_hash(StateLeafDomain, std::tuple { domain_, key, value });
                sodium_hex2bin(entry.leaf.data(),
                               entry.leaf.size(),
                               leaf.data(),
                               leaf.size(),
                               nullptr,
                               nullptr,
                               nullptr);
                entry.value = value_mark;
            }
            entry.generation = generation_;
            ++counts[entry.bucket];
            ordered.push_back(&entry);
        }
        std::array<std::vector<std::string>, 256> leaves;
        for (std::size_t index = 0; index < 256; ++index) {
            changed[index] = changed[index] || first || generation_ == 1 || counts[index] != counts_[index];
            if (changed[index])
                leaves[index].reserve(counts[index]);
        }
        counts_ = counts;
        for (const auto* entry : ordered) {
            if (!changed[entry->bucket])
                continue;
            std::array<char, 65> text {};
            sodium_bin2hex(text.data(), text.size(), entry->leaf.data(), entry->leaf.size());
            leaves[entry->bucket].emplace_back(text.data(), 64);
        }
        std::vector<std::string> roots;
        roots.reserve(256);
        for (std::size_t index = 0; index < 256; ++index) {
            if (changed[index])
                buckets_[index] =
                    domain_hash(StateBucketDomain, std::tuple { domain_, index, std::move(leaves[index]) });
            roots.push_back(buckets_[index]);
        }
        return domain_hash(StateRootDomain, std::tuple { domain_, roots });
    }

    std::expected<StateEntryProofV1, ConsensusError> make_state_entry_proof(
        std::string_view                                        domain,
        const std::vector<std::pair<std::string, std::string>>& entries,
        std::string_view                                        key) {
        const auto selected = state_bucket(domain, key);
        const auto buckets  = state_buckets(domain, entries);
        if (!selected.has_value() || !buckets.has_value())
            return std::unexpected(ConsensusError::InvalidProof);
        const auto& bucket = buckets.value()[selected.value()];
        const auto  found  = std::ranges::find(bucket, key, &std::pair<std::string, std::string>::first);
        if (found == bucket.end() || bucket.size() > MaximumStateProofLeaves)
            return std::unexpected(ConsensusError::DataUnavailable);
        StateEntryProofV1 proof {
            .bucket   = selected.value(),
            .position = static_cast<std::uint32_t>(found - bucket.begin()),
            .leaves   = state_leaves(domain, bucket),
        };
        proof.bucket_roots.reserve(256);
        for (std::size_t index = 0; index < 256; ++index)
            proof.bucket_roots.push_back(domain_hash(StateBucketDomain,
                                                     std::tuple { std::string(domain),
                                                                  index,
                                                                  state_leaves(domain, buckets.value()[index]) }));
        return proof;
    }

    bool verify_state_entry_proof(std::string_view         domain,
                                  std::string_view         key,
                                  std::string_view         value,
                                  const StateEntryProofV1& proof,
                                  std::string_view         root) {
        const auto bucket = state_bucket(domain, key);
        if (!bucket.has_value() || proof.bucket != bucket.value() || proof.bucket_roots.size() != 256
            || proof.leaves.empty() || proof.leaves.size() > MaximumStateProofLeaves
            || proof.position >= proof.leaves.size() || !state_hash_shape(root)
            || !std::ranges::all_of(proof.leaves, state_hash_shape)
            || !std::ranges::all_of(proof.bucket_roots, state_hash_shape))
            return false;
        const auto leaf =
            domain_hash(StateLeafDomain, std::tuple { std::string(domain), std::string(key), std::string(value) });
        return proof.leaves[proof.position] == leaf
               && proof.bucket_roots[proof.bucket]
                      == domain_hash(StateBucketDomain,
                                     std::tuple { std::string(domain),
                                                  static_cast<std::size_t>(proof.bucket),
                                                  proof.leaves })
               && domain_hash(StateRootDomain, std::tuple { std::string(domain), proof.bucket_roots }) == root;
    }

} // namespace ExtraChain::Consensus
