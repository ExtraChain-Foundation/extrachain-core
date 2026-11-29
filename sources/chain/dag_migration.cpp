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

#include "chain/dag_migration.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

#include "chain/dag.h"
#include "chain/hot_section_store.h"
#include "chain/pack.h"
#include "network/wire_format.h"
#include "utils/bignumber.h"
#include "utils/bignumber_float.h"
#include "utils/db_connector.h"
#include "utils/exc_logs.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"

namespace DagMigration {

    namespace {

        namespace fs = std::filesystem;

        // Legacy layout:  dag/<hex(id / 10000)>/<hex id>   one JSON file per section, hex numbers
        // Current layout: dag/packs/<id / 10000>.pack       sealed ranges
        //                 dag/hot/HotSections.db            the unsealed tail
        //
        // The conversion runs in place, one shard at a time, so a node with 15 million sections
        // never needs a second copy of its history or a second set of inodes. A shard is retired
        // only after its pack reads back equal to the converted sections, and it is renamed away
        // before it is deleted: a stop mid-deletion must not leave a partial shard that a rerun
        // would seal with gaps.
        constexpr std::uint64_t SECTIONS_PER_SHARD = Pack::SECTIONS_PER_PACK;
        constexpr const char   *STATE_FILE         = "legacy-migration";
        constexpr const char   *RETIRED_PREFIX     = ".retired-";
        constexpr const char   *BALANCE_DONE_TABLE = "legacy_migration_done";

        struct State {
            std::optional<SectionRange> range;
        };
        BOOST_DESCRIBE_STRUCT(State, (), (range))

        struct Shard {
            std::uint64_t index;
            fs::path      path;
        };

        struct Bounds {
            std::uint64_t first;
            std::uint64_t last;
        };

        std::optional<std::uint64_t> parse_decimal(const std::string &s) {
            if (s.empty() || !std::ranges::all_of(s, [](char c) {
                    return c >= '0' && c <= '9';
                }))
                return std::nullopt;
            try {
                return std::stoull(s);
            } catch (const std::exception &) {
                return std::nullopt;
            }
        }

        std::optional<Bounds> parse_bounds(const SectionRange &range) {
            const auto first = parse_decimal(range.first);
            const auto last  = parse_decimal(range.last);
            if (!first.has_value() || !last.has_value() || last.value() < first.value())
                return std::nullopt;
            return Bounds { .first = first.value(), .last = last.value() };
        }

        bool is_all_hex(const std::string &s) {
            return !s.empty() && std::ranges::all_of(s, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            });
        }

        bool is_shard_dir(const fs::directory_entry &entry) {
            std::error_code ec;
            return entry.is_directory(ec) && is_all_hex(entry.path().filename().string());
        }

        std::string legacy_name(std::uint64_t id) {
            return fmt::format("{:x}", id);
        }

        std::uint64_t parse_hex(const std::string &s) {
            return std::stoull(s, nullptr, 16);
        }

        std::expected<std::vector<Shard>, Error> list_shards(const fs::path &dag_root) {
            std::vector<Shard> shards;
            std::error_code    ec;
            for (const auto &entry : fs::directory_iterator(dag_root, ec)) {
                if (!is_shard_dir(entry))
                    continue;
                try {
                    shards.push_back(
                        Shard { .index = parse_hex(entry.path().filename().string()), .path = entry.path() });
                } catch (const std::exception &) {
                    return std::unexpected(Error::ReadFailed);
                }
            }
            if (ec)
                return std::unexpected(Error::ReadFailed);
            std::ranges::sort(shards, {}, &Shard::index);
            return shards;
        }

        bool has_legacy_shards(const fs::path &dag_root) {
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(dag_root, ec)) {
                if (is_shard_dir(entry))
                    return true;
            }
            return false;
        }

        void remove_retired(const fs::path &dag_root) {
            std::error_code       ec;
            std::vector<fs::path> retired;
            for (const auto &entry : fs::directory_iterator(dag_root, ec)) {
                if (entry.path().filename().string().starts_with(RETIRED_PREFIX))
                    retired.push_back(entry.path());
            }
            for (const auto &path : retired) {
                std::error_code remove_error;
                fs::remove_all(path, remove_error);
            }
        }

        bool is_section_file(const std::string &name, std::uint64_t shard) {
            if (!is_all_hex(name) || name.size() > 16)
                return false;
            const auto id = parse_hex(name);
            return id / SECTIONS_PER_SHARD == shard && legacy_name(id) == name;
        }

        // Operators kept archives and notes inside shard folders; only section files and
        // macOS metadata may be deleted with the shard.
        std::expected<void, Error> keep_foreign_files(const fs::path &dag_root, const Shard &shard) {
            std::error_code       ec;
            std::vector<fs::path> foreign;
            for (const auto &entry : fs::directory_iterator(shard.path, ec)) {
                const auto name = entry.path().filename().string();
                if (!is_section_file(name, shard.index) && !name.starts_with("._") && name != ".DS_Store")
                    foreign.push_back(entry.path());
            }
            if (ec)
                return std::unexpected(Error::ReadFailed);
            const auto keep = dag_root / "legacy-extra" / shard.path.filename();
            for (const auto &path : foreign) {
                fs::create_directories(keep, ec);
                fs::rename(path, keep / path.filename(), ec);
                if (ec)
                    return std::unexpected(Error::WriteFailed);
                eWarning("[Migration] Kept {} from shard {} in {}",
                         path.filename().string(),
                         shard.index,
                         keep.string());
            }
            return {};
        }

        std::expected<void, Error> retire(const fs::path &dag_root, const Shard &shard) {
            const auto kept = keep_foreign_files(dag_root, shard);
            if (!kept.has_value())
                return kept;
            const auto      target = dag_root / (RETIRED_PREFIX + shard.path.filename().string());
            std::error_code ec;
            fs::remove_all(target, ec);
            fs::rename(shard.path, target, ec);
            if (ec)
                return std::unexpected(Error::WriteFailed);
            fs::remove_all(target, ec);
            return {};
        }

        // Numeric fields are hex in the legacy JSON. Hash, signature and control are strings and
        // stay as they are, so signatures still verify after the decimal re-serialization.
        std::expected<std::string, Error> convert_payload(const std::string &payload, std::uint64_t id) {
            std::optional<Section> section;
            {
                WireFormat::Scope legacy(WireFormat::Mode::Legacy);
                auto              parsed = Json::deserialize<Section>(payload);
                if (parsed.has_value())
                    section = std::move(parsed.value());
            }
            const SectionId section_id(static_cast<long long>(id));
            if (!section.has_value()) {
                eCritical("[Migration] Section {} does not parse", id);
                return std::unexpected(Error::ParseFailed);
            }
            section->id = section_id;
            for (const auto &tx : section->transactions) {
                if (tx.section() != section_id) {
                    eCritical("[Migration] Section {} holds a transaction of section {}", id, tx.section());
                    return std::unexpected(Error::ParseFailed);
                }
            }
            WireFormat::Scope canonical(WireFormat::Mode::Canonical);
            return Json::serialize(section.value());
        }

        // nullopt: the legacy node stored no file, which it does for a section without transactions.
        std::expected<std::optional<std::string>, Error> read_converted(const fs::path &shard_dir,
                                                                        std::uint64_t   id) {
            const auto      path = shard_dir / legacy_name(id);
            std::error_code ec;
            if (!fs::is_regular_file(path, ec))
                return ec && ec != std::errc::no_such_file_or_directory
                           ? std::unexpected(Error::ReadFailed)
                           : std::expected<std::optional<std::string>, Error> {};
            auto content = FileIo::read_all(path);
            if (!content.has_value())
                return std::unexpected(Error::ReadFailed);
            auto converted = convert_payload(content.value(), id);
            if (!converted.has_value())
                return std::unexpected(converted.error());
            return std::optional<std::string>(std::move(converted.value()));
        }

        std::expected<void, Error> pack_shard(const fs::path    &dag_root,
                                              const Shard       &shard,
                                              const std::string &empty) {
            WireFormat::Scope   canonical(WireFormat::Mode::Canonical);
            const std::uint64_t first = shard.index * SECTIONS_PER_SHARD;
            const std::uint64_t last  = first + SECTIONS_PER_SHARD - 1;

            std::vector<std::string> payloads;
            payloads.reserve(SECTIONS_PER_SHARD);
            for (std::uint64_t id = first; id <= last; ++id) {
                auto payload = read_converted(shard.path, id);
                if (!payload.has_value())
                    return std::unexpected(payload.error());
                payloads.push_back(payload.value().value_or(empty));
            }

            const auto pack_path = dag_root / "packs" / (std::to_string(shard.index) + ".pack");
            const auto written   = Pack::write(pack_path,
                                             shard.index,
                                             SectionId(static_cast<long long>(first)),
                                             SectionId(static_cast<long long>(last)),
                                             [&](const SectionId &id) -> std::optional<std::string> {
                                                 const auto value = id.to_int();
                                                 if (!value.has_value() || *value < 0)
                                                     return std::nullopt;
                                                 return payloads[static_cast<std::uint64_t>(*value) - first];
                                             });
            if (!written.has_value()) {
                eCritical("[Migration] Pack {} write failed: {}",
                          shard.index,
                          magic_enum::enum_name(written.error()));
                return std::unexpected(Error::PackFailed);
            }

            auto reader = Pack::Reader::open(pack_path);
            if (!reader.has_value())
                return std::unexpected(Error::ValidationFailed);
            for (std::uint64_t frame_first = first; frame_first <= last; frame_first += Pack::SECTIONS_PER_FRAME) {
                const SectionId frame_id(static_cast<long long>(frame_first));
                const auto      index = reader->frame_for(frame_id);
                if (!index.has_value())
                    return std::unexpected(Error::ValidationFailed);
                const auto frame = reader->frame(index.value());
                if (!frame.has_value())
                    return std::unexpected(Error::ValidationFailed);
                const auto frame_last = std::min(last, frame_first + Pack::SECTIONS_PER_FRAME - 1);
                for (std::uint64_t id = frame_first; id <= frame_last; ++id) {
                    const auto stored = reader->section_from_frame(SectionId(static_cast<long long>(id)),
                                                                   index.value(),
                                                                   frame.value());
                    if (!stored.has_value() || stored.value() != payloads[id - first]) {
                        eCritical("[Migration] Pack {} does not read back section {}", shard.index, id);
                        return std::unexpected(Error::ValidationFailed);
                    }
                }
            }
            return retire(dag_root, shard);
        }

        std::expected<void, Error> store_shard_hot(const fs::path  &dag_root,
                                                   const Shard     &shard,
                                                   HotSectionStore &hot,
                                                   const Bounds    &bounds) {
            WireFormat::Scope                canonical(WireFormat::Mode::Canonical);
            std::map<SectionId, std::string> sections;
            std::error_code                  ec;
            for (const auto &entry : fs::directory_iterator(shard.path, ec)) {
                const auto name = entry.path().filename().string();
                if (!is_all_hex(name) || !entry.is_regular_file(ec))
                    continue;
                std::uint64_t id = 0;
                try {
                    id = parse_hex(name);
                } catch (const std::exception &) {
                    continue;
                }
                if (id / SECTIONS_PER_SHARD != shard.index)
                    continue;
                auto payload = read_converted(shard.path, id);
                if (!payload.has_value())
                    return std::unexpected(payload.error());
                if (payload.value().has_value())
                    sections.emplace(SectionId(static_cast<long long>(id)), std::move(payload.value().value()));
            }
            if (ec)
                return std::unexpected(Error::ReadFailed);
            const std::pair<SectionId, SectionId> committed { SectionId(static_cast<long long>(bounds.first)),
                                                              SectionId(static_cast<long long>(bounds.last)) };
            if (!sections.empty() && !hot.commit_batch(sections, committed))
                return std::unexpected(Error::WriteFailed);
            return retire(dag_root, shard);
        }

        // The rule of Dag::try_pack_hot: a range is sealed HOT_PACK_LAG sections behind the tip and
        // never below the first saved section.
        bool pack_sealed(std::uint64_t shard, const Bounds &bounds) {
            const std::uint64_t pack_first = shard * SECTIONS_PER_SHARD;
            return bounds.last >= static_cast<std::uint64_t>(HOT_PACK_LAG) && pack_first >= bounds.first
                   && pack_first + SECTIONS_PER_SHARD <= bounds.last - HOT_PACK_LAG;
        }

        std::expected<SectionRange, Error> legacy_range(const fs::path           &dag_root,
                                                        const std::vector<Shard> &shards) {
            std::optional<std::uint64_t> last_found;
            if (!shards.empty()) {
                std::error_code ec;
                for (const auto &entry : fs::directory_iterator(shards.back().path, ec)) {
                    const auto name = entry.path().filename().string();
                    if (!is_all_hex(name))
                        continue;
                    try {
                        last_found = std::max(last_found.value_or(0), parse_hex(name));
                    } catch (const std::exception &) {
                    }
                }
            }

            SectionRange range { .first = "0", .last = "0", .last_cached = "0" };
            const auto   content = FileIo::read_all(dag_root / ChainConst::DAG_RANGE);
            if (content.has_value()) {
                const auto parsed = Json::deserialize<SectionRange>(content.value());
                if (!parsed.has_value())
                    return std::unexpected(Error::ParseFailed);
                const auto decimal = [](const std::string &hex) {
                    return hex.empty() ? std::string("0") : BigNumber::from_hex(hex).to_string();
                };
                range = SectionRange { .first       = decimal(parsed->first),
                                       .last        = decimal(parsed->last),
                                       .last_cached = decimal(parsed->last_cached) };
            } else if (!shards.empty()) {
                range.first = std::to_string(shards.front().index * SECTIONS_PER_SHARD);
            }
            const auto last = parse_decimal(range.last);
            if (!last.has_value() || !parse_decimal(range.first).has_value())
                return std::unexpected(Error::ParseFailed);
            if (last_found.has_value() && last.value() < last_found.value())
                range.last = std::to_string(last_found.value());
            return range;
        }

        std::expected<State, Error> read_state(const fs::path &dag_root) {
            const auto content = FileIo::read_all(dag_root / STATE_FILE);
            if (!content.has_value())
                return std::unexpected(Error::ReadFailed);
            auto state = Json::deserialize<State>(content.value());
            if (!state.has_value())
                return std::unexpected(Error::ParseFailed);
            return state.value();
        }

        // The flag table is created in the same transaction as the conversion, so a rerun after a
        // stop never reads decimal balances as hex a second time.
        std::expected<void, Error> migrate_balance_cache(const fs::path &dag_root) {
            const auto      db_path = dag_root / "cache" / "BalanceCache.db";
            std::error_code ec;
            if (!fs::exists(db_path, ec))
                return {};

            DbConnector db(db_path.string());
            if (!db.open(false))
                return std::unexpected(Error::ReadFailed);
            if (db.table_exists(BALANCE_DONE_TABLE) || !db.table_exists("balance_cache"))
                return {};

            const auto rows = db.select("SELECT actor_id, token_id, balance FROM balance_cache");
            if (!db.query("BEGIN TRANSACTION"))
                return std::unexpected(Error::WriteFailed);
            for (const auto &row : rows) {
                const auto balance = row.find("balance");
                const auto actor   = row.find("actor_id");
                const auto token   = row.find("token_id");
                if (balance == row.end() || actor == row.end() || token == row.end())
                    continue;
                if (!db.update("balance_cache",
                               { { "balance", BigNumberFloat::from_hex(balance->second).to_string() } },
                               { { "actor_id", actor->second }, { "token_id", token->second } })) {
                    db.query("ROLLBACK");
                    return std::unexpected(Error::WriteFailed);
                }
            }
            if (!db.query(fmt::format("CREATE TABLE {}(done INTEGER)", BALANCE_DONE_TABLE))
                || !db.query("COMMIT")) {
                db.query("ROLLBACK");
                return std::unexpected(Error::WriteFailed);
            }
            eLog("[Migration] Balance cache: {} rows converted to decimal", rows.size());
            return {};
        }

        std::expected<void, Error> migrate_at(const fs::path         &dag_root,
                                              bool                    light,
                                              const ProgressCallback &on_progress) {
            std::error_code ec;
            if (!fs::exists(dag_root, ec))
                return std::unexpected(Error::DagNotFound);
            remove_retired(dag_root);

            auto shards = list_shards(dag_root);
            if (!shards.has_value())
                return std::unexpected(shards.error());

            const auto state_path = dag_root / STATE_FILE;
            if (!fs::exists(state_path, ec)) {
                auto range = legacy_range(dag_root, shards.value());
                if (!range.has_value())
                    return std::unexpected(range.error());
                if (!FileIo::write_atomic(state_path, Json::serialize(State { .range = range.value() }))
                         .has_value())
                    return std::unexpected(Error::WriteFailed);
            }
            const auto state = read_state(dag_root);
            if (!state.has_value())
                return std::unexpected(state.error());
            const auto range =
                state->range.value_or(SectionRange { .first = "0", .last = "0", .last_cached = "0" });
            const auto bounds = parse_bounds(range);
            if (!bounds.has_value())
                return std::unexpected(Error::ParseFailed);

            fs::create_directories(dag_root / "packs", ec);
            fs::create_directories(dag_root / "hot", ec);
            if (ec)
                return std::unexpected(Error::WriteFailed);

            std::vector<Shard> sealed;
            std::vector<Shard> tail;
            for (auto &shard : shards.value()) {
                (!light && pack_sealed(shard.index, bounds.value()) ? sealed : tail).push_back(std::move(shard));
            }
            const std::uint64_t total = (sealed.size() + tail.size()) * SECTIONS_PER_SHARD;
            eLog("[Migration] {} shards to pack, {} to the hot store, range {}..{}",
                 sealed.size(),
                 tail.size(),
                 range.first,
                 range.last);

            std::string empty;
            {
                WireFormat::Scope canonical(WireFormat::Mode::Canonical);
                empty = Json::serialize(Section { .id = SectionId(0) });
            }

            std::atomic_size_t   next = 0;
            std::atomic_uint64_t done = 0;
            std::atomic_bool     stop = false;
            std::optional<Error> failure;
            std::mutex           mutex;
            const auto           worker = [&] {
                while (!stop.load()) {
                    const auto index = next.fetch_add(1);
                    if (index >= sealed.size())
                        return;
                    std::expected<void, Error> packed;
                    try {
                        packed = pack_shard(dag_root, sealed[index], empty);
                    } catch (const std::exception &error) {
                        eCritical("[Migration] Shard {} failed: {}", sealed[index].index, error.what());
                        packed = std::unexpected(Error::ReadFailed);
                    }
                    std::lock_guard lock(mutex);
                    if (!packed.has_value()) {
                        if (!failure.has_value())
                            failure = packed.error();
                        stop.store(true);
                        return;
                    }
                    done += SECTIONS_PER_SHARD;
                    if (on_progress)
                        on_progress({ .processed = done.load(), .total = total, .stage = "sections" });
                }
            };
            const auto               workers = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 4);
            std::vector<std::thread> threads;
            for (std::size_t i = 1; i < std::min(workers, sealed.size()); ++i)
                threads.emplace_back(worker);
            worker();
            for (auto &thread : threads)
                thread.join();
            if (failure.has_value())
                return std::unexpected(failure.value());

            if (!tail.empty()) {
                HotSectionStore hot(dag_root / "hot" / "HotSections.db");
                if (!hot.is_open())
                    return std::unexpected(Error::WriteFailed);
                for (const auto &shard : tail) {
                    const auto stored = store_shard_hot(dag_root, shard, hot, bounds.value());
                    if (!stored.has_value())
                        return stored;
                    done += SECTIONS_PER_SHARD;
                    if (on_progress)
                        on_progress({ .processed = done.load(), .total = total, .stage = "hot" });
                }
            }

            if (state->range.has_value()) {
                if (!FileIo::write_atomic(dag_root / ChainConst::DAG_RANGE, Json::serialize(range)).has_value())
                    return std::unexpected(Error::WriteFailed);
            }
            auto balances = migrate_balance_cache(dag_root);
            if (!balances.has_value())
                return balances;

            auto settings        = Utils::read_settings();
            settings.dag_version = CURRENT_DAG_VERSION;
            if (!Utils::write_settings(settings))
                return std::unexpected(Error::WriteFailed);
            fs::remove(state_path, ec);
            if (on_progress)
                on_progress({ .processed = total, .total = total, .stage = "done" });
            return {};
        }

    } // namespace

    bool needs_migration() {
        const fs::path  dag_root = ChainConst::DAG_FOLDER;
        std::error_code ec;
        return has_legacy_shards(dag_root) || fs::exists(dag_root / STATE_FILE, ec);
    }

    std::expected<void, Error> migrate(bool light, ProgressCallback on_progress) {
        const auto settings = Utils::read_settings();
        if (!needs_migration()) {
            return std::unexpected(settings.dag_version.value_or(0) >= CURRENT_DAG_VERSION ? Error::AlreadyCurrent
                                                                                           : Error::NoWorkNeeded);
        }
        // A Light node keeps a sparse history: a missing file there is not an empty section, so
        // nothing may be sealed with placeholders.
        light = light || settings.dag_mode == DagMode::Light;
        eLog("[Migration] Converting the legacy DAG in place{}", light ? " (Light: hot store only)" : "");
        std::expected<void, Error> migrated;
        try {
            migrated = migrate_at(ChainConst::DAG_FOLDER, light, on_progress);
        } catch (const std::exception &error) {
            eCritical("[Migration] Stopped: {}", error.what());
            migrated = std::unexpected(Error::ReadFailed);
        }
        if (migrated.has_value())
            eLog("[Migration] Complete");
        return migrated;
    }

} // namespace DagMigration
