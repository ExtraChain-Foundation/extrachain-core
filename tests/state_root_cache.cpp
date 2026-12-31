#include "consensus/consensus_protocol.h"
#include "consensus/state_root_cache.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <chrono>
#include <cstdio>
#include <map>
#include <random>

using namespace ExtraChain::Consensus;

// The state root goes into every block, and all participants have to get the same one. The cache only skips the
// hashing of what stayed: after any change it has to give the root of the whole computation
namespace {
    using State = std::map<std::string, std::string>;

    std::vector<std::pair<std::string, std::string>> entries_of(const State& state) {
        return { state.begin(), state.end() };
    }

    std::string key(std::mt19937& random) {
        return "account-" + std::to_string(random() % 4'000);
    }

    void follows_every_change() {
        std::mt19937   random(3);
        StateRootCache cache("accounts");
        State          state;
        const auto     same = [&] {
            const auto entries = entries_of(state);
            return cache.root(entries) == segmented_state_root("accounts", entries);
        };
        TEST_REQUIRE(same());
        for (int index = 0; index < 1'500; ++index)
            state[key(random)] = std::to_string(random());
        TEST_REQUIRE(same());
        TEST_REQUIRE(same());
        State before = state;
        for (int step = 0; step < 1'500; ++step) {
            switch (random() % 6) {
            case 0:
                for (unsigned count = random() % 4; count > 0; --count)
                    state.erase(key(random));
                break;
            case 1:
                // The block of another leader stands on the state before
                std::swap(state, before);
                break;
            case 2:
                before = state;
                break;
            case 3:
                // Most of the state goes at once, as after a reset of the balances
                if (random() % 20 == 0)
                    state.clear();
                break;
            default:
                for (unsigned count = random() % 5; count > 0; --count)
                    state[key(random)] = std::to_string(random() % 3);
            }
            TEST_REQUIRE(same());
        }
    }

    void takes_the_long_way() {
        StateRootCache cache("accounts");
        const auto     check = [&](const std::vector<std::pair<std::string, std::string>>& entries) {
            TEST_REQUIRE_EQ(cache.root(entries), segmented_state_root("accounts", entries));
        };
        check({ { "a", "1" }, { "b", "2" } });
        check({ { "b", "2" }, { "a", "1" } });
        // A key that comes twice has no root
        check({ { "a", "1" }, { "a", "1" } });
        check({ { "a", "1" }, { "a", "2" } });
        TEST_REQUIRE(cache.root({ { "a", "1" }, { "a", "2" } }).empty());
        check({ { "", "1" } });
        check({});
        check({ { "a", "1" }, { "b", "2" } });
        // Another domain gives another root for the same entries
        TEST_REQUIRE(StateRootCache("tokens").root({ { "a", "1" } }) != cache.root({ { "a", "1" } }));
    }

    void measure() {
        std::mt19937 random(9);
        State        state;
        for (int index = 0; index < 41'000; ++index)
            state[Utils::generate_random_hex(40) + ':' + std::string(40, '0')] = std::to_string(random()) + ".5";
        StateRootCache cache("accounts");
        const auto     timed = [](const char* name, const auto& work) {
            const auto began = std::chrono::steady_clock::now();
            const auto root  = work();
            std::printf("  %-34s %7.1f ms\n",
                        name,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began)
                            .count());
            return root;
        };
        auto entries = entries_of(state);
        timed("the whole root, 41000 accounts", [&] {
            return segmented_state_root("accounts", entries);
        });
        timed("the first root of the cache", [&] {
            return cache.root(entries);
        });
        for (auto entry = entries.begin(); entry < entries.begin() + 41'000; entry += 4'100)
            entry->second = "7";
        const auto whole = segmented_state_root("accounts", entries);
        TEST_REQUIRE_EQ(timed("ten accounts changed",
                              [&] {
                                  return cache.root(entries);
                              }),
                        whole);
        TEST_REQUIRE_EQ(timed("nothing changed",
                              [&] {
                                  return cache.root(entries);
                              }),
                        whole);
    }
} // namespace

int main() {
    follows_every_change();
    takes_the_long_way();
    measure();
    return 0;
}
