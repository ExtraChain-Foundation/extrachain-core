/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "chain/hot_section_store.h"

#include <boost/endian/conversion.hpp>
#include <simdutf.h>
#include <sodium.h>
#include <sqlite3.h>
#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <vector>

#include "utils/compression.h"
#include "utils/exc_logs.h"

namespace {

    using ResetStatement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_reset)>;

    std::optional<sqlite3_int64> section_to_i64(const SectionId &section) {
        auto value = section.to_int();
        if (!value.has_value() || *value < 0)
            return std::nullopt;
        return static_cast<sqlite3_int64>(*value);
    }

    // A compact row contains a Zstd frame with an original byte count and part count (little-endian u32).
    // Each part contains a literal length and binary length (u32), then both spans. The last literal is implicit.
    // The marker is distinct from plain Zstd and raw JSON rows.
    constexpr std::string_view ZstdMagic { "\x28\xb5\x2f\xfd", 4 };
    constexpr std::string_view CompactMagic {
        "\x89"
        "EXCHOT\x01",
        8
    };
    constexpr std::size_t      FramedPayloadThreshold = 4 * 1024;
    constexpr std::size_t      FramedPayloadLimit     = 128 * 1024 * 1024;
    constexpr std::size_t      MinimumMetadataSize      = 1024;
    constexpr int              MetadataCompressionLevel = 1;

    void append_size(std::string &output, std::size_t size) {
        char bytes[4];
        boost::endian::store_little_u32(reinterpret_cast<unsigned char *>(bytes),
                                        static_cast<std::uint32_t>(size));
        output.append(bytes, sizeof(bytes));
    }

    std::uint32_t read_size(std::string_view &input) {
        const auto size = boost::endian::load_little_u32(reinterpret_cast<const unsigned char *>(input.data()));
        input.remove_prefix(4);
        return size;
    }

    void decode_metadata(std::string_view encoded, std::string &binary) {
        const auto complete     = encoded.size() / 4 * 4;
        const auto prefix_size  = complete / 4 * 3;
        const auto tail         = encoded.substr(complete);
        const auto decoded_size = prefix_size + tail.size() * 3 / 4;
        binary.resize_and_overwrite(decoded_size, [&](char *output, std::size_t) -> std::size_t {
            const auto result =
                simdutf::base64_to_binary(encoded.data(), complete, output, simdutf::base64_url, simdutf::strict);
            // Every group must contain four alphabet characters, with no ignored bytes or padding.
            if (result.error != simdutf::SUCCESS || result.count != prefix_size)
                return 0;
            // The strict SIMD decoder requires padding on partial groups. Sodium validates the canonical
            // unpadded tail, including unused bits, without re-encoding the preceding groups.
            if (!tail.empty()
                && sodium_base642bin(reinterpret_cast<unsigned char *>(output + prefix_size),
                                     decoded_size - prefix_size,
                                     tail.data(),
                                     tail.size(),
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     sodium_base64_VARIANT_URLSAFE_NO_PADDING)
                       != 0)
                return 0;
            return decoded_size;
        });
    }

    std::optional<std::string> compact_payload(std::string_view payload) {
        constexpr std::string_view TransactionsKey = "{\"transactions\":[";
        constexpr std::string_view TypeKey         = "\"type\":";
        constexpr std::string_view MetadataKey     = "\"meta\":\"";
        if (!payload.starts_with(TransactionsKey))
            return std::nullopt;

        std::string parts;
        std::string binary;
        std::size_t count    = 0;
        std::size_t cursor   = 0;
        std::size_t position = TransactionsKey.size();
        while ((position = payload.find(TypeKey, position)) != std::string_view::npos) {
            position += TypeKey.size();
            if (!payload.substr(position).starts_with("15,") && !payload.substr(position).starts_with("16,"))
                continue;
            // These canonical fields contain IDs, the amount and timestamp. This bound also keeps
            // noncanonical rows without a metadata field from triggering repeated full-row scans.
            constexpr std::size_t MetadataSearchLimit = 1024;
            const auto            fields              = payload.substr(position, MetadataSearchLimit);
            const auto            key                 = fields.find(MetadataKey);
            if (key == std::string_view::npos || fields.substr(0, key).find('}') != std::string_view::npos)
                continue;
            const auto first = position + key + MetadataKey.size();
            const auto last  = payload.find('"', first);
            if (last == std::string_view::npos)
                break;
            position           = last + 1;
            const auto encoded = payload.substr(first, last - first);
            if (encoded.size() < MinimumMetadataSize)
                continue;

            decode_metadata(encoded, binary);
            if (binary.empty())
                continue;
            if (count == 0) {
                append_size(parts, payload.size());
                append_size(parts, 0);
            }
            append_size(parts, first - cursor);
            append_size(parts, binary.size());
            parts.append(payload.substr(cursor, first - cursor));
            parts.append(binary);
            cursor = last;
            ++count;
        }
        if (count == 0)
            return std::nullopt;
        boost::endian::store_little_u32(reinterpret_cast<unsigned char *>(parts.data() + 4),
                                        static_cast<std::uint32_t>(count));
        parts.append(payload.substr(cursor));
        auto compressed = Compression::compress(parts, { }, MetadataCompressionLevel);
        if (!compressed.has_value())
            return std::nullopt;
        compressed.value().insert(0, CompactMagic);
        return std::move(compressed.value());
    }

    std::optional<std::string> expand_payload(std::string_view parts) {
        if (parts.size() < 8 || parts.size() > FramedPayloadLimit)
            return std::nullopt;
        const auto size  = read_size(parts);
        const auto count = read_size(parts);
        if (size > FramedPayloadLimit || count == 0 || count > size / MinimumMetadataSize)
            return std::nullopt;
        std::string payload;
        payload.reserve(size);
        for (std::uint32_t index = 0; index < count; ++index) {
            if (parts.size() < 8)
                return std::nullopt;
            const auto literal = read_size(parts);
            const auto binary  = read_size(parts);
            if (literal > parts.size() || binary > parts.size() - literal || binary == 0)
                return std::nullopt;
            const auto encoded   = simdutf::base64_length_from_binary(binary, simdutf::base64_url);
            const auto remaining = size - payload.size();
            if (literal > remaining || encoded > remaining - literal || encoded < MinimumMetadataSize)
                return std::nullopt;
            payload.append(parts.substr(0, literal));
            const auto offset = payload.size();
            payload.resize_and_overwrite(offset + encoded, [&](char *output, std::size_t) {
                simdutf::binary_to_base64(parts.data() + literal, binary, output + offset, simdutf::base64_url);
                return offset + encoded;
            });
            parts.remove_prefix(literal + binary);
        }
        if (parts.size() != size - payload.size())
            return std::nullopt;
        payload.append(parts);
        return payload;
    }

    bool is_framed(std::string_view stored) {
        return stored.starts_with(ZstdMagic) || stored.starts_with(CompactMagic);
    }

    std::optional<std::string> encode_payload(const std::string &payload) {
        const bool must_frame = is_framed(payload);
        if (payload.size() > FramedPayloadLimit)
            return must_frame ? std::nullopt : std::optional<std::string>(payload);
        if (!must_frame && payload.size() < FramedPayloadThreshold)
            return payload;
        if (!must_frame) {
            auto compacted = compact_payload(payload);
            if (compacted.has_value() && compacted.value().size() < payload.size())
                return std::move(compacted.value());
        }
        auto framed = Compression::compress(payload);
        if (!framed.has_value())
            return must_frame ? std::nullopt : std::optional<std::string>(payload);
        if (!must_frame && framed.value().size() >= payload.size())
            return payload;
        return std::move(framed.value());
    }

    std::optional<std::string> decode_frame(std::string_view stored) {
        const bool compacted = stored.starts_with(CompactMagic);
        if (compacted) {
            stored.remove_prefix(CompactMagic.size());
            if (ZSTD_getFrameContentSize(stored.data(), stored.size()) > FramedPayloadLimit
                || ZSTD_findFrameCompressedSize(stored.data(), stored.size()) != stored.size())
                return std::nullopt;
        }
        thread_local Compression::Context decoder;
        auto                              payload = decoder.decompress_frame(stored);
        if (!payload.has_value()) {
            eWarning("[HotSectionStore] cannot decompress a stored section");
            return std::nullopt;
        }
        if (compacted) {
            auto expanded = expand_payload(payload.value());
            if (!expanded.has_value())
                eWarning("[HotSectionStore] cannot expand a compact section");
            return expanded;
        }
        return std::move(payload.value());
    }

} // namespace

struct HotSectionStore::Impl {
    sqlite3           *db                = nullptr;
    sqlite3_stmt      *put_stmt          = nullptr;
    sqlite3_stmt      *get_stmt          = nullptr;
    sqlite3_stmt      *contains_stmt     = nullptr;
    sqlite3_stmt      *range_stmt        = nullptr;
    sqlite3_stmt      *ids_stmt          = nullptr;
    sqlite3_stmt      *has_sections_stmt = nullptr;
    sqlite3_stmt      *bounds_stmt       = nullptr;
    sqlite3_stmt      *meta_put_stmt     = nullptr;
    sqlite3_stmt      *meta_get_stmt     = nullptr;
    sqlite3_stmt      *erase_range_stmt  = nullptr;
    sqlite3_stmt      *erase_from_stmt   = nullptr;
    mutable std::mutex mutex;

    ~Impl() {
        sqlite3_finalize(put_stmt);
        sqlite3_finalize(get_stmt);
        sqlite3_finalize(contains_stmt);
        sqlite3_finalize(range_stmt);
        sqlite3_finalize(ids_stmt);
        sqlite3_finalize(has_sections_stmt);
        sqlite3_finalize(bounds_stmt);
        sqlite3_finalize(meta_put_stmt);
        sqlite3_finalize(meta_get_stmt);
        sqlite3_finalize(erase_range_stmt);
        sqlite3_finalize(erase_from_stmt);
        if (db)
            sqlite3_close(db);
    }

    bool exec(const char *sql) {
        char     *error  = nullptr;
        const int result = sqlite3_exec(db, sql, nullptr, nullptr, &error);
        if (result == SQLITE_OK)
            return true;
        eWarning("[HotSectionStore] SQL error: {}", error ? error : sqlite3_errmsg(db));
        sqlite3_free(error);
        return false;
    }

    sqlite3_stmt *prepare(const char *sql) {
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK)
            return statement;
        eWarning("[HotSectionStore] prepare failed: {}", sqlite3_errmsg(db));
        return nullptr;
    }

    bool put_meta(const char *key, sqlite3_int64 value) {
        sqlite3_reset(meta_put_stmt);
        sqlite3_clear_bindings(meta_put_stmt);
        sqlite3_bind_text(meta_put_stmt, 1, key, -1, SQLITE_STATIC);
        sqlite3_bind_int64(meta_put_stmt, 2, value);
        return sqlite3_step(meta_put_stmt) == SQLITE_DONE;
    }

    std::optional<sqlite3_int64> get_meta(const char *key) {
        sqlite3_reset(meta_get_stmt);
        sqlite3_clear_bindings(meta_get_stmt);
        sqlite3_bind_text(meta_get_stmt, 1, key, -1, SQLITE_STATIC);
        if (sqlite3_step(meta_get_stmt) != SQLITE_ROW)
            return std::nullopt;
        return sqlite3_column_int64(meta_get_stmt, 0);
    }

    bool migrate_sections_to_rowid() {
        auto *statement = prepare("SELECT wr FROM pragma_table_list WHERE schema='main' AND name='sections'");
        if (statement == nullptr)
            return false;
        const auto result        = sqlite3_step(statement);
        const bool without_rowid = result == SQLITE_ROW && sqlite3_column_int(statement, 0) == 1;
        const bool complete      = result == SQLITE_ROW && sqlite3_step(statement) == SQLITE_DONE;
        sqlite3_finalize(statement);
        if (!complete)
            return false;
        if (!without_rowid)
            return true;
        if (!exec("BEGIN IMMEDIATE"))
            return false;
        // Large payloads must not sit in the key index used by every section lookup.
        if (!exec("CREATE TABLE sections_rowid(section INTEGER PRIMARY KEY,payload BLOB NOT NULL)")
            || !exec("INSERT INTO sections_rowid SELECT section,payload FROM sections")
            || !exec("DROP TABLE sections") || !exec("ALTER TABLE sections_rowid RENAME TO sections")
            || !exec("COMMIT")) {
            exec("ROLLBACK");
            return false;
        }
        return true;
    }

    bool open(const std::filesystem::path &path) {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            eWarning("[HotSectionStore] cannot create directory: {}", error.message());
            return false;
        }

        if (sqlite3_open(path.string().c_str(), &db) != SQLITE_OK) {
            eWarning("[HotSectionStore] cannot open {}: {}", path.string(), sqlite3_errmsg(db));
            if (db) {
                sqlite3_close(db);
                db = nullptr;
            }
            return false;
        }

        sqlite3_busy_timeout(db, 5000);
        if (!exec("PRAGMA journal_mode=WAL") || !exec("PRAGMA synchronous=NORMAL")
            || !exec("PRAGMA temp_store=MEMORY")
            || !exec("CREATE TABLE IF NOT EXISTS sections ("
                     "section INTEGER PRIMARY KEY, payload BLOB NOT NULL)")
            || !exec("CREATE TABLE IF NOT EXISTS chain_meta ("
                     "key TEXT PRIMARY KEY, value INTEGER NOT NULL) WITHOUT ROWID")
            || !migrate_sections_to_rowid()) {
            return false;
        }

        put_stmt = prepare(
            "INSERT INTO sections(section,payload) VALUES(?1,?2) "
            "ON CONFLICT(section) DO UPDATE SET payload=excluded.payload");
        get_stmt      = prepare("SELECT payload FROM sections WHERE section=?1");
        contains_stmt = prepare("SELECT 1 FROM sections WHERE section=?1");
        range_stmt    = prepare(
            "SELECT section,payload FROM sections "
            "WHERE section>=?1 AND section<=?2 ORDER BY section");
        ids_stmt          = prepare("SELECT section FROM sections WHERE section>=?1 AND section<=?2");
        has_sections_stmt = prepare("SELECT 1 FROM sections WHERE section>=?1 AND section<=?2 LIMIT 1");
        bounds_stmt       = prepare("SELECT MIN(section),MAX(section) FROM sections");
        meta_put_stmt     = prepare(
            "INSERT INTO chain_meta(key,value) VALUES(?1,?2)"
            " ON CONFLICT(key) DO UPDATE SET value=excluded.value");
        meta_get_stmt    = prepare("SELECT value FROM chain_meta WHERE key=?1");
        erase_range_stmt = prepare("DELETE FROM sections WHERE section>=?1 AND section<=?2");
        erase_from_stmt  = prepare("DELETE FROM sections WHERE section>=?1");
        return put_stmt && get_stmt && contains_stmt && range_stmt && ids_stmt && has_sections_stmt && bounds_stmt
               && meta_put_stmt && meta_get_stmt && erase_range_stmt && erase_from_stmt;
    }
};

HotSectionStore::HotSectionStore(const std::filesystem::path &path)
    : impl_(std::make_unique<Impl>()) {
    if (!impl_->open(path))
        eCritical("[HotSectionStore] initialization failed");
}

HotSectionStore::~HotSectionStore() = default;

bool HotSectionStore::is_open() const {
    return impl_->db && impl_->put_stmt && impl_->get_stmt && impl_->contains_stmt && impl_->range_stmt
           && impl_->ids_stmt && impl_->bounds_stmt && impl_->meta_put_stmt && impl_->meta_get_stmt
           && impl_->has_sections_stmt && impl_->erase_range_stmt && impl_->erase_from_stmt;
}

bool HotSectionStore::put(const SectionId &section, const std::string &payload) {
    const auto id = section_to_i64(section);
    if (!is_open() || !id.has_value() || payload.empty())
        return false;
    const auto stored_payload = encode_payload(payload);
    if (!stored_payload.has_value())
        return false;
    std::lock_guard lock(impl_->mutex);
    sqlite3_reset(impl_->put_stmt);
    sqlite3_clear_bindings(impl_->put_stmt);
    sqlite3_bind_int64(impl_->put_stmt, 1, *id);
    sqlite3_bind_blob(impl_->put_stmt,
                      2,
                      stored_payload->data(),
                      static_cast<int>(stored_payload->size()),
                      SQLITE_STATIC);
    const bool stored = sqlite3_step(impl_->put_stmt) == SQLITE_DONE;
    if (!stored)
        eWarning("[HotSectionStore] write failed: {}", sqlite3_errmsg(impl_->db));
    sqlite3_reset(impl_->put_stmt);
    sqlite3_clear_bindings(impl_->put_stmt);
    return stored;
}

bool HotSectionStore::put_many(const std::map<SectionId, std::string> &sections) {
    return commit_batch(sections, std::nullopt);
}

bool HotSectionStore::commit_batch(const std::map<SectionId, std::string>               &sections,
                                   const std::optional<std::pair<SectionId, SectionId>> &committed_range) {
    if (!is_open() || sections.empty())
        return false;
    // Compression runs outside the write transaction so readers are not held behind it.
    std::vector<std::pair<sqlite3_int64, std::string>> stored;
    stored.reserve(sections.size());
    for (const auto &[section, payload] : sections) {
        const auto id = section_to_i64(section);
        if (!id.has_value() || payload.empty())
            return false;
        auto stored_payload = encode_payload(payload);
        if (!stored_payload.has_value())
            return false;
        stored.emplace_back(*id, std::move(stored_payload.value()));
    }
    std::lock_guard lock(impl_->mutex);
    if (!impl_->exec("BEGIN IMMEDIATE"))
        return false;

    for (const auto &[id, payload] : stored) {
        sqlite3_reset(impl_->put_stmt);
        sqlite3_clear_bindings(impl_->put_stmt);
        sqlite3_bind_int64(impl_->put_stmt, 1, id);
        sqlite3_bind_blob(impl_->put_stmt, 2, payload.data(), static_cast<int>(payload.size()), SQLITE_STATIC);
        if (sqlite3_step(impl_->put_stmt) != SQLITE_DONE) {
            eWarning("[HotSectionStore] batch write failed: {}", sqlite3_errmsg(impl_->db));
            sqlite3_reset(impl_->put_stmt);
            sqlite3_clear_bindings(impl_->put_stmt);
            impl_->exec("ROLLBACK");
            return false;
        }
    }
    sqlite3_reset(impl_->put_stmt);
    sqlite3_clear_bindings(impl_->put_stmt);

    if (committed_range.has_value()) {
        const auto first = section_to_i64(committed_range->first);
        const auto last  = section_to_i64(committed_range->second);
        if (!first.has_value() || !last.has_value() || *last < *first) {
            impl_->exec("ROLLBACK");
            return false;
        }
        if (!impl_->put_meta("committed_first", *first) || !impl_->put_meta("committed_last", *last)) {
            sqlite3_reset(impl_->meta_put_stmt);
            impl_->exec("ROLLBACK");
            return false;
        }
        sqlite3_reset(impl_->meta_put_stmt);
    }
    if (impl_->exec("COMMIT"))
        return true;
    impl_->exec("ROLLBACK");
    return false;
}

std::optional<std::pair<SectionId, SectionId>> HotSectionStore::committed_range() const {
    if (!is_open())
        return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    const auto      first = impl_->get_meta("committed_first");
    const auto      last  = impl_->get_meta("committed_last");
    sqlite3_reset(impl_->meta_get_stmt);
    if (!first.has_value() || !last.has_value() || *first < 0 || *last < *first)
        return std::nullopt;
    return std::pair { SectionId(static_cast<long long>(*first)), SectionId(static_cast<long long>(*last)) };
}

std::optional<std::string> HotSectionStore::get(const SectionId &section) const {
    const auto id = section_to_i64(section);
    if (!is_open() || !id.has_value())
        return std::nullopt;
    std::optional<std::string> stored;
    {
        std::lock_guard lock(impl_->mutex);
        auto                *statement = impl_->get_stmt;
        const ResetStatement reset(statement, sqlite3_reset);
        if (sqlite3_bind_int64(statement, 1, id.value()) != SQLITE_OK || sqlite3_step(statement) != SQLITE_ROW)
            return std::nullopt;
        const auto *data = static_cast<const char *>(sqlite3_column_blob(statement, 0));
        const int   size = sqlite3_column_bytes(statement, 0);
        if (data && size > 0)
            stored.emplace(data, static_cast<std::size_t>(size));
    }
    if (stored.has_value() && is_framed(stored.value()))
        return decode_frame(stored.value());
    return stored;
}

bool HotSectionStore::contains(const SectionId &section) const {
    const auto id = section_to_i64(section);
    if (!is_open() || !id.has_value())
        return false;
    std::lock_guard lock(impl_->mutex);
    sqlite3_reset(impl_->contains_stmt);
    sqlite3_clear_bindings(impl_->contains_stmt);
    sqlite3_bind_int64(impl_->contains_stmt, 1, *id);
    const bool found = sqlite3_step(impl_->contains_stmt) == SQLITE_ROW;
    sqlite3_reset(impl_->contains_stmt);
    return found;
}

std::map<SectionId, std::string> HotSectionStore::read_range(const SectionId &from, const SectionId &to) const {
    std::map<SectionId, std::string> result;
    const auto                       first = section_to_i64(from);
    const auto                       last  = section_to_i64(to);
    if (!is_open() || !first.has_value() || !last.has_value() || *first > *last)
        return result;

    std::lock_guard lock(impl_->mutex);
    auto                *statement = impl_->range_stmt;
    const ResetStatement reset(statement, sqlite3_reset);
    if (sqlite3_bind_int64(statement, 1, first.value()) != SQLITE_OK
        || sqlite3_bind_int64(statement, 2, last.value()) != SQLITE_OK)
        return result;
    while (sqlite3_step(statement) == SQLITE_ROW) {
        const auto  section = sqlite3_column_int64(statement, 0);
        const auto *data    = static_cast<const char *>(sqlite3_column_blob(statement, 1));
        const int   size    = sqlite3_column_bytes(statement, 1);
        if (section < 0 || !data || size <= 0)
            continue;
        const std::string_view stored(data, static_cast<std::size_t>(size));
        const auto             id = static_cast<long long>(section);
        if (!is_framed(stored)) {
            result.try_emplace(SectionId(id), stored);
        } else if (auto payload = decode_frame(stored); payload.has_value()) {
            result.emplace(SectionId(id), std::move(payload.value()));
        }
    }
    return result;
}

std::optional<std::set<SectionId>> HotSectionStore::section_ids(const SectionId &from, const SectionId &to) const {
    const auto first = section_to_i64(from);
    const auto last  = section_to_i64(to);
    if (!is_open() || !first.has_value() || !last.has_value())
        return std::nullopt;
    std::set<SectionId> result;
    std::lock_guard     lock(impl_->mutex);
    sqlite3_reset(impl_->ids_stmt);
    sqlite3_bind_int64(impl_->ids_stmt, 1, *first);
    sqlite3_bind_int64(impl_->ids_stmt, 2, *last);
    int status = sqlite3_step(impl_->ids_stmt);
    for (; status == SQLITE_ROW; status = sqlite3_step(impl_->ids_stmt))
        result.emplace(static_cast<long long>(sqlite3_column_int64(impl_->ids_stmt, 0)));
    sqlite3_reset(impl_->ids_stmt);
    if (status != SQLITE_DONE)
        return std::nullopt;
    return result;
}

std::optional<std::pair<SectionId, SectionId>> HotSectionStore::bounds() const {
    if (!is_open() || !impl_->bounds_stmt)
        return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    sqlite3_reset(impl_->bounds_stmt);
    const bool has_row = sqlite3_step(impl_->bounds_stmt) == SQLITE_ROW;
    if (!has_row || sqlite3_column_type(impl_->bounds_stmt, 0) == SQLITE_NULL
        || sqlite3_column_type(impl_->bounds_stmt, 1) == SQLITE_NULL) {
        sqlite3_reset(impl_->bounds_stmt);
        return std::nullopt;
    }
    const auto first = sqlite3_column_int64(impl_->bounds_stmt, 0);
    const auto last  = sqlite3_column_int64(impl_->bounds_stmt, 1);
    sqlite3_reset(impl_->bounds_stmt);
    if (first < 0 || last < first)
        return std::nullopt;
    return std::pair { SectionId(static_cast<long long>(first)), SectionId(static_cast<long long>(last)) };
}

std::optional<bool> HotSectionStore::has_sections(const SectionId &from, const SectionId &to) const {
    const auto first = section_to_i64(from);
    const auto last  = section_to_i64(to);
    if (!is_open() || !first.has_value() || !last.has_value() || first.value() > last.value())
        return std::nullopt;
    std::lock_guard      lock(impl_->mutex);
    auto                *statement = impl_->has_sections_stmt;
    const ResetStatement reset(statement, sqlite3_reset);
    if (sqlite3_bind_int64(statement, 1, first.value()) != SQLITE_OK
        || sqlite3_bind_int64(statement, 2, last.value()) != SQLITE_OK)
        return std::nullopt;
    switch (sqlite3_step(statement)) {
    case SQLITE_ROW:
        return true;
    case SQLITE_DONE:
        return false;
    default:
        return std::nullopt;
    }
}

bool HotSectionStore::erase_range(const SectionId &from, const SectionId &to) {
    const auto first = section_to_i64(from);
    const auto last  = section_to_i64(to);
    if (!is_open() || !first.has_value() || !last.has_value() || *first > *last)
        return false;
    std::lock_guard lock(impl_->mutex);
    sqlite3_reset(impl_->erase_range_stmt);
    sqlite3_clear_bindings(impl_->erase_range_stmt);
    sqlite3_bind_int64(impl_->erase_range_stmt, 1, *first);
    sqlite3_bind_int64(impl_->erase_range_stmt, 2, *last);
    const bool erased = sqlite3_step(impl_->erase_range_stmt) == SQLITE_DONE;
    sqlite3_reset(impl_->erase_range_stmt);
    return erased;
}

bool HotSectionStore::erase_from(const SectionId &from) {
    const auto first = section_to_i64(from);
    if (!is_open() || !first.has_value())
        return false;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->exec("BEGIN IMMEDIATE"))
        return false;

    sqlite3_reset(impl_->erase_from_stmt);
    sqlite3_clear_bindings(impl_->erase_from_stmt);
    sqlite3_bind_int64(impl_->erase_from_stmt, 1, *first);
    const bool erased = sqlite3_step(impl_->erase_from_stmt) == SQLITE_DONE;
    sqlite3_reset(impl_->erase_from_stmt);
    if (!erased) {
        impl_->exec("ROLLBACK");
        return false;
    }

    const auto committed_first = impl_->get_meta("committed_first");
    const auto committed_last  = impl_->get_meta("committed_last");
    sqlite3_reset(impl_->meta_get_stmt);
    if (committed_first.has_value() && committed_last.has_value()) {
        const auto new_last  = std::min(*committed_last, *first);
        const auto new_first = std::min(*committed_first, new_last);
        if (!impl_->put_meta("committed_first", new_first) || !impl_->put_meta("committed_last", new_last)) {
            sqlite3_reset(impl_->meta_put_stmt);
            impl_->exec("ROLLBACK");
            return false;
        }
        sqlite3_reset(impl_->meta_put_stmt);
    }

    if (impl_->exec("COMMIT"))
        return true;
    impl_->exec("ROLLBACK");
    return false;
}

bool HotSectionStore::make_durable() {
    if (!is_open())
        return false;
    std::lock_guard lock(impl_->mutex);
    return sqlite3_wal_checkpoint_v2(impl_->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr) == SQLITE_OK;
}

bool HotSectionStore::clear() {
    if (!is_open())
        return false;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->exec("BEGIN IMMEDIATE"))
        return false;
    if (!impl_->exec("DELETE FROM sections") || !impl_->exec("DELETE FROM chain_meta") || !impl_->exec("COMMIT")) {
        impl_->exec("ROLLBACK");
        return false;
    }
    // Emptied rows keep their pages: a client that left mining kept 89 MB of a chain it had deleted
    impl_->exec("VACUUM");
    impl_->exec("PRAGMA wal_checkpoint(TRUNCATE)");
    return true;
}
