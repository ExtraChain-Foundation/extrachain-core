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

#include "chain/chain_index.h"

#include <sqlite3.h>

#include <algorithm>
#include <iterator>
#include <tuple>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <limits>
#include <unordered_map>

#include "chain/dag.h"
#include "chain/transaction.h"
#include "contracts/contract_transaction.h"
#include "managers/account_controller.h"
#include "core/extrachain_node.h"
#include "utils/exc_logs.h"
#include "utils/exc_utils.h"

namespace {

    constexpr const char *DB_FILENAME = "ChainIndex.db";

    // actor/token are integer FKs into small lookup tables. The blob->id mapping
    // is cached in-process so steady-state writes cost one prepared INSERT per tx.
    constexpr const char *SCHEMA_SQL = R"(
    CREATE TABLE IF NOT EXISTS actors (
        id    INTEGER PRIMARY KEY,
        actor BLOB    UNIQUE NOT NULL
    );
    CREATE TABLE IF NOT EXISTS tokens (
        id    INTEGER PRIMARY KEY,
        actor BLOB    UNIQUE NOT NULL
    );
    CREATE TABLE IF NOT EXISTS tx_index (
        id        INTEGER PRIMARY KEY,
        section   INTEGER NOT NULL,
        sender    INTEGER NOT NULL,
        receiver  INTEGER NOT NULL,
        token     INTEGER NOT NULL,
        type      INTEGER NOT NULL,
        timestamp INTEGER NOT NULL,
        amount    TEXT    NOT NULL
    );
    CREATE INDEX IF NOT EXISTS idx_sender   ON tx_index(sender, timestamp DESC);
    CREATE INDEX IF NOT EXISTS idx_receiver ON tx_index(receiver, timestamp DESC);
    CREATE INDEX IF NOT EXISTS idx_section  ON tx_index(section);
    CREATE INDEX IF NOT EXISTS idx_sender_token_plain
        ON tx_index(sender, token, timestamp DESC) WHERE type NOT IN (4, 6);
    CREATE INDEX IF NOT EXISTS idx_receiver_token_plain
        ON tx_index(receiver, token, timestamp DESC) WHERE type NOT IN (4, 6);
    CREATE TABLE IF NOT EXISTS contract_tx_index (
        section  INTEGER NOT NULL,
        hash     TEXT    NOT NULL,
        contract TEXT    NOT NULL,
        PRIMARY KEY (section, hash, contract)
    );
    CREATE INDEX IF NOT EXISTS idx_contract_section
        ON contract_tx_index(contract, section);
    CREATE TABLE IF NOT EXISTS index_meta (
        key   TEXT PRIMARY KEY,
        value TEXT NOT NULL
    );
)";

    // A wallet that hides its rewards reads the two partial indexes: a miner has thousands of rewards between
    // two transfers, and they may be in another token. The lookup must repeat their condition word for word,
    // or SQLite does not pick them
    constexpr const char *WITHOUT_REWARDS = " AND t.type NOT IN (4, 6)";
    static_assert(static_cast<int>(TransactionType::Reward) == 4
                  && static_cast<int>(TransactionType::Conversion) == 6);

    // The rows of a light client's transfer feed: no rewards and no service records, of which the chain gets
    // thousands a day. The index holds only these rows, and its condition is repeated in each lookup
    constexpr const char *TRANSFER_ROWS = "type NOT IN (4, 6, 13, 14, 15, 16, 17, 19, 20, 22)";
    static_assert(static_cast<int>(TransactionType::StorageRegister) == 13
                  && static_cast<int>(TransactionType::StorageUnregister) == 14
                  && static_cast<int>(TransactionType::StorageProof) == 15
                  && static_cast<int>(TransactionType::MiningSettlement) == 16
                  && static_cast<int>(TransactionType::IntentCancel) == 17
                  && static_cast<int>(TransactionType::StakeRequest) == 19
                  && static_cast<int>(TransactionType::StakeRelease) == 20
                  && static_cast<int>(TransactionType::MiningRejected) == 22);

    constexpr const char *DERIVED_INDEX_VERSION = "2";
    constexpr long long   NO_SEALED_POSITION    = -2;
    constexpr std::size_t LIVE_WRITE_BATCH_SIZE = 128;
    constexpr auto        LIVE_WRITE_BATCH_AGE  = std::chrono::milliseconds(250);
    // The rows of one wallet at one moment that a history page completes
    constexpr int MaximumMomentRows = 4096;

    std::uint64_t section_to_u64(const SectionId &id) {
        auto i = id.to_int();
        if (i.has_value() && *i >= 0)
            return static_cast<std::uint64_t>(*i);
        try {
            return std::stoull(id.to_string());
        } catch (...) {
            return 0;
        }
    }

    // Hex string -> raw bytes. Returns empty on malformed input.
    std::vector<std::uint8_t> hex_to_blob(const std::string &hex) {
        std::vector<std::uint8_t> out;
        if (hex.size() % 2 != 0)
            return out;
        out.reserve(hex.size() / 2);
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'a' && c <= 'f')
                return c - 'a' + 10;
            if (c >= 'A' && c <= 'F')
                return c - 'A' + 10;
            return -1;
        };
        for (std::size_t i = 0; i < hex.size(); i += 2) {
            int hi = nibble(hex[i]);
            int lo = nibble(hex[i + 1]);
            if (hi < 0 || lo < 0)
                return {};
            out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
        }
        return out;
    }

    std::string blob_to_hex(const void *data, int size) {
        static constexpr char digits[] = "0123456789abcdef";
        const auto           *p        = static_cast<const std::uint8_t *>(data);
        std::string           out;
        out.resize(size * 2);
        for (int i = 0; i < size; ++i) {
            out[i * 2]     = digits[p[i] >> 4];
            out[i * 2 + 1] = digits[p[i] & 0xF];
        }
        return out;
    }

    // Caches blob -> rowid for actors/tokens. Used on hot write path so the typical
    // case (actor seen recently) is one map lookup, not a SELECT.
    struct BlobIdCache {
        struct ByteVecHash {
            std::size_t operator()(const std::vector<std::uint8_t> &v) const noexcept {
                std::size_t h = 1469598103934665603ull; // FNV-1a 64
                for (auto b : v) {
                    h ^= b;
                    h *= 1099511628211ull;
                }
                return h;
            }
        };
        std::unordered_map<std::vector<std::uint8_t>, sqlite3_int64, ByteVecHash> map;
    };

} // namespace

struct ChainIndex::Impl {
    ExtraChain::Core::ExtraChainNode *node = nullptr;
    sqlite3        *db   = nullptr;

    sqlite3_stmt *stmt_insert_tx               = nullptr;
    sqlite3_stmt *stmt_delete_section          = nullptr;
    sqlite3_stmt *stmt_find_sent               = nullptr;
    sqlite3_stmt *stmt_find_sent_token         = nullptr;
    sqlite3_stmt *stmt_find_recv               = nullptr;
    sqlite3_stmt *stmt_find_recv_token         = nullptr;
    sqlite3_stmt *stmt_find_sent_plain         = nullptr;
    sqlite3_stmt *stmt_find_sent_token_plain   = nullptr;
    sqlite3_stmt *stmt_find_recv_plain         = nullptr;
    sqlite3_stmt *stmt_find_recv_token_plain   = nullptr;
    sqlite3_stmt *stmt_row_count               = nullptr;
    sqlite3_stmt *stmt_last_section            = nullptr;
    sqlite3_stmt *stmt_delete_contract_section = nullptr;
    sqlite3_stmt *stmt_insert_contract_tx      = nullptr;
    sqlite3_stmt *stmt_find_contract_sections  = nullptr;
    sqlite3_stmt *stmt_actor_select            = nullptr;
    sqlite3_stmt *stmt_actor_insert            = nullptr;
    sqlite3_stmt *stmt_token_select            = nullptr;
    sqlite3_stmt *stmt_token_insert            = nullptr;
    sqlite3_stmt *stmt_actor_blob_by_id        = nullptr;
    sqlite3_stmt *stmt_token_blob_by_id        = nullptr;
    sqlite3_stmt *stmt_count_actor_type_since  = nullptr;
    sqlite3_stmt *stmt_transfers_end           = nullptr;
    sqlite3_stmt *stmt_transfers               = nullptr;
    sqlite3_stmt *stmt_transfers_total         = nullptr;

    mutable std::mutex                    write_mutex;
    bool                                  derived_index_ready  = false;
    std::atomic<long long>                sealed_through       = NO_SEALED_POSITION;
    bool                                  write_batch_open     = false;
    std::size_t                           write_batch_sections = 0;
    std::chrono::steady_clock::time_point write_batch_started;

    // Taken after write_mutex when both are necessary. Not held during database work.
    std::mutex                   queued_mutex;
    std::map<SectionId, Section> queued_sections;

    BlobIdCache actor_cache;
    BlobIdCache token_cache;

    ~Impl() {
        if (db && flush_write_batch() && derived_index_ready) {
            exec("INSERT OR REPLACE INTO index_meta(key, value) VALUES ('clean_shutdown', '1')");
        }

        auto finalize = [](sqlite3_stmt *&s) {
            if (s)
                sqlite3_finalize(s);
            s = nullptr;
        };
        finalize(stmt_insert_tx);
        finalize(stmt_delete_section);
        finalize(stmt_find_sent);
        finalize(stmt_find_sent_token);
        finalize(stmt_find_recv);
        finalize(stmt_find_recv_token);
        finalize(stmt_find_sent_plain);
        finalize(stmt_find_sent_token_plain);
        finalize(stmt_find_recv_plain);
        finalize(stmt_find_recv_token_plain);
        finalize(stmt_row_count);
        finalize(stmt_last_section);
        finalize(stmt_delete_contract_section);
        finalize(stmt_insert_contract_tx);
        finalize(stmt_find_contract_sections);
        finalize(stmt_actor_select);
        finalize(stmt_actor_insert);
        finalize(stmt_token_select);
        finalize(stmt_token_insert);
        finalize(stmt_actor_blob_by_id);
        finalize(stmt_token_blob_by_id);
        finalize(stmt_count_actor_type_since);
        finalize(stmt_transfers_end);
        finalize(stmt_transfers);
        finalize(stmt_transfers_total);
        if (db) {
            sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
            sqlite3_close(db);
        }
    }

    bool exec(const char *sql) {
        char *err = nullptr;
        int   rc  = sqlite3_exec(db, sql, nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            derived_index_ready = false;
            std::string msg = err ? err : "?";
            sqlite3_free(err);
            eWarning("[ChainIndex] SQL error: {} | sql: {}", msg, sql);
            return false;
        }
        return true;
    }

    bool begin_write_batch() {
        if (write_batch_open)
            return true;
        if (!exec("BEGIN IMMEDIATE"))
            return false;
        write_batch_open     = true;
        write_batch_sections = 0;
        write_batch_started  = std::chrono::steady_clock::now();
        return true;
    }

    void rollback_write_batch() {
        derived_index_ready = false;
        if (write_batch_open)
            exec("ROLLBACK");
        write_batch_open     = false;
        write_batch_sections = 0;
        // IDs inserted by the rolled-back transaction no longer exist. Clear
        // both derived caches so the next write resolves committed IDs again.
        actor_cache.map.clear();
        token_cache.map.clear();
    }

    bool flush_write_batch() {
        if (!write_batch_open)
            return true;
        if (!exec("COMMIT")) {
            rollback_write_batch();
            return false;
        }
        write_batch_open     = false;
        write_batch_sections = 0;
        return true;
    }

    bool finish_section_write() {
        ++write_batch_sections;
        const auto age = std::chrono::steady_clock::now() - write_batch_started;
        if (write_batch_sections < LIVE_WRITE_BATCH_SIZE && age < LIVE_WRITE_BATCH_AGE)
            return true;
        return flush_write_batch();
    }

    // The caller holds write_mutex, so no other write can be between this and its rows.
    auto take_queued_section(const SectionId &id) {
        std::lock_guard<std::mutex> lock(queued_mutex);
        return queued_sections.extract(id);
    }

    void drop_queued_sections() {
        std::lock_guard<std::mutex> lock(queued_mutex);
        queued_sections.clear();
    }

    bool invalidate_derived_index() {
        derived_index_ready = false;
        sealed_through      = NO_SEALED_POSITION;
        return flush_write_batch()
               && exec(
                   "INSERT OR REPLACE INTO index_meta(key, value) VALUES ('derived_index_version', 'rebuilding')");
    }

    // The rows below the first changed section stay: the next rebuild, also after a restart, appends only the
    // tail above them. Without a position to keep the whole index is rebuilt
    bool invalidate_derived_index_from(long long from) {
        const long long sealed = sealed_through;
        if (sealed == NO_SEALED_POSITION) {
            if (derived_index_ready)
                eLog("[ChainIndex] The whole index is invalidated from section {}: no sealed position", from);
            return derived_index_ready ? invalidate_derived_index() : true;
        }
        if (from <= 0) {
            eLog("[ChainIndex] The whole index is invalidated: the change starts at section {}", from);
            return invalidate_derived_index();
        }
        const long long kept = std::min(sealed, from - 1);
        if (!derived_index_ready && kept == sealed)
            return true;
        derived_index_ready = false;
        sealed_through      = kept;
        // The version stays current and the shutdown stays unclean, so a restart recovers the same tail
        return flush_write_batch()
               && exec(fmt::format("INSERT OR REPLACE INTO index_meta(key, value) VALUES ('sealed_through', '{}')",
                                   kept)
                           .c_str());
    }

    sqlite3_stmt *prepare(const char *sql) {
        sqlite3_stmt *s = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK) {
            eWarning("[ChainIndex] prepare failed: {} | sql: {}", sqlite3_errmsg(db), sql);
            return nullptr;
        }
        return s;
    }

    std::string read_meta(const char *key) {
        std::string value;
        auto       *statement = prepare("SELECT value FROM index_meta WHERE key = ?");
        if (statement == nullptr)
            return value;
        sqlite3_bind_text(statement, 1, key, -1, SQLITE_STATIC);
        if (sqlite3_step(statement) == SQLITE_ROW) {
            const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(statement, 0));
            if (text != nullptr)
                value = text;
        }
        sqlite3_finalize(statement);
        return value;
    }

    bool open() {
        std::filesystem::create_directories(ChainConst::DAG_CACHE_FOLDER);
        auto path = ChainConst::DAG_CACHE_FOLDER + "/" + DB_FILENAME;

        if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
            eWarning("[ChainIndex] Failed to open {}: {}", path, sqlite3_errmsg(db));
            sqlite3_close(db);
            db = nullptr;
            return false;
        }

        exec("PRAGMA journal_mode = WAL");
        exec("PRAGMA synchronous = NORMAL");
        exec("PRAGMA temp_store = MEMORY");
        const auto full_node = node == nullptr || node->runtime_profile() == RuntimeProfile::FullNode;
        exec(full_node ? "PRAGMA cache_size = -32000" : "PRAGMA cache_size = -4000");
        sqlite3_wal_autocheckpoint(db, full_node ? 4096 : 1024);
        exec(full_node ? "PRAGMA journal_size_limit = 67108864" : "PRAGMA journal_size_limit = 16777216");

        if (!exec(SCHEMA_SQL)) {
            return false;
        }

        bool          has_hash = false;
        sqlite3_stmt *columns  = nullptr;
        if (sqlite3_prepare_v2(db, "PRAGMA table_info(tx_index)", -1, &columns, nullptr) == SQLITE_OK) {
            while (sqlite3_step(columns) == SQLITE_ROW) {
                const auto *name = reinterpret_cast<const char *>(sqlite3_column_text(columns, 1));
                if (name != nullptr && std::string_view(name) == "hash") {
                    has_hash = true;
                    break;
                }
            }
        }
        if (columns != nullptr)
            sqlite3_finalize(columns);
        if (has_hash) {
            if (!exec("BEGIN IMMEDIATE") || !exec("ALTER TABLE tx_index RENAME TO tx_index_with_hash")
                || !exec("CREATE TABLE tx_index ("
                         "id INTEGER PRIMARY KEY, section INTEGER NOT NULL, sender INTEGER NOT NULL,"
                         "receiver INTEGER NOT NULL, token INTEGER NOT NULL, type INTEGER NOT NULL,"
                         "timestamp INTEGER NOT NULL, amount TEXT NOT NULL)")
                || !exec("INSERT INTO tx_index(id,section,sender,receiver,token,type,timestamp,amount)"
                         " SELECT id,section,sender,receiver,token,type,timestamp,amount FROM tx_index_with_hash")
                || !exec("DROP TABLE tx_index_with_hash")
                || !exec("CREATE INDEX idx_sender ON tx_index(sender, timestamp DESC)")
                || !exec("CREATE INDEX idx_receiver ON tx_index(receiver, timestamp DESC)")
                || !exec("CREATE INDEX idx_section ON tx_index(section)")
                || !exec("CREATE INDEX idx_sender_token_plain ON tx_index(sender, token, timestamp DESC)"
                         " WHERE type NOT IN (4, 6)")
                || !exec("CREATE INDEX idx_receiver_token_plain ON tx_index(receiver, token, timestamp DESC)"
                         " WHERE type NOT IN (4, 6)")
                || !exec("UPDATE index_meta SET value='2'"
                         " WHERE key='derived_index_version' AND value='1'")
                || !exec("COMMIT")) {
                exec("ROLLBACK");
                return false;
            }
        }

        // After the table is in its present shape: the change of an old one drops it with its indexes
        if (!exec(fmt::format("CREATE INDEX IF NOT EXISTS idx_transfers ON tx_index(section, timestamp) WHERE {}",
                              TRANSFER_ROWS)
                      .c_str())) {
            return false;
        }
        // The first start with this index reads the whole table for it, and the pages stayed in memory: 25 MB
        exec("PRAGMA shrink_memory");

        const bool current  = read_meta("derived_index_version") == DERIVED_INDEX_VERSION;
        derived_index_ready = current && read_meta("clean_shutdown") == "1";
        if (current) {
            const auto position = read_meta("sealed_through");
            long long  value    = NO_SEALED_POSITION;
            const auto parsed   = std::from_chars(position.data(), position.data() + position.size(), value);
            if (parsed.ec == std::errc {} && parsed.ptr == position.data() + position.size() && value >= -1)
                sealed_through = value;
        }

        // Canonical sections and this derived database have separate commits.
        // A process exit between them requires replay, even when the index schema is current.
        if (!exec("INSERT OR REPLACE INTO index_meta(key, value) VALUES ('clean_shutdown', '0')"))
            return false;

        // Prepared statements
        stmt_insert_tx = prepare(
            "INSERT INTO tx_index"
            " (section, sender, receiver, token, type, timestamp, amount)"
            " VALUES (?, ?, ?, ?, ?, ?, ?)");
        stmt_delete_section = prepare("DELETE FROM tx_index WHERE section = ?");

        // Column order in every SELECT below must match row_to_entry().
        const char *select_cols =
            "SELECT t.section, sa.actor, ra.actor, tk.actor, t.type, t.timestamp, t.amount"
            " FROM tx_index t"
            " JOIN actors sa ON sa.id = t.sender"
            " JOIN actors ra ON ra.id = t.receiver"
            " JOIN tokens tk ON tk.id = t.token";

        // Both ends of the time range are plain comparisons, so the lookup starts at the asked moment in the
        // index. As "? = 0 OR timestamp < ?" it walked every newer row of the wallet first
        auto build = [&](const char *side, bool with_token, bool without_rewards) {
            std::string sql = select_cols;
            sql += " WHERE t.";
            sql += side;
            sql += " = ?";
            if (with_token)
                sql += " AND t.token = ?";
            if (without_rewards)
                sql += WITHOUT_REWARDS;
            sql += " AND t.timestamp < ? AND t.timestamp > ? ORDER BY t.timestamp DESC LIMIT ?";
            return prepare(sql.c_str());
        };

        stmt_find_sent             = build("sender", false, false);
        stmt_find_sent_token       = build("sender", true, false);
        stmt_find_recv             = build("receiver", false, false);
        stmt_find_recv_token       = build("receiver", true, false);
        stmt_find_sent_plain       = build("sender", false, true);
        stmt_find_sent_token_plain = build("sender", true, true);
        stmt_find_recv_plain       = build("receiver", false, true);
        stmt_find_recv_token_plain = build("receiver", true, true);

        stmt_row_count               = prepare("SELECT COUNT(*) FROM tx_index");
        stmt_last_section            = prepare("SELECT COALESCE(MAX(section), -1) FROM tx_index");
        stmt_delete_contract_section = prepare("DELETE FROM contract_tx_index WHERE section = ?");
        stmt_insert_contract_tx =
            prepare("INSERT OR IGNORE INTO contract_tx_index(section, hash, contract) VALUES (?, ?, ?)");
        stmt_find_contract_sections = prepare(
            "SELECT DISTINCT section FROM contract_tx_index"
            " WHERE contract = ? AND section >= ? ORDER BY section");

        stmt_actor_select           = prepare("SELECT id FROM actors WHERE actor = ?");
        stmt_actor_insert           = prepare("INSERT INTO actors(actor) VALUES (?)");
        stmt_actor_blob_by_id       = prepare("SELECT actor FROM actors WHERE id = ?");
        stmt_token_select           = prepare("SELECT id FROM tokens WHERE actor = ?");
        stmt_token_insert           = prepare("INSERT INTO tokens(actor) VALUES (?)");
        stmt_token_blob_by_id       = prepare("SELECT actor FROM tokens WHERE id = ?");
        stmt_count_actor_type_since = prepare(
            "SELECT COUNT(*) FROM tx_index"
            " WHERE type = ? AND timestamp >= ? AND (sender = ? OR receiver = ?)");
        stmt_transfers_end   = prepare(fmt::format("SELECT section FROM tx_index WHERE {} AND section >= ?"
                                                   " ORDER BY section LIMIT 1 OFFSET ?",
                                                 TRANSFER_ROWS)
                                         .c_str());
        stmt_transfers       = prepare(fmt::format("{} WHERE t.{} AND t.section >= ? AND t.section < ?"
                                                   " ORDER BY t.section, t.timestamp, t.id",
                                             select_cols,
                                             TRANSFER_ROWS)
                                     .c_str());
        stmt_transfers_total = prepare(
            fmt::format("SELECT {} FROM tx_index WHERE {} AND section < ?", TransferTotal::Columns, TRANSFER_ROWS)
                .c_str());

        return stmt_insert_tx && stmt_delete_section && stmt_find_sent && stmt_find_sent_token && stmt_find_recv
               && stmt_find_recv_token && stmt_find_sent_plain && stmt_find_sent_token_plain
               && stmt_find_recv_plain && stmt_find_recv_token_plain && stmt_row_count && stmt_last_section
               && stmt_delete_contract_section && stmt_insert_contract_tx && stmt_find_contract_sections
               && stmt_actor_select && stmt_actor_insert && stmt_token_select && stmt_token_insert
               && stmt_actor_blob_by_id && stmt_token_blob_by_id && stmt_count_actor_type_since
               && stmt_transfers_end && stmt_transfers && stmt_transfers_total;
    }

    bool should_index(const Transaction &tx) const {
        if (!node)
            return true;
        auto *dag = node->dag();
        if (!dag || dag->mode() == DagMode::Full)
            return true;
        auto *ac = node->account_controller();
        if (!ac || ac->empty())
            return false;
        auto actors = ac->accounts_ids();
        for (const auto &a : actors) {
            if (tx.sender() == a || tx.receiver() == a)
                return true;
        }
        return false;
    }

    sqlite3_int64 get_or_create_id(BlobIdCache                     &cache,
                                   sqlite3_stmt                    *select,
                                   sqlite3_stmt                    *insert,
                                   const std::vector<std::uint8_t> &blob) {
        auto it = cache.map.find(blob);
        if (it != cache.map.end())
            return it->second;

        sqlite3_reset(select);
        sqlite3_bind_blob(select, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(select) == SQLITE_ROW) {
            sqlite3_int64 id = sqlite3_column_int64(select, 0);
            sqlite3_reset(select);
            cache.map.emplace(blob, id);
            return id;
        }
        sqlite3_reset(select);

        sqlite3_reset(insert);
        sqlite3_bind_blob(insert, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(insert) != SQLITE_DONE) {
            eWarning("[ChainIndex] actor/token insert failed: {}", sqlite3_errmsg(db));
            return -1;
        }
        sqlite3_int64 id = sqlite3_last_insert_rowid(db);
        cache.map.emplace(blob, id);
        return id;
    }

    bool insert_tx(const Transaction &tx, const SectionId &section_id) {
        if (!should_index(tx))
            return true;

        auto sender_blob   = hex_to_blob(tx.sender().to_string());
        auto receiver_blob = hex_to_blob(tx.receiver().to_string());
        auto token_blob    = hex_to_blob(tx.token().to_string());
        if (sender_blob.empty() || receiver_blob.empty() || token_blob.empty()) {
            return false;
        }

        auto sender_id   = get_or_create_id(actor_cache, stmt_actor_select, stmt_actor_insert, sender_blob);
        auto receiver_id = get_or_create_id(actor_cache, stmt_actor_select, stmt_actor_insert, receiver_blob);
        auto token_id    = get_or_create_id(token_cache, stmt_token_select, stmt_token_insert, token_blob);
        if (sender_id < 0 || receiver_id < 0 || token_id < 0)
            return false;

        std::string amount = tx.amount().to_string();

        auto *s = stmt_insert_tx;
        sqlite3_reset(s);
        sqlite3_bind_int64(s, 1, static_cast<sqlite3_int64>(section_to_u64(section_id)));
        sqlite3_bind_int64(s, 2, sender_id);
        sqlite3_bind_int64(s, 3, receiver_id);
        sqlite3_bind_int64(s, 4, token_id);
        sqlite3_bind_int(s, 5, static_cast<int>(tx.type()));
        sqlite3_bind_int64(s, 6, static_cast<sqlite3_int64>(tx.timestamp()));
        sqlite3_bind_text(s, 7, amount.c_str(), -1, SQLITE_TRANSIENT);

        if (sqlite3_step(s) != SQLITE_DONE) {
            eWarning("[ChainIndex] insert failed: {}", sqlite3_errmsg(db));
            return false;
        }

        if (!is_contract_transaction(tx.type()))
            return true;
        if (!tx.meta().has_value())
            return false;
        const auto metadata = Json::deserialize<ContractTransactionData>(*tx.meta());
        if (!metadata.has_value() || metadata->schema != 4)
            return false;

        std::vector<std::string> contracts;
        contracts.reserve(metadata->transitions.size() + 1);
        contracts.push_back(tx.receiver().to_string());
        for (const auto &transition : metadata->transitions) {
            if (!transition.contract_id.empty())
                contracts.push_back(transition.contract_id);
        }
        std::ranges::sort(contracts);
        contracts.erase(std::ranges::unique(contracts).begin(), contracts.end());
        for (const auto &contract : contracts) {
            sqlite3_reset(stmt_insert_contract_tx);
            sqlite3_clear_bindings(stmt_insert_contract_tx);
            sqlite3_bind_int64(stmt_insert_contract_tx, 1, static_cast<sqlite3_int64>(section_to_u64(section_id)));
            sqlite3_bind_text(stmt_insert_contract_tx, 2, tx.hash().c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt_insert_contract_tx, 3, contract.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt_insert_contract_tx) != SQLITE_DONE) {
                eWarning("[ChainIndex] contract insert failed: {}", sqlite3_errmsg(db));
                return false;
            }
        }
        return true;
    }

    bool replace_section(const Section &section) {
        for (auto *statement : { stmt_delete_section, stmt_delete_contract_section }) {
            sqlite3_reset(statement);
            sqlite3_bind_int64(statement, 1, static_cast<sqlite3_int64>(section_to_u64(section.id)));
            if (sqlite3_step(statement) != SQLITE_DONE) {
                eWarning("[ChainIndex] section cleanup failed: {}", sqlite3_errmsg(db));
                return false;
            }
        }
        return std::ranges::all_of(section.transactions, [&](const Transaction &transaction) {
            return insert_tx(transaction, section.id);
        });
    }

    // Adds the rows of all sections from `first`. The caller removed the old rows.
    // Returns the new sealed position. It moves only through complete packed frames,
    // because a section that cannot be read looks like a missing section.
    std::optional<long long> append_sections(Dag                   &dag,
                                             long long              first,
                                             const std::stop_token &stop,
                                             std::uint64_t         &count) {
        const auto cancel = [this]() -> std::optional<long long> {
            exec("ROLLBACK");
            actor_cache.map.clear();
            token_cache.map.clear();
            return std::nullopt;
        };
        // Read the packed limit first: a section that changes later stays hot or above it.
        const SectionId packed = dag.last_packed_section();
        const SectionId last   = dag.current_section();
        long long       sealed = first - 1;
        if (!exec("BEGIN IMMEDIATE"))
            return std::nullopt;
        SectionId through;
        for (SectionId from(first); from <= last; from = through + 1) {
            if (stop.stop_requested())
                return cancel();
            through =
                std::min(from <= packed ? std::min(packed, last) : last, from + Pack::SECTIONS_PER_FRAME - 1);
            const auto sections = dag.read_section_batch(from, through);
            for (const auto &[_, section] : sections) {
                for (const auto &tx : section.transactions) {
                    if (stop.stop_requested() || !insert_tx(tx, section.id))
                        return cancel();
                    count++;
                    if (count % 10000 == 0) {
                        if (!exec("COMMIT") || !exec("BEGIN IMMEDIATE"))
                            return cancel();
                        eLog("[ChainIndex] Rebuild progress: {} tx", count);
                    }
                }
            }
            if (from == SectionId(sealed + 1) && through <= packed && dag.has_pack(from)
                && SectionId(sections.size()) == through - from + 1)
                sealed += static_cast<long long>(sections.size());
        }
        if (!exec("COMMIT"))
            return cancel();
        return sealed;
    }

    // Replaces the rows that a process stop can leave stale: the hot sections at or
    // below the sealed position and all sections above it.
    bool recover_tail(Dag &dag, const std::stop_token &stop) {
        const long long sealed = sealed_through;
        if (stop.stop_requested() || !flush_write_batch())
            return false;
        std::size_t hot_count = 0;
        if (sealed >= 0) {
            const auto hot = dag.hot_section_ids(SectionId(0), SectionId(sealed));
            if (!hot.has_value() || !begin_write_batch())
                return false;
            for (const auto &id : hot.value()) {
                const auto found   = dag.read_section_batch(id, id);
                const auto section = found.find(id);
                if (!replace_section(section == found.end() ? Section { .id = id } : section->second)) {
                    rollback_write_batch();
                    return false;
                }
            }
            if (!flush_write_batch())
                return false;
            hot_count = hot.value().size();
        }
        const auto remove_tail = fmt::format(
            "DELETE FROM tx_index WHERE section > {0};"
            "DELETE FROM contract_tx_index WHERE section > {0}",
            sealed);
        if (!exec(remove_tail.c_str()))
            return false;
        std::uint64_t count    = 0;
        const auto    position = append_sections(dag, sealed + 1, stop, count);
        if (!position.has_value() || !complete_rebuild(position.value()))
            return false;
        eLog("[ChainIndex] Tail rebuild done, {} tx above section {}, {} hot sections below it",
             count,
             sealed,
             hot_count);
        return true;
    }

    bool complete_rebuild(long long sealed) {
        // One statement, so the version is never current with an older position.
        derived_index_ready = exec(fmt::format("INSERT OR REPLACE INTO index_meta(key, value)"
                                               " VALUES ('derived_index_version', '{}'), ('sealed_through', '{}')",
                                               DERIVED_INDEX_VERSION,
                                               sealed)
                                       .c_str());
        if (derived_index_ready)
            sealed_through = sealed;
        return derived_index_ready;
    }

    void write_section(const Section &s) {
        if (!begin_write_batch())
            return;
        if (!replace_section(s)) {
            rollback_write_batch();
            return;
        }
        finish_section_write();
    }

    static ChainIndexEntry row_to_entry(sqlite3_stmt *s) {
        // Column order: section, sender_blob, receiver_blob, token_blob, type,
        // timestamp, amount. Hash isn't stored — callers fetch it via Dag if needed.
        ChainIndexEntry e;
        e.section_id             = SectionId(static_cast<long long>(sqlite3_column_int64(s, 0)));
        e.sender                 = blob_to_hex(sqlite3_column_blob(s, 1), sqlite3_column_bytes(s, 1));
        e.receiver               = blob_to_hex(sqlite3_column_blob(s, 2), sqlite3_column_bytes(s, 2));
        e.token                  = blob_to_hex(sqlite3_column_blob(s, 3), sqlite3_column_bytes(s, 3));
        e.type                   = sqlite3_column_int(s, 4);
        e.timestamp              = static_cast<std::uint64_t>(sqlite3_column_int64(s, 5));
        const unsigned char *amt = sqlite3_column_text(s, 6);
        e.amount                 = amt ? reinterpret_cast<const char *>(amt) : "";
        return e;
    }

    std::vector<ChainIndexEntry> run_select_one_side(sqlite3_stmt      *no_token,
                                                     sqlite3_stmt      *with_token,
                                                     const std::string &actor_hex,
                                                     const std::string &token_hex,
                                                     std::uint64_t      before_ts,
                                                     int                limit,
                                                     std::uint64_t      after_ts = 0) const {
        std::vector<ChainIndexEntry> out;
        out.reserve(limit);

        auto actor_blob = hex_to_blob(actor_hex);
        if (actor_blob.empty())
            return out;

        // Resolve actor blob -> id once. If the actor has never been seen,
        // there's nothing to return.
        auto find_id = [this](sqlite3_stmt *select, const std::vector<std::uint8_t> &blob) -> sqlite3_int64 {
            sqlite3_reset(select);
            sqlite3_bind_blob(select, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(select) == SQLITE_ROW) {
                const auto id = sqlite3_column_int64(select, 0);
                sqlite3_reset(select);
                return id;
            }
            sqlite3_reset(select);
            return -1;
        };

        auto actor_id = find_id(stmt_actor_select, actor_blob);
        if (actor_id < 0)
            return out;

        sqlite3_int64 token_id = -1;
        if (!token_hex.empty()) {
            auto token_blob = hex_to_blob(token_hex);
            if (token_blob.empty())
                return out;
            token_id = find_id(stmt_token_select, token_blob);
            if (token_id < 0)
                return out;
        }

        sqlite3_stmt *s     = token_hex.empty() ? no_token : with_token;
        const auto    query = [&](sqlite3_int64 upper, sqlite3_int64 lower, int rows) {
            sqlite3_reset(s);
            int idx = 1;
            sqlite3_bind_int64(s, idx++, actor_id);
            if (!token_hex.empty()) {
                sqlite3_bind_int64(s, idx++, token_id);
            }
            sqlite3_bind_int64(s, idx++, upper);
            sqlite3_bind_int64(s, idx++, lower);
            sqlite3_bind_int(s, idx++, rows);
            std::vector<ChainIndexEntry> found;
            while (sqlite3_step(s) == SQLITE_ROW) {
                found.push_back(row_to_entry(s));
            }
            sqlite3_reset(s);
            return found;
        };

        // 0 means no bound on that side: the largest value above, and below a value under the moment 0
        constexpr auto no_upper = std::numeric_limits<sqlite3_int64>::max();
        const auto     bounded  = [](std::uint64_t moment) {
            return moment > static_cast<std::uint64_t>(no_upper) ? no_upper : static_cast<sqlite3_int64>(moment);
        };
        out = query(before_ts == 0 ? no_upper : bounded(before_ts),
                    after_ts == 0 ? sqlite3_int64 { -1 } : bounded(after_ts),
                    limit);
        // The next page asks for rows older than the last moment of this one: all transactions of a batch share
        // one moment, and the limit must not leave some of them behind
        if (limit > 0 && static_cast<int>(out.size()) == limit) {
            const auto last = bounded(out.back().timestamp);
            if (last < no_upper) {
                std::erase_if(out, [&](const ChainIndexEntry &entry) {
                    return bounded(entry.timestamp) == last;
                });
                auto moment = query(last + 1, last - 1, MaximumMomentRows);
                out.insert(out.end(),
                           std::make_move_iterator(moment.begin()),
                           std::make_move_iterator(moment.end()));
            }
        }
        return out;
    }
};

ChainIndex::ChainIndex(ExtraChain::Core::ExtraChainNode *node)
    : impl_(std::make_unique<Impl>()) {
    impl_->node = node;
    if (!impl_->open()) {
        impl_->derived_index_ready = false;
        eCritical("[ChainIndex] Failed to initialize index database");
    }
}

ChainIndex::~ChainIndex() = default;

void ChainIndex::on_section_written(const Section &s) {
    if (!impl_->db)
        return;

    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    impl_->take_queued_section(s.id);
    impl_->write_section(s);
}

void ChainIndex::queue_section(Section s) {
    if (!impl_->db)
        return;

    std::lock_guard<std::mutex> lock(impl_->queued_mutex);
    const auto                  id = s.id;
    impl_->queued_sections.insert_or_assign(id, std::move(s));
}

void ChainIndex::write_queued_section(const SectionId &id) {
    if (!impl_->db)
        return;

    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    const auto                  queued = impl_->take_queued_section(id);
    if (!queued.empty())
        impl_->write_section(queued.mapped());
}

std::vector<ChainIndexEntry> ChainIndex::find_sent_by(const std::string &actor,
                                                      const std::string &token,
                                                      std::uint64_t      before_timestamp,
                                                      int                limit) const {
    if (!impl_->db)
        return {};
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    return impl_->run_select_one_side(impl_->stmt_find_sent,
                                      impl_->stmt_find_sent_token,
                                      actor,
                                      token,
                                      before_timestamp,
                                      limit);
}

std::vector<ChainIndexEntry> ChainIndex::find_received_by(const std::string &actor,
                                                          const std::string &token,
                                                          std::uint64_t      before_timestamp,
                                                          int                limit) const {
    if (!impl_->db)
        return {};
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    return impl_->run_select_one_side(impl_->stmt_find_recv,
                                      impl_->stmt_find_recv_token,
                                      actor,
                                      token,
                                      before_timestamp,
                                      limit);
}

std::vector<SectionId> ChainIndex::find_contract_sections(const std::string &contract,
                                                          const SectionId   &from_section) const {
    std::vector<SectionId> sections;
    if (!impl_->db || !impl_->stmt_find_contract_sections || contract.empty())
        return sections;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    auto                       *statement = impl_->stmt_find_contract_sections;
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
    sqlite3_bind_text(statement, 1, contract.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(statement, 2, static_cast<sqlite3_int64>(section_to_u64(from_section)));
    while (sqlite3_step(statement) == SQLITE_ROW) {
        sections.emplace_back(static_cast<long long>(sqlite3_column_int64(statement, 0)));
    }
    sqlite3_reset(statement);
    return sections;
}

bool ChainIndex::derived_index_ready() const {
    if (!impl_->db)
        return false;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    return impl_->derived_index_ready;
}

bool ChainIndex::invalidate_derived_index(std::source_location where) {
    if (!impl_->db)
        return false;
    eLog("[ChainIndex] The whole index is invalidated by {}:{}",
         std::filesystem::path(where.file_name()).filename().string(),
         where.line());
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    return impl_->invalidate_derived_index();
}

bool ChainIndex::invalidate_derived_index_from(const SectionId &from) {
    if (!impl_->db)
        return false;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    return impl_->invalidate_derived_index_from(from < SectionId(0) ? 0 : static_cast<long long>(section_to_u64(from)));
}

std::vector<ChainIndexEntry> ChainIndex::find_for_actor(const std::string &actor,
                                                        const std::string &token,
                                                        std::uint64_t      before_timestamp,
                                                        int                limit,
                                                        std::uint64_t      after_timestamp,
                                                        bool               without_rewards) const {
    if (!impl_->db)
        return {};

    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    auto sent = impl_->run_select_one_side(without_rewards ? impl_->stmt_find_sent_plain : impl_->stmt_find_sent,
                                           without_rewards ? impl_->stmt_find_sent_token_plain
                                                           : impl_->stmt_find_sent_token,
                                           actor,
                                           token,
                                           before_timestamp,
                                           limit,
                                           after_timestamp);
    auto recv = impl_->run_select_one_side(without_rewards ? impl_->stmt_find_recv_plain : impl_->stmt_find_recv,
                                           without_rewards ? impl_->stmt_find_recv_token_plain
                                                           : impl_->stmt_find_recv_token,
                                           actor,
                                           token,
                                           before_timestamp,
                                           limit,
                                           after_timestamp);

    std::vector<ChainIndexEntry> merged;
    merged.reserve(sent.size() + recv.size());
    merged.insert(merged.end(), sent.begin(), sent.end());
    merged.insert(merged.end(), recv.begin(), recv.end());

    // The rows of one transaction end up side by side, also among other rows of the same moment
    std::sort(merged.begin(), merged.end(), [](const ChainIndexEntry &a, const ChainIndexEntry &b) {
        if (a.timestamp != b.timestamp)
            return a.timestamp > b.timestamp;
        return std::tie(a.sender, a.receiver, a.token, a.type, a.amount)
               < std::tie(b.sender, b.receiver, b.token, b.type, b.amount);
    });
    // Deduplicate self-transfers (sender == receiver of the same tx appears
    // in both sent/recv result sets). Match on the natural identity columns.
    auto same_tx = [](const ChainIndexEntry &a, const ChainIndexEntry &b) {
        return a.section_id == b.section_id && a.timestamp == b.timestamp && a.sender == b.sender
               && a.receiver == b.receiver && a.token == b.token && a.type == b.type && a.amount == b.amount;
    };
    std::vector<ChainIndexEntry> out;
    out.reserve(merged.size());
    for (auto &e : merged) {
        if (!out.empty() && same_tx(out.back(), e))
            continue;
        // A page ends between two moments, so the next one, older than its last, misses nothing
        if (static_cast<int>(out.size()) >= limit && e.timestamp != out.back().timestamp)
            break;
        out.push_back(std::move(e));
    }
    return out;
}

std::optional<TransferRange> ChainIndex::transfers_from(std::uint64_t first, int limit, bool with_total) const {
    if (!impl_->db || limit <= 0) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    if (!impl_->derived_index_ready) {
        return std::nullopt;
    }
    const auto number = [](sqlite3_stmt *statement, std::initializer_list<sqlite3_int64> values, int column = 0) {
        std::optional<sqlite3_int64> result;
        sqlite3_reset(statement);
        int index = 0;
        for (const auto value : values) {
            sqlite3_bind_int64(statement, ++index, value);
        }
        if (sqlite3_step(statement) == SQLITE_ROW) {
            result = sqlite3_column_int64(statement, column);
        }
        sqlite3_reset(statement);
        return result;
    };
    const auto last = number(impl_->stmt_last_section, {}).value_or(-1);
    const auto from =
        static_cast<sqlite3_int64>(std::min<std::uint64_t>(first, std::numeric_limits<sqlite3_int64>::max()));

    TransferRange range { .next = static_cast<std::uint64_t>(last + 1) };
    if (from > last) {
        return range;
    }
    const auto end = number(impl_->stmt_transfers_end, { from, limit - 1 });
    if (end.has_value() && end.value() < last) {
        range.next = static_cast<std::uint64_t>(end.value() + 1);
        range.more = true;
    }
    const auto next      = static_cast<sqlite3_int64>(range.next);
    auto      *statement = impl_->stmt_transfers;
    sqlite3_reset(statement);
    sqlite3_bind_int64(statement, 1, from);
    sqlite3_bind_int64(statement, 2, next);
    while (sqlite3_step(statement) == SQLITE_ROW) {
        range.rows.push_back(Impl::row_to_entry(statement));
    }
    sqlite3_reset(statement);
    if (with_total && !range.more) {
        const auto count = number(impl_->stmt_transfers_total, { next }, 0);
        const auto sum   = number(impl_->stmt_transfers_total, { next }, 1);
        if (count.has_value() && sum.has_value()) {
            range.total = TransferTotal { .count = static_cast<std::uint64_t>(count.value()),
                                          .sum   = static_cast<std::uint64_t>(sum.value()) };
        }
    }
    return range;
}

std::uint64_t ChainIndex::count_for_actor_by_type_since(const std::string &actor,
                                                        int                type,
                                                        std::uint64_t      since_timestamp) const {
    if (!impl_->db || !impl_->stmt_actor_select || !impl_->stmt_count_actor_type_since)
        return 0;

    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    const auto                  actor_blob = hex_to_blob(actor);
    if (actor_blob.empty())
        return 0;

    sqlite3_reset(impl_->stmt_actor_select);
    sqlite3_clear_bindings(impl_->stmt_actor_select);
    sqlite3_bind_blob(impl_->stmt_actor_select,
                      1,
                      actor_blob.data(),
                      static_cast<int>(actor_blob.size()),
                      SQLITE_TRANSIENT);
    if (sqlite3_step(impl_->stmt_actor_select) != SQLITE_ROW) {
        sqlite3_reset(impl_->stmt_actor_select);
        return 0;
    }
    const auto actor_id = sqlite3_column_int64(impl_->stmt_actor_select, 0);
    sqlite3_reset(impl_->stmt_actor_select);

    auto *statement = impl_->stmt_count_actor_type_since;
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
    sqlite3_bind_int(statement, 1, type);
    sqlite3_bind_int64(statement, 2, static_cast<sqlite3_int64>(since_timestamp));
    sqlite3_bind_int64(statement, 3, actor_id);
    sqlite3_bind_int64(statement, 4, actor_id);
    const auto result =
        sqlite3_step(statement) == SQLITE_ROW ? static_cast<std::uint64_t>(sqlite3_column_int64(statement, 0)) : 0;
    sqlite3_reset(statement);
    return result;
}

void ChainIndex::rebuild_from_disk(std::stop_token stop) {
    if (!impl_->db || !impl_->node)
        return;

    auto *dag = impl_->node->dag();
    if (!dag)
        return;

    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    // Queued sections are already stored, so the rebuild reads them.
    impl_->drop_queued_sections();

    const long long kept = impl_->sealed_through;
    if (!impl_->derived_index_ready && kept != NO_SEALED_POSITION
        && (impl_->recover_tail(*dag, stop) || stop.stop_requested()))
        return;

    eLog("[ChainIndex] Rebuild started: {}",
         impl_->derived_index_ready ? std::string("the index was ready")
         : kept == NO_SEALED_POSITION
             ? std::string("no sealed position")
             : fmt::format("the tail above section {} was not recovered", kept));

    if (!impl_->invalidate_derived_index() || stop.stop_requested())
        return;

    std::uint64_t            count = 0;
    std::optional<long long> sealed;
    {
        impl_->exec("PRAGMA journal_mode = MEMORY");
        impl_->exec("PRAGMA synchronous = OFF");
        struct Restore {
            Impl *i;
            ~Restore() {
                i->exec("PRAGMA synchronous = NORMAL");
                i->exec("PRAGMA journal_mode = WAL");
            }
        } restore_on_exit { impl_.get() };

        if (!impl_->exec("DELETE FROM tx_index") || !impl_->exec("DELETE FROM contract_tx_index")
            || !impl_->exec("DELETE FROM actors") || !impl_->exec("DELETE FROM tokens"))
            return;
        impl_->actor_cache.map.clear();
        impl_->token_cache.map.clear();

        const auto first = std::max(dag->first_saved_section(), SectionId(0));
        sealed = impl_->append_sections(*dag, static_cast<long long>(section_to_u64(first)), stop, count);
    }
    if (!sealed.has_value() || stop.stop_requested())
        return;
    impl_->exec("ANALYZE");
    // The bulk load is not synced. The checkpoint syncs the database file before the
    // sealed position becomes valid, so a power loss cannot keep only the position.
    if (sqlite3_wal_checkpoint_v2(impl_->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr) != SQLITE_OK) {
        eWarning("[ChainIndex] Rebuild checkpoint failed: {}", sqlite3_errmsg(impl_->db));
        return;
    }
    if (!impl_->complete_rebuild(sealed.value()))
        return;

    eLog("[ChainIndex] Rebuild done, {} tx, {} actors, {} tokens",
         count,
         impl_->actor_cache.map.size(),
         impl_->token_cache.map.size());
    impl_->actor_cache.map.clear();
    impl_->token_cache.map.clear();
}

void ChainIndex::index_sealed(const Dag &dag, std::stop_token stop) {
    if (!impl_->db)
        return;

    const SectionId packed = dag.last_packed_section();
    while (!stop.stop_requested()) {
        const long long position = impl_->sealed_through;
        const SectionId first(position + 1);
        if (position == NO_SEALED_POSITION || first > packed || !dag.has_pack(first))
            return;
        const SectionId last     = std::min(packed, first + Pack::SECTIONS_PER_FRAME - 1);
        const auto      sections = dag.read_section_batch(first, last);
        if (SectionId(sections.size()) != last - first + 1)
            return;

        std::lock_guard<std::mutex> lock(impl_->write_mutex);
        if (impl_->sealed_through != position)
            continue;
        // A hot copy can be newer than the copy that was read without the lock.
        // Its writer adds its rows, and recovery replaces them.
        const auto hot = dag.hot_section_ids(first, last);
        if (!hot.has_value() || !impl_->flush_write_batch() || !impl_->begin_write_batch())
            return;
        for (const auto &[id, section] : sections) {
            if (!hot.value().contains(id) && !impl_->replace_section(section)) {
                impl_->rollback_write_batch();
                return;
            }
        }
        const auto sealed = position + static_cast<long long>(sections.size());
        const auto update =
            fmt::format("INSERT OR REPLACE INTO index_meta(key, value) VALUES ('sealed_through', '{}')", sealed);
        if (!impl_->exec(update.c_str())) {
            impl_->rollback_write_batch();
            return;
        }
        if (!impl_->flush_write_batch())
            return;
        impl_->sealed_through = sealed;
    }
}

bool ChainIndex::keep_only(const SectionId &first, const SectionId &last, const std::vector<Section> &kept) {
    if (!impl_->db)
        return false;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    if (!impl_->flush_write_batch() || !impl_->begin_write_batch())
        return false;
    const auto range = fmt::format("section BETWEEN {} AND {}", first.to_string(), last.to_string());
    bool       done  = impl_->exec(("DELETE FROM tx_index WHERE " + range).c_str())
                && impl_->exec(("DELETE FROM contract_tx_index WHERE " + range).c_str());
    for (const auto &section : kept)
        done = done && impl_->replace_section(section);
    if (!done) {
        impl_->rollback_write_batch();
        return false;
    }
    return impl_->flush_write_batch();
}

void ChainIndex::clear() {
    if (!impl_->db)
        return;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    impl_->drop_queued_sections();
    // Remove the position first. It must not cover rows that are already deleted.
    impl_->sealed_through = NO_SEALED_POSITION;
    if (!impl_->flush_write_batch() || !impl_->exec("DELETE FROM index_meta WHERE key = 'sealed_through'"))
        return;
    if (!impl_->exec("DELETE FROM tx_index") || !impl_->exec("DELETE FROM contract_tx_index")
        || !impl_->exec("DELETE FROM actors") || !impl_->exec("DELETE FROM tokens"))
        return;
    impl_->derived_index_ready =
        impl_->exec("INSERT OR REPLACE INTO index_meta(key, value) VALUES ('derived_index_version', '2')");
    impl_->actor_cache.map.clear();
    impl_->token_cache.map.clear();
}

void ChainIndex::flush() {
    if (!impl_->db)
        return;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    impl_->flush_write_batch();
}

bool ChainIndex::make_durable() {
    if (!impl_->db)
        return false;
    std::lock_guard lock(impl_->write_mutex);
    return impl_->flush_write_batch()
           && sqlite3_wal_checkpoint_v2(impl_->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr) == SQLITE_OK;
}

std::uint64_t ChainIndex::row_count() const {
    if (!impl_->db || !impl_->stmt_row_count)
        return 0;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    auto                       *s = impl_->stmt_row_count;
    sqlite3_reset(s);
    if (sqlite3_step(s) == SQLITE_ROW) {
        const auto rows = static_cast<std::uint64_t>(sqlite3_column_int64(s, 0));
        sqlite3_reset(s);
        return rows;
    }
    sqlite3_reset(s);
    return 0;
}

SectionId ChainIndex::last_indexed_section() const {
    if (!impl_->db || !impl_->stmt_last_section)
        return SectionId(-1);
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    auto                       *s = impl_->stmt_last_section;
    sqlite3_reset(s);
    if (sqlite3_step(s) == SQLITE_ROW) {
        const auto section = SectionId(static_cast<long long>(sqlite3_column_int64(s, 0)));
        sqlite3_reset(s);
        return section;
    }
    sqlite3_reset(s);
    return SectionId(-1);
}
