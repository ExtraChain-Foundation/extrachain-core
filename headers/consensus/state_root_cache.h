/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "extrachain_global.h"

namespace ExtraChain::Consensus {

    // The root that segmented_state_root gives, for a state that changes a little from one block to the next.
    // Every block hashed every account of the network again, 115 ms of a server for 41,000 of them. Here an entry
    // that stayed the same is only recognised, and only the buckets with another entry are hashed.
    class EXTRACHAIN_EXPORT StateRootCache {
    public:
        explicit StateRootCache(std::string domain);
        // The entries in the order of their keys. Empty when a key comes twice, as segmented_state_root
        std::string root(const std::vector<std::pair<std::string, std::string>>& entries);

    private:
        // Keys and values are known by keyed hashes of 128 bits. The key is random and stays here, so nobody can
        // look for two that meet
        using Mark = std::array<std::uint64_t, 2>;
        struct MarkHash {
            std::size_t operator()(const Mark& mark) const noexcept {
                return static_cast<std::size_t>(mark[0]);
            }
        };
        struct Entry {
            Mark                          value {};
            std::array<unsigned char, 32> leaf {};
            std::uint32_t                 generation = 0;
            std::uint8_t                  bucket     = 0;
        };
        [[nodiscard]] Mark mark(const std::string& text) const;

        std::mutex                                mutex_;
        std::string                               domain_;
        std::array<unsigned char, 16>             secret_ {};
        std::uint32_t                             generation_ = 0;
        std::unordered_map<Mark, Entry, MarkHash> entries_;
        std::array<std::uint32_t, 256>            counts_ {};
        std::array<std::string, 256>              buckets_;
    };
} // namespace ExtraChain::Consensus
