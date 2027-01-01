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
#include "consensus/proof_history.h"
#include "consensus/stake_state.h"
#include "network/wire_format.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"
#include "utils/msgpack_limits.h"
#include "utils/serialization.h"

#include <variant>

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
            // The wallet shows a refused transfer; it moved nothing
            if (is_rejection(transaction.type()))
                return true;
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

        // The accounts that a settlement paid for their proofs, in the order of their ids
        std::vector<std::string> proven_in(const MiningEpochState& period) {
            std::set<std::string> accounts;
            for (const auto& [_, dataset] : period.datasets)
                accounts.insert(dataset.accepted.begin(), dataset.accepted.end());
            return { accounts.begin(), accounts.end() };
        }

        const MiningProofSubmission* submission_of(const Transaction&            proof,
                                                   std::optional<MiningRequest>& request) {
            const auto envelope = intent_from_transaction(proof);
            if (proof.type() != TransactionType::StorageProof || !envelope.has_value())
                return nullptr;
            auto decoded = decode_mining_request(envelope.value());
            if (!decoded.has_value())
                return nullptr;
            request = std::move(decoded.value());
            return std::get_if<MiningProofSubmission>(&request.value());
        }

        bool compatible_proof_history(const Proposal& last) {
            const auto& history = last.state.proof_history;
            return history.samples == configured_proof_samples(last.header.epoch) && valid_proof_history(history);
        }

        const Proposal* previous_epoch_end(const ThinEpochStarts& starts, std::uint64_t proof_section) {
            if (!starts.previous_first_section.has_value() || proof_section < starts.previous_first_section.value()
                || !starts.own.previous_end.has_value())
                return nullptr;
            const auto& last = starts.own.previous_end.value().finalized_proposal;
            if (proof_section > last.header.dag_section || last.header.epoch != starts.own.validators.epoch - 1
                || !compatible_proof_history(last))
                return nullptr;
            return &last;
        }

        std::expected<void, ConsensusError> attach_proof_memberships(const std::vector<std::string>& leaves,
                                                                     const ProofHistory&             history,
                                                                     const std::vector<ThinSample*>& samples) {
            if (leaves.size() != history.count)
                return std::unexpected(ConsensusError::InvalidProof);
            if (leaves.empty()) {
                if (!samples.empty() || merkle_root(leaves) != history.root)
                    return std::unexpected(ConsensusError::InvalidProof);
                return { };
            }
            std::vector<std::uint64_t> targets;
            for (const auto* sample : samples) {
                const auto leaf = storage_proof_leaf(sample->proof);
                if (!leaf.has_value())
                    return std::unexpected(ConsensusError::InvalidProof);
                const auto found = std::ranges::find(leaves, leaf.value());
                if (found == leaves.end())
                    return std::unexpected(ConsensusError::InvalidProof);
                targets.push_back(static_cast<std::uint64_t>(found - leaves.begin()));
            }
            // The common builder processes up to sixteen paths in one pass.
            constexpr std::size_t TargetsPerPass = 16;
            for (std::size_t begin = 0; begin < std::max<std::size_t>(1, targets.size());
                 begin += TargetsPerPass) {
                const auto end       = std::min(targets.size(), begin + TargetsPerPass);
                const auto positions = std::vector<std::uint64_t>(targets.begin() + begin, targets.begin() + end);
                auto       tree      = build_merkle_tree(
                    leaves.size(),
                    [&leaves](std::uint64_t index) {
                        return leaves[index];
                    },
                    positions);
                if (!tree.has_value() || tree.value().root != history.root)
                    return std::unexpected(ConsensusError::InvalidProof);
                for (std::size_t i = 0; i < tree.value().proofs.size(); ++i)
                    samples[begin + i]->membership = std::move(tree.value().proofs[i]);
            }
            return { };
        }

        bool check_sample_membership(const ThinSample&      sample,
                                     const ThinEpochStarts& starts,
                                     const Proposal&        last,
                                     std::uint64_t          first_section) {
            if (last.state.proof_history.samples == 0)
                return !sample.membership.has_value();
            const auto  section = section_number(sample.proof);
            const auto* end     = section < first_section ? previous_epoch_end(starts, section) : &last;
            if (end == nullptr || section > end->header.dag_section)
                return false;
            const auto& committed = end->state.proof_history;
            // A settlement in the first upgraded epoch can pay a proof from the last legacy epoch.
            if (committed.samples == 0)
                return !sample.membership.has_value();
            const auto leaf = storage_proof_leaf(sample.proof);
            return leaf.has_value() && sample.membership.has_value()
                   && sample.membership.value().leaf_count == committed.count
                   && verify_merkle_proof(leaf.value(), sample.membership.value(), committed.root);
        }

        // The settlement holds by itself: the participants signed its end. The proof is applied to its period once
        // more
        std::expected<void, ConsensusError> check_sample(const ThinEpochV1&                    record,
                                                         const ThinSample&                     sample,
                                                         std::uint64_t                         period,
                                                         std::uint64_t                         pick,
                                                         const std::map<ActorId, std::string>& keys,
                                                         const LightClientVerifier&            verifier) {
            const auto at = section_number(sample.settlement);
            if (sample.settlement.type() != TransactionType::MiningSettlement || at < record.first_section
                || at > record.last_section)
                return std::unexpected(ConsensusError::InvalidProof);
            const auto paid = verify_mining_settlement_transaction(sample.settlement, record.network_id, verifier);
            const auto stored = decode_mining_settlement_transaction(sample.settlement);
            if (!paid.has_value())
                return std::unexpected(paid.error());
            if (!stored.has_value() || stored.value().witness.epoch.epoch != period)
                return std::unexpected(ConsensusError::InvalidProof);
            const auto& ended    = stored.value().witness.epoch;
            const auto  accounts = proven_in(ended);
            // The signed tree of the epoch holds the hash: a proof made later could borrow the one of a true proof
            if (accounts.empty() || sample.proof.sender().to_string() != accounts[pick % accounts.size()]
                || sample.proof.hash() != sample.proof.calculate_hash() || !signed_by_account(sample.proof, keys))
                return std::unexpected(ConsensusError::InvalidSignature);
            auto again = ended;
            for (auto& [_, dataset] : again.datasets)
                dataset.accepted.erase(sample.proof.sender().to_string());
            std::optional<MiningRequest> request;
            const auto*                  submission = submission_of(sample.proof, request);
            if (submission == nullptr || submission->epoch != period)
                return std::unexpected(ConsensusError::InvalidProof);
            const auto accepted =
                accept_mining_proof(again, sample.proof.sender(), section_number(sample.proof), submission->proof);
            if (!accepted.has_value())
                return std::unexpected(accepted.error());
            const bool same =
                std::ranges::equal(again.datasets, ended.datasets, [](const auto& left, const auto& right) {
                    return left.second.accepted == right.second.accepted;
                });
            return same ? std::expected<void, ConsensusError> {} : std::unexpected(ConsensusError::InvalidProof);
        }

        std::uint64_t period_length(const StartDocumentV1& document) {
            return document.mining_policy.has_value()
                       ? std::max<std::uint64_t>(document.mining_policy.value().epoch_ms, 1)
                       : 0;
        }

        // The mining period that a block works in
        std::uint64_t period_of(const Proposal& block, std::uint64_t length) {
            return block.batch.parent_time / std::max<std::uint64_t>(length, 1);
        }

        // The periods between two blocks in a row, or an error when they are not that
        std::expected<std::pair<std::uint64_t, std::uint64_t>, ConsensusError> check_pause(
            const ThinPause&           pause,
            const StartDocumentV1&     document,
            const ThinEpochStarts&     starts,
            std::uint64_t              length,
            const LightClientVerifier& verifier) {
            const auto& before = pause.before;
            const auto& after  = pause.after.finalized_proposal;
            const bool  first  = after.header.height == starts.own.bootstrap.activation_height;
            if (after.header.epoch != starts.own.validators.epoch
                || hash_batch_manifest(after.batch) != after.header.batch_root
                || !verifier.verify_finality_proof(pause.after))
                return std::unexpected(ConsensusError::InvalidProof);
            const auto to = period_of(after, length);
            // The first block of the network has none before it: its pause begins at the start time
            if (first && !starts.own.previous_end.has_value()) {
                const auto from = document.start_time_ms / length;
                if (to <= from || MessagePack::serialize(before) != MessagePack::serialize(Proposal {}))
                    return std::unexpected(ConsensusError::InvalidProof);
                return std::pair { from, to - 1 };
            }
            if (before.header.height + 1 != after.header.height
                || hash_header(before.header)
                       != (first ? starts.own.bootstrap.previous_header_hash
                                 : after.parent_certificate.header_hash)
                || hash_batch_manifest(before.batch) != before.header.batch_root
                || to < period_of(before, length) + 2)
                return std::unexpected(ConsensusError::InvalidProof);
            return std::pair { period_of(before, length) + 1, to - 1 };
        }

        std::pair<std::uint64_t, std::uint64_t> epoch_times(const StartDocumentV1& document,
                                                            const ThinEpochStarts& starts) {
            const auto end = [](const EpochStartV1& start) {
                return start.previous_end.value().finalized_proposal.header.logical_time;
            };
            return { starts.own.previous_end.has_value() ? end(starts.own) : document.start_time_ms,
                     end(starts.next) };
        }

        // Periods at the start of the network and at the end of an epoch that are not settled yet
        constexpr std::uint64_t UnexplainedPeriods = 4;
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

    std::optional<ThinEpochStarts> thin_epoch_starts(const ThinStartReader& read, std::uint64_t epoch) {
        auto own    = read(epoch);
        auto next   = read(epoch + 1);
        auto choice = read(epoch + 1 + ThinChoiceDelay);
        if (!own.has_value() || !next.has_value() || !choice.has_value() || !next.value().previous_end.has_value()
            || !choice.value().previous_end.has_value())
            return std::nullopt;
        const auto previous = epoch > 1 ? read(epoch - 1) : std::nullopt;
        return ThinEpochStarts {
            .own    = std::move(own.value()),
            .next   = std::move(next.value()),
            .choice = std::move(choice.value()),
            .previous_first_section =
                previous.has_value() ? std::optional(previous.value().bootstrap.first_dag_section) : std::nullopt,
        };
    }

    std::uint64_t thin_candidate_periods(const StartDocumentV1& document, const ThinEpochStarts& starts) {
        // The last periods of an epoch are settled in the next one.
        constexpr std::uint64_t Tail   = 3;
        const auto              length = period_length(document);
        if (length == 0)
            return 0;
        const auto [begin, end] = epoch_times(document, starts);
        const auto first        = begin / length;
        const auto beyond       = end / length;
        return beyond > first && beyond - first > Tail ? beyond - first - Tail : 0;
    }

    std::vector<std::pair<std::uint64_t, std::uint64_t>> thin_choice(const StartDocumentV1& document,
                                                                     const ThinEpochStarts& starts) {
        const auto periods = thin_candidate_periods(document, starts);
        if (periods == 0)
            return {};
        const auto first = epoch_times(document, starts).first / period_length(document);
        const auto seed  = hash_header(starts.choice.previous_end.value().finalized_proposal.header);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> choice;
        const auto samples = starts.next.previous_end.value().finalized_proposal.state.proof_history.samples;
        if (samples == 0) {
            for (std::uint64_t index = 0; index < ThinSamples; ++index) {
                const auto hash = Utils::calculate_hash(
                    fmt::format("thin sample {} {} {}", starts.own.validators.epoch, index, seed));
                choice.emplace_back(first + std::stoull(hash.substr(0, 15), nullptr, 16) % periods,
                                    std::stoull(hash.substr(15, 15), nullptr, 16));
            }
        } else {
            const auto              count = std::min<std::uint64_t>(samples, periods);
            std::set<std::uint64_t> chosen;
            for (auto last = periods - count; last < periods; ++last) {
                const auto hash = Utils::calculate_hash(
                    fmt::format("thin committed sample {} {} {}", starts.own.validators.epoch, last, seed));
                const auto drawn  = std::stoull(hash.substr(0, 15), nullptr, 16) % (last + 1);
                const auto period = chosen.insert(drawn).second ? drawn : last;
                chosen.insert(period);
                choice.emplace_back(first + period, std::stoull(hash.substr(15, 15), nullptr, 16));
            }
        }
        return choice;
    }

    std::optional<std::uint64_t> thin_startup_period(const StartDocumentV1& document,
                                                     const ThinEpochStarts& starts) {
        const auto length = period_length(document);
        if (length == 0 || document.continuation.has_value() || starts.own.validators.epoch != 1
            || starts.own.previous_end.has_value())
            return std::nullopt;
        return document.start_time_ms / length;
    }

    bool thin_startup_sample_missing(const StartDocumentV1&     document,
                                     const ThinEpochStarts&     starts,
                                     const ThinEpochV1&         record,
                                     const LightClientVerifier& verifier) {
        const auto period = thin_startup_period(document, starts);
        if (!period.has_value()
            || !std::ranges::contains(thin_choice(document, starts), period.value(), [](const auto& choice) {
                   return choice.first;
               }))
            return false;
        if (std::ranges::any_of(record.pauses, [&](const auto& pause) {
                const auto range = check_pause(pause, document, starts, period_length(document), verifier);
                return range.has_value() && period.value() >= range.value().first
                       && period.value() <= range.value().second;
            }))
            return false;
        return std::ranges::none_of(record.samples, [&](const auto& sample) {
            const auto settlement = decode_mining_settlement_transaction(sample.settlement);
            return settlement.has_value() && settlement.value().witness.epoch.epoch == period.value();
        });
    }

    std::optional<std::uint64_t> check_thin_startup_evidence(const StartDocumentV1&     document,
                                                             const ThinEpochStarts&     starts,
                                                             std::string_view           bytes,
                                                             const LightClientVerifier& verifier) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        const auto        period = thin_startup_period(document, starts);
        if (!period.has_value() || bytes.size() > 16 * 1024 * 1024
            || !MessagePack::has_bounded_structure(bytes, 262144, 16384, 32))
            return std::nullopt;
        const auto decoded = MessagePack::deserialize<FinalityProof>(bytes);
        if (!decoded.has_value() || MessagePack::serialize(decoded.value()) != bytes)
            return std::nullopt;
        const auto& proof  = decoded.value();
        const auto& anchor = proof.finalized_proposal;
        if (anchor.header.epoch != 1 || anchor.header.network_id != document.network_id
            || anchor.parent_certificate.phase != Phase::Genesis
            || anchor.header.height != document.activation_height
            || anchor.header.dag_section != document.activation_dag_section || proof.descendants.empty()
            || !verifier.verify_finality_proof(proof))
            return std::nullopt;
        const auto& first = proof.descendants.front();
        // The activation block carries the fresh mining state. Its child freezes the first period
        // using the empty registry before it applies any of that child's storage registrations.
        if (first.batch.first_section != document.activation_dag_section + 1
            || period_of(first, period_length(document)) != period.value())
            return std::nullopt;
        return period;
    }

    std::optional<std::string> make_thin_startup_evidence(const StartDocumentV1&     document,
                                                          const ThinEpochStarts&     starts,
                                                          const ThinProofReader&     read_proofs,
                                                          const LightClientVerifier& verifier) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        if (document.activation_height == 0 || !thin_startup_period(document, starts).has_value())
            return std::nullopt;
        const auto proofs = read_proofs(1, document.activation_height - 1, 1);
        if (!proofs.has_value() || proofs.value().empty())
            return std::nullopt;
        auto bytes = MessagePack::serialize(proofs.value().front());
        if (!check_thin_startup_evidence(document, starts, bytes, verifier).has_value())
            return std::nullopt;
        return bytes;
    }

    std::expected<ThinEpochV1, ConsensusError> make_thin_epoch(const StartDocumentV1&   document,
                                                               const ThinEpochStarts&   starts,
                                                               const ThinSectionReader& read_section,
                                                               const ThinKeyReader&     read_key,
                                                               const ThinProofReader&   read_proofs) {
        const auto& start = starts.next;
        if (!start.previous_end.has_value() || start.validators.epoch < 2)
            return std::unexpected(ConsensusError::InvalidEpoch);
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        const auto&       last = start.previous_end.value().finalized_proposal;
        ThinEpochV1       record { .network_id          = document.network_id,
                                   .start_document_hash = hash_start_document(document),
                                   .epoch               = start.validators.epoch - 1,
                                   .first_section       = starts.own.bootstrap.first_dag_section,
                                   .last_section        = last.header.dag_section };
        if (record.first_section > record.last_section)
            return std::unexpected(ConsensusError::InvalidHeight);
        const auto& committed = last.state.proof_history;
        if (!compatible_proof_history(last))
            return std::unexpected(ConsensusError::InvalidProof);
        if (last.state.contract_state_root != empty_state_root("contracts")
            || last.state.token_registry_root != empty_state_root("tokens"))
            return std::unexpected(ConsensusError::NotReady);

        AccountBalances                      rewards;
        AccountNonces                        numbers;
        std::string                          hashes;
        std::set<ActorId>                    signers;
        std::map<std::uint64_t, Transaction> settlements;
        std::map<ActorId, std::uint64_t>     proven;
        std::vector<std::string>             proof_leaves;
        const auto                           choice   = thin_choice(document, starts);
        const auto                           remember = [&](const Transaction& transaction) {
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
                if (committed.samples != 0) {
                    auto leaf = storage_proof_leaf(transaction);
                    if (leaf.has_value()) {
                        if (proof_leaves.size() >= committed.count)
                            return std::unexpected(ConsensusError::InvalidProof);
                        proof_leaves.push_back(std::move(leaf.value()));
                    }
                }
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
                const auto settled = decode_mining_settlement_transaction(transaction);
                if (!settled.has_value())
                    return std::unexpected(settled.error());
                const auto& period = settled.value().witness.epoch;
                ++record.periods;
                for (const auto& account : proven_in(period)) {
                    const auto id = ActorId::create(account);
                    if (!id.has_value())
                        return std::unexpected(ConsensusError::InvalidIntent);
                    ++proven[id.value()];
                }
                if (std::ranges::contains(choice, period.epoch, [](const auto& one) {
                        return one.first;
                    }))
                    settlements.emplace(period.epoch, transaction);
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

        record.proven.assign(proven.begin(), proven.end());
        if (const auto length = period_length(document); length != 0) {
            std::optional<Proposal> before;
            if (starts.own.previous_end.has_value())
                before = starts.own.previous_end.value().finalized_proposal;
            const auto last_height = last.header.height;
            for (auto height = starts.own.bootstrap.activation_height - 1; height < last_height;) {
                const auto proofs = read_proofs(record.epoch, height, 64);
                if (!proofs.has_value())
                    return std::unexpected(proofs.error());
                if (proofs.value().empty())
                    return std::unexpected(ConsensusError::DataUnavailable);
                for (const auto& proof : proofs.value()) {
                    const auto& block = proof.finalized_proposal;
                    if (block.header.height != height + 1)
                        return std::unexpected(ConsensusError::DataUnavailable);
                    height = block.header.height;
                    if (before.has_value() ? period_of(block, length) > period_of(before.value(), length) + 1
                                           : period_of(block, length) > document.start_time_ms / length)
                        record.pauses.push_back(
                            ThinPause { .before = before.value_or(Proposal {}), .after = proof });
                    before = block;
                    if (height == last_height)
                        break;
                }
            }
        }
        for (const auto& [number, pick] : choice) {
            const auto settlement = settlements.find(number);
            if (settlement == settlements.end())
                continue;
            const auto  settled  = decode_mining_settlement_transaction(settlement->second);
            const auto& period   = settled.value().witness.epoch;
            const auto  accounts = proven_in(period);
            if (accounts.empty())
                continue;
            const auto&                account = accounts[pick % accounts.size()];
            std::optional<Transaction> found;
            // The window of the proofs can begin in the epoch before
            for (auto section = period.proof_first_section; section <= period.proof_last_section && !found;
                 ++section) {
                const auto stored = read_section(section);
                if (!stored.has_value())
                    return std::unexpected(ConsensusError::DataUnavailable);
                for (const auto& transaction : stored.value().transactions) {
                    if (transaction.type() != TransactionType::StorageProof
                        || transaction.sender().to_string() != account)
                        continue;
                    std::optional<MiningRequest> request;
                    const auto*                  submission = submission_of(transaction, request);
                    if (submission != nullptr && submission->epoch == number)
                        found = transaction;
                }
            }
            if (!found.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            signers.insert(found.value().sender());
            record.samples.push_back(
                ThinSample { .settlement = settlement->second, .proof = std::move(found.value()) });
        }
        if (committed.samples != 0) {
            std::vector<ThinSample*> epoch_samples;
            std::vector<ThinSample*> previous_samples;
            for (auto& sample : record.samples) {
                const auto section = section_number(sample.proof);
                if (section >= record.first_section) {
                    if (section > record.last_section)
                        return std::unexpected(ConsensusError::InvalidProof);
                    epoch_samples.push_back(&sample);
                } else {
                    const auto* previous = previous_epoch_end(starts, section);
                    if (previous == nullptr)
                        return std::unexpected(ConsensusError::DataUnavailable);
                    if (previous->state.proof_history.samples != 0)
                        previous_samples.push_back(&sample);
                }
            }
            const auto own = attach_proof_memberships(proof_leaves, committed, epoch_samples);
            if (!own.has_value())
                return std::unexpected(own.error());
            if (!previous_samples.empty()) {
                const auto& previous = starts.own.previous_end.value().finalized_proposal;
                const auto& history  = previous.state.proof_history;
                proof_leaves.clear();
                for (auto section = starts.previous_first_section.value(); section <= previous.header.dag_section;
                     ++section) {
                    const auto stored = read_section(section);
                    if (!stored.has_value())
                        return std::unexpected(ConsensusError::DataUnavailable);
                    for (const auto& transaction : stored.value().transactions) {
                        auto leaf = storage_proof_leaf(transaction);
                        if (!leaf.has_value())
                            continue;
                        if (proof_leaves.size() >= history.count)
                            return std::unexpected(ConsensusError::InvalidProof);
                        proof_leaves.push_back(std::move(leaf.value()));
                    }
                }
                const auto attached = attach_proof_memberships(proof_leaves, history, previous_samples);
                if (!attached.has_value())
                    return std::unexpected(attached.error());
            }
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
                                                          const ThinEpochStarts&     starts,
                                                          const LightClientVerifier& verifier) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        if (record.protocol_version != ProtocolVersion || record.network_id != document.network_id
            || record.start_document_hash != hash_start_document(document))
            return std::unexpected(ConsensusError::InvalidNetwork);
        const auto& start = starts.next;
        if (!start.previous_end.has_value() || start.validators.epoch != record.epoch + 1
            || starts.own.validators.epoch != record.epoch
            || starts.choice.validators.epoch != record.epoch + 1 + ThinChoiceDelay)
            return std::unexpected(ConsensusError::InvalidEpoch);
        const auto& last = start.previous_end.value().finalized_proposal;
        if (last.header.epoch != record.epoch || last.header.height != last.header.last_height
            || last.header.state_commitment != hash_state_commitment(last.state)
            || !compatible_proof_history(last))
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

        // Who proved what: not more periods than fit into the time, and no reward without a proof
        const auto length       = period_length(document);
        const auto [begin, end] = epoch_times(document, starts);
        if (record.periods > (length == 0 ? 0 : (end - begin) / length + UnexplainedPeriods))
            return std::unexpected(ConsensusError::InvalidProof);
        std::map<ActorId, std::uint64_t> proven;
        for (const auto& [account, count] : record.proven) {
            if (count == 0 || count > record.periods || (!proven.empty() && !(proven.rbegin()->first < account)))
                return std::unexpected(ConsensusError::InvalidProof);
            proven.emplace(account, count);
            next.proven[account] += count;
        }
        for (const auto& [key, _] : rewards)
            if (!proven.contains(key.first))
                return std::unexpected(ConsensusError::InvalidProof);
        next.periods += record.periods;

        // Every period since the start was paid, or lies in a proven pause, but for the few at the two ends
        std::vector<std::pair<std::uint64_t, std::uint64_t>> pauses;
        for (const auto& pause : record.pauses) {
            const auto between = check_pause(pause, document, starts, length, verifier);
            if (!between.has_value())
                return std::unexpected(between.error());
            if (!pauses.empty() && between.value().first <= pauses.back().second)
                return std::unexpected(ConsensusError::InvalidProof);
            pauses.push_back(between.value());
            next.skipped += between.value().second - between.value().first + 1;
        }

        const auto startup_period = thin_startup_period(document, starts);
        // Two samples can fall on the same period
        std::set<std::uint64_t> unpaid;
        auto                    sample = record.samples.begin();
        for (const auto& [period, pick] : thin_choice(document, starts)) {
            const auto settled = sample == record.samples.end()
                                     ? std::expected<MiningSettlementRecord, ConsensusError>(
                                           std::unexpected(ConsensusError::DataUnavailable))
                                     : decode_mining_settlement_transaction(sample->settlement);
            if (settled.has_value() && settled.value().witness.epoch.epoch == period) {
                if (!check_sample_membership(*sample, starts, last, record.first_section))
                    return std::unexpected(ConsensusError::InvalidProof);
                const auto checked = check_sample(record, *sample, period, pick, keys, verifier);
                if (!checked.has_value())
                    return checked;
                signers.insert(sample->proof.sender());
                ++sample;
                ++next.samples;
            } else if (std::ranges::any_of(pauses, [&](const auto& pause) {
                           return period >= pause.first && period <= pause.second;
                       })) {
                ++next.paused;
            } else if (unpaid.insert(period).second) {
                ++next.missing;
                if (startup_period.has_value() && period == startup_period.value())
                    ++next.startup_unconfirmed;
            }
        }
        if (sample != record.samples.end())
            return std::unexpected(ConsensusError::InvalidProof);
        if (length != 0) {
            // The rewards are in the signed balances, so a record cannot count fewer periods than were paid. What
            // is neither paid nor paused has no explanation: nobody proved anything in that period, or a sample is
            // hidden
            // The period at the end of an epoch can be paid already, so the count is one ahead at times
            const auto& policy = document.mining_policy.value();
            if (next.opened == 0)
                next.opened = begin / length;
            const auto slots   = std::max(end / length, next.opened + 1) - next.opened;
            const auto counted = next.periods + next.skipped;
            const auto open    = slots > counted ? slots - counted : 0;
            const auto budget  = mining_policy_budget(policy, next.opened);
            const auto most    = next.periods * budget.value_or(0);
            const auto limit =
                BigNumberFloat::create(fmt::format("{}.{:08}", most / NativeCoinUnits, most % NativeCoinUnits));
            if (!budget.has_value() || !limit.has_value() || next.rewarded > limit.value() || counted > slots + 1
                || next.missing > slots + 1 - counted || open > UnexplainedPeriods + slots / 100)
                return std::unexpected(ConsensusError::InvalidPolicy);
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
