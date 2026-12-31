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

#ifndef EXTRACHAIN_CONTROL_INDEX_H
#define EXTRACHAIN_CONTROL_INDEX_H

#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>

#include "extrachain_global.h"
#include "utils/bignumber.h"

class Dag;

namespace ExtraChain::Core {
    class ExtraChainNode;
}

/**
 * Read-side accelerator for control hashes.
 *
 * Control hashes are still stored in their sections (consensus + wire stay
 * unchanged); this index is a rebuildable cache mapping section_id -> hash so
 * find_last_control()/read_control() become O(1) lookups instead of walking
 * and decompressing whole section frames. dag/cache/Control.db, droppable.
 *
 * Not part of consensus: if the file is missing or stale, rebuild_from_dag()
 * repopulates it from the on-disk control sections.
 *
 * The durable sealed position limits the work after an unclean stop. Each section
 * at or below it that can have a control has one row, with the value from its pack.
 * Any later change of such a row first moves the position below it.
 */
class EXTRACHAIN_EXPORT ControlIndex {
public:
    explicit ControlIndex(ExtraChain::Core::ExtraChainNode *node);
    ~ControlIndex();

    ControlIndex(const ControlIndex &)            = delete;
    ControlIndex &operator=(const ControlIndex &) = delete;

    // Record (or replace) the control hash for a section. Mirrors write_control.
    void put(const SectionId &section_id, const std::string &hash);

    // Drop the control hash for a section (mirrors remove_control / invalidation).
    void erase(const SectionId &section_id);

    // Exact lookup. nullopt if absent.
    std::optional<std::string> get(const SectionId &section_id) const;

    // Highest section_id <= `from` that has a control hash, or nullopt.
    // `from` < 0 means "from the highest known". This is the index-backed
    // equivalent of Dag::find_last_control's backward walk.
    std::optional<std::pair<SectionId, std::string>> last_at_or_below(const SectionId &from) const;

    // Rebuild the index by scanning control sections on disk. Blocking. After an
    // unclean stop, an index with complete sealed rows gets new rows only above its
    // sealed position. Any other index gets a full rebuild.
    void rebuild_from_dag();

    // Write the rows of newly packed sections again and move the sealed position.
    // Without a position, this starts at section 0. Sections are read without the
    // index lock, so lookups do not wait. Only one thread can call this at a time.
    void index_sealed(const Dag &dag, std::stop_token stop = {});

    // Move the sealed position below this section before it changes. Only a write
    // without the hot database needs this: recovery finds the hot sections.
    void unseal(const SectionId &section_id);

    // Drop all rows and the sealed position (wipe flows).
    void clear();

    // Rows below the first changed section stay: the next rebuild writes only the rows from it
    void clear_from(const SectionId &section_id);
    // The sections before this one are not here any more
    void clear_before(const SectionId &section_id);

    std::uint64_t row_count() const;
    std::uint64_t row_count_at_or_below(const SectionId &section_id) const;
    bool          rebuild_required() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif // EXTRACHAIN_CONTROL_INDEX_H
