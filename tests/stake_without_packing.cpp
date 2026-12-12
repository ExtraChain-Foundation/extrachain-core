#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "consensus/storage_packing.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <filesystem>
#include <memory>

using namespace ExtraChain::Consensus;

// A node that cannot pack storage units (the mobile applications) does not enter the consensus: its stake has
// weight only in the bootstrap epochs, and phones that sleep at the same time could stop the finality. A node
// with packing gets past this rule and stops at the next one: it has no consensus here.
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-stake-packing-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    {
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->process();
        node->dag()->set_mode(DagMode::Full);
        Actor<KeyPrivate> account;
        account.create(ActorType::User);
        node->account_controller()->create_profile("stake-packing", ActorType::User, account);
        ConsensusService service(*node, directory / "consensus");
        const auto       deposit = service.submit_stake_deposit("1");
        const auto       expected =
            Packing::available() ? ConsensusError::NotReady : ConsensusError::StoragePackingUnavailable;
        TEST_REQUIRE_MESSAGE(!deposit.has_value() && deposit.error() == expected,
                             Packing::available() ? "a node that packs gets past the packing rule"
                                                  : "a node that cannot pack refuses a stake deposit");
        node->cleanUp();
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
}
