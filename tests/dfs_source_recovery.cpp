#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>

#include <boost/asio/post.hpp>

#include "chain/actor_index.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "dfs/legacy_catalog.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "test_support.h"

namespace {
    using namespace std::chrono_literals;

    class Source final : public SocketService {
    public:
        explicit Source(ExtraChain::Core::ExtraChainNode& node)
            : SocketService(*node.network())
            , node_(node) {
            identifier_ = std::string(64, 'f');
            activated_  = true;
        }

        std::atomic_uint          requests { 0 };
        std::atomic_uint          notifications { 0 };
        std::atomic_uint          probes { 0 };
        std::atomic_bool          available { false };
        std::atomic<std::int64_t> pending { 0 };
        Actor<KeyPrivate>         signer;
        std::mutex                frames_mutex;
        std::vector<MessageBody>  frames;
        std::set<std::string>     probed;

        std::vector<MessageBody> captured() {
            std::lock_guard lock(frames_mutex);
            return frames;
        }

        std::string protocol_string() const override {
            return "test";
        }
        Network::Protocol protocol() const override {
            return Network::Protocol::WebSocket;
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::uint16_t port() const override {
            return 0;
        }
        std::uint16_t server_port() const override {
            return 0;
        }
        void flush() override {
        }
        std::int64_t pending_bytes() const noexcept override {
            return pending.load();
        }

        void send_message(std::span<const std::uint8_t> data, Priority) override {
            constexpr std::size_t signature_bytes = 64;
            if (data.size() <= signature_bytes) {
                return;
            }
            const auto message = MessagePack::deserialize<MessageBody>(
                std::string(reinterpret_cast<const char*>(data.data()), data.size() - signature_bytes));
            if (!message.has_value()) {
                return;
            }
            if (message.value().message_type == MessageType::DfsFileFragment) {
                std::lock_guard lock(frames_mutex);
                frames.push_back(message.value());
                return;
            }
            if (message.value().message_type == MessageType::DfsFileExistNotification) {
                const auto state = MessagePack::deserialize<Dfs::Packets::FileState>(message.value().data);
                TEST_REQUIRE(state.has_value());
                if (state.value().file_id == std::string(64, 'b')
                    && state.value().state == Dfs::FileState::Ready) {
                    notifications.fetch_add(1);
                }
                return;
            }
            if (message.value().message_type == MessageType::DfsFileState
                && message.value().status == MessageStatus::Request) {
                if (const auto link = MessagePack::deserialize<Dfs::FileLink>(message.value().data);
                    link.has_value()) {
                    std::lock_guard lock(frames_mutex);
                    probed.insert(link.value().file_id);
                }
                probes.fetch_add(1);
                return;
            }
            if (message.value().message_type != MessageType::DfsFileRequest) {
                return;
            }
            const auto request = MessagePack::deserialize<Dfs::FileLinkFragment>(message.value().data);
            TEST_REQUIRE(request.has_value());
            requests.fetch_add(1);
            boost::asio::post(node_.serial_executor(),
                              [this,
                               self       = shared_from_this(),
                               node       = &node_,
                               link       = request.value().file_link,
                               source     = identifier_,
                               message_id = message.value().message_id,
                               ready      = available.load()] {
                                  const auto batch = captured();
                                  if (ready && !batch.empty()) {
                                      for (auto frame : batch) {
                                          frame.message_id             = message_id;
                                          frame.sender_id              = signer.id();
                                          frame.init_sender_id         = signer.id();
                                          frame.init_sender_identifier = source;
                                          const auto signature =
                                              signer.key()
                                                  .sign(ByteArray(frame.calculate_hash()).toBytes())
                                                  .value();
                                          const auto bytes = frame.serialize() + ByteArray(signature).toString();
                                          node->network()->message_received(bytes, "127.0.0.1", source);
                                          node->network()->message_received(bytes, "127.0.0.1", source);
                                      }
                                  } else if (ready) {
                                      node->dfs()
                                          ->download_manager()
                                          .file_fragment_achieved({ .owner_id        = link.owner_id,
                                                                    .file_id         = link.file_id,
                                                                    .data            = std::string(1024, 'x'),
                                                                    .offset          = 0,
                                                                    .current_size    = 1024,
                                                                    .fragment_number = 1,
                                                                    .full_amount_fragments = 1 },
                                                                  source,
                                                                  message_id);
                                  } else {
                                      Responder responder;
                                      responder.add_identifier(source);
                                      node->dfs()->network_response_file_state({ .owner_id = link.owner_id,
                                                                                 .file_id  = link.file_id,
                                                                                 .state = Dfs::FileState::Known },
                                                                               responder);
                                  }
                              });
        }

    private:
        ExtraChain::Core::ExtraChainNode& node_;
    };

    template <typename Predicate>
    bool wait_for(Predicate predicate) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!predicate() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        return predicate();
    }
} // namespace

class LoadManagerTestAccess {
public:
    static bool cooling_down(LoadManager& manager, const Dfs::FileLink& link) {
        auto locked = *manager.m_active_downloads_priority;
        auto item   = locked->find(link);
        return item != locked->end() && item->second.cooldown_until > std::chrono::system_clock::now();
    }

    static void expire_cooldown(LoadManager& manager, const Dfs::FileLink& link) {
        auto locked = *manager.m_active_downloads_priority;
        auto item   = locked->find(link);
        TEST_REQUIRE(item != locked->end());
        item->second.cooldown_until = std::chrono::system_clock::now() - 1s;
    }

    // Runs `use` on the transfer under its pool's lock; false when the link is in neither pool
    template <typename Use>
    static bool with_info(LoadManager& manager, const Dfs::FileLink& link, Use use) {
        for (auto* pool : { &manager.m_active_downloads_priority, &manager.m_active_downloads }) {
            auto locked = **pool;
            auto item   = locked->find(link);
            if (item != locked->end()) {
                use(item->second);
                return true;
            }
        }
        return false;
    }

    static bool waiting(LoadManager& manager, const Dfs::FileLink& link) {
        bool result = false;
        with_info(manager, link, [&](LoadInfo& info) {
            result = info.cooldown_until > std::chrono::system_clock::now();
        });
        return result;
    }

    static std::chrono::seconds wait_left(LoadManager& manager, const Dfs::FileLink& link) {
        auto result = 0s;
        with_info(manager, link, [&](LoadInfo& info) {
            result = std::chrono::duration_cast<std::chrono::seconds>(info.cooldown_until
                                                                      - std::chrono::system_clock::now());
        });
        return result;
    }

    // The state after a round in which every source refused, with `rounds` waits behind it: the next exhausted
    // round starts the next wait. Urgent, so that the vector gate of a busy test node does not hold the pass
    static void exhaust(LoadManager&         manager,
                        const Dfs::FileLink& link,
                        const std::string&   source,
                        int                  rounds,
                        int                  refresh_cycles = 1) {
        TEST_REQUIRE(with_info(manager, link, [&](LoadInfo& info) {
            info.identifier_list            = { { source, LoadInfo::Attempts { .counter = 3, .refused = true } } };
            info.identifier_storage_checker = { source };
            info.source_refresh_cycles      = refresh_cycles;
            info.cooldown_rounds            = rounds;
            info.cooldown_until             = {};
            info.forced                     = true;
        }));
    }

    static bool forced(LoadManager& manager, const Dfs::FileLink& link) {
        auto locked = *manager.m_active_downloads_priority;
        auto item   = locked->find(link);
        return item != locked->end() && item->second.forced;
    }

    static void kick(LoadManager& manager) {
        manager.kick();
    }

    static void save(LoadManager& manager) {
        manager.save_cooldowns();
    }
};

int main(int argc, char** argv) {
    TEST_REQUIRE(argc == 2);
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-dfs-source-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    node->account_controller()->create_profile("dfs-source", ActorType::User, owner);
    node->dfs()->set_mode(DfsMode::Full);
    auto        db = node->dfs()->get_db_instance();
    Dfs::DirRow row;
    row.owner_id      = owner.id();
    row.actor_id      = owner.id();
    row.file_id       = std::string(64, 'b');
    row.name          = "recovered-file";
    const bool batch  = std::string_view(argv[1]) == "batch";
    row.size          = batch ? 2 * Dfs::Basic::FRAGMENT_SIZE + 17 : 1024;
    row.last_modified = 500;
    row.state         = batch ? Dfs::FileState::Ready : Dfs::FileState::Known;
    row.type          = Dfs::FileType::File;
    const auto path   = Dfs::Path::file_path(owner.id(), row.file_id);
    TEST_REQUIRE(path.has_value());
    std::filesystem::create_directories(
        std::filesystem::path(Dfs::Path::filePath(owner.id(), row.file_id)).parent_path());
    {
        std::ofstream file(Dfs::Path::filePath(owner.id(), row.file_id), std::ios::binary);
        file << std::string(row.size, 'x');
    }
    row.hash                         = Utils::calculate_hash_file(path.value()).value();
    const bool notice_before_catalog = std::string_view(argv[1]) == "notice-before-catalog";
    if (notice_before_catalog) {
        Responder holder;
        holder.add_identifier(std::string(64, 'f'));
        node->dfs()->network_response_file_state({ .owner_id          = owner.id(),
                                                   .file_id           = row.file_id,
                                                   .state             = Dfs::FileState::Ready,
                                                   .hash              = row.hash,
                                                   .notify_neighbours = true },
                                                 holder);
        TEST_REQUIRE_EQ(node->dfs()->download_manager().active_downloads_size(), std::size_t(0));
        TEST_REQUIRE(!Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db, owner.id(), row.file_id).has_value());
    }
    auto stored = Utils::to_dbrow(row);
    stored.erase("prev_file_id");
    using namespace Dfs::Tables::DirsFile;
    TEST_REQUIRE(db->insert(TableNameActorsFiles, stored));
    const auto state = [&] {
        const auto current = ActorSpace::get_dir_row(db, owner.id(), row.file_id);
        TEST_REQUIRE(current.has_value());
        return current.value().state;
    };

    bool storage_progress = true;
    if (batch) {
        auto source = std::make_shared<Source>(*node);
        source->signer.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->save_actor(source->signer.to_public()).has_value());
        node->network()->connections()->insert(source);
        Responder request;
        request.add_identifier(source->identifier());
        request.set_message_id(std::string(15, 'a'));
        node->dfs()->download_manager().share_stored_file({ .file_link        = { .owner_id = owner.id(),
                                                                                  .file_id  = row.file_id },
                                                            .fragment_numbers = { 1, 2, 3 } },
                                                          request);
        TEST_REQUIRE(wait_for([&] {
            return source->captured().size() == 3;
        }));
        source->pending = 5 * 1024 * 1024;
        for (std::size_t index = 0; index < node->runtime_limits().storage_workers; ++index) {
            node->dfs()->download_manager().share_stored_file({ .file_link        = { .owner_id = owner.id(),
                                                                                      .file_id  = row.file_id },
                                                                .fragment_numbers = { 1 } },
                                                              request);
        }
        TEST_REQUIRE(wait_for([&] {
            return source->captured().size() == 3 + node->runtime_limits().storage_workers;
        }));
        auto probe      = std::make_shared<std::promise<void>>();
        auto progressed = probe->get_future();
        node->post_storage([probe] {
            probe->set_value();
        });
        storage_progress = progressed.wait_for(1s) == std::future_status::ready;
        source->pending  = 0;
        TEST_REQUIRE(progressed.wait_for(5s) == std::future_status::ready);
        std::filesystem::remove(path.value().native());
        ActorSpace::update_file_state(db, owner.id(), row.file_id, Dfs::FileState::Known);
        row.state         = Dfs::FileState::Known;
        source->available = true;
        node->dfs()->download_manager().add_to_queue(owner.id(), row, source->identifier());
        TEST_REQUIRE(wait_for([&] {
            return state() == Dfs::FileState::Ready;
        }));
        TEST_REQUIRE_EQ(source->requests.load(), 1U);
        TEST_REQUIRE_EQ(Utils::calculate_hash_file(path.value()).value(), row.hash);
        TEST_REQUIRE(wait_for([&] {
            return source->notifications.load() == 1;
        }));
        source->close_connection();
        node->network()->connections()->erase(source);
    } else if (std::string_view(argv[1]) == "metadata") {
        Responder                     holder;
        const Dfs::Packets::FileState forged { .owner_id = owner.id(),
                                               .file_id  = row.file_id,
                                               .state    = Dfs::FileState::Ready,
                                               .hash     = std::string(64, '0') };
        node->dfs()->network_response_file_state(forged, holder);
        holder.add_identifier(std::string(64, 'f'));
        node->dfs()->network_response_file_state(forged, holder);
        TEST_REQUIRE_EQ(node->dfs()->download_manager().active_downloads_size(), std::size_t(0));
        TEST_REQUIRE_EQ(ActorSpace::get_dir_row(db, owner.id(), row.file_id).value().hash, row.hash);
        node->dfs()->download_manager().add_to_queue(owner.id(), row, "");
        TEST_REQUIRE_EQ(state(), Dfs::FileState::Ready);
        ActorSpace::update_file_state(db, owner.id(), row.file_id, Dfs::FileState::Known);
        node->dfs()->sync("");
        TEST_REQUIRE(wait_for([&] {
            return state() == Dfs::FileState::Ready;
        }));
        ActorSpace::update_file_state(db, owner.id(), row.file_id, Dfs::FileState::Known);
        auto obsolete = row;
        obsolete.hash = std::string(64, '0');
        node->dfs()->completeDownloadedFile(owner.id(), obsolete);
        TEST_REQUIRE_EQ(state(), Dfs::FileState::Known);
        TEST_REQUIRE(node->dfs()->remove_stored_file(owner.id(), row.file_id).has_value());
        node->dfs()->completeDownloadedFile(owner.id(), row);
        TEST_REQUIRE_EQ(state(), Dfs::FileState::Removed);
        ActorSpace::update_file_state(db, owner.id(), row.file_id, Dfs::FileState::Known);
        TEST_REQUIRE_EQ(state(), Dfs::FileState::Removed);
        TEST_REQUIRE(!std::filesystem::exists(path.value().native()));

    } else if (std::string_view(argv[1]) == "restart") {
        // A process that stops after the catalog commit leaves only the Known row. Catalog
        // digests ignore the local state, so only the local file scan can request the payload.
        std::filesystem::remove(Dfs::Path::filePath(owner.id(), row.file_id));
        db.reset();
        node->cleanUp();
        node.reset();
        node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        TEST_REQUIRE(node->login("dfs-source").has_value());
        node->dfs()->set_mode(DfsMode::Full);
        db = node->dfs()->get_db_instance();
        TEST_REQUIRE_EQ(state(), Dfs::FileState::Known);
        auto source       = std::make_shared<Source>(*node);
        source->available = true;
        node->network()->connections()->insert(source);
        node->dfs()->sync(source->identifier());
        TEST_REQUIRE(wait_for([&] {
            return source->requests.load() > 0;
        }));
        TEST_REQUIRE(wait_for([&] {
            return state() == Dfs::FileState::Ready;
        }));
        TEST_REQUIRE_EQ(Utils::calculate_hash_file(path.value()).value(), row.hash);
        source->close_connection();
        node->network()->connections()->erase(source);
    } else if (std::string_view(argv[1]) == "hopeless") {
        // Content that no peer has: the second round in which every source refused starts a wait, and each wait
        // is twice the one before, past the old minute up to 32 minutes. A peer that has the content ends it
        std::filesystem::remove(Dfs::Path::filePath(owner.id(), row.file_id));
        auto&               manager = node->dfs()->download_manager();
        const Dfs::FileLink link { .owner_id = owner.id(), .file_id = row.file_id };
        auto                source = std::make_shared<Source>(*node);
        node->network()->connections()->insert(source);
        manager.add_to_queue(owner.id(), row, source->identifier());
        const auto wait_long = [&](auto predicate) {
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            while (!predicate() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(10ms);
            }
            return predicate();
        };
        // A first round in which every source said it cannot serve the file is not asked again at once. The
        // request of the queued file goes first, if the pass sends it, so that it does not land after the count
        wait_for([&] {
            return source->requests.load() > 0;
        });
        const auto asked = source->requests.load();
        LoadManagerTestAccess::exhaust(manager, link, source->identifier(), 0, 0);
        LoadManagerTestAccess::kick(manager);
        TEST_REQUIRE(wait_long([&] {
            return LoadManagerTestAccess::waiting(manager, link);
        }));
        TEST_REQUIRE_EQ(source->requests.load(), asked);
        for (const auto [rounds, at_least, at_most] : { std::tuple { 0, 25s, 30s },
                                                        std::tuple { 3, 200s, 240s },
                                                        std::tuple { 6, 1800s, 1920s },
                                                        std::tuple { 7, 1800s, 1920s } }) {
            LoadManagerTestAccess::exhaust(manager, link, source->identifier(), rounds);
            LoadManagerTestAccess::kick(manager);
            TEST_REQUIRE(wait_long([&] {
                return LoadManagerTestAccess::waiting(manager, link);
            }));
            const auto left = LoadManagerTestAccess::wait_left(manager, link);
            std::printf("DFS wait after %d waits: %llds\n", rounds, static_cast<long long>(left.count()));
            std::fflush(stdout);
            TEST_REQUIRE(left >= at_least && left <= at_most);
        }
        // A sync leaves the waiting file to its wait: four clients syncing with a validator at once asked it about
        // 7 600 such files every two minutes
        {
            std::lock_guard lock(source->frames_mutex);
            source->probed.clear();
        }
        node->dfs()->sync(source->identifier());
        std::atomic_bool synced { false };
        node->post_storage([&] {
            synced = true;
        });
        TEST_REQUIRE(wait_for([&] {
            return synced.load();
        }));
        std::this_thread::sleep_for(200ms);
        {
            std::lock_guard lock(source->frames_mutex);
            std::printf("DFS waiting file asked by a sync: %d\n",
                        static_cast<int>(source->probed.contains(row.file_id)));
            std::fflush(stdout);
            TEST_REQUIRE(!source->probed.contains(row.file_id));
        }
        source->available = true;
        Responder responder;
        responder.add_identifier(source->identifier());
        node->dfs()->network_response_file_state({ .owner_id = owner.id(),
                                                   .file_id  = row.file_id,
                                                   .state    = Dfs::FileState::Ready,
                                                   .hash     = row.hash },
                                                 responder);
        TEST_REQUIRE(wait_long([&] {
            return state() == Dfs::FileState::Ready;
        }));
        source->close_connection();
        node->network()->connections()->erase(source);
    } else if (std::string_view(argv[1]) == "reprobe") {
        // A storage write holds the file's write lock and then reads the download pool.
        // The scheduler must not wait for that write lock while it holds the pool, which
        // it did when a cooldown ended and it asked the network for the file again.
        std::filesystem::remove(Dfs::Path::filePath(owner.id(), row.file_id));
        auto&                manager = node->dfs()->download_manager();
        const Dfs::FileLink link { .owner_id = owner.id(), .file_id = row.file_id };
        manager.add_to_queue(owner.id(), row, "");
        TEST_REQUIRE(wait_for([&] {
            return LoadManagerTestAccess::cooling_down(manager, link);
        }));
        {
            auto write_lock = manager.lock_file(link);
            LoadManagerTestAccess::expire_cooldown(manager, link);
            LoadManagerTestAccess::kick(manager);
            std::this_thread::sleep_for(300ms);
            auto pool_read = std::async(std::launch::async, [&] {
                return manager.is_downloading(link);
            });
            if (pool_read.wait_for(5s) != std::future_status::ready) {
                std::printf("DFS scheduler deadlocked on the file write lock\n");
                std::fflush(stdout);
                std::_Exit(1);
            }
        }
        // The probe itself still happens once the write lock is free, and a probe leaves the file as urgent as
        // it was.
        auto source = std::make_shared<Source>(*node);
        node->network()->connections()->insert(source);
        LoadManagerTestAccess::expire_cooldown(manager, link);
        LoadManagerTestAccess::kick(manager);
        TEST_REQUIRE(wait_for([&] {
            return source->probes.load() > 0;
        }));
        TEST_REQUIRE(!LoadManagerTestAccess::forced(manager, link));
        source->close_connection();
        node->network()->connections()->erase(source);
    } else if (std::string_view(argv[1]) == "background") {
        // Content that no peer has: 2538 such files of one node came back together every 128 min, 21 000 refusals
        // in a burst. A background file waits up to 8.5 hours, each at its own time; an urgent one up to 32 min
        int  urgent_rounds = 0;
        auto urgent        = 0s;
        for (int round = 0; round < 16; ++round) {
            urgent = LoadManager::exhausted_wait(urgent_rounds, true, 12345);
        }
        TEST_REQUIRE(urgent == 1920s);
        std::set<long long> waits;
        for (std::size_t file = 0; file < 64; ++file) {
            int  rounds = 0;
            auto wait   = 0s;
            for (int round = 0; round < 16; ++round) {
                wait = LoadManager::exhausted_wait(rounds, false, file * 977);
            }
            if (file == 0) {
                std::printf("DFS background wait: %llds\n", static_cast<long long>(wait.count()));
                std::fflush(stdout);
            }
            TEST_REQUIRE(wait >= 30720s && wait <= 38400s);
            waits.insert(wait.count());
        }
        TEST_REQUIRE(waits.size() > 32);
    } else if (std::string_view(argv[1]) == "restart-wait") {
        // A restart forgot the waits of content that no peer had: 2538 such files of one node were asked again from
        // 30 s up, 117 000 refusals in the first hour. The waits are kept, and those already over come back spread
        const auto now = std::chrono::system_clock::now();
        const auto ms  = [](std::chrono::system_clock::time_point point) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(point.time_since_epoch()).count();
        };
        const Dfs::FileLink link { .owner_id = owner.id(), .file_id = row.file_id };
        const Dfs::FileLink other { .owner_id = owner.id(), .file_id = std::string(64, 'd') };
        const std::unordered_map<Dfs::FileLink, LoadManager::SavedCooldown> saved {
            { link, { .rounds = 9, .until_ms = ms(now + 1h) } },
            { other, { .rounds = 11, .until_ms = ms(now - 1h) } },
        };
        const std::filesystem::path file = std::filesystem::path(Dfs::Basic::DFS_FOLDER) / "load-cooldowns.txt";
        TEST_REQUIRE(LoadManager::write_cooldowns(file, saved));
        const auto read = LoadManager::read_cooldowns(file);
        TEST_REQUIRE(read.size() == 2 && read.at(link).rounds == 9 && read.at(other).until_ms == ms(now - 1h));
        const auto over = LoadManager::restored_until(read.at(other), 128, now);
        TEST_REQUIRE(over >= now + 14min && over <= now + 16min);
        TEST_REQUIRE(LoadManager::restored_until(read.at(link), 128, now) >= now + 59min);
        std::filesystem::remove(Dfs::Path::filePath(owner.id(), row.file_id));
        auto& manager = node->dfs()->download_manager();
        auto  source  = std::make_shared<Source>(*node);
        node->network()->connections()->insert(source);
        manager.add_to_queue(owner.id(), row, source->identifier());
        TEST_REQUIRE(wait_for([&] {
            return LoadManagerTestAccess::waiting(manager, link);
        }));
        const auto left = LoadManagerTestAccess::wait_left(manager, link);
        std::printf("DFS restored wait: %llds\n", static_cast<long long>(left.count()));
        std::fflush(stdout);
        TEST_REQUIRE(left >= 3500s && left <= 3600s);
        std::this_thread::sleep_for(300ms);
        TEST_REQUIRE_EQ(source->requests.load(), 0u);
        // The long waits of the pools are written down, with those not queued yet
        LoadManagerTestAccess::save(manager);
        const auto kept = LoadManager::read_cooldowns(file);
        TEST_REQUIRE(kept.contains(link) && kept.at(link).rounds == 9 && kept.contains(other));
        source->close_connection();
        node->network()->connections()->erase(source);
    } else if (std::string_view(argv[1]) == "legacy") {
        // A Ready vector of the old network carries the hash of the template its owner signed, not of its rows.
        // Every sync queued it again and asked the neighbours for it: 254 such files, ~8 000 requests an hour
        auto schema = Dfs::CollectionTemplate::create("legacy_rows").value();
        schema.use_id().add_fields({ Dfs::Field::String("payload").not_null() });
        const auto stored = node->dfs()->store_template(owner.id(), schema).value();
        const auto vector =
            node->dfs()->store_vector(owner.id(), owner.id(), "legacy_rows", owner.id(), stored.file_id).value();
        TEST_REQUIRE(db->update(TableNameActorsFiles,
                                { { "hash", std::string(64, 'c') },
                                  { "metadata_revision", "0" },
                                  { "template_hash", "" } },
                                { { "owner_id", owner.id().to_string() }, { "file_id", vector.file_id } }));
        const auto legacy = ActorSpace::get_dir_row(db, owner.id(), vector.file_id);
        TEST_REQUIRE(legacy.has_value() && Dfs::legacy_catalog_row(legacy.value()));
        TEST_REQUIRE(legacy.value().state == Dfs::FileState::Ready && legacy.value().hash == std::string(64, 'c'));
        auto& manager = node->dfs()->download_manager();
        manager.add_to_queue(owner.id(), legacy.value(), "");
        const bool queued = manager.is_downloading({ .owner_id = owner.id(), .file_id = vector.file_id });
        // A sync with a peer looks over every Ready row: the known file of this test is asked, the vector is not
        auto source = std::make_shared<Source>(*node);
        node->network()->connections()->insert(source);
        node->dfs()->sync(source->identifier());
        TEST_REQUIRE(wait_for([&] {
            std::lock_guard lock(source->frames_mutex);
            return source->probed.contains(row.file_id);
        }));
        std::atomic_bool looked { false };
        node->post_storage([&] {
            looked = true;
        });
        TEST_REQUIRE(wait_for([&] {
            return looked.load();
        }));
        bool asked = false;
        {
            std::lock_guard lock(source->frames_mutex);
            asked = source->probed.contains(vector.file_id);
        }
        std::printf("DFS legacy vector: queued %d, asked %d\n", queued, asked);
        std::fflush(stdout);
        TEST_REQUIRE(!queued && !asked);
        source->close_connection();
        node->network()->connections()->erase(source);
    } else {
        const bool plain_completion = std::string_view(argv[1]) == "completion";
        TEST_REQUIRE(plain_completion || notice_before_catalog || std::string_view(argv[1]) == "backoff");
        std::filesystem::remove(Dfs::Path::filePath(owner.id(), row.file_id));
        auto source       = std::make_shared<Source>(*node);
        source->available = notice_before_catalog;
        node->network()->connections()->insert(source);
        node->dfs()->download_manager().add_to_queue(owner.id(), row, source->identifier());
        TEST_REQUIRE(wait_for([&] {
            return source->requests.load() > 0;
        }));
        std::this_thread::sleep_for(250ms);
        std::printf("DFS refused-source requests in 250ms: %u\n", source->requests.load());
        std::fflush(stdout);
        TEST_REQUIRE(source->requests.load() <= 3);
        Responder responder;
        responder.add_identifier(source->identifier());
        if (!notice_before_catalog) {
            source->available = true;
            node->dfs()->network_response_file_state({ .owner_id          = owner.id(),
                                                       .file_id           = row.file_id,
                                                       .state             = Dfs::FileState::Ready,
                                                       .hash              = row.hash,
                                                       .notify_neighbours = !plain_completion },
                                                     responder);
        }
        TEST_REQUIRE(wait_for([&] {
            return state() == Dfs::FileState::Ready;
        }));
        TEST_REQUIRE(node->dfs()->is_file_already_downloaded(owner.id(), row.file_id, row.hash));
        TEST_REQUIRE(wait_for([&] {
            return source->notifications.load() == 1;
        }));
        node->dfs()->network_response_file_state({ .owner_id = owner.id(),
                                                   .file_id  = row.file_id,
                                                   .state    = Dfs::FileState::Ready,
                                                   .hash     = row.hash },
                                                 responder);
        std::this_thread::sleep_for(50ms);
        TEST_REQUIRE_EQ(source->notifications.load(), 1U);
        source->close_connection();
        node->network()->connections()->erase(source);
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    TEST_REQUIRE(storage_progress);
}
