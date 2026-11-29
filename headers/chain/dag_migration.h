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
#include <expected>
#include <functional>
#include <string>

#include "extrachain_global.h"

namespace DagMigration {

enum class Error {
    NoWorkNeeded,
    AlreadyCurrent,
    DagNotFound,
    ReadFailed,
    WriteFailed,
    ParseFailed,
    PackFailed,
    ValidationFailed
};

struct Progress {
    std::uint64_t processed;   // sections converted so far
    std::uint64_t total;       // estimated total sections
    std::string   stage;       // "sections" | "hot" | "done"
};

using ProgressCallback = std::function<void(const Progress &)>;

/**
 * True while dag/ holds legacy hex shard folders or an unfinished conversion.
 */
EXTRACHAIN_EXPORT bool needs_migration();

/**
 * Convert the legacy hex-sharded DAG in place: every sealed range becomes one pack, the
 * tail goes to the hot section store, then the range file, the balance cache and
 * dag_version follow. Each shard is deleted once its pack reads back equal, so the
 * conversion needs no second copy of the history. A rerun after a stop resumes.
 * A Light node seals nothing: its missing sections are not empty ones.
 */
EXTRACHAIN_EXPORT std::expected<void, Error> migrate(bool light, ProgressCallback on_progress = {});

} // namespace DagMigration
