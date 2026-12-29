/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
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

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <boost/describe.hpp>

#include "chain/actor_id.h"
#include "extrachain_global.h"

class DbConnector;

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

// A light client asks for the transfers of the whole network that it does not have yet, and finds the rows of its
// wallets itself. Every client asks the same question, so no node learns which wallets it shows
struct TransferFeedRequest {
    std::uint64_t from  = 0;     // the first section that the client does not have
    bool          check = false; // with the count and the sum of all transfers before the end of the page
};
BOOST_DESCRIBE_STRUCT(TransferFeedRequest, (), (from, check))

struct TransferFeedPage {
    std::uint64_t                 from = 0;
    std::uint64_t                 next = 0; // the first section after the page; 0 when the node cannot tell
    bool                          more = false;
    std::vector<WalletHistoryRow> rows;
    bool                          checked = false;
    std::uint64_t                 count   = 0;
    std::uint64_t                 sum     = 0;
};
BOOST_DESCRIBE_STRUCT(TransferFeedPage, (), (from, next, more, rows, checked, count, sum))

// Two nodes with the same transfers have the same total. SQL counts both sides with one expression
struct TransferTotal {
    std::uint64_t count = 0;
    std::uint64_t sum   = 0;

    static constexpr const char *Columns =
        "COUNT(*) AS entries, COALESCE(SUM((section * 31 + timestamp) % 1000000007), 0) AS total";

    bool operator==(const TransferTotal &) const = default;
};

// The transfers of the network on a light client, for display only like the pages they came in
class EXTRACHAIN_EXPORT TransferFeed {
public:
    explicit TransferFeed(std::filesystem::path file);
    ~TransferFeed();

    // The first section that is not here, 0 before the first page
    [[nodiscard]] std::uint64_t next() const;
    // The whole page or nothing of it: it has to follow what is here, and every row has to read as a transaction
    bool                                        apply(const TransferFeedPage &page);
    // Goes on from this section. The rows that are here stay, and what lies between is never asked for
    bool skip_to(std::uint64_t section);
    // False once something was skipped: a node counts all transfers in its total
    [[nodiscard]] bool                          whole() const;
    [[nodiscard]] TransferTotal                 total() const;
    [[nodiscard]] std::vector<WalletHistoryRow> rows(const ActorId &actor,
                                                     const TokenId &token,
                                                     std::uint64_t  before,
                                                     std::uint64_t  after,
                                                     std::size_t    limit) const;
    void                                        clear();

    static bool valid(const WalletHistoryRow &row);

private:
    DbConnector *database() const;

    std::filesystem::path                file_;
    mutable std::mutex                   mutex_;
    mutable std::unique_ptr<DbConnector> database_;
    mutable std::uint64_t                next_  = 0;
    mutable bool                         whole_ = true;
};
