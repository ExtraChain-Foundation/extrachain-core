/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus_cluster.h"

#include <chrono>
#include <thread>

using namespace ConsensusCluster;

// A voter waits in the proposal window for a block of a lower rank, up to half of the view timeout. That wait
// can be longer than the clock drift. The proposer must check its own block time against the time it made the
// block, as a voter checks a peer block against the time it arrived: else the proposer refused its own block
// on the stand ("Proposer could not persist its vote: 32") and the view lost one vote.
int main() {
    Committee  committee(std::vector<std::uint64_t>(4, 1));
    Directory  stores("own-proposal-time");
    const auto leader = committee.engine(committee.leader(1), stores.file("leader"));
    const auto made   = propose(*leader, "A");
    TEST_REQUIRE(made.has_value());
    TEST_REQUIRE(leader->stage_batch_for_vote(made.value().second).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(MaximumBlockClockDriftMs + 500));
    const auto vote = leader->accept_proposal(made.value().first);
    if (!vote.has_value())
        std::fprintf(stderr, "the proposer refused its own block: %u\n", static_cast<unsigned>(vote.error()));
    TEST_REQUIRE(vote.has_value());
    return 0;
}
