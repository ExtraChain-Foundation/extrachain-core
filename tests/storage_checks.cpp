#include "consensus/mining_state.h"
#include "consensus/stake_state.h"
#include "consensus/storage_checks.h"
#include "consensus/storage_packing.h"
#include "consensus/vrf.h"
#include "test_support.h"
#include "utils/serialization.h"

#include "../sources/consensus/storage_check_schedule.h"
#include "../sources/consensus/storage_readiness.h"
#include "../sources/consensus/storage_request_schedule.h"

#include <thread>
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
    {
        using namespace std::chrono_literals;

        const auto                                      start    = std::chrono::steady_clock::time_point {};
        const std::expected<std::string, ConsensusError> accepted = "hash";
        const auto not_ready            = std::unexpected(ConsensusError::NotReady);
        const auto no_data              = std::unexpected(ConsensusError::DataUnavailable);
        const auto invalid              = std::unexpected(ConsensusError::InvalidIntent);
        const auto declaration_interval = 5min;
        const auto activity_interval    = 5s;

        StorageRequestSchedule declaration;
        StorageRequestSchedule activity;
        TEST_REQUIRE(declaration.ready(start, declaration_interval, true, false));
        TEST_REQUIRE(activity.ready(start, activity_interval, true, true));
        declaration.record_attempt(start, not_ready, false);
        activity.record_attempt(start, invalid, true);
        TEST_REQUIRE(declaration.deferred());
        TEST_REQUIRE(activity.deferred());
        TEST_REQUIRE(!declaration.retry_due(start, false));
        TEST_REQUIRE(declaration.ready(start + 1s, declaration_interval, false, false));
        declaration.record_attempt(start + 1s, no_data, false);
        TEST_REQUIRE(!declaration.retry_due(start + 2s, false));
        TEST_REQUIRE(declaration.retry_due(start + 3s, false));
        declaration.record_attempt(start + 3s, accepted, false);
        TEST_REQUIRE(!declaration.deferred());

        TEST_REQUIRE(!activity.retry_due(start + 9s, true));
        TEST_REQUIRE(activity.retry_due(start + 10s, true));
        activity.record_attempt(start + 10s, invalid, true);
        TEST_REQUIRE(!activity.retry_due(start + 29s, true));
        TEST_REQUIRE(activity.retry_due(start + 30s, true));
        activity.record_attempt(start + 30s, invalid, true);
        TEST_REQUIRE(!activity.retry_due(start + 69s, true));
        TEST_REQUIRE(activity.retry_due(start + 70s, true));
        activity.record_attempt(start + 70s, invalid, true);
        TEST_REQUIRE(!activity.retry_due(start + 109s, true));
        TEST_REQUIRE(activity.retry_due(start + 110s, true));

        TEST_REQUIRE(activity.ready(start + 71s, activity_interval, false, false));
        activity.record_attempt(start + 71s, accepted, false);
        TEST_REQUIRE(!activity.deferred());
        TEST_REQUIRE(!activity.ready(start + 75s, activity_interval, true, false));
        TEST_REQUIRE(!activity.ready(start + 76s, activity_interval, false, false));
        TEST_REQUIRE(activity.ready(start + 76s, activity_interval, true, false));

        const auto retry = start + declaration_interval + 3s;
        TEST_REQUIRE(!declaration.ready(retry - 1s, declaration_interval, true, false));
        TEST_REQUIRE(declaration.ready(retry, declaration_interval, true, false));
        declaration.record_attempt(retry, invalid, false);
        TEST_REQUIRE(!declaration.deferred());
        TEST_REQUIRE(!declaration.ready(retry + 10s, declaration_interval, true, false));
        TEST_REQUIRE(declaration.ready(retry + declaration_interval, declaration_interval, true, false));

        // The own transfers of the account fill its part of the pool: a block makes room in a second or two
        const std::expected<std::string, ConsensusError> full = std::unexpected(ConsensusError::PoolFull);
        activity.record_attempt(retry, full, false);
        TEST_REQUIRE(activity.deferred());
        TEST_REQUIRE(activity.ready(retry + 1s, activity_interval, false, false));
    }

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
        // A stop ends a unit in work: this one would take minutes
        {
            std::atomic_bool stop { false };
            std::jthread     stopper([&stop] {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                stop = true;
            });
            const auto       begun = std::chrono::steady_clock::now();
            TEST_REQUIRE(!packer.unit(2, 100'000, "network", "participant", 0, &stop).has_value());
            TEST_REQUIRE(std::chrono::steady_clock::now() - begun < std::chrono::seconds(20));
        }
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

    {
        auto recovery                          = create_mining_state(Network, 0).value();
        recovery.stake.epoch_duration_ms       = 2'000;
        recovery.stake.bootstrap_epochs        = 1;
        recovery.stake.minimum_stake_units     = 1;
        recovery.stake.check_round_ms          = 1'000;
        recovery.stake.checker_seats           = 1'000'000;
        recovery.stake.check_pass_basis_points = 6'667;
        add_stake(recovery, a, 100);
        add_stake(recovery, b, 300);
        add_stake(recovery, c, 100);
        const auto apply_at = [&](const IntentEnvelope& envelope, std::uint64_t at) {
            return apply_stake_request(recovery, envelope, at).has_value();
        };
        auto& returning = recovery.stakes.at(a.actor.to_string());
        TEST_REQUIRE(apply_at(request(a.actor, IntentOperation::StorageUnits, "3"), time - 3'000));
        TEST_REQUIRE(!needs_storage_recheck(recovery, returning, time - 3'000));
        TEST_REQUIRE(apply_at(attestation(b, a, round, false), time));
        TEST_REQUIRE(!needs_storage_recheck(recovery, returning, time));
        TEST_REQUIRE(apply_at(request(a.actor, IntentOperation::StakeActive, ""), time));
        TEST_REQUIRE(needs_storage_recheck(recovery, returning, time));
        TEST_REQUIRE_EQ(stake_weight(recovery, returning, 2, time), std::uint64_t(0));

        const StakeEntry                         ordinary;
        const std::vector<StorageCheckCandidate> eligible {
            { .seats = 4, .output = "b", .entry = &ordinary }, { .seats = 2, .output = "b", .entry = &returning },
            { .seats = 4, .output = "a", .entry = &ordinary }, { .seats = 2, .output = "a", .entry = &returning },
            { .seats = 3, .output = "c", .entry = &ordinary },
        };
        const auto selected =
            [&](std::size_t budget, std::uint64_t epoch, std::uint64_t check_round, std::string_view checker) {
                auto candidates = eligible;
                limit_storage_checks(candidates, recovery, budget, epoch, time, check_round, checker);
                return candidates;
            };
        const auto regular = selected(1, 2, round, "b");
        TEST_REQUIRE_EQ(regular.size(), std::size_t(1));
        TEST_REQUIRE(regular.front().entry == &ordinary);
        TEST_REQUIRE_EQ(regular.front().output, std::string("a"));
        TEST_REQUIRE(selected(1, 2, round, "a").front().entry == &returning);
        TEST_REQUIRE_EQ(selected(1, 2, round, "a").front().output, std::string("a"));
        TEST_REQUIRE(selected(1, 2, round + 1, "a").front().entry == &ordinary);
        TEST_REQUIRE(selected(1, 2, round + 1, "b").front().entry == &returning);
        TEST_REQUIRE(selected(1, 1, round, "a").front().entry == &ordinary);
        const auto larger = selected(3, 2, round, "a");
        TEST_REQUIRE_EQ(larger.size(), std::size_t(3));
        TEST_REQUIRE(larger[0].entry == &returning);
        TEST_REQUIRE(larger[1].entry == &ordinary);
        TEST_REQUIRE(larger[2].entry == &ordinary);
        TEST_REQUIRE_EQ(larger[1].output, std::string("a"));
        TEST_REQUIRE_EQ(larger[2].output, std::string("b"));

        TEST_REQUIRE(!apply_at(attestation(c, a, round, true, proof_of(b, a, round)), time));
        TEST_REQUIRE_EQ(stake_weight(recovery, returning, 2, time), std::uint64_t(0));
        TEST_REQUIRE(apply_at(attestation(c, a, round, true), time));
        TEST_REQUIRE_EQ(stake_weight(recovery, returning, 2, time), std::uint64_t(0));
        const auto next_time = time + recovery.stake.check_round_ms;
        TEST_REQUIRE(apply_at(attestation(b, a, round + 1, true), next_time));
        TEST_REQUIRE_EQ(stake_weight(recovery, returning, 2, next_time), std::uint64_t(0));
        const auto recovery_time = next_time + recovery.stake.check_round_ms;
        TEST_REQUIRE(apply_at(attestation(b, a, round + 2, true), recovery_time));
        TEST_REQUIRE(returning.storage_checks.contains(round));
        TEST_REQUIRE_EQ(stake_weight(recovery, returning, 2, recovery_time), std::uint64_t(3));
        TEST_REQUIRE(!needs_storage_recheck(recovery, returning, recovery_time));
    }

    {
        const auto              recovery    = create_mining_state(Network, 0).value();
        constexpr std::uint64_t check_round = 100;
        const auto              check_time  = check_round * recovery.stake.check_round_ms;
        StakeEntry              returning;
        returning.storage_units = 1;
        returning.active_time   = check_time;
        const StakeEntry ordinary;
        const auto selected = [&](std::uint64_t current_round,
                                  std::string_view checker,
                                  const ActorId& target,
                                  StorageCheckPriority priority = StorageCheckPriority::Adaptive,
                                  std::uint64_t returning_seats = 1) {
            std::vector<StorageCheckCandidate> candidates {
                { .seats = 2, .output = "a", .entry = &ordinary },
                { .seats = returning_seats, .output = "b", .participant = target, .entry = &returning },
            };
            limit_storage_checks(candidates,
                                 recovery,
                                 1,
                                 recovery.stake.bootstrap_epochs + 1,
                                 check_time,
                                 current_round,
                                 checker,
                                 priority);
            return candidates.front().entry == &returning;
        };
        const auto count_promotions = [&] {
            std::size_t count = 0;
            for (auto current_round = check_round; current_round < check_round + 16; ++current_round)
                count += selected(current_round, "0a", a.actor);
            return count;
        };

        returning.storage_checks[check_round - 1] = {};
        const auto add_failure                    = [&](std::uint64_t failed_round) {
            returning.storage_checks[failed_round] = { .checked = 1 };
        };
        add_failure(check_round - 10);
        TEST_REQUIRE_EQ(count_promotions(), std::size_t(8));
        add_failure(check_round - 9);
        TEST_REQUIRE_EQ(count_promotions(), std::size_t(4));
        TEST_REQUIRE(!selected(check_round + 1, "0a", a.actor));
        TEST_REQUIRE(selected(check_round + 1, "1a", a.actor));
        TEST_REQUIRE(selected(check_round + 1, "0a", b.actor));
        TEST_REQUIRE(selected(check_round + 1, "0a", a.actor, StorageCheckPriority::Legacy));
        TEST_REQUIRE(!selected(check_round + 3, "0a", a.actor, StorageCheckPriority::Disabled));
        TEST_REQUIRE(selected(check_round + 1, "0a", a.actor, StorageCheckPriority::Adaptive, 3));

        add_failure(check_round - 8);
        TEST_REQUIRE_EQ(count_promotions(), std::size_t(4));
        add_failure(check_round - 7);
        TEST_REQUIRE_EQ(count_promotions(), std::size_t(2));
        for (auto failed_round = check_round - 6; failed_round <= check_round - 3; ++failed_round)
            add_failure(failed_round);
        TEST_REQUIRE_EQ(count_promotions(), std::size_t(1));

        returning.storage_checks[check_round - 2] = { .checked = 2, .passed = 1 };
        TEST_REQUIRE_EQ(proven_storage_units(returning, recovery.stake), std::uint64_t(0));
        TEST_REQUIRE_EQ(count_promotions(), std::size_t(8));
        add_failure(check_round - 1);
        TEST_REQUIRE_EQ(count_promotions(), std::size_t(8));
    }

    {
        auto recovery = create_mining_state(Network, 0).value();
        constexpr std::uint64_t notice_round = 101;
        const auto              at           = notice_round * recovery.stake.check_round_ms;
        add_stake(recovery, a, 100);
        auto& returning                            = recovery.stakes.at(a.actor.to_string());
        returning.record.node_identifier           = "returning";
        returning.storage_units                    = 1;
        returning.active_time                      = at;
        returning.storage_checks[notice_round - 2] = { .checked = 2 };
        returning.storage_checks[notice_round - 1] = { .checked = 2 };

        StorageReadiness readiness;
        PackedReadiness  notice { Network, a.actor, returning.storage_units, notice_round - 1 };
        const auto       accept = [&](const ActorId& origin, std::string_view peer, std::uint64_t round) {
            return readiness.accept(recovery, notice, origin, peer, at, round);
        };
        TEST_REQUIRE(!accept(b.actor, "returning", notice_round));
        TEST_REQUIRE(!accept(a.actor, "forwarder", notice_round));
        TEST_REQUIRE(!accept(a.actor, "returning", notice_round - 2));
        TEST_REQUIRE(!accept(a.actor, "returning", notice_round + 1));
        notice.network = b.actor;
        TEST_REQUIRE(!accept(a.actor, "returning", notice_round));
        notice.network = Network;
        notice.units   = 2;
        TEST_REQUIRE(!accept(a.actor, "returning", notice_round));
        notice.units = 1;
        TEST_REQUIRE(accept(a.actor, "returning", notice_round));
        TEST_REQUIRE(!accept(a.actor, "returning", notice_round));
        TEST_REQUIRE(!readiness.available(a.actor.to_string(), returning, notice_round + 1));
        TEST_REQUIRE(readiness.available(a.actor.to_string(), returning, notice_round));

        const StakeEntry                         ordinary;
        const std::vector<StorageCheckCandidate> eligible {
            { .seats = 4, .output = "a", .participant = b.actor, .entry = &ordinary },
            { .seats               = 2,
              .output              = "b",
              .participant         = a.actor,
              .entry               = &returning,
              .readiness_available = true },
            { .seats               = 1,
              .output              = "c",
              .participant         = c.actor,
              .entry               = &returning,
              .readiness_available = true },
        };
        struct Scheduled {
            std::vector<StorageCheckCandidate> candidates;
            StorageCheckSelection              selection;
        };
        const auto schedule = [&](std::uint64_t round, std::size_t budget, StorageCheckPriority priority) {
            auto       candidates = eligible;
            const auto selection  = limit_storage_checks(candidates,
                                                        recovery,
                                                        budget,
                                                        recovery.stake.bootstrap_epochs + 1,
                                                        at,
                                                        round,
                                                        "0a",
                                                        priority);
            return Scheduled { std::move(candidates), selection };
        };
        const auto adaptive = schedule(notice_round, 1, StorageCheckPriority::Adaptive);
        TEST_REQUIRE_EQ(adaptive.candidates.front().participant, b.actor);
        TEST_REQUIRE(!adaptive.selection.readiness_probe.has_value());
        const auto ordinary_round = schedule(notice_round - 1, 1, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(ordinary_round.candidates.front().participant, b.actor);
        TEST_REQUIRE(!ordinary_round.selection.readiness_probe.has_value());
        const auto probe = schedule(notice_round, 1, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(probe.candidates.size(), std::size_t(1));
        TEST_REQUIRE_EQ(probe.candidates.front().participant, a.actor);
        TEST_REQUIRE_EQ(probe.selection.promoted, std::size_t(1));
        TEST_REQUIRE(probe.selection.readiness_probe == a.actor);
        const auto larger = schedule(notice_round, 2, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(larger.candidates.size(), std::size_t(2));
        TEST_REQUIRE_EQ(larger.candidates.front().participant, c.actor);
        TEST_REQUIRE_EQ(larger.candidates.back().participant, b.actor);
        TEST_REQUIRE_EQ(larger.selection.promoted, std::size_t(1));
        TEST_REQUIRE(larger.selection.readiness_probe == c.actor);

        readiness.used(a.actor.to_string(), notice_round);
        TEST_REQUIRE(!readiness.available(a.actor.to_string(), returning, notice_round));
        notice.round = notice_round + 7;
        TEST_REQUIRE(!accept(a.actor, "returning", notice.round));
        notice.round = notice_round + 8;
        TEST_REQUIRE(accept(a.actor, "returning", notice.round));
        TEST_REQUIRE_EQ(proven_storage_units(returning, recovery.stake), std::uint64_t(0));
        returning.storage_checks[notice_round] = { .checked = 2, .passed = 1 };
        TEST_REQUIRE_EQ(proven_storage_units(returning, recovery.stake), std::uint64_t(0));
        TEST_REQUIRE_EQ(storage_recheck_interval(returning), std::uint64_t(1));
        TEST_REQUIRE(!storage_readiness_target(recovery, returning, at));
    }

    {
        auto recovery = create_mining_state(Network, 0).value();
        recovery.stake.minimum_stake_units = 1;
        recovery.stake.checker_seats = 1'000'000;
        constexpr std::uint64_t round = 103;
        const auto at = round * recovery.stake.check_round_ms;
        const auto d = participant(4);
        const auto e = participant(5);
        for (const auto& member : { a, b, c, d, e }) {
            add_stake(recovery, member, 100);
            auto& record = recovery.stakes.at(member.actor.to_string());
            record.record.node_identifier = member.actor.to_string();
            record.active_time = at;
        }
        const auto stake = [&](const Participant& member) -> StakeEntry& {
            return recovery.stakes.at(member.actor.to_string());
        };
        stake(a).record.validator_id = "0a";
        stake(b).record.validator_id = "0c";
        stake(c).record.validator_id = "0e";
        stake(d).record.validator_id = "0b";
        stake(e).record.validator_id = "01";
        stake(e).release_time = 1;
        stake(b).active_time = at + 1;
        auto& returning = stake(a);
        returning.storage_units = 1;
        returning.storage_checks[round - 3] = { .checked = 1'000'000 };
        returning.storage_checks[round - 2] = { .checked = 1'000'000 };

        struct Scheduled {
            ActorId participant;
            StorageCheckSelection selection;
        };
        const auto schedule = [&](const Participant& checker,
                                  std::uint64_t check_round,
                                  StorageCheckPriority priority,
                                  std::uint64_t returning_seats = 1) {
            std::vector<StorageCheckCandidate> candidates {
                { .seats = 2, .output = "d", .participant = d.actor, .entry = &stake(d) },
            };
            if (returning_seats != 0)
                candidates.push_back({ .seats = returning_seats, .output = "a", .participant = a.actor,
                                       .entry = &returning,
                                       .readiness_available = storage_recheck_interval(returning) >= 2 });
            const auto selected = limit_storage_checks(candidates, recovery, 1, recovery.stake.bootstrap_epochs + 1,
                                                        at, check_round, stake(checker).record.validator_id,
                                                        priority, checker.actor.to_string());
            return Scheduled { candidates.front().participant, selected };
        };

        // The same snapshot picks one checker, even though several are otherwise eligible.
        const auto assigned = schedule(b, round, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(assigned.participant, a.actor);
        TEST_REQUIRE(assigned.selection.readiness_probe == a.actor);
        const auto other = schedule(c, round, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(other.participant, d.actor);
        TEST_REQUIRE_EQ(other.selection.checker_blocked, std::size_t(1));
        TEST_REQUIRE_EQ(schedule(d, round, StorageCheckPriority::Readiness).participant, d.actor);
        TEST_REQUIRE_EQ(schedule(b, round, StorageCheckPriority::Readiness, 0).participant, d.actor);
        TEST_REQUIRE_EQ(schedule(c, round, StorageCheckPriority::Adaptive).participant, d.actor);
        const auto after_rotation = schedule(c, round + 2, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(after_rotation.participant, a.actor);
        TEST_REQUIRE(after_rotation.selection.readiness_probe == a.actor);
        TEST_REQUIRE_EQ(schedule(b, round, StorageCheckPriority::Adaptive).participant, a.actor);

        returning.storage_checks[round - 1] = { .checked = 1'000'000 };
        const auto too_soon = schedule(b, round, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(too_soon.participant, d.actor);
        TEST_REQUIRE_EQ(too_soon.selection.spacing_blocked, std::size_t(1));
        TEST_REQUIRE_EQ(schedule(b, round, StorageCheckPriority::Adaptive).participant, d.actor);
        TEST_REQUIRE_EQ(schedule(b, round, StorageCheckPriority::Readiness, 3).participant, a.actor);

        using Block = SharedStorageRecovery::Block;
        for (const auto interval : { 4u, 8u }) {
            StakeEntry failing;
            for (auto failed = round - interval; failed < round; ++failed)
                failing.storage_checks[failed] = { .checked = 1 };
            const auto spacing = interval == 4 ? 3 : 4;
            const SharedStorageRecovery early(recovery, round + spacing - 2, b.actor.to_string());
            const SharedStorageRecovery ready(recovery, round + spacing - 1, b.actor.to_string());
            const auto observed = storage_recheck_interval(failing);
            TEST_REQUIRE_EQ(observed, interval);
            TEST_REQUIRE(early.blocked(a.actor.to_string(), failing, observed) == Block::Spacing);
            TEST_REQUIRE(ready.blocked(a.actor.to_string(), failing, observed) != Block::Spacing);
        }

        TEST_REQUIRE(apply_stake_request(recovery, attestation(c, a, round, true), at).has_value());
        TEST_REQUIRE_EQ(proven_storage_units(returning, recovery.stake), std::uint64_t(0));
        TEST_REQUIRE_EQ(storage_recheck_interval(returning), std::uint64_t(1));
        const auto reset = schedule(c, round, StorageCheckPriority::Readiness);
        TEST_REQUIRE_EQ(reset.participant, a.actor);
        TEST_REQUIRE_EQ(reset.selection.promoted, std::size_t(1));
        TEST_REQUIRE(!reset.selection.readiness_probe.has_value());
        TEST_REQUIRE_EQ(reset.selection.spacing_blocked + reset.selection.checker_blocked, std::size_t(0));
    }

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
