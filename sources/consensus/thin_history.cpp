/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/thin_history.h"

#include <algorithm>
#include <map>
#include <set>

#include "chain/actor.h"
#include "chain/dag.h"
#include "consensus/balance_snapshot.h"
#include "consensus/base_state.h"
#include "consensus/light_client.h"
#include "consensus/mining_policy.h"
#include "consensus/mining_request.h"
#include "consensus/mining_transaction.h"
#include "consensus/stake_state.h"
#include "network/wire_format.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"
#include "utils/msgpack_limits.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        std::uint64_t section_number(const Transaction& transaction) {
            return static_cast<std::uint64_t>(
                std::max<std::int64_t>(0, transaction.section().to_int().value_or(0)));
        }

        std::optional<std::pair<ActorId, std::uint64_t>> request_number(const Transaction& transaction) {
            if (!transaction.consensus_intent().has_value())
                return std::nullopt;
            const auto envelope = intent_from_transaction(transaction);
            return envelope.has_value() ? std::optional(std::pair { envelope.value().intent.sender,
                                                                    envelope.value().intent.account_nonce })
                                        : std::nullopt;
        }

        // An epoch with another type keeps its blocks: this version cannot check it without them
        bool supported(TransactionType type) {
            switch (type) {
            case TransactionType::Regular:
            case TransactionType::StorageRegister:
            case TransactionType::StorageUnregister:
            case TransactionType::StorageProof:
            case TransactionType::MiningSettlement:
            case TransactionType::IntentCancel:
            case TransactionType::ContractRejected:
            case TransactionType::StakeRequest:
            case TransactionType::StakeRelease:
            case TransactionType::TransferRejected:
            case TransactionType::MiningRejected:
                return true;
            default:
                return false;
            }
        }

        // As DagCache counts the types above that stay whole
        bool apply(const Transaction& transaction, AccountBalances& balances) {
            if (transaction.type() == TransactionType::StakeRelease) {
                const auto released = stake_release_deltas(transaction);
                if (!released.has_value())
                    return false;
                for (const auto& [account, amount] : released.value())
                    balances[{ account, ActorId {} }] += amount;
                return true;
            }
            if (!transaction.receiver().is_zero())
                balances[{ transaction.receiver(), transaction.token() }] += transaction.amount();
            if (!transaction.sender().is_zero())
                balances[{ transaction.sender(), transaction.token() }] -= transaction.amount();
            return true;
        }

        bool signed_by_account(const Transaction& transaction, const std::map<ActorId, std::string>& keys) {
            const auto key = keys.find(transaction.sender());
            return key != keys.end() && verify_materialized_intent(transaction, Utils::to_base64(key->second));
        }

        std::expected<Actor<KeyPublic>, ConsensusError> account_of(const ActorId& id, const std::string& key) {
            PublicKey raw {};
            if (key.size() != raw.size())
                return std::unexpected(ConsensusError::InvalidSignature);
            std::ranges::copy(key, raw.begin());
            Actor<KeyPublic> actor;
            actor.set_id(id);
            actor.set_type(ActorType::User);
            actor.set_public_key(raw);
            if (!actor.has_valid_id())
                return std::unexpected(ConsensusError::InvalidSignature);
            return actor;
        }

        // The proofs of the sample period are applied to its state once more: every reward of it was earned
        std::expected<void, ConsensusError> check_sample(const ThinEpochV1&                    record,
                                                         std::uint64_t                         period,
                                                         const std::map<ActorId, std::string>& keys,
                                                         const LightClientVerifier&            verifier) {
            const auto& settlement = record.sample.back();
            if (settlement.type() != TransactionType::MiningSettlement
                || section_number(settlement) < record.first_section
                || section_number(settlement) > record.last_section)
                return std::unexpected(ConsensusError::InvalidProof);
            const auto paid   = verify_mining_settlement_transaction(settlement, record.network_id, verifier);
            const auto stored = decode_mining_settlement_transaction(settlement);
            if (!paid.has_value())
                return std::unexpected(paid.error());
            if (!stored.has_value() || stored.value().witness.epoch.epoch != period)
                return std::unexpected(ConsensusError::InvalidProof);
            const auto& ended = stored.value().witness.epoch;
            auto        again = ended;
            for (auto& [_, dataset] : again.datasets)
                dataset.accepted.clear();
            for (std::size_t index = 0; index + 1 < record.sample.size(); ++index) {
                const auto& proof    = record.sample[index];
                const auto  envelope = intent_from_transaction(proof);
                if (proof.type() != TransactionType::StorageProof || !envelope.has_value()
                    || !signed_by_account(proof, keys))
                    return std::unexpected(ConsensusError::InvalidSignature);
                const auto  request = decode_mining_request(envelope.value());
                const auto* submission =
                    request.has_value() ? std::get_if<MiningProofSubmission>(&request.value()) : nullptr;
                if (submission == nullptr || submission->epoch != period)
                    return std::unexpected(ConsensusError::InvalidProof);
                const auto accepted =
                    accept_mining_proof(again, proof.sender(), section_number(proof), submission->proof);
                if (!accepted.has_value())
                    return std::unexpected(accepted.error());
            }
            const bool same =
                std::ranges::equal(again.datasets, ended.datasets, [](const auto& left, const auto& right) {
                    return left.second.accepted == right.second.accepted;
                });
            return same ? std::expected<void, ConsensusError> {} : std::unexpected(ConsensusError::InvalidProof);
        }

        bool within_emission(const StartDocumentV1& document,
                             std::uint64_t          time_ms,
                             const BigNumberFloat&  rewarded) {
            if (!document.mining_policy.has_value())
                return rewarded == 0;
            const auto& policy = document.mining_policy.value();
            const auto  first  = document.start_time_ms / std::max<std::uint64_t>(policy.epoch_ms, 1);
            const auto  last   = time_ms / std::max<std::uint64_t>(policy.epoch_ms, 1);
            const auto  before = mining_policy_remaining(policy, first);
            const auto  after  = mining_policy_remaining(policy, last + 1);
            if (!before.has_value() || !after.has_value() || after.value() > before.value())
                return false;
            const auto units = before.value() - after.value();
            const auto allowed =
                BigNumberFloat::create(fmt::format("{}.{:08}", units / NativeCoinUnits, units % NativeCoinUnits));
            return allowed.has_value() && !(rewarded > allowed.value());
        }
    } // namespace

    std::expected<ThinState, ConsensusError> thin_state_before(const std::vector<ThinEpochV1>& records,
                                                               AccountBalances                 balances,
                                                               AccountNonces                   nonces) {
        if (records.empty())
            return std::unexpected(ConsensusError::InvalidHeight);
        AccountBalances moved;
        for (const auto& record : records) {
            const auto sums = unpack_balances(record.sums, MaximumBaseStateAccounts);
            if (!sums.has_value())
                return std::unexpected(ConsensusError::InvalidRoot);
            for (const auto& [key, amount] : sums.value().first)
                moved[key] += amount;
            for (const auto& [account, _] : sums.value().second)
                nonces.erase(account);
            for (const auto& transaction : record.transactions)
                if (!apply(transaction, moved))
                    return std::unexpected(ConsensusError::InvalidIntent);
        }
        for (const auto& [key, amount] : moved)
            balances[key] -= amount;
        std::erase_if(balances, [](const auto& entry) {
            return entry.second == 0;
        });
        return ThinState { .section  = records.front().first_section - 1,
                           .balances = std::move(balances),
                           .nonces   = std::move(nonces) };
    }

    bool only_summed(const Transaction& transaction) {
        switch (transaction.type()) {
        case TransactionType::StorageProof:
        case TransactionType::MiningSettlement:
        case TransactionType::IntentCancel:
        case TransactionType::ContractRejected:
        case TransactionType::TransferRejected:
        case TransactionType::MiningRejected:
            return true;
        case TransactionType::StakeRequest: {
            const auto envelope = intent_from_transaction(transaction);
            return envelope.has_value()
                   && (envelope.value().intent.operation == IntentOperation::StakeActive
                       || envelope.value().intent.operation == IntentOperation::StorageAttest);
        }
        default:
            return false;
        }
    }

    std::uint64_t thin_group(std::uint64_t epoch) {
        return epoch == 0 ? 0 : (epoch - 1) / ThinSampleEpochs;
    }

    std::uint64_t thin_sample_period(const StartDocumentV1& document,
                                     const EpochStartV1&    group,
                                     const EpochStartV1&    after) {
        if (!document.mining_policy.has_value() || !after.previous_end.has_value())
            return UINT64_MAX;
        const auto  length = std::max<std::uint64_t>(document.mining_policy.value().epoch_ms, 1);
        const auto& last   = after.previous_end.value().finalized_proposal.header;
        const auto  begin  = group.previous_end.has_value()
                                 ? group.previous_end.value().finalized_proposal.header.logical_time
                                 : document.start_time_ms;
        // A period is settled some periods after it began: the last ones of the group end in the next group
        constexpr std::uint64_t Tail   = 4;
        const auto              first  = begin / length + 1;
        const auto              beyond = last.logical_time / length;
        if (beyond <= first + Tail)
            return UINT64_MAX;
        const auto hash = Utils::calculate_hash("thin sample" + hash_header(last));
        return first + std::stoull(hash.substr(0, 15), nullptr, 16) % (beyond - Tail - first);
    }

    std::expected<ThinEpochV1, ConsensusError> make_thin_epoch(const StartDocumentV1&   document,
                                                               const EpochStartV1&      start,
                                                               std::uint64_t            first_section,
                                                               std::uint64_t            sample_period,
                                                               const ThinSectionReader& read_section,
                                                               const ThinKeyReader&     read_key) {
        if (!start.previous_end.has_value() || start.validators.epoch < 2)
            return std::unexpected(ConsensusError::InvalidEpoch);
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        const auto&       last = start.previous_end.value().finalized_proposal;
        ThinEpochV1       record { .network_id          = document.network_id,
                                   .start_document_hash = hash_start_document(document),
                                   .epoch               = start.validators.epoch - 1,
                                   .first_section       = first_section,
                                   .last_section        = last.header.dag_section };
        if (record.first_section > record.last_section)
            return std::unexpected(ConsensusError::InvalidHeight);
        if (last.state.contract_state_root != empty_state_root("contracts")
            || last.state.token_registry_root != empty_state_root("tokens"))
            return std::unexpected(ConsensusError::NotReady);

        AccountBalances            rewards;
        AccountNonces              numbers;
        std::string                hashes;
        std::set<ActorId>          signers;
        std::optional<Transaction> settlement;
        const auto                 remember = [&](const Transaction& transaction) {
            const auto number = request_number(transaction);
            if (number.has_value()) {
                auto& known = numbers[number.value().first];
                known       = std::max(known, number.value().second);
            }
            return number.has_value() ? number.value().second : 0;
        };
        for (auto section = record.first_section; section <= record.last_section; ++section) {
            const auto stored = read_section(section);
            if (!stored.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            std::vector<std::pair<std::uint64_t, Transaction>> kept;
            for (const auto& transaction : stored.value().transactions) {
                if (!supported(transaction.type()))
                    return std::unexpected(ConsensusError::NotReady);
                const auto number = remember(transaction);
                if (!only_summed(transaction)) {
                    if (!is_system_record(transaction.type()))
                        signers.insert(transaction.sender());
                    kept.emplace_back(number, transaction);
                    continue;
                }
                ++record.summed;
                hashes += transaction.hash();
                // The hash of all, a megabyte at a time
                if (hashes.size() > 1024 * 1024)
                    hashes = Utils::calculate_hash(hashes);
                if (transaction.type() != TransactionType::MiningSettlement)
                    continue;
                const auto deltas = mining_settlement_deltas(transaction);
                if (!deltas.has_value())
                    return std::unexpected(deltas.error());
                for (const auto& [account, amount] : *deltas.value())
                    rewards[{ account, ActorId {} }] += amount;
                if (sample_period != UINT64_MAX) {
                    const auto settled = decode_mining_settlement_transaction(transaction);
                    if (settled.has_value() && settled.value().witness.epoch.epoch == sample_period)
                        settlement = transaction;
                }
            }
            std::ranges::stable_sort(kept, {}, [](const auto& entry) {
                return entry.first;
            });
            for (auto& [_, transaction] : kept)
                record.transactions.push_back(std::move(transaction));
        }
        record.summed_hash = Utils::calculate_hash(hashes);
        std::erase_if(rewards, [](const auto& entry) {
            return entry.second == 0;
        });

        if (settlement.has_value()) {
            const auto  settled = decode_mining_settlement_transaction(settlement.value());
            const auto& period  = settled.value().witness.epoch;
            // The window of the proofs can begin in the epoch before
            for (auto section = period.proof_first_section; section <= period.proof_last_section; ++section) {
                const auto stored = read_section(section);
                if (!stored.has_value())
                    return std::unexpected(ConsensusError::DataUnavailable);
                for (const auto& transaction : stored.value().transactions) {
                    if (transaction.type() != TransactionType::StorageProof)
                        continue;
                    const auto  envelope = intent_from_transaction(transaction);
                    const auto  request  = envelope.has_value() ? decode_mining_request(envelope.value())
                                                                : std::unexpected(envelope.error());
                    const auto* submission =
                        request.has_value() ? std::get_if<MiningProofSubmission>(&request.value()) : nullptr;
                    if (submission == nullptr || submission->epoch != sample_period)
                        continue;
                    signers.insert(transaction.sender());
                    record.sample.push_back(transaction);
                }
            }
            record.sample.push_back(settlement.value());
        }
        for (const auto& signer : signers) {
            const auto key = read_key(signer);
            if (!key.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            record.keys.emplace_back(signer, key.value());
        }
        const auto sums = pack_balances(rewards, numbers);
        if (!sums.has_value())
            return std::unexpected(ConsensusError::InvalidRoot);
        record.sums = sums.value();
        return record;
    }

    std::expected<void, ConsensusError> follow_thin_epoch(ThinState&                 state,
                                                          const ThinEpochV1&         record,
                                                          const StartDocumentV1&     document,
                                                          const EpochStartV1&        start,
                                                          std::uint64_t              sample_period,
                                                          const LightClientVerifier& verifier) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        if (record.protocol_version != ProtocolVersion || record.network_id != document.network_id
            || record.start_document_hash != hash_start_document(document))
            return std::unexpected(ConsensusError::InvalidNetwork);
        if (!start.previous_end.has_value() || start.validators.epoch != record.epoch + 1)
            return std::unexpected(ConsensusError::InvalidEpoch);
        const auto& last = start.previous_end.value().finalized_proposal;
        if (last.header.epoch != record.epoch || last.header.height != last.header.last_height
            || last.header.state_commitment != hash_state_commitment(last.state))
            return std::unexpected(ConsensusError::InvalidProof);
        if (record.first_section != state.section + 1 || record.last_section != last.header.dag_section
            || record.first_section > record.last_section)
            return std::unexpected(ConsensusError::InvalidHeight);

        // Each key belongs to its account, once, and nobody else is listed
        std::map<ActorId, std::string> keys;
        std::set<ActorId>              signers;
        for (const auto& [id, key] : record.keys) {
            if (!keys.empty() && !(keys.rbegin()->first < id))
                return std::unexpected(ConsensusError::InvalidSignature);
            if (const auto account = account_of(id, key); !account.has_value())
                return std::unexpected(account.error());
            keys.emplace(id, key);
        }

        const auto sums = unpack_balances(record.sums, MaximumBaseStateAccounts);
        if (!sums.has_value())
            return std::unexpected(ConsensusError::InvalidRoot);
        const auto& [rewards, numbers] = sums.value();
        const auto packed              = pack_balances(rewards, numbers);
        if (!packed.has_value() || packed.value() != record.sums)
            return std::unexpected(ConsensusError::InvalidRoot);

        auto next = state;
        for (const auto& [key, amount] : rewards) {
            // A sum that takes something away would hide a transfer that is not in the record
            if (!key.second.is_zero() || !(amount > 0))
                return std::unexpected(ConsensusError::InvalidRoot);
            next.balances[key] += amount;
            next.rewarded += amount;
        }
        if (!within_emission(document, last.header.logical_time, next.rewarded))
            return std::unexpected(ConsensusError::InvalidPolicy);

        std::uint64_t section = record.first_section;
        for (const auto& transaction : record.transactions) {
            const auto at = section_number(transaction);
            if (at < section || at > record.last_section)
                return std::unexpected(ConsensusError::InvalidHeight);
            section = at;
            if (!supported(transaction.type()) || only_summed(transaction))
                return std::unexpected(ConsensusError::InvalidIntent);
            if (is_system_record(transaction.type())) {
                // The stakes that go back: no account signs them, and the root below knows their sum
                if (transaction.type() != TransactionType::StakeRelease
                    || transaction.hash() != transaction.calculate_hash())
                    return std::unexpected(ConsensusError::InvalidIntent);
            } else {
                const auto number = request_number(transaction);
                if (!number.has_value() || number.value().first != transaction.sender()
                    || transaction.hash() != transaction.calculate_hash() || !signed_by_account(transaction, keys))
                    return std::unexpected(ConsensusError::InvalidSignature);
                auto& known = next.nonces[transaction.sender()];
                if (number.value().second <= known)
                    return std::unexpected(ConsensusError::InvalidNonce);
                known = number.value().second;
                signers.insert(transaction.sender());
            }
            if (transaction.amount() < 0 || !apply(transaction, next.balances))
                return std::unexpected(ConsensusError::InvalidIntent);
        }
        for (const auto& [account, number] : numbers) {
            auto& known = next.nonces[account];
            if (number < known || number == 0)
                return std::unexpected(ConsensusError::InvalidNonce);
            known = number;
        }
        std::erase_if(next.balances, [](const auto& entry) {
            return entry.second == 0;
        });
        if (std::ranges::any_of(next.balances, [](const auto& entry) {
                return entry.second < 0;
            }))
            return std::unexpected(ConsensusError::InvalidRoot);
        if (balance_snapshot_root(next.balances, next.nonces) != last.state.account_state_root)
            return std::unexpected(ConsensusError::InvalidRoot);

        if (!record.sample.empty()) {
            for (const auto& transaction : record.sample)
                if (transaction.type() == TransactionType::StorageProof)
                    signers.insert(transaction.sender());
            const auto earned = check_sample(record, sample_period, keys, verifier);
            if (!earned.has_value())
                return earned;
            ++next.samples;
        }
        if (signers.size() != keys.size())
            return std::unexpected(ConsensusError::InvalidSignature);
        next.section = record.last_section;
        next.transactions += record.transactions.size();
        next.summed += record.summed;
        state = std::move(next);
        return {};
    }

    std::string thin_record_name(std::uint64_t epoch) {
        return fmt::format("epoch-{}.thin", epoch);
    }

    std::expected<std::string, ConsensusError> encode_thin_epoch(const ThinEpochV1& record) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        auto              bytes = MessagePack::serialize(record);
        if (bytes.size() > MaximumThinEpochBytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        return bytes;
    }

    std::expected<ThinEpochV1, ConsensusError> decode_thin_epoch(std::string_view bytes) {
        constexpr std::size_t MaximumObjects = 16'777'216;
        constexpr std::size_t MaximumDepth   = 16;
        if (bytes.empty() || bytes.size() > MaximumThinEpochBytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        if (!MessagePack::has_bounded_structure(bytes, MaximumObjects, MaximumObjects, MaximumDepth))
            return std::unexpected(ConsensusError::InvalidProtocol);
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        auto              record = MessagePack::deserialize<ThinEpochV1>(std::string(bytes));
        // One record has one spelling
        if (!record.has_value() || MessagePack::serialize(record.value()) != bytes)
            return std::unexpected(ConsensusError::InvalidProtocol);
        return std::move(record.value());
    }
} // namespace ExtraChain::Consensus
