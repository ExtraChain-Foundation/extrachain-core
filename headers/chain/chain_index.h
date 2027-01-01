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

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <stop_token>
#include <vector>

#include "chain/transfer_feed.h"
#include "extrachain_global.h"
#include "utils/bignumber.h"

namespace ExtraChain::Core {
    class ExtraChainNode;
}
struct Section;
class Dag;
class Transaction;

/**
 * @brief Compact representation of a transaction stored in the index.
 *
 * Amount stays as string to match the wire/storage canonical form (decimal).
 */
struct ChainIndexEntry {
    SectionId     section_id;
    std::string   sender;
    std::string   receiver;
    std::string   token;
    int           type;      // TransactionType enum value
    std::uint64_t timestamp; // ms
    std::string   amount;
};

// Transfers of the whole network from some section on, see TransferFeedRequest
struct TransferRange {
    std::vector<ChainIndexEntry> rows;
    std::uint64_t                next = 0; // the first section after the range
    bool                         more = false;
    std::optional<TransferTotal> total;
};

/**
 * @brief Persistent transaction index on top of dag storage.
 *
 * Writes: several adjacent sections per SQLite transaction via on_section_written().
 * Reads: prepared statements with compound indexes — sender/receiver/token/timestamp.
 *
 * Mode:
 *   DagMode::Full  — indexes every transaction (can answer any query).
 *   DagMode::Light — indexes only transactions involving a local wallet actor.
 *
 * The database (dag/cache/ChainIndex.db) is rebuildable from packs+hot; if the
 * file is missing or truncated, rebuild_from_disk() walks the on-disk chain and
 * repopulates from scratch with sync-off + journal-in-memory for speed.
 *
 * The durable sealed position limits the work after an unclean stop. The rows of
 * each section at or below it agree with the stored section, unless the section
 * has a hot copy. The position moves in the transaction that writes these rows
 * from sealed sections, so it does not depend on the live writers.
 */
class EXTRACHAIN_EXPORT ChainIndex {
public:
    explicit ChainIndex(ExtraChain::Core::ExtraChainNode *node);
    ~ChainIndex();

    ChainIndex(const ChainIndex &)            = delete;
    ChainIndex &operator=(const ChainIndex &) = delete;

    // Called by Dag::write_section. Replaces rows for the section. Adjacent writes
    // share a bounded transaction, so replays do not duplicate query results and
    // the live path does not pay one durable commit for every section.
    void on_section_written(const Section &s);

    // Background writes. queue_section() keeps a stored section without waiting for an index
    // write, and write_queued_section() writes its rows later. Queue the section before the next
    // write of it can start. A newer on_section_written(), a rebuild or clear() drops the kept
    // section, so a late background write cannot put older rows back.
    void queue_section(Section s);
    void write_queued_section(const SectionId &id);

    // All tx where sender == actor OR receiver == actor, optionally filtered by token, newest first: older
    // than one moment, newer than another (0 — no bound), with rewards and conversions left out on request.
    // limit caps result size.
    std::vector<ChainIndexEntry> find_for_actor(const std::string &actor,
                                                const std::string &token            = {},
                                                std::uint64_t      before_timestamp = 0,
                                                int                limit            = 50,
                                                std::uint64_t      after_timestamp  = 0,
                                                bool               without_rewards  = false) const;

    // Same but restricted to sender side only. Useful for "outgoing tx" views.
    std::vector<ChainIndexEntry> find_sent_by(const std::string &actor,
                                              const std::string &token            = {},
                                              std::uint64_t      before_timestamp = 0,
                                              int                limit            = 50) const;

    std::vector<ChainIndexEntry> find_received_by(const std::string &actor,
                                                  const std::string &token            = {},
                                                  std::uint64_t      before_timestamp = 0,
                                                  int                limit            = 50) const;

    // What a wallet can show apart from rewards and the service records of the consensus, by sections and about
    // `limit` rows: a range ends between two sections. Nothing while the index is incomplete
    std::optional<TransferRange> transfers_from(std::uint64_t first, int limit, bool with_total) const;

    // Count transactions of one type that involve the actor at or after the
    // supplied timestamp. This avoids loading matching DAG sections.
    std::uint64_t count_for_actor_by_type_since(const std::string &actor,
                                                int                type,
                                                std::uint64_t      since_timestamp) const;

    // Sections that contain a root or nested transition for this contract.
    // The result is ordered and contains no duplicates.
    std::vector<SectionId> find_contract_sections(const std::string &contract,
                                                  const SectionId   &from_section = SectionId(0)) const;

    // True after contract references cover every indexed row.
    // An older database stays on the safe DAG fallback until a full rebuild.
    bool derived_index_ready() const;

    // Persist pending reconstruction before a separate recovery marker is removed.
    bool invalidate_derived_index(std::source_location where = std::source_location::current());
    // The same for a change that starts at a known section: the rows below it are kept, and the rebuild
    // appends only the tail above them
    bool invalidate_derived_index_from(const SectionId &from);

    // Rebuild index from pack registry + hot sections. Blocking. An incomplete
    // index with a sealed position gets new rows only for the sections above the
    // position and for the hot sections. Any other index gets a full rebuild.
    // It uses bulk-load pragmas (sync=off, journal=memory) and restores safe
    // settings afterwards.
    void rebuild_from_disk(std::stop_token stop = { });

    // Write the rows of newly packed sections again and move the sealed position.
    // Sections are read without the index lock, so live writers do not wait.
    void index_sealed(const Dag &dag, std::stop_token stop = {});

    // Drop all rows. Used by wipe flows.
    void clear();

    // The rows of these sections become those of the given ones: the blocks went, and only a part of them stays
    bool keep_only(const SectionId &first, const SectionId &last, const std::vector<Section> &kept);

    // Commit a partial live-write batch. Used at a clean node stop.
    void flush();
    bool make_durable();

    // Number of rows (heavy — uses COUNT(*); for rough estimates, prefer
    // last_indexed_section()).
    std::uint64_t row_count() const;

    // Highest section_id that has been indexed so far. Cheap.
    SectionId last_indexed_section() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
