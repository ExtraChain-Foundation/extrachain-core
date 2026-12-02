/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "chain/transaction.h"
#include "contracts/contract_transaction.h"
#include "utils/serialization.h"

namespace ExtraChain::Contracts {

    struct OrderedContractTransaction {
        const Transaction      *transaction = nullptr;
        ContractTransactionData metadata;
    };

    // All transactions in execution order. In a section the contract intents run last, by
    // their sequence. The other transactions keep the order of the section.
    template <typename Transactions>
    [[nodiscard]] std::vector<const Transaction *> execution_order(const Transactions &transactions) {
        std::vector<std::pair<std::tuple<SectionId, bool, std::uint32_t>, const Transaction *>> keyed;
        for (const Transaction &transaction : transactions) {
            const bool ordered = transaction.consensus_intent().has_value()
                                 && (is_contract_transaction(transaction.type())
                                     || transaction.type() == TransactionType::ContractRejected);
            std::uint32_t sequence = 0;
            if (ordered) {
                const auto metadata =
                    Json::deserialize<ContractTransactionData>(transaction.meta().value_or(std::string {}));
                if (metadata.has_value())
                    sequence = metadata.value().sequence;
            }
            keyed.push_back({ { transaction.section(), ordered, sequence }, &transaction });
        }
        std::ranges::stable_sort(keyed, [](const auto &left, const auto &right) {
            return left.first < right.first;
        });
        std::vector<const Transaction *> result;
        result.reserve(keyed.size());
        for (const auto &[_, transaction] : keyed)
            result.push_back(transaction);
        return result;
    }

    // Legacy transactions of a section stamped with one moment were made together, and their
    // order by hash is arbitrary: a reward and the conversion of it share a timestamp. Returns
    // the end of the moment that starts at begin; a transaction under Shadow stands alone
    [[nodiscard]] inline std::size_t legacy_moment_end(const std::vector<const Transaction *> &ordered,
                                                       std::size_t                             begin) {
        const auto *first = ordered[begin];
        auto        end   = begin + 1;
        if (first->consensus_intent().has_value())
            return end;
        while (end < ordered.size() && !ordered[end]->consensus_intent().has_value()
               && ordered[end]->section() == first->section() && ordered[end]->timestamp() == first->timestamp())
            ++end;
        return end;
    }

    // The contract transactions in execution order with their metadata. Transactions without
    // an intent have sequence 0 and keep the order of the section.
    template <typename Transactions>
    [[nodiscard]] std::vector<OrderedContractTransaction> contract_execution_order(
        const Transactions &transactions) {
        std::vector<OrderedContractTransaction> result;
        for (const auto *transaction : execution_order(transactions)) {
            if (!is_contract_transaction(transaction->type()) || !transaction->meta().has_value())
                continue;
            auto metadata = Json::deserialize<ContractTransactionData>(transaction->meta().value());
            if (metadata.has_value())
                result.push_back({ transaction, std::move(metadata.value()) });
        }
        return result;
    }

} // namespace ExtraChain::Contracts
