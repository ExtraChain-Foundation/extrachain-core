#include "consensus/mining_state.h"
#include "consensus/stake_state.h"
#include "consensus/storage_checks.h"
#include "consensus/vrf.h"
#include "test_support.h"
#include "utils/serialization.h"

#include <sodium.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <future>
#include <random>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

// Years of the slow rules in seconds. The stake, the activity, the storage checks and the participant
// sets are the real state functions with block time instead of wall time; only the network is a model.
// An epoch makes blocks while the online weight of its set has a quorum. A request goes into the state
// only in a block, and an epoch ends at the first block after its end time, as on a real chain.
// A plain run takes 30 days of block time; EXC_LONG_HORIZON_YEARS=10 is the nightly run.
namespace {
    const ActorId Network("0123456789abcdef0123456789abcdef01234567");

    constexpr std::uint64_t HourMs    = 60ULL * 60ULL * 1'000ULL;
    constexpr std::uint64_t DayMs     = 24 * HourMs;
    constexpr std::uint64_t YearMs    = 365 * DayMs;
    constexpr std::uint64_t StepMs    = 15ULL * 60ULL * 1'000ULL;
    constexpr std::uint64_t StoreUnit = 2;

    struct Node {
        ActorId      actor;
        Vrf::KeyPair vrf;
        std::uint64_t coins = 1;
        bool          stores = true;
        // Online at a block time
        std::function<bool(std::uint64_t)> online = [](std::uint64_t) { return true; };
        // The highest consensus rules that its build knows at a block time
        std::function<std::uint32_t(std::uint64_t)> rules = [](std::uint64_t) { return std::uint32_t(1); };
    };

    struct Report {
        std::uint64_t epochs = 0;
        // Epoch changes at which the stake state gave nobody and the set stayed as it was
        std::uint64_t frozen_sets = 0;
        // Frozen set changes after the bootstrap epochs, while some participant was online and stored
        std::uint64_t frozen_with_storage = 0;
        std::uint64_t stalled_ms          = 0;
        std::uint64_t longest_stall_ms    = 0;
        bool          stalled_at_end      = false;
        std::size_t   smallest_set        = SIZE_MAX;
        std::size_t   last_set            = 0;
        std::uint32_t rules               = 1;
        // The block time at which the epoch of the last rules began
        std::uint64_t rules_since_ms = 0;
    };

    Node node(std::uint8_t index, std::uint64_t coins = 1) {
        std::string seed(Vrf::SeedBytes, char(index + 1));
        return { .actor = ActorId(fmt::format("{:040x}", 0x200 + index)),
                 .vrf   = Vrf::key_from_seed(seed).value(),
                 .coins = coins };
    }

    IntentEnvelope request(const ActorId& sender, IntentOperation operation, std::string metadata = { }) {
        return { .intent   = TransactionIntentV2 { .network_id = Network,
                                                   .sender     = sender,
                                                   .receiver   = Network,
                                                   .amount     = "0",
                                                   .operation  = operation },
                 .metadata = std::move(metadata) };
    }

    // EXC_LONG_HORIZON_YEARS for a nightly run of years, EXC_LONG_HORIZON_DAYS otherwise (30 by default)
    std::uint64_t span_ms() {
        if (const char* text = std::getenv("EXC_LONG_HORIZON_YEARS"); text != nullptr)
            return std::clamp<std::uint64_t>(std::strtoull(text, nullptr, 10), 1, 100) * YearMs;
        const char* text = std::getenv("EXC_LONG_HORIZON_DAYS");
        return std::clamp<std::uint64_t>(text == nullptr ? 30 : std::strtoull(text, nullptr, 10), 1, 36'500) * DayMs;
    }

    // A test network document: one-hour epochs, 24 bootstrap epochs, 21 evidence epochs, 16 checker seats
    StakeParameters test_network_stake() {
        StakeParameters stake;
        stake.minimum_stake_units = NativeCoinUnits;
        stake.checker_seats       = RecommendedCheckerSeats;
        stake.bootstrap_epochs    = 24;
        return stake;
    }

    class Model final {
    public:
        Model(std::vector<Node> nodes, StakeParameters stake)
            : nodes_(std::move(nodes)) {
            state_.network = Network;
            state_.stake   = stake;
            for (const auto& value : nodes_) {
                auto& entry                   = state_.stakes[value.actor.to_string()];
                entry.units                   = value.coins * NativeCoinUnits;
                entry.active_time             = 0;
                entry.record.actor_id         = value.actor;
                entry.record.validator_id     = "validator-" + value.actor.to_string();
                entry.record.node_identifier  = "node-" + value.actor.to_string();
                entry.record.vrf_public_key   = Utils::to_base64(value.vrf.public_key);
                entry.record.weight           = value.coins;
                set_.push_back(entry.record);
            }
            next_set_ = set_;
        }

        Report run(std::uint64_t duration_ms) {
            Report        report;
            std::uint64_t stall_started = 0;
            bool          stalled       = false;
            for (std::uint64_t time = StepMs; time <= duration_ms; time += StepMs) {
                const bool live = quorum_online(time);
                if (!live) {
                    if (!stalled)
                        stall_started = time;
                    stalled = true;
                    continue;
                }
                if (stalled) {
                    const auto stall = time - stall_started;
                    report.stalled_ms += stall;
                    report.longest_stall_ms = std::max(report.longest_stall_ms, stall);
                    stalled                 = false;
                }
                block(time, report);
            }
            report.stalled_at_end = stalled;
            if (stalled) {
                const auto stall = duration_ms - stall_started;
                report.stalled_ms += stall;
                report.longest_stall_ms = std::max(report.longest_stall_ms, stall);
            }
            report.epochs   = epoch_;
            report.last_set = set_.size();
            report.rules    = rules_;
            return report;
        }

    private:
        const Node* find(const ActorId& actor) const {
            const auto found = std::ranges::find(nodes_, actor, &Node::actor);
            return found == nodes_.end() ? nullptr : &*found;
        }

        // Seats by weight: 5,049 of 7,500 expected seats is the quorum of the test network. A node that does not
        // know the rules of the epoch follows without voting
        bool quorum_online(std::uint64_t time) const {
            std::uint64_t total  = 0;
            std::uint64_t online = 0;
            for (const auto& record : set_) {
                total += record.weight;
                const auto* value = find(record.actor_id);
                if (value != nullptr && value->online(time) && value->rules(time) >= rules_)
                    online += record.weight;
            }
            return total != 0 && online * 7'500 >= total * 5'049;
        }

        // One block at this time: the requests of the online nodes, the checks, and maybe an epoch change
        void block(std::uint64_t time, Report& report) {
            const bool half_epoch = time % (state_.stake.epoch_duration_ms / 2) < StepMs;
            for (const auto& value : nodes_) {
                if (!value.online(time))
                    continue;
                auto& entry = state_.stakes.at(value.actor.to_string());
                if (value.stores && entry.storage_units == 0 && entry.release_time == 0)
                    static_cast<void>(apply_stake_request(state_,
                                                          request(value.actor,
                                                                  IntentOperation::StorageUnits,
                                                                  std::to_string(StoreUnit)),
                                                          time));
                if (half_epoch) {
                    const auto known  = value.rules(time);
                    const auto signal = known > 1 ? std::to_string(known) : std::string();
                    static_cast<void>(
                        apply_stake_request(state_, request(value.actor, IntentOperation::StakeActive, signal), time));
                }
            }
            check_storage(time);
            expire_storage_checks(state_, time);
            static_cast<void>(release_stakes(state_, time));

            if (time < epoch_start_ + state_.stake.epoch_duration_ms)
                return;
            // The set of epoch e + 2 comes from the state at the end of epoch e
            ++epoch_;
            epoch_start_ = time;
            set_         = next_set_;
            if (next_rules_ != rules_) {
                rules_                 = next_rules_;
                report.rules_since_ms = time;
            }
            // The accounts of this epoch say which rules their nodes know: the epoch after the next one can move up
            const ValidatorSet current { .network_id     = Network,
                                         .epoch          = epoch_,
                                         .validators     = set_,
                                         .expected_seats = 7'500,
                                         .quorum_seats   = 5'049,
                                         .rules_version  = rules_ };
            next_rules_ = std::max(next_rules_, next_rules_version(state_, current));
            auto next   = stake_participants(state_, epoch_ + 1, time);
            if (next.empty()) {
                ++report.frozen_sets;
                const bool storing = std::ranges::any_of(nodes_, [&](const Node& value) {
                    return value.stores && value.online(time);
                });
                if (epoch_ + 1 > state_.stake.bootstrap_epochs && storing)
                    ++report.frozen_with_storage;
                next = next_set_;
            }
            next_set_            = std::move(next);
            report.smallest_set = std::min(report.smallest_set, set_.size());
        }

        // Each online checker with seats checks each other participant with declared units once a round.
        // An offline participant does not answer, and its checks fail.
        void check_storage(std::uint64_t time) {
            const auto round = storage_round(state_.stake, time);
            if (round == checked_round_)
                return;
            checked_round_ = round;
            for (const auto& target : nodes_) {
                const auto& target_entry = state_.stakes.at(target.actor.to_string());
                if (target_entry.storage_units == 0 || active_stake_coins(state_, target_entry) == 0)
                    continue;
                for (const auto& checker : nodes_) {
                    if (checker.actor == target.actor || !checker.online(time))
                        continue;
                    const auto& checker_entry = state_.stakes.at(checker.actor.to_string());
                    if (active_stake_coins(state_, checker_entry) == 0)
                        continue;
                    const auto proof =
                        Vrf::prove(checker.vrf, storage_check_input(Network, target.actor, round)).value();
                    const auto output = Vrf::proof_to_hash(proof).value();
                    if (storage_checker_seats(state_, checker_entry, output) == 0)
                        continue;
                    const PackedAttestation value { .participant = target.actor,
                                                    .round       = round,
                                                    .vrf_proof   = proof,
                                                    .passed      = target.stores && target.online(time) };
                    static_cast<void>(apply_stake_request(
                        state_,
                        request(checker.actor,
                                IntentOperation::StorageAttest,
                                Utils::to_base64(MessagePack::serialize(value))),
                        time));
                }
            }
        }

        std::vector<Node>            nodes_;
        MiningState                  state_;
        std::vector<ValidatorRecord> set_;
        std::vector<ValidatorRecord> next_set_;
        std::uint64_t                epoch_         = 1;
        std::uint32_t                rules_         = 1;
        std::uint32_t                next_rules_    = 1;
        std::uint64_t                epoch_start_   = 0;
        std::uint64_t                checked_round_ = UINT64_MAX;
    };

    void print(std::string_view name, const Report& report) {
        std::printf("  %.*s: %llu epochs, frozen sets %llu (with storage %llu), stalled %.1f h (longest %.1f h)%s, "
                    "sets %zu..%zu, rules %u since day %.1f\n",
                    static_cast<int>(name.size()),
                    name.data(),
                    static_cast<unsigned long long>(report.epochs),
                    static_cast<unsigned long long>(report.frozen_sets),
                    static_cast<unsigned long long>(report.frozen_with_storage),
                    double(report.stalled_ms) / double(HourMs),
                    double(report.longest_stall_ms) / double(HourMs),
                    report.stalled_at_end ? ", stalled at the end" : "",
                    report.smallest_set == SIZE_MAX ? std::size_t(0) : report.smallest_set,
                    report.last_set,
                    report.rules,
                    double(report.rules_since_ms) / double(DayMs));
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    TestSupport::Runner tests;
    const auto          span = span_ms();
    const auto          event = 10 * DayMs;

    // Each scenario is independent: they run at once, and the checks read their reports
    std::vector<Node> steady { node(0), node(1), node(2), node(3) };
    auto              unstored = steady;
    for (auto& value : unstored)
        value.stores = false;
    std::vector<Node> churn;
    for (std::uint8_t index = 0; index < 6; ++index) {
        churn.push_back(node(index));
        // Each node is away for two days in its own weeks, one node at a time
        churn.back().online = [index](std::uint64_t time) {
            const auto week = time / (7 * DayMs);
            const auto day  = (time / DayMs) % 7;
            return !(week % 3 == index % 3 && day >= std::uint64_t(index / 3) * 3
                     && day < std::uint64_t(index / 3) * 3 + 2);
        };
    }
    auto outage = steady;
    for (std::uint8_t index = 2; index < 4; ++index)
        outage[index].online = [event](std::uint64_t time) { return time < event || time >= event + 2 * DayMs; };
    // Three of four nodes update to rules 2 on day 3, the fourth never does; then only two of four update
    auto upgrade = steady;
    for (std::uint8_t index = 0; index < 3; ++index)
        upgrade[index].rules = [](std::uint64_t time) { return time >= 3 * DayMs ? std::uint32_t(2) : std::uint32_t(1); };
    auto minority = steady;
    for (std::uint8_t index = 0; index < 2; ++index)
        minority[index].rules = [](std::uint64_t time) { return time >= 3 * DayMs ? std::uint32_t(2) : std::uint32_t(1); };
    auto loss = steady;
    for (std::uint8_t index = 2; index < 4; ++index)
        loss[index].online = [event](std::uint64_t time) { return time < event; };
    const auto longer = std::max(span, event + 10 * DayMs);

    const auto start = [](std::vector<Node> nodes, std::uint64_t duration) {
        return std::async(std::launch::async, [nodes = std::move(nodes), duration] {
            return Model(nodes, test_network_stake()).run(duration);
        });
    };
    auto steady_run   = start(steady, span);
    auto unstored_run = start(unstored, span);
    auto churn_run    = start(churn, span);
    auto outage_run   = start(outage, longer);
    auto loss_run     = start(loss, longer);
    auto upgrade_run  = start(upgrade, span);
    auto minority_run = start(minority, span);
    std::printf("Simulated %.0f days of block time\n", double(span) / double(DayMs));

    tests.run("Four storing participants run without a stop or a frozen set", [&] {
        const auto report = steady_run.get();
        print("steady", report);
        TEST_REQUIRE_EQ(report.stalled_ms, std::uint64_t(0));
        TEST_REQUIRE_EQ(report.frozen_with_storage, std::uint64_t(0));
        TEST_REQUIRE_EQ(report.last_set, std::size_t(4));
    });

    tests.run("Without proven storage the set freezes after the bootstrap epochs and the chain goes on", [&] {
        const auto report = unstored_run.get();
        print("no storage", report);
        TEST_REQUIRE_EQ(report.stalled_ms, std::uint64_t(0));
        TEST_REQUIRE(report.frozen_sets + 30 >= report.epochs);
        TEST_REQUIRE_EQ(report.last_set, std::size_t(4));
    });

    tests.run("Nodes that go away one at a time leave the set and come back, the chain never stops", [&] {
        const auto report = churn_run.get();
        print("churn", report);
        TEST_REQUIRE_EQ(report.stalled_ms, std::uint64_t(0));
        TEST_REQUIRE_EQ(report.frozen_with_storage, std::uint64_t(0));
        // The run can end on a day when one node is away
        TEST_REQUIRE(report.last_set >= 5);
        TEST_REQUIRE(report.smallest_set >= 5);
    });

    tests.run("Half of the weight offline for two days stops the chain, which goes on when it returns", [&] {
        const auto report = outage_run.get();
        print("outage", report);
        TEST_REQUIRE(!report.stalled_at_end);
        TEST_REQUIRE(report.longest_stall_ms >= 2 * DayMs - StepMs);
        TEST_REQUIRE(report.longest_stall_ms <= 2 * DayMs + StepMs);
        TEST_REQUIRE_EQ(report.last_set, std::size_t(4));
    });

    // Known gap: with more than a third of the weight gone for good the chain stops for good. Today it needs a
    // continuation start document by hand; a run of years must show it, so this case expects the stop.
    tests.run("Half of the weight gone for good stops the chain until a continuation", [&] {
        const auto report = loss_run.get();
        print("loss", report);
        TEST_REQUIRE(report.stalled_at_end);
    });

    tests.run("Three of four nodes that know rules 2 move the network to them; the fourth follows without voting", [&] {
        const auto report = upgrade_run.get();
        print("upgrade", report);
        TEST_REQUIRE_EQ(report.rules, std::uint32_t(2));
        TEST_REQUIRE(report.rules_since_ms >= 3 * DayMs);
        TEST_REQUIRE(report.rules_since_ms <= 3 * DayMs + 4 * HourMs);
        TEST_REQUIRE_EQ(report.stalled_ms, std::uint64_t(0));
    });

    tests.run("Two of four nodes that know rules 2 do not move the network", [&] {
        const auto report = minority_run.get();
        print("minority", report);
        TEST_REQUIRE_EQ(report.rules, std::uint32_t(1));
        TEST_REQUIRE_EQ(report.stalled_ms, std::uint64_t(0));
    });

    return tests.result();
}
