#include "chain/actor_index.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/db_connector.h"
#include "utils/exc_utils.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

namespace {
    class OfflineNode final : public ExtraChain::Core::ExtraChainNode {
    public:
        using ExtraChainNode::ExtraChainNode;

    protected:
        std::unique_ptr<NetworkService> create_network_service() override {
            auto network = ExtraChainNode::create_network_service();
            network->go_offline();
            return network;
        }
    };

    std::unique_ptr<OfflineNode> start() {
        auto node = std::make_unique<OfflineNode>(true, true, 0);
        node->process();
        return node;
    }

    std::vector<Actor<KeyPublic>> make_actors(std::size_t count) {
        std::vector<Actor<KeyPublic>> actors;
        for (std::size_t index = 0; index < count; ++index) {
            Actor<KeyPrivate> actor;
            actor.create(ActorType::User);
            actors.push_back(actor.to_public());
        }
        return actors;
    }
} // namespace

// A client's first actor sync waited for the whole list before writing any of it: a batch lost on the way left a
// phone at half of the list for good, and a restart lost what it had received
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-actor-sync-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    const auto actors = make_actors(350);
    std::size_t before = 0;
    {
        auto  node  = start();
        auto *index = node->actor_index();
        before      = index->records();
        index->note_network_count(before + actors.size());
        TEST_REQUIRE(!index->is_prepare());

        // Each batch is written as it arrives
        const std::vector<Actor<KeyPublic>> first(actors.begin(), actors.begin() + 100);
        index->network_actors_response(first);
        TEST_REQUIRE_EQ(index->records(), before + 100);
        TEST_REQUIRE(index->exists(actors.front().id()));
        TEST_REQUIRE(!index->is_prepare());

        // A batch repeated by another peer adds nothing
        index->network_actors_response(first);
        TEST_REQUIRE_EQ(index->records(), before + 100);

        const std::vector<Actor<KeyPublic>> second(actors.begin() + 100, actors.begin() + 200);
        index->network_actors_response(second);
        TEST_REQUIRE_EQ(index->records(), before + 200);
        TEST_REQUIRE(!index->is_prepare());
    }
    {
        // What came before a restart stays, and the rest completes the first sync
        auto  node  = start();
        auto *index = node->actor_index();
        TEST_REQUIRE_EQ(index->records(), before + 200);
        TEST_REQUIRE(index->exists(actors[150].id()));
        index->note_network_count(before + actors.size());
        const std::vector<Actor<KeyPublic>> rest(actors.begin() + 200, actors.end());
        index->network_actors_response(rest);
        TEST_REQUIRE_EQ(index->records(), before + actors.size());
        TEST_REQUIRE(index->is_prepare());

        // Files without their rows: a phone held every actor file and half of the index
        DbConnector db(index->folder_path() + "actors");
        TEST_REQUIRE(db.open());
        TEST_REQUIRE(db.query("DELETE FROM Actors WHERE id IN (SELECT id FROM Actors ORDER BY id LIMIT 120)"));
    }
    {
        auto  node  = start();
        auto *index = node->actor_index();
        TEST_REQUIRE_EQ(index->records(), before + actors.size() - 120);
        index->note_network_count(before + actors.size());
        index->network_actors_response(actors);
        TEST_REQUIRE_EQ(index->records(), before + actors.size());
        TEST_REQUIRE(index->is_prepare());
    }
    {
        // A node with no more actors answers with nothing. A peer told of more, so the next node is asked: counted
        // as a batch, the nothing ended the sync of a client behind the network
        auto  node  = start();
        auto *index = node->actor_index();
        TEST_REQUIRE(!index->is_prepare());
        index->note_network_count(index->records() + 100);
        index->network_actors_response({});
        TEST_REQUIRE(!index->is_prepare());
        std::this_thread::sleep_for(std::chrono::seconds(21));
        index->continue_sync();
        TEST_REQUIRE(!index->is_prepare());
    }
    {
        // No peer told of more: the first sync is over. A phone that held every actor asked node after node
        auto  node  = start();
        auto *index = node->actor_index();
        index->network_actors_response({});
        TEST_REQUIRE(index->is_prepare());
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
