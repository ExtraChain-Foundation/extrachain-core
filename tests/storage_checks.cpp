#include "consensus/mining_state.h"
#include "consensus/stake_state.h"
#include "consensus/storage_checks.h"
#include "consensus/storage_packing.h"
#include "consensus/vrf.h"
#include "test_support.h"
#include "utils/serialization.h"

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

namespace {
    const ActorId Network("0123456789abcdef0123456789abcdef01234567");

    struct Participant {
        ActorId      actor;
        Vrf::KeyPair vrf;
    };

    Participant participant(std::uint8_t index) {
        std::string seed(Vrf::SeedBytes, char(index));
        return { ActorId(fmt::format("{:040x}", 0x100 + index)), Vrf::key_from_seed(seed).value() };
    }

    void add_stake(MiningState& state, const Participant& value, std::uint64_t coins) {
        auto& entry                 = state.stakes[value.actor.to_string()];
        entry.units                 = coins * NativeCoinUnits;
        entry.record.validator_id   = "validator-" + value.actor.to_string();
        entry.record.actor_id       = value.actor;
        entry.record.vrf_public_key = Utils::to_base64(value.vrf.public_key);
    }

    IntentEnvelope request(const ActorId& sender, IntentOperation operation, std::string metadata) {
        return { .intent   = TransactionIntentV2 { .network_id = Network,
                                                   .sender     = sender,
                                                   .receiver   = Network,
                                                   .amount     = "0",
                                                   .operation  = operation },
                 .metadata = std::move(metadata) };
    }

    std::string proof_of(const Participant& checker, const Participant& target, std::uint64_t round) {
        return Vrf::prove(checker.vrf, storage_check_input(Network, target.actor, round)).value();
    }

    IntentEnvelope attestation(const Participant& checker,
                               const Participant& target,
                               std::uint64_t      round,
                               bool               passed,
                               std::string        proof = {}) {
        const PackedAttestation value { .participant = target.actor,
                                        .round       = round,
                                        .vrf_proof   = proof.empty() ? proof_of(checker, target, round) : proof,
                                        .passed      = passed };
        return request(checker.actor,
                       IntentOperation::StorageAttest,
                       Utils::to_base64(MessagePack::serialize(value)));
    }

    std::uint64_t round_seats(const MiningState& state,
                              const Participant& checker,
                              const Participant& target,
                              std::uint64_t      round) {
        const auto output = Vrf::proof_to_hash(proof_of(checker, target, round)).value();
        return storage_checker_seats(state, state.stakes.at(checker.actor.to_string()), output);
    }

    std::uint64_t proven(const MiningState& state, const Participant& value) {
        return proven_storage_units(state.stakes.at(value.actor.to_string()), state.stake);
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);

    // Packing: the bytes depend on each input, and a second call gives the same bytes.
    {
        auto engine = Packing::Engine::create(Packing::Mode::Light);
        TEST_REQUIRE_MESSAGE(engine.has_value(), engine.has_value() ? "" : engine.error());
        const auto& packer = *engine.value();
        const auto  first  = packer.unit(2, 3, "network", "participant", 0).value();
        TEST_REQUIRE_EQ(first.size(), 2 * Packing::LaneBytes);
        TEST_REQUIRE(first == packer.unit(2, 3, "network", "participant", 0).value());
        TEST_REQUIRE(first != packer.unit(2, 3, "network", "participant", 1).value());
        TEST_REQUIRE(first != packer.unit(2, 3, "network", "other", 0).value());
        TEST_REQUIRE(first != packer.unit(2, 3, "other", "participant", 0).value());
        TEST_REQUIRE(first != packer.unit(2, 4, "network", "participant", 0).value());
        TEST_REQUIRE(!packer.unit(0, 3, "network", "participant", 0).has_value());
        // A checker in the fast mode (the 288 MiB dataset) makes the same bytes as a packer in the light mode
        auto fast = Packing::Engine::create(Packing::Mode::Fast, 2);
        TEST_REQUIRE_MESSAGE(fast.has_value(), fast.has_value() ? "" : fast.error());
        TEST_REQUIRE(first == fast.value()->unit(2, 3, "network", "participant", 0).value());

        // A target asks blocks inside the unit; the blocks are the bytes at their offsets.
        StakeParameters stake;
        stake.packing_lanes = 2;
        stake.check_blocks  = 4;
        const auto output   = std::string(64, '\x5a');
        const auto target   = packed_target(stake, output, 3);
        TEST_REQUIRE(target == packed_target(stake, output, 3));
        TEST_REQUIRE(target.unit < 3);
        TEST_REQUIRE_EQ(target.blocks.size(), std::size_t(4));
        const auto blocks = packed_blocks(first, target).value();
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            TEST_REQUIRE(target.blocks[index] < first.size() / Packing::BlockBytes);
            TEST_REQUIRE(blocks[index]
                         == first.substr(target.blocks[index] * Packing::BlockBytes, Packing::BlockBytes));
        }
        TEST_REQUIRE(!packed_blocks(first.substr(0, Packing::BlockBytes), PackedTarget { 0, { 1 } }).has_value());
    }

    // The state: three participants with equal stake and many expected checker seats.
    auto state                          = create_mining_state(Network, 0).value();
    state.stake.minimum_stake_units     = 1;
    state.stake.storage_factor          = 10;
    state.stake.bootstrap_epochs        = 0;
    state.stake.check_round_ms          = 1'000;
    state.stake.checker_seats           = 1'000'000;
    state.stake.check_pass_basis_points = 6'667;
    const auto a                        = participant(1);
    const auto b                        = participant(2);
    const auto c                        = participant(3);
    add_stake(state, a, 100);
    add_stake(state, b, 100);
    add_stake(state, c, 100);
    const std::uint64_t time  = 5'500;
    const std::uint64_t round = storage_round(state.stake, time);
    TEST_REQUIRE_EQ(round, std::uint64_t(5));
    TEST_REQUIRE_EQ(total_stake_coins(state), std::uint64_t(300));

    const auto apply = [&](const IntentEnvelope& envelope) {
        return apply_storage_request(state, envelope, time).has_value();
    };

    // Declarations: a decimal count without leading zeros, from an account with stake, and a change.
    TEST_REQUIRE(apply(request(a.actor, IntentOperation::StorageUnits, "3")));
    TEST_REQUIRE_EQ(state.stakes.at(a.actor.to_string()).storage_units, std::uint64_t(3));
    TEST_REQUIRE(!apply(request(a.actor, IntentOperation::StorageUnits, "3")));
    TEST_REQUIRE(!apply(request(a.actor, IntentOperation::StorageUnits, "03")));
    TEST_REQUIRE(!apply(request(a.actor, IntentOperation::StorageUnits, "")));
    TEST_REQUIRE(!apply(request(participant(9).actor, IntentOperation::StorageUnits, "1")));
    TEST_REQUIRE_EQ(proven(state, a), std::uint64_t(0));

    // Attestations: the VRF of the checker gives its seats; each checker counts once in a round.
    TEST_REQUIRE(round_seats(state, b, a, round) > 0);
    TEST_REQUIRE(apply(attestation(b, a, round, true)));
    TEST_REQUIRE(!apply(attestation(b, a, round, true)));
    TEST_REQUIRE(!apply(attestation(a, a, round, true)));
    TEST_REQUIRE(!apply(attestation(c, b, round, true)));
    TEST_REQUIRE(!apply(attestation(c, a, round + 1, true)));
    TEST_REQUIRE(!apply(attestation(c, a, round - 2, true)));
    TEST_REQUIRE(!apply(attestation(c, a, round, true, proof_of(b, a, round))));
    TEST_REQUIRE_EQ(proven(state, a), std::uint64_t(3));

    // A result of the last round still goes in; failed seats lower the accepted part.
    const auto seats_b = round_seats(state, b, a, round);
    const auto seats_c = round_seats(state, c, a, round - 1);
    TEST_REQUIRE(apply(attestation(c, a, round - 1, false)));
    const auto& checks = state.stakes.at(a.actor.to_string()).storage_checks;
    TEST_REQUIRE_EQ(checks.at(round).checked, seats_b);
    TEST_REQUIRE_EQ(checks.at(round).passed, seats_b);
    TEST_REQUIRE_EQ(checks.at(round - 1).checked, seats_c);
    TEST_REQUIRE_EQ(checks.at(round - 1).passed, std::uint64_t(0));
    const bool accepted = seats_b * 10'000 >= (seats_b + seats_c) * state.stake.check_pass_basis_points;
    TEST_REQUIRE_EQ(proven(state, a), std::uint64_t(accepted ? 3 : 0));

    // The weight: min(proven units, storage_factor * coins); without proven units there is no weight.
    state.stakes.at(a.actor.to_string()).storage_checks.erase(round - 1);
    const auto participants = stake_participants(state, 1, 0);
    TEST_REQUIRE_EQ(participants.size(), std::size_t(1));
    TEST_REQUIRE(participants.front().actor_id == a.actor);
    TEST_REQUIRE_EQ(participants.front().weight, std::uint64_t(3));
    // During the bootstrap epochs the weight is the coins.
    state.stake.bootstrap_epochs = 1;
    TEST_REQUIRE_EQ(stake_participants(state, 1, 0).size(), std::size_t(3));
    state.stake.bootstrap_epochs = 0;

    // A new declaration needs new checks.
    TEST_REQUIRE(apply(request(a.actor, IntentOperation::StorageUnits, "5")));
    TEST_REQUIRE(state.stakes.at(a.actor.to_string()).storage_checks.empty());
    TEST_REQUIRE(stake_participants(state, 1, 0).empty());

    // Old rounds go: the units stop to count when nobody checks them.
    TEST_REQUIRE(apply(attestation(b, a, round, true)));
    TEST_REQUIRE_EQ(proven(state, a), std::uint64_t(5));
    const auto rounds = storage_check_rounds(state.stake);
    expire_storage_checks(state, (round + rounds - 1) * state.stake.check_round_ms);
    TEST_REQUIRE_EQ(proven(state, a), std::uint64_t(5));
    expire_storage_checks(state, (round + rounds) * state.stake.check_round_ms);
    TEST_REQUIRE_EQ(proven(state, a), std::uint64_t(0));

    // A stake that exits does not check.
    state.stakes.at(c.actor.to_string()).release_time = 1;
    TEST_REQUIRE(!apply(attestation(c, a, round, true)));

    // Each check makes a whole unit again: a checker does what fits a quarter of one core in a round, so
    // a checker with much stake is not selected for more work than it can do.
    const StakeParameters values;
    TEST_REQUIRE_EQ(storage_check_budget(values, 6'000), std::size_t(75));

    // Fewer checker seats keep more rounds, so that the pass rule counts the same seats. The default
    // and the test network document have 64 seats and keep 4 rounds as before.
    TEST_REQUIRE_EQ(storage_check_rounds(values), std::uint64_t(4));
    StakeParameters wide;
    wide.checker_seats = RecommendedCheckerSeats;
    TEST_REQUIRE_EQ(storage_check_rounds(wide), std::uint64_t(16));
    wide.checker_seats = 24;
    TEST_REQUIRE_EQ(storage_check_rounds(wide), std::uint64_t(11));
    wide.checker_seats = 0;
    TEST_REQUIRE_EQ(storage_check_rounds(wide), std::uint64_t(256));
    TEST_REQUIRE_EQ(storage_check_budget(values, 33'000), std::size_t(13));
    TEST_REQUIRE_EQ(storage_check_budget(values, 3'600'000), std::size_t(1));
    TEST_REQUIRE_EQ(storage_check_budget(values, 0), std::size_t(values.check_round_ms / 4));
    return 0;
}
