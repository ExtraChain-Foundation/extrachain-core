#include "open_consensus_support.h"
#include "test_support.h"

#include <algorithm>

#include <sodium.h>

using namespace ExtraChain;
using namespace OpenConsensus;

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    const auto               network = ActorId::create("0123456789abcdef0123456789abcdef01234567").value();
    std::vector<Participant> participants;
    for (std::size_t index = 0; index < 9; ++index) {
        const auto label = "safe-rotation-" + std::to_string(index);
        participants.push_back(make_participant(network, label, label, 3 * NativeCoinUnits));
    }

    auto start                      = make_start(network, participants);
    start.sortition                 = { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 };
    start.stake.minimum_stake_units = NativeCoinUnits;
    start.stake.epoch_duration_ms   = 10'000;
    const auto sets                 = start_validator_sets(start);
    TEST_REQUIRE(sets.has_value());
    const auto& [current, next] = sets.value();
    const auto initial          = start_mining_state(start);
    TEST_REQUIRE(initial.has_value());
    TEST_REQUIRE_EQ(current.validators.front().weight, std::uint64_t(3));
    TEST_REQUIRE_EQ(initial.value().stakes.begin()->second.units, 3 * NativeCoinUnits);

    auto unsafe_start = start;
    unsafe_start.participants.resize(3);
    TEST_REQUIRE(!verify_start_document(unsafe_start));
    TEST_REQUIRE(!LightClientVerifier::bootstrap(unsafe_start).has_value());
    unsafe_start                             = start;
    unsafe_start.participants.front().weight = 30 * NativeCoinUnits;
    TEST_REQUIRE(!start_validator_sets(unsafe_start).has_value());

    auto unsafe = next;
    unsafe.validators.resize(1);
    TEST_REQUIRE(!ValidatorSetView::create(unsafe).has_value());
    unsafe = next;
    unsafe.validators.resize(4);
    for (auto& record : unsafe.validators)
        record.weight = 1;
    TEST_REQUIRE(ValidatorSetView::create(unsafe).has_value());
    unsafe.validators.front().weight = 2;
    TEST_REQUIRE(!ValidatorSetView::create(unsafe).has_value());
    unsafe.validators.front().weight = 7;
    TEST_REQUIRE(!ValidatorSetView::create(unsafe).has_value());
    for (auto& record : unsafe.validators)
        record.weight = 2'000;
    TEST_REQUIRE(!ValidatorSetView::create(unsafe).has_value());

    const Proposal last { .header = ConsensusHeader { .network_id   = network,
                                                      .epoch        = current.epoch,
                                                      .height       = 10,
                                                      .dag_section  = 10 * ShadowSectionInterval,
                                                      .logical_time = 40'000,
                                                      .last_height  = 10 } };
    const auto     derive = [&](const MiningState& state) {
        return derive_safe_epoch_rotation(start, current, next, last, state);
    };
    const auto stake_key = [&](std::size_t index) {
        return participants[index].actor.id().to_string();
    };
    const auto prove = [&](MiningState& state, std::size_t index, std::uint64_t weight) {
        auto& entry             = state.stakes.at(stake_key(index));
        entry.active_time       = last.header.logical_time;
        entry.storage_units     = weight;
        entry.storage_checks[4] = PackedCheckRound { .checked = 1, .passed = 1 };
    };

    auto state = initial.value();
    prove(state, 0, 3);
    TEST_REQUIRE_EQ(stake_participants(state, 3, 40'000).size(), std::size_t(1));
    const auto carried = derive(state);
    TEST_REQUIRE(carried.has_value() && carried.value().carried);
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
    TEST_REQUIRE_EQ(carried.value().validators.validators.size(),
                    std::min(participants.size(), MaximumReserveRotationCommittee));
#else
    TEST_REQUIRE_EQ(carried.value().validators.validators.size(), std::size_t(9));
#endif
    TEST_REQUIRE_EQ(carried.value().validators.epoch, std::uint64_t(3));
    TEST_REQUIRE_EQ(carried.value().validators.seed, next_seed(hash_start_document(start), next, last));
    TEST_REQUIRE_EQ(hash_validator_set(derive(state).value().validators),
                    hash_validator_set(carried.value().validators));

    state.stakes.at(stake_key(0)).units = 12 * NativeCoinUnits;
    prove(state, 0, 12);
    for (std::size_t index = 1; index < 4; ++index)
        prove(state, index, 1);
    TEST_REQUIRE_EQ(stake_participants(state, 3, 40'000).size(), std::size_t(4));
    const auto skew = derive(state);
    TEST_REQUIRE(skew.has_value() && skew.value().carried);
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
    TEST_REQUIRE_EQ(skew.value().validators.validators.size(), std::size_t(4));
    TEST_REQUIRE(std::ranges::all_of(skew.value().validators.validators, [](const auto& record) {
        return record.weight == 3;
    }));
#else
    TEST_REQUIRE_EQ(hash_validator_set(skew.value().validators), hash_validator_set(carried.value().validators));
#endif

    state                                      = initial.value();
    state.stakes.at(stake_key(0)).release_time = 100'000;
    state.stakes.at(stake_key(1)).penalized    = true;
    state.stakes.erase(stake_key(2));
    state.stakes.at(stake_key(3)).record.node_identifier = "replacement";
    state.stakes.at(stake_key(4)).units                  = 2 * NativeCoinUnits;
    const auto eligible                                  = derive(state);
    TEST_REQUIRE(eligible.has_value() && eligible.value().carried);
    const auto view = ValidatorSetView::create(eligible.value().validators);
    TEST_REQUIRE(view.has_value());
    TEST_REQUIRE_EQ(view.value().active().size(), std::size_t(5));
    for (std::size_t index = 0; index < 4; ++index)
        TEST_REQUIRE(view.value().find(participants[index].validator_id()) == nullptr);
    TEST_REQUIRE(view.value().find(participants[4].validator_id()) != nullptr);
    TEST_REQUIRE_EQ(view.value().find(participants[4].validator_id())->weight, std::uint64_t(2));
    for (const auto& record : view.value().active()) {
        TEST_REQUIRE(!view.value().has_quorum(record.weight));
        TEST_REQUIRE(view.value().has_quorum(view.value().total_weight() - record.weight));
    }

    state.stakes.at(stake_key(4)).units        = 1;
    state.stakes.at(stake_key(5)).release_time = 100'000;
    const auto closed                          = derive(state);
    TEST_REQUIRE(!closed.has_value());
    TEST_REQUIRE_EQ(closed.error(), ConsensusError::InvalidValidatorSet);

    state = initial.value();
    for (std::size_t index = 0; index < 5; ++index)
        state.stakes.at(stake_key(index)).release_time = 100'000;
    for (std::size_t index = 5; index < 8; ++index)
        state.stakes.at(stake_key(index)).units = NativeCoinUnits;
    TEST_REQUIRE(!derive(state).has_value());

    state = initial.value();
    for (std::size_t index = 0; index < 4; ++index)
        prove(state, index, 1);
    const auto restored = derive(state);
    TEST_REQUIRE(restored.has_value() && !restored.value().carried);
    TEST_REQUIRE_EQ(restored.value().validators.validators.size(), std::size_t(4));
    TEST_REQUIRE(std::ranges::all_of(restored.value().validators.validators, [](const auto& record) {
        return record.weight == 1;
    }));
    return 0;
}
