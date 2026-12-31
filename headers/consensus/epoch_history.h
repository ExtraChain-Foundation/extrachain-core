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

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "consensus/consensus_protocol.h"

namespace ExtraChain::Consensus {

    // The starts of all epochs from the first one, a MessagePack array in one file. Memory has the current one and
    // where each lies in the file: all of them, and the same participants in the mining verifier, took 80 KB more
    // each hour with 12 participants, for as long as the chain lives.
    class EXTRACHAIN_EXPORT EpochHistory {
    public:
        // Takes the start before it, or nullptr for the first one; an error stops the walk
        using Visitor = std::function<std::expected<void, ConsensusError>(const EpochStartV1* previous,
                                                                          const EpochStartV1& start)>;

        // The first epoch comes from the start document: the file appears with the second one
        EpochHistory(std::filesystem::path path, EpochStartV1 first);
        // Checks only that the file can be read. Whether the starts hold is for the caller, with visit
        static std::expected<EpochHistory, ConsensusError> load(const std::filesystem::path& path);
        static std::expected<EpochStartV1, ConsensusError> first_of(const std::filesystem::path& path);

        [[nodiscard]] const EpochStartV1& current() const noexcept;
        [[nodiscard]] std::size_t         size() const noexcept;
        // Of the bytes of the file, and of what they would be while there is no file
        [[nodiscard]] const std::string& hash() const noexcept;
        // The last epoch that has started at this section, or zero before the first one
        [[nodiscard]] std::uint64_t epoch_at_section(std::uint64_t section) const noexcept;

        std::expected<void, ConsensusError> visit(const Visitor& visitor) const;
        // Not more than `maximum` starts of the epochs after this one
        std::expected<std::vector<EpochStartV1>, ConsensusError> after(std::uint64_t epoch,
                                                                       std::size_t   maximum) const;

        // The file first: after an error the history is the one before
        std::expected<void, ConsensusError> append(EpochStartV1 start);
        // Several at once, in order: a download writes a page and not each start
        std::expected<void, ConsensusError> append(std::vector<EpochStartV1> starts);
        std::expected<void, ConsensusError> replace_current(EpochStartV1 start);

    private:
        struct Place {
            std::uint64_t epoch         = 0;
            std::uint64_t first_section = 0;
            // From the end of the array header, whose length depends on the count
            std::uint64_t offset = 0;
            std::uint64_t size   = 0;
        };

        EpochHistory() = default;
        std::expected<std::string, ConsensusError> read() const;
        std::expected<void, ConsensusError>        write(std::size_t kept, std::vector<EpochStartV1> starts);

        std::filesystem::path path_;
        EpochStartV1          current_;
        std::vector<Place>    places_;
        std::string           hash_;
        bool                  written_ = false;
    };
} // namespace ExtraChain::Consensus
