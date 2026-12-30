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
        auto text = index->read_by_id(victim.id());
        text.replace(text.find(",0,"), 3, ",77,");
        {
            DbConnector rows(index->folder_path() + "actors");
            TEST_REQUIRE(rows.open());
            TEST_REQUIRE(rows.update("Actors", { { "data", text } }, { { "id", victim.id().to_string() } }));
        }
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
    {
        // The profile of an earlier version: a file for each account and a database without their keys. A crash
        // left a file without a row, and one file is damaged
        const auto old     = make_actors(300);
        const auto path_of = [](const Actor<KeyPublic> &actor) {
            const auto name = actor.id().to_string();
            return std::filesystem::path("actors") / name.substr(name.size() - 2) / name;
        };
        const auto folders = [] {
            return std::ranges::count_if(std::filesystem::directory_iterator("actors"), [](const auto &entry) {
                return entry.is_directory();
            });
        };
        std::vector<Actor<KeyPublic>> before_move;
        {
            auto node = start();
            for (const auto &id : node->actor_index()->read_all_actors_ids())
                before_move.push_back(node->actor_index()->read_actor(id, ActorGetType::NoRequest).value());
            TEST_REQUIRE_EQ(folders(), 0);
        }
        TEST_REQUIRE(std::filesystem::remove("actors/actors"));
        {
            DbConnector rows(std::string("actors/actors"));
            TEST_REQUIRE(rows.open());
            TEST_REQUIRE(rows.query("CREATE TABLE Actors (id TEXT PRIMARY KEY NOT NULL, type INT NOT NULL);"));
            before_move.insert(before_move.end(), old.begin(), old.end());
            for (const auto &actor : before_move) {
                std::filesystem::create_directories(path_of(actor).parent_path());
                TEST_REQUIRE(FileIo::write_unsynced(path_of(actor), actor.toJson()).has_value());
                if (actor.id() != old.back().id())
                    TEST_REQUIRE(rows.replace("Actors", { { "id", actor.id().to_string() }, { "type", "0" } }));
            }
            TEST_REQUIRE(FileIo::write_unsynced(path_of(old[0]), "damaged").has_value());
        }
        const auto readable = [&](ActorIndex &index) {
            return std::ranges::all_of(before_move, [&](const auto &actor) {
                const auto read = index.read_actor(actor.id(), ActorGetType::NoRequest);
                return actor.id() == old[0].id() ? !read.has_value()
                                                 : read.has_value() && read.value().id() == actor.id();
            });
        };
        {
            // Stopped before the move is over: what is left stays in the files
            ActorIndex index(nullptr);
            TEST_REQUIRE(readable(index));
        }
        TEST_REQUIRE(folders() > 100);
        for (int restart = 0; restart < 2; ++restart) {
            auto  node  = start();
            auto *index = node->actor_index();
            index->move_files();
            // Each account can be read all the time
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            do {
                TEST_REQUIRE(readable(*index));
            } while (folders() != 0 && std::chrono::steady_clock::now() < until);
            TEST_REQUIRE_EQ(folders(), 0);
            TEST_REQUIRE_EQ(index->records(), before_move.size());
            TEST_REQUIRE_EQ(index->read_all_actors_ids().size(), before_move.size());
            // The damaged one is taken again from a peer
            if (restart == 1) {
                TEST_REQUIRE(index->save_actor(old[0]).has_value());
                TEST_REQUIRE(index->read_actor(old[0].id(), ActorGetType::NoRequest).has_value());
                TEST_REQUIRE_EQ(index->records(), before_move.size());
            }
        }
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
