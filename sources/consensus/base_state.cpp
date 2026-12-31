/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/base_state.h"

#include <algorithm>

#include "chain/dag.h"
#include "consensus/mining_policy.h"
#include "consensus/proof_history.h"
#include "consensus/stake_state.h"
#include "network/wire_format.h"
#include "utils/exc_utils.h"
#include "utils/msgpack_limits.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        // The checks of ConsensusEngine::stage_batch against a header that is already final
        bool matches_batch(const SectionBatchData& batch, const Proposal& proposal) {
            const auto& manifest = batch.manifest;
            const auto  hash     = hash_batch_manifest(manifest);
            if (hash != proposal.header.batch_root || hash != hash_batch_manifest(proposal.batch)
                || batch.header_hash != hash_header(proposal.header)
                || manifest.first_section > manifest.last_section
                || manifest.last_section != proposal.header.dag_section
                || batch.sections.size() != manifest.last_section - manifest.first_section + 1
                || manifest.transaction_root != calculate_transaction_root(manifest.transaction_hashes))
                return false;
            std::uint64_t bytes    = 0;
            auto          expected = manifest.first_section;
            for (const auto& [section, content] : batch.sections) {
                if (section != expected++)
                    return false;
                bytes += content.size();
            }
            return bytes == manifest.payload_bytes && calculate_data_root(batch.sections) == manifest.data_root;
        }

        // The one part that no root covers: the network signed its first transaction itself. Nothing else of the
        // section is taken, so nothing else of it can be changed on the way
        std::optional<Transaction> genesis_of(const std::string& bytes, const ActorId& network) {
            WireFormat::Scope canonical(WireFormat::Mode::Canonical);
            const auto        section = Json::deserialize<Section>(bytes);
            if (!section.has_value() || section.value().transactions.size() != 1
                || section.value().control.has_value() || Json::serialize(section.value()) != bytes)
                return std::nullopt;
            const auto& transaction = *section.value().transactions.begin();
            if (transaction.type() != TransactionType::Genesis || transaction.section() != SectionId(0)
                || transaction.sender() != network || transaction.receiver() != network
                || transaction.amount() != 0
                // The old hash joins the time and the note without a mark between them: a digit could move over
                || transaction.timestamp() < 1'000'000'000'000 || transaction.timestamp() >= 10'000'000'000'000
                || !transaction.prev_hashs().empty() || transaction.consensus_intent().has_value()
                || (transaction.hash() != transaction.calculate_hash()
                    && transaction.hash() != transaction.calculate_hash_hex()))
                return std::nullopt;
            return transaction;
        }
    } // namespace

    std::string empty_state_root(std::string_view name) {
        return segmented_state_root(name, {});
    }

    std::string encode_base_state(const BaseStateV1& state) {
        return MessagePack::serialize(state);
    }

    std::expected<BaseStateV1, ConsensusError> decode_base_state(std::string_view bytes) {
        constexpr std::size_t MaximumObjects = 1'048'576;
        constexpr std::size_t MaximumDepth   = 16;
        if (bytes.empty() || bytes.size() > MaximumBaseStateBytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        if (!MessagePack::has_bounded_structure(bytes, MaximumObjects, MaximumObjects, MaximumDepth))
            return std::unexpected(ConsensusError::InvalidProtocol);
        auto state = MessagePack::deserialize<BaseStateV1>(std::string(bytes));
        // One state has one spelling, or a peer could make many of it
        if (!state.has_value() || MessagePack::serialize(state.value()) != bytes)
            return std::unexpected(ConsensusError::InvalidProtocol);
        return std::move(state.value());
    }

    std::expected<CheckedBaseState, ConsensusError> verify_base_state(const BaseStateV1&     state,
                                                                      const StartDocumentV1& document,
                                                                      const EpochStartV1&    before,
                                                                      const EpochStartV1&    start,
                                                                      const GenesisCheck&    signed_by_network) {
        if (state.protocol_version != ProtocolVersion || start.protocol_version != ProtocolVersion
            || state.network_id != document.network_id || start.validators.network_id != document.network_id
            || state.start_document_hash != hash_start_document(document))
            return std::unexpected(ConsensusError::InvalidNetwork);
        if (state.epoch != start.validators.epoch || !start.previous_end.has_value())
            return std::unexpected(ConsensusError::InvalidEpoch);
        if (before.validators.epoch + 1 != start.validators.epoch
            || hash_validator_set(before.next_validators) != hash_validator_set(start.validators))
            return std::unexpected(ConsensusError::InvalidEpoch);
        const auto& end    = start.previous_end.value();
        const auto& last   = end.finalized_proposal;
        const auto& header = last.header;
        // The history proved these; a caller that skipped it must not pass here with a block of its own
        if (header.epoch + 1 != state.epoch || header.height != header.last_height
            || header.state_commitment != hash_state_commitment(last.state)
            || !matches_proof_history_policy(last.state)
            || start.bootstrap.previous_header_hash != hash_header(header)
            || start.bootstrap.previous_finalized_height != header.height
            || start.bootstrap.first_dag_section != header.dag_section + 1
            || last.state.section_root != header.section_root)
            return std::unexpected(ConsensusError::InvalidProof);
        // The catalog of contracts needs their modules and states too, which this version does not carry
        if (last.state.contract_state_root != empty_state_root("contracts")
            || last.state.token_registry_root != empty_state_root("tokens"))
            return std::unexpected(ConsensusError::NotReady);

        const auto accounts = unpack_balances(state.accounts, MaximumBaseStateAccounts);
        if (!accounts.has_value())
            return std::unexpected(ConsensusError::InvalidRoot);
        const auto& [balances, nonces] = accounts.value();
        // The root says nothing of a zero: a list could carry any number of them
        const auto packed = pack_balances(balances, nonces);
        if (!packed.has_value() || packed.value() != state.accounts
            || std::ranges::any_of(balances,
                                   [](const auto& row) {
                                       return row.second == 0;
                                   })
            || std::ranges::any_of(nonces,
                                   [](const auto& row) {
                                       return row.second == 0;
                                   })
            || balance_snapshot_root(balances, nonces) != last.state.account_state_root)
            return std::unexpected(ConsensusError::InvalidRoot);

        constexpr std::size_t MaximumMiningObjects = 1'048'576;
        constexpr std::size_t MaximumMiningDepth   = 32;
        if (!MessagePack::has_bounded_structure(state.mining,
                                                MaximumMiningObjects,
                                                MaximumMiningRegistrations,
                                                MaximumMiningDepth))
            return std::unexpected(ConsensusError::InvalidProtocol);
        auto mining = MessagePack::deserialize<MiningState>(state.mining);
        if (!mining.has_value() || MessagePack::serialize(mining.value()) != state.mining)
            return std::unexpected(ConsensusError::InvalidProtocol);
        const auto root = mining_state_root(mining.value());
        if (root.empty() || root != last.state.mining_state_root || mining.value().network != document.network_id
            || mining.value().section != header.dag_section
            || mining.value().emission_policy_hash != mining_policy_hash(document.mining_policy))
            return std::unexpected(ConsensusError::InvalidRoot);

        // The end of the epoch names the participants of this one. Those of the next one stand in the last start
        // alone, unsigned: a peer could write its own, and this node would stop for good at the end of the epoch
        const auto next =
            derive_next_participants(document, before.validators, before.next_validators, last, mining.value());
        if (!next.has_value() || hash_validator_set(next.value()) != hash_validator_set(start.next_validators))
            return std::unexpected(ConsensusError::InvalidValidatorSet);

        if (!matches_batch(state.last_batch, last))
            return std::unexpected(ConsensusError::InvalidRoot);
        const auto genesis = genesis_of(state.genesis, document.network_id);
        if (!genesis.has_value() || !signed_by_network(genesis.value()))
            return std::unexpected(ConsensusError::InvalidNetwork);

        return CheckedBaseState {
            .balances   = balances,
            .nonces     = nonces,
            .mining     = std::move(mining.value()),
            .last_batch = state.last_batch,
            .genesis    = state.genesis,
            .end        = end,
        };
    }

    bool BaseStateDownload::add(const BaseStateChunk& chunk) {
        if (chunk.size == 0 || chunk.size > MaximumBaseStateBytes || chunk.epoch == 0 || chunk.hash.size() != 64
            || chunk.bytes.empty() || chunk.offset != bytes_.size() || chunk.offset >= chunk.size)
            return false;
        // Each part is whole, but the last one
        if (chunk.bytes.size() != std::min(BaseStateChunkBytes, chunk.size - chunk.offset))
            return false;
        if (bytes_.empty()) {
            epoch_ = chunk.epoch;
            size_  = chunk.size;
            hash_  = chunk.hash;
        } else if (chunk.epoch != epoch_ || chunk.size != size_ || chunk.hash != hash_) {
            return false;
        }
        bytes_ += chunk.bytes;
        return true;
    }

    bool BaseStateDownload::complete() const noexcept {
        return size_ != 0 && bytes_.size() == size_;
    }

    std::uint64_t BaseStateDownload::epoch() const noexcept {
        return epoch_;
    }

    std::uint64_t BaseStateDownload::next_offset() const noexcept {
        return bytes_.size();
    }

    std::optional<std::string> BaseStateDownload::take() {
        if (!complete() || Utils::calculate_hash(bytes_) != hash_)
            return std::nullopt;
        size_ = 0;
        return std::exchange(bytes_, {});
    }
} // namespace ExtraChain::Consensus
