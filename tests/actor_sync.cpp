#include "chain/actor_index.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/db_connector.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <set>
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

    const std::string Peer(64, 'a');

    // Lists come only as answers to this node, as many actors in one as a peer sends
    void answer(ExtraChain::Core::ExtraChainNode &node, const std::vector<Actor<KeyPublic>> &actors) {
        Responder peer(node.network());
        peer.add_identifier(Peer);
        node.actor_index()->request_actors_hash(peer);
        for (std::size_t first = 0; first == 0 || first < actors.size(); first += 100)
            TEST_REQUIRE(
                node.actor_index()->network_actors_response({ actors.begin() + static_cast<std::ptrdiff_t>(first),
                                                              actors.begin()
                                                                  + static_cast<std::ptrdiff_t>(
                                                                      std::min(first + 100, actors.size())) },
                                                            Peer));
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
        TEST_REQUIRE(!index->is_prepare());

        // Each batch is written as it arrives. The first one can come before a peer says how many actors there
        // are: it is not the whole list
        const std::vector<Actor<KeyPublic>> first(actors.begin(), actors.begin() + 100);
        answer(*node, first);
        TEST_REQUIRE(!index->is_prepare());
        index->note_network_count(before + actors.size());
        TEST_REQUIRE_EQ(index->records(), before + 100);
        TEST_REQUIRE(index->exists(actors.front().id()));
        TEST_REQUIRE(!index->is_prepare());

        // A batch repeated by another peer adds nothing
        answer(*node, first);
        TEST_REQUIRE_EQ(index->records(), before + 100);

        const std::vector<Actor<KeyPublic>> second(actors.begin() + 100, actors.begin() + 200);
        answer(*node, second);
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
        answer(*node, rest);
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
        answer(*node, actors);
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
        answer(*node, {});
        TEST_REQUIRE(!index->is_prepare());
        std::this_thread::sleep_for(std::chrono::seconds(21));
        index->continue_sync();
        TEST_REQUIRE(!index->is_prepare());
    }
    {
        // No peer told of more: the first sync is over. A phone that held every actor asked node after node
        auto  node  = start();
        auto *index = node->actor_index();
        answer(*node, {});
        TEST_REQUIRE(index->is_prepare());
    }
    {
        // Nobody asked for this list, or it is longer than an answer: one frame held a node for hours
        auto       node      = start();
        auto      *index     = node->actor_index();
        const auto known     = index->records();
        const auto strangers = make_actors(300);
        TEST_REQUIRE(
            !index->network_actors_response({ strangers.begin(), strangers.begin() + 50 }, std::string(64, 'b')));
        Responder peer(node->network());
        peer.add_identifier(Peer);
        index->request_actors_hash(peer);
        TEST_REQUIRE(!index->network_actors_response(strangers, Peer));
        TEST_REQUIRE_EQ(index->records(), known);

        // A record with a type nobody can read back is refused, and one stored by an earlier build is repaired
        auto broken = strangers.front();
        broken.set_type(static_cast<ActorType>(77));
        TEST_REQUIRE(!index->save_actor(broken).has_value());
        const auto &victim = strangers[1];
        TEST_REQUIRE(index->save_actor(victim).has_value());
        std::filesystem::path file;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(index->folder_path()))
            if (entry.is_regular_file()
                && entry.path().filename().string().find(victim.id().to_string()) != std::string::npos)
                file = entry.path();
        auto text = FileIo::read_all(file).value();
        text.replace(text.find(",0,"), 3, ",77,");
        TEST_REQUIRE(FileIo::write_atomic(file, text).has_value());
        TEST_REQUIRE(!index->read_actor(victim.id(), ActorGetType::NoRequest).has_value());
        TEST_REQUIRE(index->save_actor(victim).has_value());
        TEST_REQUIRE_EQ(index->read_actor(victim.id(), ActorGetType::NoRequest).value().id(), victim.id());
        TEST_REQUIRE_EQ(index->records(), known + 1);
    }
    {
        // A restored account is not told to anyone: the list of a peer brings it back. Kept over a restart
        const auto own     = make_actors(2);
        const auto waiting = std::filesystem::path("actors") / "own-unseen.msgpack";
        const auto unseen  = [&] {
            const auto bytes = FileIo::read_all(waiting);
            return bytes.has_value() ? MessagePack::deserialize<std::set<ActorId>>(bytes.value()).value()
                                      : std::set<ActorId> {};
        };
        {
            auto node = start();
            for (const auto &actor : own)
                TEST_REQUIRE(node->actor_index()->keep_own_actor(actor).has_value());
            TEST_REQUIRE(!node->actor_index()->keep_own_actor(own.front()).has_value());
            TEST_REQUIRE(unseen().contains(own[0].id()) && unseen().contains(own[1].id()));
        }
        auto       node  = start();
        const auto known = node->actor_index()->records();
        TEST_REQUIRE(unseen().contains(own[0].id()) && unseen().contains(own[1].id()));
        answer(*node, { own.front() });
        TEST_REQUIRE(!unseen().contains(own[0].id()) && unseen().contains(own[1].id()));
        TEST_REQUIRE(!node->actor_index()->save_actor(own.back()).has_value());
        TEST_REQUIRE(!unseen().contains(own[1].id()));
        TEST_REQUIRE_EQ(node->actor_index()->records(), known);
        // One that came from the network before is known there
        const auto restored = make_actors(1);
        answer(*node, restored);
        TEST_REQUIRE(!node->actor_index()->keep_own_actor(restored.front()).has_value());
        TEST_REQUIRE(!unseen().contains(restored.front().id()));
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
