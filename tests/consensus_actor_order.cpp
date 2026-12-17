/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "consensus/consensus_service.h"
#include "test_support.h"

using namespace ExtraChain::Consensus;

namespace {
    ActorId actor(std::mt19937_64& random) {
        return ActorId(fmt::format("{:016x}{:016x}{:08x}", random(), random(), random() & 0xffffffffu));
    }

    std::vector<ActorId> fully_sorted(std::vector<ActorId> actors) {
        std::ranges::sort(actors, {}, &ActorId::to_string);
        actors.erase(std::unique(actors.begin(), actors.end()), actors.end());
        return actors;
    }
} // namespace

// A state commitment sorted the 41 thousand actors of the index with the few accounts of its transactions,
// twice a view on the thread of every message. The index lists them sorted, and the merge has to give the same
// accounts in the same order, or the state root changes
int main() {
    std::mt19937_64 random(65);
    for (const std::size_t indexed : { 0ull, 1ull, 7ull, 41'495ull }) {
        for (const std::size_t added : { 0ull, 1ull, 5ull, 300ull }) {
            std::vector<ActorId> actors;
            for (std::size_t index = 0; index < indexed; ++index) {
                actors.push_back(actor(random));
            }
            std::ranges::sort(actors, {}, &ActorId::to_string);
            actors.erase(std::unique(actors.begin(), actors.end()), actors.end());
            const auto sorted = actors.size();
            for (std::size_t index = 0; index < added; ++index) {
                // Senders of the batch are often known actors already, and repeat within it
                if (sorted != 0 && index % 3 == 0) {
                    const auto known = ActorId(actors[random() % sorted].to_string());
                    actors.push_back(known);
                } else if (index % 3 == 1 && !actors.empty()) {
                    const auto last = ActorId(actors.back().to_string());
                    actors.push_back(last);
                } else {
                    actors.push_back(actor(random));
                }
            }
            const auto expected = fully_sorted(actors);
            sort_actor_ids(actors, sorted);
            TEST_REQUIRE(actors == expected);
        }
    }
    // An index that is not in order is sorted as a whole
    std::vector<ActorId> unordered;
    for (int index = 0; index < 50; ++index) {
        unordered.push_back(actor(random));
    }
    unordered.push_back(unordered.front());
    const auto expected = fully_sorted(unordered);
    sort_actor_ids(unordered, 40);
    TEST_REQUIRE(unordered == expected);

    // The time the commitment spent on it
    std::vector<ActorId> index;
    for (int count = 0; count < 41'495; ++count) {
        index.push_back(actor(random));
    }
    std::ranges::sort(index, {}, &ActorId::to_string);
    auto merged = index;
    auto full   = index;
    for (int count = 0; count < 8; ++count) {
        merged.push_back(actor(random));
        full.push_back(merged.back());
    }
    const auto started = std::chrono::steady_clock::now();
    sort_actor_ids(merged, index.size());
    const auto merged_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started);
    const auto again     = std::chrono::steady_clock::now();
    full                 = fully_sorted(std::move(full));
    const auto full_ms   = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - again);
    std::printf(
        "41495 actors and 8 accounts: merged %.1f ms, sorted %.1f ms\n", merged_ms.count(), full_ms.count());
    TEST_REQUIRE(merged == full);
    TEST_REQUIRE(merged_ms < full_ms);
    return 0;
}
