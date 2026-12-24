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

#pragma once

#include "chain/actor_id.h"
#include "chain/transaction.h"
#include "chain/transaction_status.h"
#include "runtime/event.h"
#include "runtime/work_budget.h"

#include <boost/describe.hpp>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ExtraChain::Core {
    class ExtraChainNode;
    class DeadlineTask;
} // namespace ExtraChain::Core
class Transaction;
class Responder;

// A wallet's page of transactions as a full node gives it to a light client. It is for display only: the node
// can leave rows out or make them up, and the balance is verified apart
struct WalletHistoryRequest {
    ActorId       actor;
    TokenId       token;
    std::uint64_t before        = 0; // 0 is the newest page
    bool          reward_hidden = false;
    std::uint64_t after         = 0; // only rows newer than this moment: a wallet's check for something new
};
BOOST_DESCRIBE_STRUCT(WalletHistoryRequest, (), (actor, token, before, reward_hidden, after))

struct WalletHistoryRow {
    std::string   section;
    ActorId       sender;
    ActorId       receiver;
    TokenId       token;
    int           type      = 0;
    std::uint64_t timestamp = 0;
    std::string   amount;
    std::string   hash;
};
BOOST_DESCRIBE_STRUCT(WalletHistoryRow, (), (section, sender, receiver, token, type, timestamp, amount, hash))

struct WalletHistoryPage {
    ActorId                       actor;
    TokenId                       token;
    std::uint64_t                 before        = 0;
    bool                          reward_hidden = false;
    std::uint64_t                 after         = 0;
    std::vector<WalletHistoryRow> rows;
};
BOOST_DESCRIBE_STRUCT(WalletHistoryPage, (), (actor, token, before, reward_hidden, after, rows))

// The balances of a light client are a snapshot of one section, renewed each half an hour. This tells when the
// list of a wallet shows a transaction after that section, so the snapshot has to be asked for now
class SnapshotLag {
public:
    void saw(const SectionId &section);
    // `covered` is the section of the snapshot; true at most once in the interval, whatever a node keeps answering
    [[nodiscard]] bool due(std::optional<std::uint64_t> covered, std::chrono::steady_clock::time_point now);

    static constexpr std::chrono::seconds Interval { 15 };

private:
    SectionId                                            newest_ = SectionId(-1);
    std::optional<std::chrono::steady_clock::time_point> asked_;
};

class TransactionCache {
public:
    explicit TransactionCache(ExtraChain::Core::ExtraChainNode *node);
    void make_files();
    void add(const Transaction &transaction);
    void request(ActorId actor_id, TokenId token, bool reward_hidden, std::uint64_t from_time);
    // Only what is newer than a moment, usually nothing: how a wallet without the chain learns of a new row
    void request_newer(ActorId actor_id, TokenId token, bool reward_hidden, std::uint64_t after);
    void make_cache();
    ExtraChain::Core::Event<ActorId, TokenId, int, std::vector<TransactionInfo>> &response_event();
    ExtraChain::Core::Event<const Transaction &, StatusTrx::StatusTrxType>       &self_transaction_event();
    // A full node answers history from a complete index: the request made while it was rebuilt is answered now
    void index_ready();
    // A light client asks a full node for the page, and a full node answers from its index
    void network_request(const WalletHistoryRequest &request, const Responder &responder);
    void network_response(const WalletHistoryPage &page, const Responder &responder);
    // The rows of a page that concern the wallet it was asked for, as the wallet shows them
    static std::vector<TransactionInfo> history_from_page(const WalletHistoryPage &page);

    static constexpr std::size_t HistoryPageRows = 50;

private:
    struct HistoryRequest {
        ActorId       actor_id;
        TokenId       token;
        bool          reward_hidden = false;
        std::uint64_t from_time     = 0;
        std::uint64_t after         = 0;

        bool operator==(const HistoryRequest &) const = default;
    };
    struct RemoteRequest {
        HistoryRequest request;
        std::string    peer;
        int            attempt = 0;
    };

    void adding(const Transaction &transaction);
    void prepare(const HistoryRequest &request);
    void cache();
    std::vector<TransactionInfo> collect(const HistoryRequest &request);
    void request_from_network(const HistoryRequest &request, int attempt = 0);
    void remote_timeout();

    ExtraChain::Core::ExtraChainNode                                            *node;
    ExtraChain::Core::Event<ActorId, TokenId, int, std::vector<TransactionInfo>> response_event_;
    ExtraChain::Core::Event<const Transaction &, StatusTrx::StatusTrxType>       self_transaction_event_;
    std::mutex                                                                   waiting_mutex_;
    std::optional<HistoryRequest>                                                waiting_;
    std::optional<RemoteRequest>                                                 remote_;
    std::size_t                                                                  remote_turn_ = 0;
    SnapshotLag                                                                  snapshot_lag_;
    std::shared_ptr<ExtraChain::Core::DeadlineTask>                              remote_timer_;
    // A page costs a node under a millisecond, a mining wallet's page with its rewards hidden some ten: four
    // at a time for one peer, and a queue the node clears within the five seconds a client waits
    ExtraChain::Core::WorkBudget history_budget_ { { 8 * 1024 * 1024, 512, 64 * 1024, 4 } };

    friend class Dag;
};
