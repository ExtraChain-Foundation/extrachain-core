/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

#include "extrachain_global.h"

// Packed storage units of a participant, as in Arweave. A unit is the state of `lanes` RandomX
// scratchpads of 2 MiB after one sequential chain of `programs` RandomX programs. The seeds come from
// the network, the participant, and the unit index, so a unit of one participant is not valid for
// another, and a node that does not keep the unit needs the full chain to make it again. The stored
// filler is zero, so the stored unit is its entropy.
namespace ExtraChain::Consensus::Packing {
    inline constexpr std::size_t LaneBytes  = 2 * 1024 * 1024;
    inline constexpr std::size_t BlockBytes = 1024;

    enum class Mode {
        // The 256 MiB dataset and the 32 MiB cache: the speed of a participant that packs and checks.
        Fast,
        // The 32 MiB cache only: about five times slower, for tests and small nodes.
        Light
    };

    // False in a build without RandomX (the mobile applications): such a node neither packs nor checks.
    [[nodiscard]] EXTRACHAIN_EXPORT bool available() noexcept;

    // Owns the RandomX cache and, in the fast mode, the dataset. The key is fixed for all networks, so a
    // node prepares it one time. unit() can run on many threads at the same time.
    class EXTRACHAIN_EXPORT Engine {
    public:
        static std::expected<std::unique_ptr<Engine>, std::string> create(Mode          mode,
                                                                          std::uint32_t init_threads = 1);
        ~Engine();

        Engine(const Engine&)            = delete;
        Engine& operator=(const Engine&) = delete;

        // The bytes of one unit: lanes * LaneBytes.
        std::expected<std::string, std::string> unit(std::uint32_t           lanes,
                                                     std::uint32_t           programs,
                                                     std::string_view        network,
                                                     std::string_view        participant,
                                                     std::uint64_t           index,
                                                     const std::atomic_bool* stop = nullptr) const;

    private:
        struct State;
        Engine();

        std::unique_ptr<State> state_;
    };
} // namespace ExtraChain::Consensus::Packing
