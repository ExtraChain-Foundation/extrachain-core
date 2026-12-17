/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include <cstdint>
#include <cstdio>

#include "consensus/consensus_service.h"
#include "test_support.h"

using namespace ExtraChain::Consensus;

// A vote waits for a proposal of a lower rank that is still in validation. The wait ended half a view timeout after
// the view opened, before the window of a proposer closes, so nobody waited: on the stand the lowest rank came
// validated 1.9 s into a 2.5 s view, the votes went to other blocks, and the view timed out four times an hour
int main() {
    for (const std::uint64_t timeout : { 2'500ull, 4'000ull, 30'000ull }) {
        const auto wait = lower_rank_wait_ms(timeout);
        std::printf("view timeout %llu ms: a lower rank is waited for up to %llu ms\n",
                    static_cast<unsigned long long>(timeout),
                    static_cast<unsigned long long>(wait));
        // A proposer opens its window with its own block some 450 ms into the view
        TEST_REQUIRE(wait > 450 + timeout / 2);
        TEST_REQUIRE(wait >= timeout * 3 / 4);
        // The vote still reaches the proposer before the view times out
        TEST_REQUIRE(wait + timeout / 10 <= timeout);
    }
    // Two validators that build an empty batch in the same millisecond propose one header: a later twin of a
    // higher rank took its pending proposal, and the votes split between the two authors three times an hour
    TEST_REQUIRE(lower_rank("1a", "2b"));
    TEST_REQUIRE(!lower_rank("2b", "1a"));
    TEST_REQUIRE(!lower_rank("1a", "1a"));
    // A proposer without a seat has no rank and never wins
    TEST_REQUIRE(lower_rank("ff", ""));
    TEST_REQUIRE(!lower_rank("", "00"));
    TEST_REQUIRE(!lower_rank("", ""));
    // Three of four voted while the window of the fourth was still open, 2-60 ms before it closed, and its vote
    // was lost in 17-19 % of views: a vote for the candidate ends the window, unless a lower rank is waited for
    TEST_REQUIRE(vote_ends_window("block-a", "block-a", "2b", "2b"));
    TEST_REQUIRE(vote_ends_window("block-a", "block-a", "2b", ""));
    TEST_REQUIRE(vote_ends_window("block-a", "block-a", "2b", "3c"));
    TEST_REQUIRE(!vote_ends_window("block-a", "block-a", "2b", "1a"));
    TEST_REQUIRE(!vote_ends_window("block-b", "block-a", "2b", "2b"));
    TEST_REQUIRE(!vote_ends_window("", "", "2b", "2b"));
    return 0;
}
