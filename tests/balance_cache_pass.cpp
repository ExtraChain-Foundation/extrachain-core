#include <filesystem>
#include <memory>

#include "chain/actor.h"
#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "test_support.h"

// A cache pass starts from the balances the previous one ended with and writes back only what it changed;
// a snapshot written in between is what the next pass starts from
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-balance-cache-pass-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    auto* dag = node->dag();
    dag->set_mode(DagMode::Full);
    Actor<KeyPrivate> actor, other;
    actor.create(ActorType::User);
    other.create(ActorType::User);
    node->account_controller()->create_profile("balance-cache-pass", ActorType::User, actor);
    // One reward of 1 in each section
    for (int section = 0; section <= 60; ++section) {
        Transaction reward;
        reward.set_sender(actor.id());
        reward.set_receiver(actor.id());
        reward.set_token(actor.id());
        reward.set_type(TransactionType::Reward);
        reward.set_amount(BigNumberFloat("1"));
        reward.set_section(SectionId(section));
        reward.set_timestamp(static_cast<std::uint64_t>(section + 1));
        TEST_REQUIRE(reward.sign(actor));
        TEST_REQUIRE(dag->save_transaction(reward));
    }
    dag->flush_admission();
    auto&      cache = dag->cache();
    const auto pass  = [&](int to) {
        const auto result = cache.update_to_genesis_section(SectionId(to),
                                                            SectionId(60),
                                                            SectionId(0),
                                                            [dag](const SectionId& section) {
                                                                return dag->read_section(section);
                                                            });
        TEST_REQUIRE(result.first);
        TEST_REQUIRE_EQ(cache.section(), SectionId(to));
    };
    const auto stored = [&](const Actor<KeyPrivate>& owner) {
        const auto balances = cache.read_cached_balances().second;
        const auto found    = balances.find({ owner.id(), actor.id() });
        return found == balances.end() ? BigNumberFloat(0) : found->second;
    };

    TestSupport::Runner tests;
    tests.run("passes in a row carry their balances", [&] {
        // The node may have run its own passes over these sections already
        TEST_REQUIRE(cache.reset_db());
        pass(10);
        TEST_REQUIRE_EQ(stored(actor), BigNumberFloat(11));
        pass(20);
        pass(30);
        TEST_REQUIRE_EQ(stored(actor), BigNumberFloat(31));
    });
    tests.run("a snapshot written between passes is where the next one starts", [&] {
        Balances snapshot;
        snapshot[{ actor.id(), actor.id() }] = BigNumberFloat(100);
        snapshot[{ other.id(), actor.id() }] = BigNumberFloat(5);
        TEST_REQUIRE(cache.write_cached_balances(snapshot, SectionId(30)));
        pass(40);
        TEST_REQUIRE_EQ(stored(actor), BigNumberFloat(110));
        // A balance no transaction touched stays as it was
        TEST_REQUIRE_EQ(stored(other), BigNumberFloat(5));
        pass(50);
        TEST_REQUIRE_EQ(stored(actor), BigNumberFloat(120));
        TEST_REQUIRE_EQ(stored(other), BigNumberFloat(5));
    });
    tests.run("a reset cache is replayed from the start", [&] {
        TEST_REQUIRE(cache.reset_db());
        pass(60);
        TEST_REQUIRE_EQ(stored(actor), BigNumberFloat(61));
        TEST_REQUIRE_EQ(stored(other), BigNumberFloat(0));
    });

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return tests.result();
}
