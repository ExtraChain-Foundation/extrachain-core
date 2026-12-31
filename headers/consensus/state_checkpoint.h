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

#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "consensus/consensus_types.h"

namespace ExtraChain::Consensus {
    struct EpochStartV1;

    struct StateStartCheckpoint {
        std::string_view start_document_hash;
        std::uint64_t    epoch;
        std::string_view finalized_header_hash;
    };

    [[nodiscard]] EXTRACHAIN_EXPORT std::optional<StateStartCheckpoint> pinned_state_checkpoint();

    // The verified start of the next epoch carries the final block in the checkpoint.
    [[nodiscard]] EXTRACHAIN_EXPORT std::expected<void, ConsensusError> verify_state_checkpoint(
        const StateStartCheckpoint& checkpoint,
        std::string_view            start_hash,
        const EpochStartV1&         next);
} // namespace ExtraChain::Consensus
