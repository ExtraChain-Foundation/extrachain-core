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

#include "chain/transfer_feed.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <set>

#include <magic_enum/magic_enum.hpp>

#include "chain/transaction.h"
#include "utils/db_connector.h"

namespace {
    constexpr const char *CreateTransfers =
        "CREATE TABLE IF NOT EXISTS transfers (section INTEGER NOT NULL, sender TEXT NOT NULL, receiver TEXT NOT "
        "NULL, token TEXT NOT NULL, type INTEGER NOT NULL, timestamp INTEGER NOT NULL, amount TEXT NOT NULL, hash "
        "TEXT NOT NULL)";
    constexpr const char *CreateSenders =
        "CREATE INDEX IF NOT EXISTS transfers_sender ON transfers(sender, timestamp)";
    constexpr const char *CreateReceivers =
        "CREATE INDEX IF NOT EXISTS transfers_receiver ON transfers(receiver, timestamp)";
    constexpr const char *CreatePosition = "CREATE TABLE IF NOT EXISTS position (next INTEGER NOT NULL)";
    constexpr const char *CreateSkipped  = "CREATE TABLE IF NOT EXISTS skipped (section INTEGER NOT NULL)";

    std::optional<std::uint64_t> whole_number(std::string_view value) {
        std::uint64_t number = 0;
        const auto    parsed = std::from_chars(value.data(), value.data() + value.size(), number);
        if (value.empty() || parsed.ec != std::errc {} || parsed.ptr != value.data() + value.size()) {
            return std::nullopt;
        }
        return number;
    }

    std::uint64_t column(const DbRow &row, const std::string &name) {
        const auto found = row.find(name);
        return found == row.end() ? 0 : whole_number(found->second).value_or(0);
    }

    bool hex_digest(std::string_view value) {
        return value.size() == 64 && std::ranges::all_of(value, [](char c) {
                   return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
               });
    }

    // Digits with at most one point between them: BigNumberFloat does not survive anything else
    bool decimal_amount(std::string_view value) {
        if (value.empty() || value.size() > 80 || value.front() == '.' || value.back() == '.') {
            return false;
        }
        return std::ranges::count(value, '.') <= 1 && std::ranges::all_of(value, [](char c) {
                   return (c >= '0' && c <= '9') || c == '.';
               });
    }

    constexpr auto MaximumInteger = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
} // namespace

TransferFeed::TransferFeed(std::filesystem::path file)
    : file_(std::move(file)) {
}

TransferFeed::~TransferFeed() = default;

bool TransferFeed::valid(const WalletHistoryRow &row) {
    const auto section = whole_number(row.section);
    return section.has_value() && section.value() < MaximumInteger && row.timestamp < MaximumInteger
           && magic_enum::enum_cast<TransactionType>(row.type).has_value() && decimal_amount(row.amount)
           && hex_digest(row.hash);
}

// Opened when a light client first needs it: a full node reads its index and gets no such file
DbConnector *TransferFeed::database() const {
    if (database_) {
        return database_.get();
    }
    std::error_code error;
    std::filesystem::create_directories(file_.parent_path(), error);
    auto database = std::make_unique<DbConnector>(file_);
    if (!database->open() || database->select("PRAGMA journal_mode=WAL").empty()
        || !database->query("PRAGMA synchronous=NORMAL") || !database->query(CreateTransfers)
        || !database->query(CreateSenders) || !database->query(CreateReceivers) || !database->query(CreatePosition)
        || !database->query(CreateSkipped)) {
        eWarning("[TransferFeed] {} does not open", file_.string());
        return nullptr;
    }
    const auto position = database->select("SELECT next FROM position");
    next_               = position.empty() ? 0 : column(position.front(), "next");
    whole_              = database->select("SELECT section FROM skipped LIMIT 1").empty();
    database_           = std::move(database);
    return database_.get();
}

std::uint64_t TransferFeed::next() const {
    std::lock_guard lock(mutex_);
    return database() == nullptr ? 0 : next_;
}

bool TransferFeed::apply(const TransferFeedPage &page) {
    std::lock_guard lock(mutex_);
    auto           *database = this->database();
    if (database == nullptr || page.from != next_ || page.next < page.from || page.next >= MaximumInteger
        || (page.more && page.next == page.from)) {
        return false;
    }
    std::set<std::string_view> hashes;
    for (const auto &row : page.rows) {
        const auto section = whole_number(row.section);
        if (!valid(row) || section.value() < page.from || section.value() >= page.next
            || !hashes.insert(row.hash).second) {
            return false;
        }
    }
    if (page.next == next_) {
        return true;
    }
    if (!database->query("BEGIN IMMEDIATE")) {
        return false;
    }
    const bool written =
        std::ranges::all_of(page.rows,
                            [&](const WalletHistoryRow &row) {
                                return database->insert("transfers",
                                                        { { "section", row.section },
                                                          { "sender", row.sender.to_string() },
                                                          { "receiver", row.receiver.to_string() },
                                                          { "token", row.token.to_string() },
                                                          { "type", std::to_string(row.type) },
                                                          { "timestamp", std::to_string(row.timestamp) },
                                                          { "amount", row.amount },
                                                          { "hash", row.hash } });
                            })
        && database->query("DELETE FROM position")
        && database->insert("position", { { "next", std::to_string(page.next) } }) && database->query("COMMIT");
    if (!written) {
        static_cast<void>(database->query("ROLLBACK"));
        return false;
    }
    next_ = page.next;
    return true;
}

bool TransferFeed::skip_to(std::uint64_t section) {
    std::lock_guard lock(mutex_);
    auto           *database = this->database();
    if (database == nullptr || section >= MaximumInteger || !database->query("BEGIN IMMEDIATE")) {
        return false;
    }
    if (!database->insert("skipped", { { "section", std::to_string(section) } })
        || !database->query("DELETE FROM position")
        || !database->insert("position", { { "next", std::to_string(section) } }) || !database->query("COMMIT")) {
        static_cast<void>(database->query("ROLLBACK"));
        return false;
    }
    next_  = section;
    whole_ = false;
    return true;
}

bool TransferFeed::whole() const {
    std::lock_guard lock(mutex_);
    return database() != nullptr && whole_;
}

TransferTotal TransferFeed::total() const {
    std::lock_guard lock(mutex_);
    auto           *database = this->database();
    if (database == nullptr) {
        return {};
    }
    const auto found = database->select(std::string("SELECT ") + TransferTotal::Columns + " FROM transfers");
    return found.empty() ? TransferTotal {}
                         : TransferTotal { .count = column(found.front(), "entries"),
                                           .sum   = column(found.front(), "total") };
}

// Newest first. All rows of one moment go together, so the page after this one can start before its last moment
std::vector<WalletHistoryRow> TransferFeed::rows(const ActorId &actor,
                                                 const TokenId &token,
                                                 std::uint64_t  before,
                                                 std::uint64_t  after,
                                                 std::size_t    limit) const {
    std::lock_guard lock(mutex_);
    auto           *database = this->database();
    if (database == nullptr || limit == 0) {
        return {};
    }
    auto where = fmt::format(" FROM transfers WHERE (sender = '{0}' OR receiver = '{0}')", actor.to_string());
    if (!token.is_zero()) {
        where += fmt::format(" AND token = '{}'", token.to_string());
    }
    if (before != 0) {
        where += fmt::format(" AND timestamp < {}", std::min(before, MaximumInteger));
    }
    if (after != 0) {
        where += fmt::format(" AND timestamp > {}", std::min(after, MaximumInteger));
    }
    const auto last = database->select("SELECT timestamp" + where
                                       + fmt::format(" ORDER BY timestamp DESC LIMIT 1 OFFSET {}", limit - 1));
    if (!last.empty()) {
        where += fmt::format(" AND timestamp >= {}", column(last.front(), "timestamp"));
    }
    std::vector<WalletHistoryRow> result;
    for (const auto &row :
         database->select("SELECT section, sender, receiver, token, type, timestamp, amount, hash" + where
                          + " ORDER BY timestamp DESC, section DESC, hash")) {
        const auto sender   = ActorId::create(row.at("sender"));
        const auto receiver = ActorId::create(row.at("receiver"));
        const auto found    = TokenId::create(row.at("token"));
        if (!sender.has_value() || !receiver.has_value() || !found.has_value()) {
            continue;
        }
        result.push_back(WalletHistoryRow { .section   = row.at("section"),
                                            .sender    = sender.value(),
                                            .receiver  = receiver.value(),
                                            .token     = found.value(),
                                            .type      = static_cast<int>(column(row, "type")),
                                            .timestamp = column(row, "timestamp"),
                                            .amount    = row.at("amount"),
                                            .hash      = row.at("hash") });
    }
    return result;
}

void TransferFeed::clear() {
    std::lock_guard lock(mutex_);
    std::error_code error;
    if (!database_ && !std::filesystem::exists(file_, error)) {
        return;
    }
    auto *database = this->database();
    if (database == nullptr) {
        return;
    }
    if (database->query("BEGIN IMMEDIATE")) {
        if (database->query("DELETE FROM transfers") && database->query("DELETE FROM position")
            && database->query("DELETE FROM skipped") && database->query("COMMIT")) {
            next_  = 0;
            whole_ = true;
        } else {
            static_cast<void>(database->query("ROLLBACK"));
        }
    }
}
