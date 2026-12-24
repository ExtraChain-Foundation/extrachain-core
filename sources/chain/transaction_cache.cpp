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
#include "consensus/consensus_service.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "network/peer_meta.h"
#include "network/responder.h"
#include "runtime/deadline_task.h"

#include <algorithm>
#include <boost/asio/post.hpp>
#include <chrono>
#include <magic_enum/magic_enum.hpp>
#include <map>
#include <set>

namespace {
    bool hex_digest(std::string_view value) {
        return value.size() == 64 && std::ranges::all_of(value, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    }

    // Digits with at most one point between them: BigNumberFloat does not survive anything else
    bool decimal_amount(std::string_view value) {
        if (value.empty() || value.size() > 80 || value.front() == '.' || value.back() == '.')
            return false;
        return std::ranges::count(value, '.') <= 1 && std::ranges::all_of(value, [](char c) {
            return (c >= '0' && c <= '9') || c == '.';
        });
    }

    TransactionAmountOperation history_operation(const ActorId  &wallet,
                                                 const ActorId  &sender,
                                                 TransactionType type) {
        return wallet == sender && (type == TransactionType::Regular || type == TransactionType::Repeatable)
                   ? TransactionAmountOperation::Minus
                   : TransactionAmountOperation::Plus;
    }
} // namespace

TransactionCache::TransactionCache(ExtraChain::Core::ExtraChainNode *node)
    : node(node) {
    make_files();
}

void TransactionCache::add(const Transaction &transaction) {
    adding(transaction);
}

void TransactionCache::request(ActorId actor_id, TokenId token, bool reward_hidden, std::uint64_t from_time) {
    prepare(HistoryRequest { actor_id, token, reward_hidden, from_time, 0 });
}

void TransactionCache::request_newer(ActorId actor_id, TokenId token, bool reward_hidden, std::uint64_t after) {
    prepare(HistoryRequest { actor_id, token, reward_hidden, 0, after });
}

void TransactionCache::index_ready() {
    std::optional<HistoryRequest> waiting;
    {
        std::lock_guard lock(waiting_mutex_);
        waiting.swap(waiting_);
    }
    if (waiting.has_value())
        prepare(waiting.value());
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

void TransactionCache::prepare(const HistoryRequest &request) {
    if (request.actor_id.is_zero()) {
        return;
    }

    eLog("[TransactionCache] Prepare for {} with from time: {}, after: {}",
         request.actor_id,
         request.from_time,
         request.after);

    auto *dag   = node->dag();
    auto *index = dag != nullptr ? dag->chain_index() : nullptr;
    if (dag != nullptr && dag->mode() == DagMode::Light) {
        request_from_network(request);
        return;
    }
    if (index == nullptr) {
        response_event_.publish(request.actor_id, request.token, 0, std::vector<TransactionInfo> { });
        return;
    }
    if (dag->mode() == DagMode::Full && !index->derived_index_ready()) {
        std::lock_guard lock(waiting_mutex_);
        waiting_ = request;
        return;
    }
    response_event_.publish(request.actor_id, request.token, 0, collect(request));
}

// One lookup for a page. A wallet that hides its rewards reads the index kept without them, so its page costs
// the same for a miner with thousands of rewards between two transfers
std::vector<TransactionInfo> TransactionCache::collect(const HistoryRequest &request) {
    std::vector<TransactionInfo> transactions;
    auto                        *dag   = node->dag();
    auto                        *index = dag != nullptr ? dag->chain_index() : nullptr;
    if (index == nullptr) {
        return transactions;
    }

    std::set<std::string> selected_hashes;
    // Rows of one page often sit in one section, and a section of thousands of balances takes a millisecond to
    // read: each section of the page is read once
    std::map<SectionId, std::optional<Section>> sections;
    for (const auto &entry : index->find_for_actor(request.actor_id.to_string(),
                                                   request.token.to_string(),
                                                   request.from_time,
                                                   static_cast<int>(HistoryPageRows),
                                                   request.after,
                                                   request.reward_hidden)) {
        auto read = sections.find(entry.section_id);
        if (read == sections.end()) {
            read = sections.emplace(entry.section_id, dag->read_section(entry.section_id)).first;
        }
        const auto &section = read->second;
        if (!section.has_value()) {
            continue;
        }

        // The cheap comparisons first: such a section is walked for every row of the page
        auto matching = std::ranges::find_if(section.value().transactions, [&](const Transaction &transaction) {
            return transaction.timestamp() == entry.timestamp
                   && static_cast<int>(transaction.type()) == entry.type
                   && transaction.sender().to_string() == entry.sender
                   && transaction.receiver().to_string() == entry.receiver
                   && transaction.token().to_string() == entry.token
                   && transaction.amount().to_string() == entry.amount
                   && !selected_hashes.contains(transaction.hash());
        });
        if (matching == section.value().transactions.end()) {
            continue;
        }

        selected_hashes.insert(matching->hash());
        transactions.push_back(TransactionInfo {
            .operation   = history_operation(request.actor_id, matching->sender(), matching->type()),
            .transaction = *matching,
            .hash        = matching->hash() });
    }
    return transactions;
}

// A light client has no chain to look in. It asks one full node that answers such requests, another one each
// time and once more when the first is silent, and shows nothing if none answers
void TransactionCache::request_from_network(const HistoryRequest &request, int attempt) {
    const auto peers = node->network()->active_full_peers_with_capability(WALLET_HISTORY_CAPABILITY);
    if (peers.empty()) {
        response_event_.publish(request.actor_id, request.token, 0, std::vector<TransactionInfo> { });
        return;
    }
    std::string peer;
    {
        std::lock_guard lock(waiting_mutex_);
        // The same page is already on its way: a screen asks for it several times as it opens
        if (attempt == 0 && remote_.has_value() && remote_->request == request) {
            return;
        }
        peer    = peers[remote_turn_++ % peers.size()];
        remote_ = RemoteRequest { request, peer, attempt };
        if (!remote_timer_) {
            remote_timer_ = ExtraChain::Core::DeadlineTask::create(node->serial_executor(), [this] {
                remote_timeout();
            });
        }
    }
    Responder target(node->network());
    target.add_identifier(peer);
    node->network()->send_message(WalletHistoryRequest { .actor         = request.actor_id,
                                                         .token         = request.token,
                                                         .before        = request.from_time,
                                                         .reward_hidden = request.reward_hidden,
                                                         .after         = request.after },
                                  MessageType::DagHistory,
                                  SendMode::Focused,
                                  MessageStatus::Request,
                                  target);
    remote_timer_->schedule_after(std::chrono::seconds(5));
}

void TransactionCache::remote_timeout() {
    std::optional<RemoteRequest> unanswered;
    {
        std::lock_guard lock(waiting_mutex_);
        unanswered.swap(remote_);
    }
    if (unanswered.has_value()) {
        eLog("[TransactionCache] No history page from {}", unanswered->peer.substr(0, 8));
        if (unanswered->attempt == 0) {
            request_from_network(unanswered->request, 1);
            return;
        }
        response_event_.publish(unanswered->request.actor_id,
                                unanswered->request.token,
                                0,
                                std::vector<TransactionInfo> { });
    }
}

void TransactionCache::network_request(const WalletHistoryRequest &request, const Responder &responder) {
    if (responder.identifiers().size() != 1 || request.actor.is_zero()) {
        return;
    }
    const auto ticket = history_budget_.reserve(*responder.identifiers().begin(), 16 * 1024);
    if (!ticket) {
        return;
    }
    node->post_storage([this, request, responder, ticket] {
        if (ticket->stopped()) {
            return;
        }
        // An answer always goes back, an empty one too: the client waits for it
        WalletHistoryPage page { .actor         = request.actor,
                                 .token         = request.token,
                                 .before        = request.before,
                                 .reward_hidden = request.reward_hidden,
                                 .after         = request.after };
        auto *dag   = node->dag();
        auto *index = dag != nullptr ? dag->chain_index() : nullptr;
        if (index != nullptr && dag->mode() == DagMode::Full && index->derived_index_ready()) {
            for (const auto &info : collect(HistoryRequest { request.actor,
                                                             request.token,
                                                             request.reward_hidden,
                                                             request.before,
                                                             request.after })) {
                const auto &transaction = info.transaction;
                page.rows.push_back(
                    WalletHistoryRow { .section   = transaction.section().to_string(),
                                       .sender    = transaction.sender(),
                                       .receiver  = transaction.receiver(),
                                       .token     = transaction.token(),
                                       .type      = static_cast<int>(transaction.type()),
                                       .timestamp = transaction.timestamp(),
                                       .amount    = transaction.amount().to_string(NumeralBase::Dec),
                                       .hash      = info.hash });
            }
        }
        responder.send_response(page, MessageType::DagHistory, SendMode::Focused, MessageStatus::Response);
    });
}

void SnapshotLag::saw(const SectionId &section) {
    newest_ = std::max(newest_, section);
}

bool SnapshotLag::due(std::optional<std::uint64_t> covered, std::chrono::steady_clock::time_point now) {
    // Without a snapshot the client asks for its first one already
    if (!covered.has_value() || newest_ <= SectionId(covered.value())
        || (asked_.has_value() && now - asked_.value() < Interval)) {
        return false;
    }
    asked_ = now;
    return true;
}

void TransactionCache::network_response(const WalletHistoryPage &page, const Responder &responder) {
    if (responder.identifiers().size() != 1 || page.rows.size() > HistoryPageRows) {
        return;
    }
    {
        // Only the page that was asked for, from the node it was asked of
        std::lock_guard lock(waiting_mutex_);
        if (!remote_.has_value() || remote_->peer != *responder.identifiers().begin()
            || remote_->request
                   != HistoryRequest { page.actor, page.token, page.reward_hidden, page.before, page.after }) {
            return;
        }
        remote_.reset();
    }
    if (remote_timer_) {
        remote_timer_->cancel();
    }
    auto rows = history_from_page(page);
    // Asked again until a snapshot covers the row: the node that answers can be a section behind. The first
    // transfer of a new wallet comes with its first page, and its balance stayed at zero until the half-hourly
    // snapshot
    if (node->dag()->mode() == DagMode::Light && node->consensus() != nullptr) {
        const auto covered = node->consensus()->verified_light_section();
        bool       due     = false;
        {
            std::lock_guard lock(waiting_mutex_);
            for (const auto &row : rows) {
                snapshot_lag_.saw(row.transaction.section());
            }
            due = snapshot_lag_.due(covered, std::chrono::steady_clock::now());
        }
        if (due) {
            boost::asio::post(node->serial_executor(), [node = node] {
                node->dag()->start_check();
            });
        }
    }
    response_event_.publish(page.actor, page.token, 0, std::move(rows));
}

std::vector<TransactionInfo> TransactionCache::history_from_page(const WalletHistoryPage &page) {
    std::vector<TransactionInfo> transactions;
    std::set<std::string>        seen;
    for (const auto &row : page.rows) {
        const auto type    = magic_enum::enum_cast<TransactionType>(row.type);
        const auto section = BigNumber::create(row.section, NumeralBase::Dec);
        // A row of another wallet or another token, or one that does not read as a transaction, is left out
        if ((row.sender != page.actor && row.receiver != page.actor)
            || (!page.token.is_zero() && row.token != page.token) || !type.has_value() || !section.has_value()
            || !decimal_amount(row.amount) || !hex_digest(row.hash)
            || (page.before != 0 && row.timestamp >= page.before)
            || (page.after != 0 && row.timestamp <= page.after) || !seen.insert(row.hash).second) {
            continue;
        }
        Transaction transaction;
        transaction.set_sender(row.sender);
        transaction.set_receiver(row.receiver);
        transaction.set_token(row.token);
        transaction.set_amount(BigNumberFloat(row.amount, NumeralBase::Dec));
        transaction.set_type(type.value());
        transaction.set_timestamp(row.timestamp);
        transaction.set_section(section.value());
        transactions.push_back(
            TransactionInfo { .operation   = history_operation(page.actor, row.sender, type.value()),
                              .transaction = std::move(transaction),
                              .hash        = row.hash });
    }
    return transactions;
}
