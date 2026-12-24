/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "network/packet_compression.h"

#include <algorithm>

#include <zstd.h>

namespace Network {
    namespace {
        constexpr int CompressionLevel = 3;

        std::size_t unpacked_limit(std::size_t packed) noexcept {
            return std::max(MaxFreeUnpackedBytes, packed * MaxPackedRatio);
        }
    } // namespace

    bool can_shrink(MessageType type) noexcept {
        switch (type) {
        case MessageType::DfsFileFragment:
        case MessageType::DagFileSections:
        case MessageType::DagPackData:
        // The host fills it, and only the host knows whether it is encrypted
        case MessageType::Custom:
            return false;
        default:
            return true;
        }
    }

    std::optional<std::vector<std::uint8_t>> pack_message(std::span<const std::uint8_t> message) {
        if (message.size() < MinPackedMessageBytes) {
            return std::nullopt;
        }
        // The output buffer ends where the frame stops being worth it, so zstd gives up there
        std::vector<std::uint8_t> packed(message.size() - message.size() / 10);
        const auto                written =
            ZSTD_compress(packed.data(), packed.size(), message.data(), message.size(), CompressionLevel);
        if (ZSTD_isError(written) != 0U || message.size() > unpacked_limit(written)) {
            return std::nullopt;
        }
        packed.resize(written);
        return packed;
    }

    bool is_packed_message(std::span<const std::uint8_t> data) noexcept {
        return data.size() >= 4 && data[0] == 0x28 && data[1] == 0xB5 && data[2] == 0x2F && data[3] == 0xFD;
    }

    std::optional<std::vector<std::uint8_t>> unpack_message(std::span<const std::uint8_t> packed,
                                                            std::size_t                   limit) {
        const auto size = ZSTD_getFrameContentSize(packed.data(), packed.size());
        if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN || size == 0
            || size > std::min(limit, unpacked_limit(packed.size()))) {
            return std::nullopt;
        }
        std::vector<std::uint8_t> message(static_cast<std::size_t>(size));
        const auto written = ZSTD_decompress(message.data(), message.size(), packed.data(), packed.size());
        if (ZSTD_isError(written) != 0U || written != message.size()) {
            return std::nullopt;
        }
        return message;
    }
} // namespace Network
