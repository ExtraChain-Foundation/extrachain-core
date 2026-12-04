/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include "chain/transaction_cache.h"

#include "chain/chain_index.h"
#include "chain/dag.h"
#include "core/extrachain_node.h"

TransactionCache::TransactionCache(ExtraChain::Core::ExtraChainNode *node)
    : node(node) {
    make_files();
}

void TransactionCache::add(const Transaction &transaction) {
    adding(transaction);
}

void TransactionCache::request(ActorId actor_id, TokenId token, bool reward_hidden, std::uint64_t from_time) {
    prepare(actor_id, token, reward_hidden, from_time);
}

void TransactionCache::index_ready() {
    std::optional<HistoryRequest> waiting;
    {
        std::lock_guard lock(waiting_mutex_);
        waiting.swap(waiting_);
    }
    if (waiting.has_value())
        prepare(waiting->actor_id, waiting->token, waiting->reward_hidden, waiting->from_time);
}

void TransactionCache::make_cache() {
    cache();
}

ExtraChain::Core::Event<ActorId, TokenId, int, std::vector<TransactionInfo>> &TransactionCache::response_event() {
    return response_event_;
}

ExtraChain::Core::Event<const Transaction &, StatusTrx::StatusTrxType> &TransactionCache::
    self_transaction_event() {
    return self_transaction_event_;
}

void TransactionCache::make_files() {
}

void TransactionCache::cache() {
}

void TransactionCache::adding(const Transaction &transaction) {
    static const auto exc_token = ActorId::create(ChainConst::ROCC_TOKEN_ID);
    if (!exc_token.has_value() || transaction.token() != exc_token.value()) {
        return;
    }
    self_transaction_event_.publish(transaction, StatusTrx::StatusTrxType::Approved);
}

void TransactionCache::prepare(ActorId actor_id, ActorId token, bool reward_hidden, std::uint64_t from_time) {
    if (actor_id.is_zero()) {
        return;
    }

    eLog("[TransactionCache] Prepare for {} with from time: {}", actor_id, from_time);

    std::vector<TransactionInfo> transactions;
    auto                        *dag   = node->dag();
    auto                        *index = dag != nullptr ? dag->chain_index() : nullptr;
    if (index == nullptr) {
        response_event_.publish(actor_id, token, 0, std::move(transactions));
        return;
    }
    if (dag->mode() == DagMode::Full && !index->derived_index_ready()) {
        std::lock_guard lock(waiting_mutex_);
        waiting_ = HistoryRequest { actor_id, token, reward_hidden, from_time };
        return;
    }

    const auto reward = [](int type) {
        return type == static_cast<int>(TransactionType::Conversion)
               || type == static_cast<int>(TransactionType::Reward);
    };
    // The index takes 0 as no upper bound: the largest value turned into -1 once bound and matched nothing
    auto                  before = from_time;
    const std::size_t     page   = reward_hidden ? 200 : 50;
    std::set<std::string> selected_hashes;
    // Hidden rewards are skipped after the lookup: a mining wallet goes further back for its transactions
    for (int pages = 0; pages < (reward_hidden ? 20 : 1) && transactions.size() < 50; ++pages) {
        const auto entries =
            index->find_for_actor(actor_id.to_string(), token.to_string(), before, static_cast<int>(page));
        for (const auto &entry : entries) {
            if (reward_hidden && reward(entry.type)) {
                continue;
            }
            auto section = dag->read_section(entry.section_id);
            if (!section.has_value()) {
                continue;
            }

            auto matching =
                std::ranges::find_if(section.value().transactions, [&](const Transaction &transaction) {
                    return !selected_hashes.contains(transaction.hash())
                           && transaction.sender().to_string() == entry.sender
                           && transaction.receiver().to_string() == entry.receiver
                           && transaction.token().to_string() == entry.token
                           && static_cast<int>(transaction.type()) == entry.type
                           && transaction.timestamp() == entry.timestamp
                           && transaction.amount().to_string() == entry.amount;
                });
            if (matching == section.value().transactions.end()) {
                continue;
            }

            selected_hashes.insert(matching->hash());
            const auto operation = actor_id == matching->sender()
                                           && (matching->type() == TransactionType::Regular
                                               || matching->type() == TransactionType::Repeatable)
                                       ? TransactionAmountOperation::Minus
                                       : TransactionAmountOperation::Plus;
            transactions.push_back(
                TransactionInfo { .operation = operation, .transaction = *matching, .hash = matching->hash() });
            if (transactions.size() == 50) {
                break;
            }
        }
        if (entries.size() < page) {
            break;
        }
        before = entries.back().timestamp;
    }

    response_event_.publish(actor_id, token, 0, std::move(transactions));
}
