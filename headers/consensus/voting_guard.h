/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "extrachain_global.h"

namespace ExtraChain::Consensus {
    class EXTRACHAIN_EXPORT VotingGuard {
    public:
        static std::shared_ptr<VotingGuard> open(const std::filesystem::path& directory,
                                                 const std::string&           network,
                                                 const std::string&           validator,
                                                 const std::string&           start_hash);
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
