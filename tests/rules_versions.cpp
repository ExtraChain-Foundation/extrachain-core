#include "consensus/mining_state.h"
#include "consensus/stake_state.h"
#include "consensus/validator_set.h"
#include "test_support.h"
#include "utils/serialization.h"

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

// A network moves to newer consensus rules by the weight that knows them, with no step by hand. Version 1 keeps
// the bytes of the state and of the participant sets that a network had before versions.
namespace {
    const ActorId Network("0123456789abcdef0123456789abcdef01234567");

    ActorId account(int index) {
        return ActorId(fmt::format("{:040x}", 0x300 + index));
    }

    IntentEnvelope active(const ActorId& sender, std::string metadata) {
        return { .intent   = TransactionIntentV2 { .network_id = Network,
                                                   .sender     = sender,
                                                   .receiver   = Network,
                                                   .amount     = "0",
                                                   .operation  = IntentOperation::StakeActive },
                 .metadata = std::move(metadata) };
    }

    MiningState state_with(int accounts) {
        MiningState state;
        state.network = Network;
        for (int index = 0; index < accounts; ++index) {
            auto& entry           = state.stakes[account(index).to_string()];
            entry.units           = NativeCoinUnits;
            entry.record.actor_id = account(index);
        }
        return state;
    }

    ValidatorSet set_of(int accounts) {
        ValidatorSet set { .network_id = Network, .epoch = 3, .expected_seats = 7'500, .quorum_seats = 5'049 };
        for (int index = 0; index < accounts; ++index)
            set.validators.push_back(ValidatorRecord { .actor_id = account(index), .weight = 1 });
        return set;
    }

    std::size_t array_size(const std::string& bytes) {
        const auto handle = msgpack::unpack(bytes.data(), bytes.size());
        return handle.get().type == msgpack::type::ARRAY ? handle.get().via.array.size : 0;
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    TestSupport::Runner tests;

    tests.run("A StakeActive says the rules of its node: empty is version 1, a decimal number otherwise", [] {
        TEST_REQUIRE_EQ(rules_signal("").value(), std::uint32_t(1));
        TEST_REQUIRE_EQ(rules_signal("2").value(), std::uint32_t(2));
        TEST_REQUIRE(!rules_signal("1").has_value());
        TEST_REQUIRE_EQ(rules_signal("1000000").value(), std::uint32_t(1'000'000));
        TEST_REQUIRE(!rules_signal("0").has_value());
        TEST_REQUIRE(!rules_signal("02").has_value());
        TEST_REQUIRE(!rules_signal("1000001").has_value());
        TEST_REQUIRE(!rules_signal("2a").has_value());
        TEST_REQUIRE(!rules_signal("-2").has_value());
    });

    tests.run("The state keeps a signal above version 1 and forgets it with version 1 or the end of the stake", [] {
        auto state = state_with(2);
        TEST_REQUIRE(apply_stake_request(state, active(account(0), "3"), 10).has_value());
        TEST_REQUIRE_EQ(state.rules_signals.at(account(0).to_string()), std::uint32_t(3));
        TEST_REQUIRE(!apply_stake_request(state, active(account(1), "03"), 10).has_value());
        TEST_REQUIRE(apply_stake_request(state, active(account(0), ""), 20).has_value());
        TEST_REQUIRE(state.rules_signals.empty());
        TEST_REQUIRE(apply_stake_request(state, active(account(1), "2"), 30).has_value());
        state.stakes.at(account(1).to_string()).release_time = 40;
        const ValidatorSet           empty;
        const StakeReleaseCommittees committees { empty, empty };
        static_cast<void>(release_stakes(state, 40, &committees));
        TEST_REQUIRE(state.rules_signals.empty());
    });

    tests.run("Two thirds of the weight move the network up, less does not, and it never goes back", [] {
        auto       state = state_with(4);
        const auto set   = set_of(4);
        TEST_REQUIRE_EQ(next_rules_version(state, set), std::uint32_t(1));
        state.rules_signals[account(0).to_string()] = 2;
        state.rules_signals[account(1).to_string()] = 2;
        TEST_REQUIRE_EQ(next_rules_version(state, set), std::uint32_t(1));
        state.rules_signals[account(2).to_string()] = 3;
        TEST_REQUIRE_EQ(next_rules_version(state, set), std::uint32_t(2));
        state.rules_signals[account(0).to_string()] = 3;
        state.rules_signals[account(1).to_string()] = 3;
        TEST_REQUIRE_EQ(next_rules_version(state, set), std::uint32_t(3));
        auto later          = set;
        later.rules_version = 4;
        TEST_REQUIRE_EQ(next_rules_version(state, later), std::uint32_t(4));
    });

    tests.run("Version 1 keeps the bytes of the state and of a participant set", [] {
        auto state = state_with(2);
        TEST_REQUIRE_EQ(array_size(MessagePack::serialize(state)), std::size_t(10));
        state.rules_signals[account(0).to_string()] = 2;
        const auto signalled = MessagePack::serialize(state);
        TEST_REQUIRE_EQ(array_size(signalled), std::size_t(11));
        const auto read = MessagePack::deserialize<MiningState>(signalled);
        TEST_REQUIRE(read.has_value());
        TEST_REQUIRE_EQ(read.value().rules_signals.at(account(0).to_string()), std::uint32_t(2));

        auto set = set_of(2);
        TEST_REQUIRE_EQ(array_size(MessagePack::serialize(set)), std::size_t(9));
        const auto first_hash = hash_validator_set(set);
        set.rules_version     = 2;
        TEST_REQUIRE_EQ(array_size(MessagePack::serialize(set)), std::size_t(10));
        TEST_REQUIRE(hash_validator_set(set) != first_hash);
        const auto again = MessagePack::deserialize<ValidatorSet>(MessagePack::serialize(set));
        TEST_REQUIRE(again.has_value());
        TEST_REQUIRE_EQ(again.value().rules_version, std::uint32_t(2));
        set.rules_version = 1;
        TEST_REQUIRE(hash_validator_set(set) == first_hash);
    });

    return tests.result();
}
