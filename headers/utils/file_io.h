/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <expected>
#include <cstdio>
#include <functional>
#include <filesystem>
#include <string>
#include <string_view>

#include "extrachain_global.h"

namespace FileIo {

    enum class Error {
        OpenFailed,
        ReadFailed,
        WriteFailed,
        FlushFailed,
        ReplaceFailed,
        DirectorySyncFailed
    };

    EXTRACHAIN_EXPORT std::expected<std::string, Error> read_all(const std::filesystem::path& path);
    // Waits until a file written elsewhere is on the disk
    EXTRACHAIN_EXPORT std::expected<void, Error> sync(const std::filesystem::path& path);
    // Moves a file written elsewhere into its place; both survive a power loss once this returns
    EXTRACHAIN_EXPORT std::expected<void, Error> move_durably(const std::filesystem::path& source,
                                                              const std::filesystem::path& destination);
    EXTRACHAIN_EXPORT std::expected<void, Error> write_atomic(const std::filesystem::path& path,
                                                              std::string_view             data);

    // Whole or not at all while the system runs, but a power loss can leave it empty: for what the network gives
    // again
    EXTRACHAIN_EXPORT std::expected<void, Error> write_unsynced(const std::filesystem::path& path,
                                                                std::string_view             data);

    EXTRACHAIN_EXPORT std::expected<void, Error> write_private_atomic(const std::filesystem::path& path,
                                                                      std::string_view             data);

    EXTRACHAIN_EXPORT std::expected<void, Error> write_private_atomic_stream(
        const std::filesystem::path&           path,
        const std::function<bool(std::FILE*)>& writer);

} // namespace FileIo
