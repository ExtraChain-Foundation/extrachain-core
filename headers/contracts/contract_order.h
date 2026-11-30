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
            const bool ordered =
                transaction.consensus_intent().has_value() && is_contract_transaction(transaction.type());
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

    // The contract transactions in execution order with their metadata. Transactions without
    // an intent have sequence 0 and keep the order of the section.
    template <typename Transactions>
    [[nodiscard]] std::vector<OrderedContractTransaction> contract_execution_order(
        const Transactions &transactions) {
        std::vector<OrderedContractTransaction> result;
        for (const Transaction &transaction : transactions) {
            if (!is_contract_transaction(transaction.type()) || !transaction.meta().has_value())
                continue;
            auto metadata = Json::deserialize<ContractTransactionData>(transaction.meta().value());
            if (metadata.has_value())
                result.push_back({ &transaction, std::move(metadata.value()) });
        }
        std::ranges::stable_sort(result, {}, [](const OrderedContractTransaction &entry) {
            return std::pair { entry.transaction->section(), entry.metadata.sequence };
        });
        return result;
    }

} // namespace ExtraChain::Contracts
