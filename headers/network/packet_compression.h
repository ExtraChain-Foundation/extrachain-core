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

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "extrachain_global.h"
#include "network/message_body.h"

// Messages between two connected peers go as a zstd frame when that makes them smaller. The signed envelope is
// inside and stays the same. A peer gets such frames only after it announced PACKET_COMPRESSION_CAPABILITY
namespace Network {
    // The ids and the signature of a shorter message do not shrink
    inline constexpr std::size_t MinPackedMessageBytes = 1024;
    // What a frame may unpack to: without this limit 10 KB of input could ask for 72 MB of memory
    inline constexpr std::size_t MaxPackedRatio       = 64;
    inline constexpr std::size_t MaxFreeUnpackedBytes = 1024 * 1024;

    // False for what is encrypted, media or compressed already
    [[nodiscard]] EXTRACHAIN_EXPORT bool can_shrink(MessageType type) noexcept;

    // Empty when the message is short or saves less than a tenth: it goes as it is
    [[nodiscard]] EXTRACHAIN_EXPORT std::optional<std::vector<std::uint8_t>> pack_message(
        std::span<const std::uint8_t> message);

    // An envelope is a msgpack array of ten, so it never starts like a zstd frame
    [[nodiscard]] EXTRACHAIN_EXPORT bool is_packed_message(std::span<const std::uint8_t> data) noexcept;

    [[nodiscard]] EXTRACHAIN_EXPORT std::optional<std::vector<std::uint8_t>> unpack_message(
        std::span<const std::uint8_t> packed,
        std::size_t                   limit);
} // namespace Network
