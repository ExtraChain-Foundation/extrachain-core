/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

#include "extrachain_global.h"

#include "chain/actor.h"
#include "chain/actor_filter.h"
#include "core/extrachain_node.h"
#include "runtime/event.h"
#include "utils/db_connector.h"
#include "utils/exc_utils.h"

namespace ExtraChain::Core {
    class ExtraChainNode;
}
class Responder;

enum class ActorIndexError {
    Unknown,
    NoActor,
    ZeroActor
};

enum class ActorSaveError {
    Undefined,
    NotExists,
    AlreadyExists,
    NotOpened
};

enum class ActorGetType {
    NoRequest,
    Request
};

/**
 * @brief Actors that stored in chain
 */
class EXTRACHAIN_EXPORT ActorIndex {
private:
    ExtraChain::Core::ExtraChainNode *node;

    const std::string folder_path_      = fmt::format("{}/", ChainConst::ACTORS_FOLDER);
    const int16_t     SECTION_NAME_SIZE = 2;

    // Each account was a file of 200 bytes: 41 thousand of them took 175 MB of the disk, and to write them held
    // the first balance of a new Windows client for 80 seconds
    mutable DbConnector database_ { folder_path_ + "actors" };
    // Files of an earlier version that are not in the database yet
    std::atomic_bool files_left_ = false;
    std::atomic_bool stopped_    = false;

    std::uint64_t records_ = 0;
    std::mutex    network_id_mutex_;
    ActorId       network_id_;

    ActorSynchronizer synch_;
    std::uint64_t     synch_count_     = 0;
    std::atomic_bool  sync_first_done_ = false;
    // The peers this node asked for their actors, and the peers that take a list from it now
    std::map<std::string, std::chrono::steady_clock::time_point> asked_peers_;
    struct Transfers {
        std::mutex            mutex;
        std::set<std::string> peers;
    };
    std::shared_ptr<Transfers> transfers_ = std::make_shared<Transfers>();

    // Own accounts that no peer has sent back yet. They stay out of the comparison of the lists, so that a peer
    // that knows them sends them
    std::set<ActorId>                                    unseen_own_actors_;
    std::optional<std::chrono::steady_clock::time_point> own_actors_told_;
    std::filesystem::path                                unseen_own_actors_path() const;
    void                                                 save_unseen_own_actors() const;
    void                                                 see_own_actors(const std::vector<ActorId> &ids);
    void                                                 tell_unseen_own_actors();

    // One peer feeds the sync at a time: it stays the source while its batches keep coming
    std::recursive_mutex                  sync_mutex_;
    std::chrono::steady_clock::time_point sync_quiet_after_ {};
    std::chrono::steady_clock::time_point last_sync_request_ {};
    std::size_t                           sync_peer_rotation_ = 0;
    std::size_t                           round_batches_      = 0;
    std::uint64_t                         round_saved_        = 0;
    // The indexed ids in id order: a state commitment reads them at every height, 41 thousand rows took 80 ms
    std::mutex                                  all_ids_mutex_;
    std::shared_ptr<const std::vector<ActorId>> all_ids_;
    void                                        forget_all_ids();

    struct ActorBatches;
    void send_actor_batches(std::shared_ptr<ActorBatches> batches);

public:
    /**
     * @brief ActorIndex
     */
    explicit ActorIndex(ExtraChain::Core::ExtraChainNode *node);
    /**
     * @brief ~ActorIndex
     */
    ~ActorIndex() = default;

private:
    struct Stored {
        bool        indexed = false;
        std::string data;
    };
    Stored                find(const ActorId &id) const;
    std::filesystem::path file_path(const ActorId &id) const;
    // Writes the row of an account unless a readable one is here
    std::expected<void, ActorSaveError> store(const Actor<KeyPublic> &actor);
    void                                send_get_actor_message(const ActorId &actorId);
    std::expected<void, ActorSaveError> write_actor(const Actor<KeyPublic> &actor);
    // Takes one folder of files into the database. False when none is left
    bool move_folder();

public:
    ActorId network_id();

    /**
     * @brief Check actor with actorId exist
     * @param actorId
     * @return resultCode, true - exist, false - none
     */
    bool exists(const ActorId &actor_id);

    /**
     * @brief Read actor from local storage
     * @param id - actor's id
     * @return Found actor, or empty actor (if not found)
     */
    Actor<KeyPublic> read_actor_old(const ActorId &id);

    std::expected<Actor<KeyPublic>, ActorIndexError> read_actor(const ActorId &id,
                                                                ActorGetType   get_type = ActorGetType::Request);

    /**
     * @brief read_by_id
     * @param id
     * @return
     */
    std::string read_by_id(const ActorId &id) const;

    std::size_t records() const;
    std::string folder_path() const;
    // Moves the files of an earlier version into the database, folder by folder in the background
    void        move_files();
    void        stop();
    void        set_network_id(const ActorId &value);

    /**
     * @brief Serializes an actor and make a file in fs.
     * @param actor
     * @return resultCode, 0 - actor is saved
     */
    std::expected<void, ActorSaveError> store_new_actor(const Actor<KeyPublic> &actor);

    std::expected<void, ActorSaveError> network_store_new_actor(const Actor<KeyPublic> &actor);
    std::expected<void, ActorSaveError> save_actor(const Actor<KeyPublic> &actor);
    // Writes a received batch in one transaction and returns how many of its actors were new
    std::expected<std::size_t, ActorSaveError> save_actor_batch(const std::vector<Actor<KeyPublic>> &actors);
    std::vector<ActorId>                read_all_actors_ids();
    // The same ids without a copy: a new actor makes a new list, and the one given out stays as it was
    std::shared_ptr<const std::vector<ActorId>> sorted_actor_ids();
    bool                                        is_prepare();

    void network_actors_request(const std::set<ActorId> &actors, const Responder &responder);
    // Returns whether the list was an answer to this node and is stored
    bool network_actors_response(const std::vector<Actor<KeyPublic>> &actors, const std::string &peer);

    // Keeps an account of this client. The network hears of it once: when it is made, or later if the list of a
    // peer does not have it. Its wallets went to each peer at each connection before
    std::expected<void, ActorSaveError> keep_own_actor(const Actor<KeyPublic> &actor);

    void network_actor_request(const ActorId &actorId, const Responder &responder);

    void request_actors_hash(const Responder &responder);
    // Asks this peer unless another one is already sending; the first sync goes on from the next peer if it stalls
    void request_actors_from(const Responder &responder);
    void continue_sync();
    // How many actors a peer holds: the first sync is done once this node has about as many
    void note_network_count(std::uint64_t count);
    void network_actors_hash_request(std::uint64_t               count,
                                     const std::vector<uint8_t> &bits,
                                     const Responder            &responder);

    ExtraChain::Core::Event<ActorId>  &new_actor_saved_event();
    ExtraChain::Core::Event<ActorId>  &actor_saved_event();
    ExtraChain::Core::Event<>         &first_sync_started_event();
    ExtraChain::Core::Event<>         &first_sync_ended_event();
    ExtraChain::Core::Event<int, int> &first_sync_progress_event();

private:
    ExtraChain::Core::Event<ActorId>  new_actor_saved_event_;
    ExtraChain::Core::Event<ActorId>  actor_saved_event_;
    ExtraChain::Core::Event<>         first_sync_started_event_;
    ExtraChain::Core::Event<>         first_sync_ended_event_;
    ExtraChain::Core::Event<int, int> first_sync_progress_event_;
};
