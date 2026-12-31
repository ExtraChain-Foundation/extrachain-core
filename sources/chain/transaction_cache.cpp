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
    TransactionAmountOperation history_operation(const ActorId  &wallet,
                                                 const ActorId  &sender,
                                                 TransactionType type) {
        return wallet == sender && (type == TransactionType::Regular || type == TransactionType::Repeatable)
                   ? TransactionAmountOperation::Minus
                   : TransactionAmountOperation::Plus;
    }

    WalletHistoryRow history_row(const TransactionInfo &info) {
        const auto &transaction = info.transaction;
        return WalletHistoryRow { .section   = transaction.section().to_string(),
                                  .sender    = transaction.sender(),
                                  .receiver  = transaction.receiver(),
                                  .token     = transaction.token(),
                                  .type      = static_cast<int>(transaction.type()),
                                  .timestamp = transaction.timestamp(),
                                  .amount    = transaction.amount().to_string(NumeralBase::Dec),
                                  .hash      = info.hash };
    }
} // namespace

TransactionCache::TransactionCache(ExtraChain::Core::ExtraChainNode *node)
    : node(node)
    , feed_(ChainConst::DAG_CACHE_FOLDER + "/Transfers.db") {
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
        transfer_pages_.clear();
    }
    if (waiting.has_value())
        prepare(waiting.value());
}

void TransactionCache::clear() {
    feed_.clear();
    std::lock_guard lock(waiting_mutex_);
    transfer_pages_.clear();
    total_due_ = true;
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
        // Not the storage worker: a phone has one, and it can be reading a large file
        node->post_compute([this, request] {
            show_transfers(request);
        });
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
    auto *dag   = node->dag();
    auto *index = dag != nullptr ? dag->chain_index() : nullptr;
    if (index == nullptr) {
        return {};
    }
    return resolve(index->find_for_actor(request.actor_id.to_string(),
                                         request.token.to_string(),
                                         request.from_time,
                                         static_cast<int>(HistoryPageRows),
                                         request.after,
                                         request.reward_hidden),
                   request.actor_id);
}

std::vector<TransactionInfo> TransactionCache::resolve(const std::vector<ChainIndexEntry> &entries,
                                                       const ActorId                      &wallet) {
    std::vector<TransactionInfo> transactions;
    std::set<std::string>        selected_hashes;
    // Rows of one page often sit in one section, and a section of thousands of balances takes a millisecond to
    // read: each section of the page is read once
    std::map<SectionId, std::optional<std::set<Transaction>>> sections;
    for (const auto &entry : entries) {
        auto read = sections.find(entry.section_id);
        if (read == sections.end()) {
            read = sections.emplace(entry.section_id, node->dag()->history_transactions(entry.section_id)).first;
        }
        const auto &stored = read->second;
        if (!stored.has_value()) {
            continue;
        }

        // The cheap comparisons first: such a section is walked for every row of the page
        auto matching = std::ranges::find_if(stored.value(), [&](const Transaction &transaction) {
            return transaction.timestamp() == entry.timestamp
                   && static_cast<int>(transaction.type()) == entry.type
                   && transaction.sender().to_string() == entry.sender
                   && transaction.receiver().to_string() == entry.receiver
                   && transaction.token().to_string() == entry.token
                   && transaction.amount().to_string() == entry.amount
                   && !selected_hashes.contains(transaction.hash());
        });
        if (matching == stored.value().end()) {
            continue;
        }

        selected_hashes.insert(matching->hash());
        transactions.push_back(
            TransactionInfo { .operation   = history_operation(wallet, matching->sender(), matching->type()),
                              .transaction = *matching,
                              .hash        = matching->hash() });
    }
    return transactions;
}

std::vector<TransactionInfo> TransactionCache::own_transfers(const HistoryRequest &request) const {
    return history_from_page(WalletHistoryPage {
        .actor  = request.actor_id,
        .token  = request.token,
        .before = request.from_time,
        .after  = request.after,
        .rows = feed_.rows(request.actor_id, request.token, request.from_time, request.after, HistoryPageRows) });
}

// A light client has no chain to look in, but it has every transfer of the network: the page comes from here at
// once, and a node is asked only for what is new. Rewards are not in the feed, there are thousands of them
void TransactionCache::show_transfers(const HistoryRequest &request) {
    const bool known = feed_.next() != 0;
    if (known && request.after == 0) {
        response_event_.publish(request.actor_id, request.token, 0, own_transfers(request));
    }
    if (request.from_time != 0) {
        if (!known) {
            response_event_.publish(request.actor_id, request.token, 0, std::vector<TransactionInfo> {});
        }
        return;
    }
    {
        std::lock_guard lock(waiting_mutex_);
        shown_ = ShownHistory { request, known };
        if (round_.has_value()) {
            return;
        }
        round_ = TransferRound { .answered = true };
    }
    ask_transfers(0, 0);
}

// The history of a large network is more than a phone should take. It asks for what it missed within a day, and
// the first time or after a longer pause only for what comes from now on
bool TransactionCache::near_present() {
    constexpr std::int64_t MaximumMissedSections = 1'000'000; // about a day of blocks
    const auto             current               = node->dag()->current_section();
    // Before the first snapshot this client does not know where the present is
    return current >= SectionId(0)
           && (current - SectionId(feed_.next()) <= SectionId(MaximumMissedSections)
               || feed_.skip_to(static_cast<std::uint64_t>(current.data())));
}

// Another node each time, and once more when the first is silent
void TransactionCache::ask_transfers(int attempt, int pages) {
    const auto peers = node->network()->active_full_peers_with_capability(TRANSFER_FEED_CAPABILITY);
    if (peers.empty() || !near_present()) {
        finish_transfers();
        return;
    }
    TransferFeedRequest request { .from = feed_.next() };
    Responder           target(node->network());
    {
        std::lock_guard lock(waiting_mutex_);
        const auto     &peer = peers[round_turn_++ % peers.size()];
        round_        = TransferRound { .peer = peer, .from = request.from, .attempt = attempt, .pages = pages };
        request.check        = total_due_ && feed_.whole();
        target.add_identifier(peer);
        if (!round_timer_) {
            round_timer_ = ExtraChain::Core::DeadlineTask::create(node->serial_executor(), [this] {
                transfers_timeout();
            });
        }
    }
    round_timer_->schedule_after(std::chrono::seconds(5));
    node->network()->send_message(request,
                                  MessageType::DagTransfers,
                                  SendMode::Focused,
                                  MessageStatus::Request,
                                  target);
}

void TransactionCache::transfers_timeout() {
    TransferRound silent;
    {
        std::lock_guard lock(waiting_mutex_);
        if (!round_.has_value() || round_->answered) {
            return;
        }
        round_->answered = true;
        silent           = round_.value();
    }
    eLog("[TransactionCache] No transfers from {}", silent.peer.substr(0, 8));
    node->post_compute([this, silent] {
        silent.attempt == 0 ? ask_transfers(1, silent.pages) : finish_transfers();
    });
}

void TransactionCache::network_transfers_response(const TransferFeedPage &page, const Responder &responder) {
    TransferRound round;
    {
        // Only the page that was asked for, from the node it was asked of
        std::lock_guard lock(waiting_mutex_);
        if (responder.identifiers().size() != 1 || !round_.has_value() || round_->answered
            || round_->peer != *responder.identifiers().begin() || round_->from != page.from) {
            return;
        }
        round_->answered = true;
        round            = round_.value();
    }
    round_timer_->cancel();
    node->post_compute([this, page, round] {
        accept_transfers(page, round);
    });
}

void TransactionCache::accept_transfers(const TransferFeedPage &page, const TransferRound &round) {
    constexpr int           MaximumPages = 4096;
    constexpr std::uint64_t FarBehind    = 2000;
    // A node a few blocks behind this client is no news; one far behind has another chain, or this client was
    // told of sections that do not exist
    if (page.next != 0 && page.next < page.from && page.from - page.next < FarBehind) {
        finish_transfers();
        return;
    }
    if (page.next < page.from || page.next == 0 || !feed_.apply(page)) {
        eLog("[TransactionCache] No transfers from section {} in the answer of {}: next {}, rows {}",
             page.from,
             round.peer.substr(0, 8),
             page.next,
             page.rows.size());
        if (page.next != 0) {
            differs_from(round.peer);
        }
        round.attempt == 0 ? ask_transfers(1, round.pages) : finish_transfers();
        return;
    }
    if (!page.rows.empty()) {
        std::lock_guard lock(waiting_mutex_);
        round_news_ = true;
        total_due_  = true;
        rows_from_  = round.peer;
        // Any transfer, not only an own one: a question that follows only these would tell them from the rest
        for (const auto &row : page.rows) {
            if (const auto section = BigNumber::create(row.section, NumeralBase::Dec); section.has_value()) {
                snapshot_lag_.saw(section.value());
            }
        }
    }
    if (page.more && round.pages < MaximumPages) {
        ask_transfers(0, round.pages + 1);
        return;
    }
    if (page.checked) {
        if (feed_.total() == TransferTotal { .count = page.count, .sum = page.sum }) {
            std::lock_guard lock(waiting_mutex_);
            differs_.clear();
            total_due_ = round.peer == rows_from_;
        } else {
            differs_from(round.peer);
        }
    }
    finish_transfers();
}

void TransactionCache::differs_from(const std::string &peer) {
    {
        std::lock_guard lock(waiting_mutex_);
        const auto      now = std::chrono::steady_clock::now();
        if (differs_.empty() || differs_ == peer) {
            differs_ = peer;
            eLog("[TransactionCache] {} has other transfers than this client", peer.substr(0, 8));
            return;
        }
        differs_.clear();
        if (restarted_.has_value() && now - restarted_.value() < std::chrono::hours(1)) {
            return;
        }
        restarted_ = now;
        total_due_ = true;
        rows_from_.clear();
    }
    eInfo("[TransactionCache] Two nodes have other transfers than this client: it goes on from the present");
    const auto current = std::max(SectionId(0), node->dag()->current_section());
    static_cast<void>(feed_.skip_to(static_cast<std::uint64_t>(current.data())));
}

void TransactionCache::finish_transfers() {
    const bool                  light   = node->dag()->mode() == DagMode::Light && node->consensus() != nullptr;
    const auto                  covered = light ? node->consensus()->verified_light_section() : std::nullopt;
    std::optional<ShownHistory> shown;
    bool                        news = false;
    bool                        due  = false;
    {
        std::lock_guard lock(waiting_mutex_);
        shown.swap(shown_);
        news = std::exchange(round_news_, false);
        round_.reset();
        // Asked again until a snapshot covers the transfer: the node that answers can be a section behind. The
        // first transfer of a new wallet comes before its balance, which stayed at zero until the half-hourly
        // snapshot
        due = light && snapshot_lag_.due(covered, std::chrono::steady_clock::now());
    }
    if (due) {
        boost::asio::post(node->serial_executor(), [node = node] {
            node->dag()->start_check();
        });
    }
    if (shown.has_value() && (news || !shown->answered)) {
        // The newest page, whatever moment was asked: a new row can share the moment of the last one shown
        shown->request.after = 0;
        response_event_.publish(shown->request.actor_id, shown->request.token, 0, own_transfers(shown->request));
    }
}

void TransactionCache::network_transfers_request(const TransferFeedRequest &request, const Responder &responder) {
    if (responder.identifiers().size() != 1) {
        return;
    }
    auto ticket = history_budget_.reserve(*responder.identifiers().begin(), 64 * 1024);
    if (!ticket) {
        return;
    }
    node->post_storage([this, request, responder, ticket = std::move(ticket)]() mutable {
        if (ticket->stopped()) {
            return;
        }
        const auto page = transfers_page(request);
        // A peer has room for one question, and it asks for the next page as soon as this one comes: that question
        // was dropped without an answer when it was faster than the end of this task
        ticket.reset();
        responder.send_response(page, MessageType::DagTransfers, SendMode::Focused, MessageStatus::Response);
    });
}

// An answer always goes back, also when this node cannot tell: the client waits for it and then asks another one
TransferFeedPage TransactionCache::transfers_page(const TransferFeedRequest &request) {
    constexpr std::size_t MaximumKeptPages = 64;
    TransferFeedPage      page { .from = request.from };
    auto                 *dag   = node->dag();
    auto                 *index = dag != nullptr ? dag->chain_index() : nullptr;
    if (index == nullptr || dag->mode() != DagMode::Full || !dag->history_complete()) {
        return page;
    }
    {
        std::lock_guard lock(waiting_mutex_);
        if (const auto kept = transfer_pages_.find(request.from); kept != transfer_pages_.end()) {
            return kept->second;
        }
    }
    const auto range = index->transfers_from(request.from, TransferPageRows, request.check);
    if (!range.has_value()) {
        return page;
    }
    const auto transactions = resolve(range->rows, ActorId());
    if (transactions.size() != range->rows.size()) {
        eWarning("[TransactionCache] {} of {} transfers from section {} have no transaction",
                 range->rows.size() - transactions.size(),
                 range->rows.size(),
                 request.from);
        return page;
    }
    page.next = range->next;
    page.more = range->more;
    page.rows.reserve(transactions.size());
    for (const auto &info : transactions) {
        page.rows.push_back(history_row(info));
    }
    if (range->total.has_value()) {
        page.checked = true;
        page.count   = range->total->count;
        page.sum     = range->total->sum;
    }
    std::lock_guard lock(waiting_mutex_);
    if (page.more && transfer_pages_.size() < MaximumKeptPages) {
        transfer_pages_.insert_or_assign(page.from, page);
    }
    return page;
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
        if (index != nullptr && dag->mode() == DagMode::Full && index->derived_index_ready()
            && dag->history_complete()) {
            for (const auto &info : collect(HistoryRequest { request.actor,
                                                             request.token,
                                                             request.reward_hidden,
                                                             request.before,
                                                             request.after })) {
                page.rows.push_back(history_row(info));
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

std::vector<TransactionInfo> TransactionCache::history_from_page(const WalletHistoryPage &page) {
    std::vector<TransactionInfo> transactions;
    std::set<std::string>        seen;
    for (const auto &row : page.rows) {
        const auto type    = magic_enum::enum_cast<TransactionType>(row.type);
        const auto section = BigNumber::create(row.section, NumeralBase::Dec);
        // A row of another wallet or another token, or one that does not read as a transaction, is left out
        if ((row.sender != page.actor && row.receiver != page.actor)
            || (!page.token.is_zero() && row.token != page.token) || !type.has_value() || !section.has_value()
            || !TransferFeed::valid(row) || (page.before != 0 && row.timestamp >= page.before)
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
