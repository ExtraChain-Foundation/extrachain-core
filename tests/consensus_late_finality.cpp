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

using namespace ConsensusCluster;

// A participant keeps the batches of blocks that it did not vote for only in memory. When one certificate
// makes many heights final, the engine drops the lower batches from memory before the node applies them.
// The batches of the final heights must stay readable: a final height cannot be staged again, so without
// them the node stopped for good on the stand (finalized checkpoint "could not be applied: 17").
int main() {
    constexpr std::uint64_t Heights = 6;
    constexpr std::size_t   Late    = 3;
    Committee               committee(std::vector<std::uint64_t>(4, 1), [](const Committee& candidate) {
        for (std::uint64_t view = 1; view <= Heights; ++view)
            if (candidate.leader(view) == Late)
                return false;
        return true;
    });
    Directory               stores("late-finality");
    std::vector<std::unique_ptr<ConsensusEngine>> validators;
    for (std::size_t index = 0; index < committee.size(); ++index)
        validators.push_back(committee.engine(index, stores.file(std::to_string(index))));
    auto& late = *validators[Late];

    std::vector<std::string>         hashes;
    std::optional<QuorumCertificate> last;
    for (std::uint64_t view = 1; view <= Heights; ++view) {
        auto&      leader = *validators[committee.leader(view)];
        const auto made   = propose(leader, "A");
        TEST_REQUIRE(made.has_value());
        hashes.push_back(made.value().second.header_hash);
        std::optional<QuorumCertificate> certificate;
        for (std::size_t index = 0; index < committee.size(); ++index) {
            if (index == Late)
                continue;
            store_block(*validators[index], made.value().first, made.value().second);
            const auto vote = validators[index]->accept_proposal(made.value().first);
            TEST_REQUIRE(vote.has_value());
            const auto accepted = leader.accept_vote(vote.value());
            TEST_REQUIRE(accepted.has_value());
            if (accepted.value().certificate.has_value())
                certificate = accepted.value().certificate;
        }
        TEST_REQUIRE(certificate.has_value());
        for (std::size_t index = 0; index < committee.size(); ++index)
            if (index != Late)
                TEST_REQUIRE(validators[index]->accept_certificate(certificate.value()).has_value());
        // The late participant has the block and its batch, but only in memory, as before its vote.
        TEST_REQUIRE(late.observe_certified_proposal(made.value().first).has_value());
        TEST_REQUIRE(late.stage_batch_for_vote(made.value().second).has_value());
        last = certificate;
    }

    // One certificate makes the heights 1 to 4 final at the same time.
    const auto accepted = late.accept_certificate(last.value());
    TEST_REQUIRE(accepted.has_value());
    TEST_REQUIRE_EQ(accepted.value().finalized.size(), std::size_t(Heights - 2));
    TEST_REQUIRE_EQ(late.safety_state().finalized_height, Heights - 2);
    for (std::uint64_t height = 1; height <= Heights - 2; ++height)
        TEST_REQUIRE(late.batch_for(hashes[height - 1]).has_value());
    return 0;
}
