/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "extrachain_global.h"

namespace ExtraChain::Consensus {
    class EXTRACHAIN_EXPORT VotingGuard {
    public:
        // previous_start: the start that this one continues, empty without one. wait: for a process that still
        // holds the record
        static std::shared_ptr<VotingGuard> open(const std::filesystem::path& directory,
                                                 const std::string&           network,
                                                 const std::string&           validator,
                                                 const std::string&           start_hash,
                                                 const std::string&           previous_start = {},
                                                 std::chrono::milliseconds    wait           = {});
        // The part of the record that stays in the consensus folder when the files of an old chain leave it
        static bool is_local_record(std::string_view file_name);
        ~VotingGuard();

        VotingGuard(const VotingGuard&)            = delete;
        VotingGuard& operator=(const VotingGuard&) = delete;

        bool advance();

    private:
        struct State;
        explicit VotingGuard(std::unique_ptr<State> state);

        std::unique_ptr<State> state_;
    };
} // namespace ExtraChain::Consensus
