#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>

namespace {
    class OfflineClient final : public ExtraChain::Core::ExtraChainNode {
    public:
        using ExtraChainNode::ExtraChainNode;

    protected:
        std::unique_ptr<NetworkService> create_network_service() override {
            auto network = ExtraChainNode::create_network_service();
            network->go_offline();
            return network;
        }
    };

    std::unique_ptr<OfflineClient> start() {
        auto node = std::make_unique<OfflineClient>(true, true, 0);
        node->process();
        return node;
    }
} // namespace

// A client application keeps the full chain only while its user mines, and that choice outlives a restart
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-mining-restart-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    {
        auto node = start();
        TEST_REQUIRE(node->dag()->mode() == DagMode::Light);
        node->start_mining();
        TEST_REQUIRE(node->dag()->mode() == DagMode::Full);
        TEST_REQUIRE(Utils::read_settings().mining.value_or(false));
    }
    {
        // Closed while mining: it comes back with the full chain, and stops as a whole
        auto node = start();
        TEST_REQUIRE(node->dag()->mode() == DagMode::Full);
        // What the full consensus kept goes with the chain; the light state stays
        std::filesystem::create_directories("consensus");
        for (const auto* name : { "safety-epoch-1.sqlite", "mining-state-v2.msgpack", "light-state.msgpack" })
            std::ofstream(std::filesystem::path("consensus") / name) << "kept";
        node->stop_mining();
        TEST_REQUIRE(node->dag()->mode() == DagMode::Light);
        TEST_REQUIRE(!Utils::read_settings().mining.value_or(true));
        for (int wait = 0; wait < 100 && std::filesystem::exists("consensus/safety-epoch-1.sqlite"); ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        TEST_REQUIRE(!std::filesystem::exists("consensus/safety-epoch-1.sqlite"));
        TEST_REQUIRE(!std::filesystem::exists("consensus/mining-state-v2.msgpack"));
        TEST_REQUIRE(std::filesystem::exists("consensus/light-state.msgpack"));
    }
    {
        auto node = start();
        TEST_REQUIRE(node->dag()->mode() == DagMode::Light);
    }
    {
        // A chain mode left in the settings by anything else is not the choice to mine
        auto settings     = Utils::read_settings();
        settings.dag_mode = DagMode::Full;
        settings.mining.reset();
        Utils::write_settings(settings);
        auto node = start();
        TEST_REQUIRE(node->dag()->mode() == DagMode::Light);
        TEST_REQUIRE(Utils::read_settings().dag_mode == DagMode::Light);
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
