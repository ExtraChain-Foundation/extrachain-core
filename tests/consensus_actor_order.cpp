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

// A state commitment asks for the balances of the 41 thousand actors of the index and the few accounts of its
// transactions, twice a view on the thread of every message. The index is kept sorted and shared, and the accounts
// have to be the same and in the same order as a sort of them all, or the state root changes
int main() {
    std::mt19937_64 random(65);
    for (const std::size_t indexed : { 0ull, 1ull, 7ull, 41'495ull }) {
        for (const std::size_t count : { 0ull, 1ull, 5ull, 300ull }) {
            for (const bool known_only : { false, true }) {
                std::vector<ActorId> index;
                for (std::size_t number = 0; number < indexed; ++number) {
                    index.push_back(actor(random));
                }
                index = fully_sorted(std::move(index));
                std::vector<ActorId> added;
                for (std::size_t number = 0; number < count; ++number) {
                    // Senders of the batch are often known actors already, and repeat within it
                    if (!index.empty() && (known_only || number % 3 == 0)) {
                        added.push_back(ActorId(index[random() % index.size()].to_string()));
                    } else if (number % 3 == 1 && !added.empty()) {
                        added.push_back(ActorId(added.back().to_string()));
                    } else if (!known_only) {
                        added.push_back(actor(random));
                    }
                }
                auto all = index;
                all.insert(all.end(), added.begin(), added.end());
                const auto           expected = fully_sorted(all);
                std::vector<ActorId> merged;
                const auto&          result = actor_ids_with(index, added, merged);
                TEST_REQUIRE(result == expected);
                // Accounts the index has already give the index itself, with no copy of it
                if (known_only || count == 0) {
                    TEST_REQUIRE(&result == &index);
                }
            }
        }
    }
    // An index that is not in order is sorted as a whole
    std::vector<ActorId> unordered;
    for (int number = 0; number < 50; ++number) {
        unordered.push_back(actor(random));
    }
    unordered.push_back(unordered.front());
    std::vector<ActorId> extra { actor(random), ActorId(unordered[7].to_string()) };
    auto                 all = unordered;
    all.insert(all.end(), extra.begin(), extra.end());
    std::vector<ActorId> merged;
    TEST_REQUIRE(actor_ids_with(unordered, extra, merged) == fully_sorted(all));

    // The time the commitment spent on it: a copy of the index with its new accounts sorted in
    std::vector<ActorId> index;
    for (int count = 0; count < 41'495; ++count) {
        index.push_back(actor(random));
    }
    index = fully_sorted(std::move(index));
    std::vector<ActorId> added;
    for (int count = 0; count < 8; ++count) {
        added.push_back(count % 2 == 0 ? actor(random) : ActorId(index[random() % index.size()].to_string()));
    }
    auto       full    = index;
    const auto started = std::chrono::steady_clock::now();
    merged.clear();
    const auto& result  = actor_ids_with(index, added, merged);
    const auto  with_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started);
    const auto  again   = std::chrono::steady_clock::now();
    full.insert(full.end(), added.begin(), added.end());
    full               = fully_sorted(std::move(full));
    const auto full_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - again);
    std::printf("41495 actors and 8 accounts: merged %.1f ms, copied and sorted %.1f ms\n",
                with_ms.count(),
                full_ms.count());
    TEST_REQUIRE(result == full);
    TEST_REQUIRE(with_ms < full_ms);
    return 0;
}
