/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include <chrono>
#include <map>
#include <string>

#include "consensus/consensus_service.h"
#include "consensus/mining_request.h"
#include "test_support.h"

using namespace ExtraChain::Consensus;
using namespace std::chrono_literals;

// A new epoch starts again from its last final block, under the certified blocks that admitted the proofs of the open
// window. At each such start the leader refused the proofs of all seven providers as early, for good. A proof that the
// state takes not yet waits a few seconds; a late one is refused after them, any other refusal at once
int main() {
    std::map<std::string, std::chrono::steady_clock::time_point> waiting;
    const auto                                                    start = std::chrono::steady_clock::now();
    TEST_REQUIRE(mining_request_waits(waiting, "early", ConsensusError::InvalidHeight, start));
    TEST_REQUIRE(mining_request_waits(waiting, "early", ConsensusError::InvalidHeight, start + 5s));
    TEST_REQUIRE(!mining_request_waits(waiting, "early", ConsensusError::InvalidHeight, start + 9s));
    TEST_REQUIRE(mining_request_waits(waiting, "other", ConsensusError::InvalidHeight, start + 9s));
    TEST_REQUIRE(!mining_request_waits(waiting, "forged", ConsensusError::InvalidProof, start));
    TEST_REQUIRE(!mining_request_waits(waiting, "repeated", ConsensusError::Replay, start));
    // The map stays bounded however many requests wait
    for (int request = 0; request < 5000; ++request) {
        mining_request_waits(waiting, std::to_string(request), ConsensusError::InvalidHeight, start);
    }
    TEST_REQUIRE(waiting.size() <= 1025);
    // A provider sent a second proof of an epoch when its first one became final while it looked: only a request
    // that was refused or ran out is sent again
    TEST_REQUIRE(mining_request_stands(IntentStatus::Accepted));
    TEST_REQUIRE(mining_request_stands(IntentStatus::Certified));
    TEST_REQUIRE(mining_request_stands(IntentStatus::Finalized));
    TEST_REQUIRE(!mining_request_stands(IntentStatus::Rejected));
    TEST_REQUIRE(!mining_request_stands(IntentStatus::Expired));
    return 0;
}
