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
#include <string>
#include <string_view>

#include "chain/actor_id.h"
#include "extrachain_global.h"

// Selection of the members of each voting step. Each unit of weight is selected with the same
// probability expected / total, so the seats of a participant follow a binomial distribution and a
// split of the weight into more participants does not change the expected seats.
namespace ExtraChain::Consensus::Sortition {
    enum class Step : std::uint8_t {
        Proposal    = 1,
        Vote        = 2,
        TimeoutVote = 3,
    };

    // The VRF input of one step. The view numbers grow through the whole epoch, so each step of an
    // epoch has its own input.
    EXTRACHAIN_EXPORT std::string input(const ActorId&   network_id,
                                        std::uint64_t    epoch,
                                        std::string_view seed,
                                        std::uint64_t    view,
                                        Step             step);

    // The seats of a participant with this VRF output. Uses a software floating point type with
    // 50 decimal digits, so all platforms get the same result.
    EXTRACHAIN_EXPORT std::uint64_t seats(std::string_view output,
                                          std::uint64_t    weight,
                                          std::uint64_t    total_weight,
                                          std::uint64_t    expected_seats);

    // The rank of a proposal: the lowest hash of the output and one of its seats. A participant with
    // more proposal seats thus leads more often. Lower is better; empty without a seat.
    EXTRACHAIN_EXPORT std::string priority(std::string_view output, std::uint64_t seats);
} // namespace ExtraChain::Consensus::Sortition
