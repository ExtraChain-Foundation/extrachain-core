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

#include "chain/control_index.h"

#include <sqlite3.h>

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <vector>

#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "utils/exc_logs.h"
#include "utils/exc_utils.h"

namespace {

    constexpr const char *DB_FILENAME     = "Control.db";
    constexpr std::size_t SEAL_BATCH_SIZE = 500;

    constexpr const char *SCHEMA_SQL = R"(
    CREATE TABLE IF NOT EXISTS control_index (
        section INTEGER PRIMARY KEY,
        hash    TEXT NOT NULL
    );
)";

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

    // Number of sections through `section` that can have a control. -1 gives 0.
    constexpr long long control_slots(long long section) {
        return (section + CONTROL_INTERVAL_MOD) / CONTROL_INTERVAL_MOD;
    }

    // The section of the state that the chain here begins with, or -1 when all sections are here
    long long begins_after(const Dag &dag) {
        return dag.base() != nullptr ? static_cast<long long>(section_to_u64(dag.history_floor())) : -1;
    }

} // namespace

struct ControlIndex::Impl {
    ExtraChain::Core::ExtraChainNode *node = nullptr;
    sqlite3        *db   = nullptr;

    sqlite3_stmt *stmt_put      = nullptr;
    sqlite3_stmt *stmt_erase    = nullptr;
    sqlite3_stmt *stmt_get      = nullptr;
    sqlite3_stmt *stmt_last     = nullptr;
    sqlite3_stmt *stmt_count    = nullptr;
    sqlite3_stmt *stmt_count_to = nullptr;

    mutable std::mutex       mutex;
    bool                     rebuild_required = true;
    std::optional<long long> sealed_through;
    // Lowest section with a changed row since index_sealed() last started to read.
    long long lowest_changed = INT64_MAX;

    ~Impl() {
        auto finalize = [](sqlite3_stmt *&s) {
            if (s)
                sqlite3_finalize(s);
            s = nullptr;
        };
        finalize(stmt_put);
        finalize(stmt_erase);
        finalize(stmt_get);
        finalize(stmt_last);
        finalize(stmt_count);
        finalize(stmt_count_to);
        if (db) {
            exec(
                "INSERT INTO control_meta(key,value) VALUES('clean_shutdown',1)"
                " ON CONFLICT(key) DO UPDATE SET value=excluded.value");
            sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
            sqlite3_close(db);
        }
    }

    bool exec(const char *sql) {
        char *err = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
            eWarning("[ControlIndex] exec failed: {} | sql: {}", err ? err : "?", sql);
            if (err)
                sqlite3_free(err);
            return false;
        }
        return true;
    }

    sqlite3_stmt *prepare(const char *sql) {
        sqlite3_stmt *s = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK) {
            eWarning("[ControlIndex] prepare failed: {} | sql: {}", sqlite3_errmsg(db), sql);
            return nullptr;
        }
        return s;
    }

    bool put_unlocked(const SectionId &section_id, const std::string &hash) {
        sqlite3_reset(stmt_put);
        sqlite3_clear_bindings(stmt_put);
        sqlite3_bind_int64(stmt_put, 1, static_cast<sqlite3_int64>(section_to_u64(section_id)));
        sqlite3_bind_text(stmt_put, 2, hash.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt_put) != SQLITE_DONE) {
            eWarning("[ControlIndex] put failed: {}", sqlite3_errmsg(db));
            return false;
        }
        return true;
    }

    std::optional<std::string> get_unlocked(const SectionId &section_id) {
        sqlite3_reset(stmt_get);
        sqlite3_bind_int64(stmt_get, 1, static_cast<sqlite3_int64>(section_to_u64(section_id)));
        std::optional<std::string> result;
        if (sqlite3_step(stmt_get) == SQLITE_ROW) {
            const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt_get, 0));
            if (text != nullptr)
                result = text;
        }
        sqlite3_reset(stmt_get);
        return result;
    }

    std::uint64_t count_unlocked(const SectionId &section_id) {
        sqlite3_reset(stmt_count_to);
        sqlite3_bind_int64(stmt_count_to, 1, static_cast<sqlite3_int64>(section_to_u64(section_id)));
        std::uint64_t result = 0;
        if (sqlite3_step(stmt_count_to) == SQLITE_ROW)
            result = static_cast<std::uint64_t>(sqlite3_column_int64(stmt_count_to, 0));
        sqlite3_reset(stmt_count_to);
        return result;
    }

    bool store_position(long long section) {
        return exec(fmt::format("INSERT INTO control_meta(key,value) VALUES('sealed_through',{})"
                                " ON CONFLICT(key) DO UPDATE SET value=excluded.value",
                                section)
                        .c_str());
    }

    // A power loss can keep a changed row but lose the hot copy of its section.
    // The lower position is thus stored before the row changes.
    void unseal(const SectionId &section_id) {
        const auto section = static_cast<long long>(section_to_u64(section_id));
        lowest_changed     = std::min(lowest_changed, section);
        if (!sealed_through.has_value() || section > sealed_through.value())
            return;
        sealed_through = section - 1;
        store_position(sealed_through.value());
    }

    // After a hard stop, the rows through this section are still correct.
    // -1 requires a full rebuild.
    long long reusable_through(const Dag &dag) {
        const auto sealed = sealed_through.value_or(-1);
        if (sealed < 0)
            return -1;
        const SectionId last(sealed);
        // The rows of a thinned history begin after the state that the chain begins with
        const auto below = begins_after(dag);
        const auto older = below < 0 ? std::uint64_t(0) : count_unlocked(SectionId(below));
        if (sealed < below || last > dag.packed_through()
            || count_unlocked(last) - older
                   != static_cast<std::uint64_t>(control_slots(sealed) - control_slots(below)))
            return -1;
        // A stop can come between a section write and the change of its row.
        const auto hot = dag.hot_section_ids(SectionId(below + 1), last);
        if (!hot.has_value())
            return -1;
        for (const auto &id : hot.value()) {
            if (id % CONTROL_INTERVAL_MOD == 0 && dag.sealed_control(id) != get_unlocked(id))
                return static_cast<long long>(section_to_u64(id)) - 1;
        }
        return sealed;
    }

    // Writes all rows above `sealed` and the new position in one transaction.
    bool rebuild_above(Dag &dag, long long sealed) {
        const auto cancel = [this] {
            exec("ROLLBACK");
            return false;
        };
        if (!exec("BEGIN IMMEDIATE"))
            return false;
        const auto remove = sealed < 0 ? std::string("DELETE FROM control_index")
                                       : fmt::format("DELETE FROM control_index WHERE section > {}", sealed);
        if (!exec(remove.c_str()))
            return cancel();

        const SectionId packed  = dag.packed_through();
        const SectionId last    = dag.current_section();
        const SectionId first   = sealed < 0
                                      ? std::max({ dag.first_saved_section(), dag.history_floor(), SectionId(0) })
                                      : SectionId(control_slots(sealed) * CONTROL_INTERVAL_MOD);
        bool            sealing = true;
        std::uint64_t   added   = 0;
        for (SectionId i = first; i <= last; i += CONTROL_INTERVAL_MOD) {
            // Read the section directly (not read_control, which consults this index).
            auto control = sealing && i <= packed ? dag.sealed_control(i) : std::nullopt;
            sealing      = control.has_value();
            if (sealing) {
                sealed = static_cast<long long>(section_to_u64(i));
            } else if (auto section = dag.read_section(i); section.has_value()) {
                control = std::move(section.value().control);
            }
            if (!control.has_value())
                continue;
            if (!put_unlocked(i, control.value()))
                return cancel();
            ++added;
        }
        if (!store_position(sealed) || !exec("COMMIT"))
            return cancel();
        sealed_through = sealed;
        eLog("[ControlIndex] rebuilt: {} control points [{}..{}], sealed through {}", added, first, last, sealed);
        return true;
    }

    bool open() {
        std::filesystem::create_directories(ChainConst::DAG_CACHE_FOLDER);
        auto path = ChainConst::DAG_CACHE_FOLDER + "/" + DB_FILENAME;

        if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
            eWarning("[ControlIndex] Failed to open {}: {}", path, sqlite3_errmsg(db));
            sqlite3_close(db);
            db = nullptr;
            return false;
        }

        exec("PRAGMA journal_mode = WAL");
        exec("PRAGMA synchronous = NORMAL");
        exec("PRAGMA temp_store = MEMORY");
        const auto full_node = node == nullptr || node->runtime_profile() == RuntimeProfile::FullNode;
        sqlite3_wal_autocheckpoint(db, full_node ? 4096 : 1024);
        exec(full_node ? "PRAGMA journal_size_limit = 67108864" : "PRAGMA journal_size_limit = 16777216");

        if (!exec(SCHEMA_SQL))
            return false;
        if (!exec("CREATE TABLE IF NOT EXISTS control_meta ("
                  "key TEXT PRIMARY KEY, value INTEGER NOT NULL) WITHOUT ROWID"))
            return false;

        sqlite3_stmt *clean_state = prepare("SELECT value FROM control_meta WHERE key='clean_shutdown'");
        rebuild_required          = clean_state == nullptr || sqlite3_step(clean_state) != SQLITE_ROW
                           || sqlite3_column_int(clean_state, 0) != 1;
        if (clean_state != nullptr)
            sqlite3_finalize(clean_state);
        sqlite3_stmt *position = prepare("SELECT value FROM control_meta WHERE key='sealed_through'");
        if (position != nullptr && sqlite3_step(position) == SQLITE_ROW
            && sqlite3_column_type(position, 0) == SQLITE_INTEGER)
            sealed_through = sqlite3_column_int64(position, 0);
        if (position != nullptr)
            sqlite3_finalize(position);
        if (!exec("INSERT INTO control_meta(key,value) VALUES('clean_shutdown',0)"
                  " ON CONFLICT(key) DO UPDATE SET value=excluded.value"))
            return false;

        stmt_put = prepare(
            "INSERT INTO control_index (section, hash) VALUES (?, ?)"
            " ON CONFLICT(section) DO UPDATE SET hash = excluded.hash");
        stmt_erase = prepare("DELETE FROM control_index WHERE section = ?");
        stmt_get   = prepare("SELECT hash FROM control_index WHERE section = ?");
        stmt_last  = prepare(
            "SELECT section, hash FROM control_index WHERE section <= ?"
             " ORDER BY section DESC LIMIT 1");
        stmt_count    = prepare("SELECT COUNT(*) FROM control_index");
        stmt_count_to = prepare("SELECT COUNT(*) FROM control_index WHERE section <= ?");

        return stmt_put && stmt_erase && stmt_get && stmt_last && stmt_count && stmt_count_to;
    }
};

ControlIndex::ControlIndex(ExtraChain::Core::ExtraChainNode *node)
    : impl_(std::make_unique<Impl>()) {
    impl_->node = node;
    if (!impl_->open()) {
        eWarning("[ControlIndex] open failed; control lookups fall back to section scan");
    }
}

ControlIndex::~ControlIndex() = default;

void ControlIndex::put(const SectionId &section_id, const std::string &hash) {
    if (!impl_->db || !impl_->stmt_put)
        return;
    std::lock_guard lock(impl_->mutex);
    impl_->unseal(section_id);
    impl_->put_unlocked(section_id, hash);
}

void ControlIndex::erase(const SectionId &section_id) {
    if (!impl_->db || !impl_->stmt_erase)
        return;
    std::lock_guard lock(impl_->mutex);
    impl_->unseal(section_id);
    sqlite3_reset(impl_->stmt_erase);
    sqlite3_bind_int64(impl_->stmt_erase, 1, static_cast<sqlite3_int64>(section_to_u64(section_id)));
    sqlite3_step(impl_->stmt_erase);
}

void ControlIndex::unseal(const SectionId &section_id) {
    if (!impl_->db)
        return;
    std::lock_guard lock(impl_->mutex);
    impl_->unseal(section_id);
}

std::optional<std::string> ControlIndex::get(const SectionId &section_id) const {
    if (!impl_->db || !impl_->stmt_get)
        return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    return impl_->get_unlocked(section_id);
}

std::optional<std::pair<SectionId, std::string>> ControlIndex::last_at_or_below(const SectionId &from) const {
    if (!impl_->db || !impl_->stmt_last)
        return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    sqlite3_reset(impl_->stmt_last);
    // from < 0 means "from the top": use the max representable section bound.
    auto          fi     = from.to_int();
    bool          is_top = !fi.has_value() || *fi < 0;
    std::uint64_t bound  = is_top ? static_cast<std::uint64_t>(INT64_MAX) : section_to_u64(from);
    sqlite3_bind_int64(impl_->stmt_last, 1, static_cast<sqlite3_int64>(bound));
    if (sqlite3_step(impl_->stmt_last) != SQLITE_ROW) {
        sqlite3_reset(impl_->stmt_last);
        return std::nullopt;
    }
    auto  sec = static_cast<std::uint64_t>(sqlite3_column_int64(impl_->stmt_last, 0));
    auto *txt = reinterpret_cast<const char *>(sqlite3_column_text(impl_->stmt_last, 1));
    if (!txt) {
        sqlite3_reset(impl_->stmt_last);
        return std::nullopt;
    }
    std::pair result { SectionId(static_cast<long long>(sec)), std::string(txt) };
    sqlite3_reset(impl_->stmt_last);
    return result;
}

void ControlIndex::clear() {
    if (!impl_->db)
        return;
    std::lock_guard lock(impl_->mutex);
    impl_->lowest_changed = -1;
    impl_->sealed_through.reset();
    // Remove the position first. It must not cover rows that are already deleted.
    impl_->exec("DELETE FROM control_meta WHERE key='sealed_through';DELETE FROM control_index");
}

void ControlIndex::clear_before(const SectionId &section_id) {
    if (!impl_->db)
        return;
    std::lock_guard lock(impl_->mutex);
    const auto      statement = "DELETE FROM control_index WHERE section < " + section_id.to_string();
    if (sqlite3_exec(impl_->db, statement.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
        eWarning("[ControlIndex] old rows could not be removed: {}", sqlite3_errmsg(impl_->db));
}

void ControlIndex::clear_from(const SectionId &section_id) {
    if (section_id <= SectionId(0)) {
        clear();
        return;
    }
    if (!impl_->db)
        return;
    std::lock_guard lock(impl_->mutex);
    impl_->unseal(section_id);
    impl_->rebuild_required = true;
}

std::uint64_t ControlIndex::row_count() const {
    if (!impl_->db || !impl_->stmt_count)
        return 0;
    std::lock_guard lock(impl_->mutex);
    sqlite3_reset(impl_->stmt_count);
    if (sqlite3_step(impl_->stmt_count) != SQLITE_ROW) {
        sqlite3_reset(impl_->stmt_count);
        return 0;
    }
    const auto result = static_cast<std::uint64_t>(sqlite3_column_int64(impl_->stmt_count, 0));
    sqlite3_reset(impl_->stmt_count);
    return result;
}

std::uint64_t ControlIndex::row_count_at_or_below(const SectionId &section_id) const {
    if (!impl_->db || !impl_->stmt_count_to)
        return 0;
    std::lock_guard lock(impl_->mutex);
    return impl_->count_unlocked(section_id);
}

bool ControlIndex::rebuild_required() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->rebuild_required;
}

void ControlIndex::rebuild_from_dag() {
    if (!impl_->db || !impl_->node)
        return;

    auto *dag = impl_->node->dag();
    if (!dag)
        return;

    // Reads go through the Dag (pack + hot aware). A writer changes its section before
    // its row, so it corrects the row after this lock if the read was too early.
    std::lock_guard lock(impl_->mutex);
    impl_->lowest_changed = -1;
    const auto sealed     = impl_->rebuild_required ? impl_->reusable_through(*dag) : -1;
    if (impl_->rebuild_above(*dag, sealed) || (sealed >= 0 && impl_->rebuild_above(*dag, -1)))
        impl_->rebuild_required = false;
}

void ControlIndex::index_sealed(const Dag &dag, std::stop_token stop) {
    if (!impl_->db || !impl_->stmt_put)
        return;

    const SectionId packed = dag.packed_through();
    while (true) {
        long long position;
        {
            std::lock_guard lock(impl_->mutex);
            // A lookup starts the rebuild of a cleared index only while it is empty.
            if (!impl_->sealed_through.has_value() && impl_->count_unlocked(SectionId(INT64_MAX)) == 0)
                return;
            impl_->lowest_changed = INT64_MAX;
            position              = std::max(impl_->sealed_through.value_or(-1), begins_after(dag));
        }
        std::vector<std::pair<SectionId, std::string>> controls;
        for (SectionId i(control_slots(position) * CONTROL_INTERVAL_MOD);
             i <= packed && controls.size() < SEAL_BATCH_SIZE;
             i += CONTROL_INTERVAL_MOD) {
            if (stop.stop_requested())
                return;
            auto control = dag.sealed_control(i);
            if (!control.has_value())
                break;
            controls.emplace_back(i, std::move(control.value()));
        }
        if (controls.empty())
            return;

        const auto      sealed = static_cast<long long>(section_to_u64(controls.back().first));
        std::lock_guard lock(impl_->mutex);
        // A change after the read can make these values old.
        if (impl_->lowest_changed <= sealed)
            continue;
        if (!impl_->exec("BEGIN IMMEDIATE"))
            return;
        if (!std::ranges::all_of(controls,
                                 [this](const auto &row) {
                                     return impl_->put_unlocked(row.first, row.second);
                                 })
            || !impl_->store_position(sealed) || !impl_->exec("COMMIT")) {
            impl_->exec("ROLLBACK");
            return;
        }
        impl_->sealed_through = sealed;
    }
}
