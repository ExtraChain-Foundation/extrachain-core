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

#include "chain/actor_index.h"

#include <memory>
#include <thread>

#include <boost/asio/steady_timer.hpp>

#include "network/network_service.h"
#include "utils/file_io.h"

ActorId ActorIndex::network_id() {
    std::lock_guard lock(network_id_mutex_);
    return network_id_;
}

ActorIndex::ActorIndex(ExtraChain::Core::ExtraChainNode *node)
    : node(node) {
    bool isDbOpen   = database_.open();
    bool isDbCreate = database_.create_table(Config::DataStorage::actorsTableCreate);
    if (isDbCreate && !database_.column_type(Config::DataStorage::actorsTable, "data").has_value()) {
        isDbCreate = database_.query("ALTER TABLE Actors ADD COLUMN data TEXT");
    }

    if (!isDbOpen || !isDbCreate) {
        eFatal("db for actors (open: {}, create: {})", isDbOpen, isDbCreate);
    }
    // An account that a power loss takes is asked for again
    static_cast<void>(database_.select("PRAGMA journal_mode=WAL"));
    static_cast<void>(database_.query("PRAGMA synchronous=NORMAL"));

    records_ = database_.count("Actors");
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(folder_path_, error)) {
        files_left_ = files_left_ || entry.is_directory(error);
    }
    eLog("[ActorIndex] Count: {}{}", records_, files_left_ ? ", files of an earlier version are here" : "");

    if (const auto unseen = FileIo::read_all(unseen_own_actors_path()); unseen.has_value()) {
        unseen_own_actors_ =
            MessagePack::deserialize<std::set<ActorId>>(unseen.value()).value_or(std::set<ActorId> {});
    }
    if (records_ > 0) {
        auto ids = read_all_actors_ids();
        std::erase_if(ids, [this](const ActorId &id) {
            return unseen_own_actors_.contains(id);
        });
        synch_.set_actors(ids);
    }
}

ExtraChain::Core::Event<ActorId> &ActorIndex::new_actor_saved_event() {
    return new_actor_saved_event_;
}

ExtraChain::Core::Event<ActorId> &ActorIndex::actor_saved_event() {
    return actor_saved_event_;
}

ExtraChain::Core::Event<> &ActorIndex::first_sync_started_event() {
    return first_sync_started_event_;
}

ExtraChain::Core::Event<> &ActorIndex::first_sync_ended_event() {
    return first_sync_ended_event_;
}

ExtraChain::Core::Event<int, int> &ActorIndex::first_sync_progress_event() {
    return first_sync_progress_event_;
}

Actor<KeyPublic> ActorIndex::read_actor_old(const ActorId &id) {
    if (id.is_zero()) {
        eWarning("[ActorIndex] Error: try get actor with id: {}", id);
        return Actor<KeyPublic>();
    }

    const auto serialized_actor = this->read_by_id(id);
    if (!serialized_actor.empty()) {
        auto actor = Actor<KeyPublic>::fromJson(serialized_actor);
        return actor;
    } else {
        this->send_get_actor_message(id);
        eWarning("[ActorIndex] There no actor with id: {}", id);
        return Actor<KeyPublic>();
    }
}

std::expected<Actor<KeyPublic>, ActorIndexError> ActorIndex::read_actor(const ActorId &id, ActorGetType get_type) {
    if (id.is_zero()) {
        eWarning("[ActorIndex] Error: try get actor with id: {}", id);
        return std::unexpected(ActorIndexError::ZeroActor);
    }

    std::string serialized_actor = this->read_by_id(id);
    auto actor = serialized_actor.empty() ? Actor<KeyPublic>() : Actor<KeyPublic>::fromJson(serialized_actor);
    // A record that cannot be read is no actor: returned as an empty one, it failed every signature of the account
    if (!actor.empty()) {
        return actor;
    } else {
        if (get_type == ActorGetType::Request) {
            this->send_get_actor_message(id);
        }

        // eWarning("[ActorIndex] There no actor with id: {}", id);
        return std::unexpected(ActorIndexError::NoActor);
    }
}

void ActorIndex::network_actor_request(const ActorId &actorId, const Responder &responder) {
    // receive id
    // create response message
    if (actorId.is_zero())
        eFatal("handleGetActor: empty actor");

    auto actor_result = this->read_actor(actorId, ActorGetType::NoRequest);
    if (!actor_result.has_value()) {
        return;
    }

    auto actor = actor_result.value();
    if (!actor.empty()) {
        responder.send_response(actor, MessageType::Actor, SendMode::Focused, MessageStatus::Response);
    } else {
        this->send_get_actor_message(actorId);
    }
}

void ActorIndex::network_actors_request(const std::set<ActorId> &actors, const Responder &responder) {
    std::vector<Actor<KeyPublic>> req_actors;

    for (const auto &actor_id : actors) {
        auto actor_result = this->read_actor(actor_id, ActorGetType::NoRequest);
        if (!actor_result.has_value()) {
            continue;
        }

        req_actors.push_back(actor_result.value());
    }

    if (req_actors.empty()) {
        return;
    }

    responder.send_response(req_actors, MessageType::Actors, SendMode::Neighbours, MessageStatus::Response);
}

namespace {
    // A peer stays the source of the sync while its batches keep coming this often
    constexpr auto ActorSyncQuiet = std::chrono::seconds(20);
    // Once synchronized, the lists are compared with a peer now and then; new wallets come by broadcast meanwhile
    constexpr auto ActorReconcileInterval = std::chrono::minutes(10);
    // A burst of hundreds of batches overflowed the peer's outbound queue, and the overflow was dropped
    constexpr std::size_t ActorSendQueueLimit = 32;
    constexpr std::size_t ActorBatchSize      = 100;
    constexpr auto        ActorSendDeadline   = std::chrono::minutes(10);
    // More than a peer sends in one answer
    constexpr std::size_t MaximumActorAnswer = 2 * ActorBatchSize;
    // One list a peer at a time: each holds a copy of all ids while the peer's queue is full
    constexpr std::size_t MaximumActorTransfers = 16;
} // namespace

struct ActorIndex::ActorBatches {
    Responder                             responder;
    std::vector<ActorId>                  ids;
    std::size_t                           next = 0;
    std::chrono::steady_clock::time_point deadline;
    std::shared_ptr<void>                 slot;
};

// The first sync kept the received actors in memory and wrote them only once the whole list was in: a lost batch
// left a client short for good, and a restart lost the rest. A phone stayed at half of the list. Each batch is
// written as it comes now.
bool ActorIndex::network_actors_response(const std::vector<Actor<KeyPublic>> &actors, const std::string &peer) {
    std::lock_guard lock(sync_mutex_);
    const auto      now   = std::chrono::steady_clock::now();
    const auto      asked = asked_peers_.find(peer);
    // A list that nobody asked for: one frame could name a million accounts and hold the network for hours
    if (asked == asked_peers_.end() || now - asked->second > ActorSendDeadline
        || actors.size() > MaximumActorAnswer) {
        eLog("[ActorIndex] A list of {} actors from {} was not asked for: ignored",
             actors.size(),
             peer.substr(0, 8));
        return false;
    }
    sync_quiet_after_ = now + ActorSyncQuiet;
    if (sync_first_done_) {
        const auto saved = save_actor_batch(actors);
        if (!saved.has_value()) {
            eWarning("[ActorIndex] Cannot save an actor batch: error {}", static_cast<int>(saved.error()));
        }
        return saved.has_value();
    }
    // A node with no more actors than this one answers with nothing: the first sync is over unless a peer told of
    // more, and then the next node is asked. Counted as a batch, it ended the sync of a client behind the network
    if (actors.empty()) {
        if (synch_count_ <= records_ + 15) {
            sync_first_done_ = true;
            eLog("[ActorIndex] First sync done: {} actors, the node had nothing more", records_);
            node->account_controller()->dogenerate();
            first_sync_ended_event_.publish();
        }
        return true;
    }
    const auto saved = save_actor_batch(actors);
    if (!saved.has_value()) {
        eWarning("[ActorIndex] Cannot save an actor batch: error {}", static_cast<int>(saved.error()));
        return false;
    }
    ++round_batches_;
    round_saved_ += saved.value();
    // Before a peer says how many there are, the first hundred looked like the whole list
    if (synch_count_ != 0 && synch_count_ <= records_ + 15) {
        sync_first_done_ = true;
        eLog("[ActorIndex] First sync done: {} actors, peers hold {}", records_, synch_count_);
        node->account_controller()->dogenerate();
        first_sync_ended_event_.publish();
    }
    return true;
}

std::filesystem::path ActorIndex::unseen_own_actors_path() const {
    return std::filesystem::path(folder_path_) / "own-unseen.msgpack";
}

void ActorIndex::save_unseen_own_actors() const {
    if (unseen_own_actors_.empty()) {
        std::error_code error;
        std::filesystem::remove(unseen_own_actors_path(), error);
        return;
    }
    if (!FileIo::write_atomic(unseen_own_actors_path(), MessagePack::serialize(unseen_own_actors_)).has_value()) {
        eWarning("[ActorIndex] The accounts that the network has not confirmed are not written");
    }
}

void ActorIndex::see_own_actors(const std::vector<ActorId> &ids) {
    std::vector<ActorId> seen;
    for (const auto &id : ids) {
        if (unseen_own_actors_.erase(id) != 0) {
            seen.push_back(id);
        }
    }
    if (!seen.empty()) {
        synch_.apply_received_ids(seen);
        save_unseen_own_actors();
        eLog("[ActorIndex] The network knows {} accounts of this node", seen.size());
    }
}

std::expected<void, ActorSaveError> ActorIndex::keep_own_actor(const Actor<KeyPublic> &actor) {
    std::lock_guard lock(sync_mutex_);
    if (!actor.has_valid_id()) {
        return std::unexpected(ActorSaveError::Undefined);
    }
    // One that is here already came from the network
    if (exists(actor.id())) {
        return std::unexpected(ActorSaveError::AlreadyExists);
    }
    // Written first: an account lost between the two would never be told of
    if (unseen_own_actors_.insert(actor.id()).second) {
        save_unseen_own_actors();
    }
    return write_actor(actor);
}

// A restored account comes back in the list of the first peer, and only one that did not is told of
void ActorIndex::tell_unseen_own_actors() {
    std::vector<Actor<KeyPublic>> actors;
    {
        std::lock_guard lock(sync_mutex_);
        const auto      now = std::chrono::steady_clock::now();
        if (unseen_own_actors_.empty() || !sync_first_done_ || now < sync_quiet_after_
            || (own_actors_told_.has_value() && now - own_actors_told_.value() < ActorReconcileInterval)
            || !node->network()->is_active_connection_exists()) {
            return;
        }
        own_actors_told_ = now;
        for (const auto &id : unseen_own_actors_) {
            if (const auto actor = read_actor(id, ActorGetType::NoRequest); actor.has_value()) {
                actors.push_back(actor.value());
            }
        }
    }
    for (const auto &actor : actors) {
        node->network()->send_broadcast(actor, MessageType::NewActor);
    }
}

void ActorIndex::request_actors_hash(const Responder &responder) {
    std::vector<uint8_t> sync_request;
    std::uint64_t        records = 0;
    {
        std::lock_guard lock(sync_mutex_);
        sync_request = synch_.create_sync_request();
        records      = records_;
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(asked_peers_, [now](const auto &asked) {
            return now - asked.second > ActorSendDeadline;
        });
        for (const auto &identifier : responder.identifiers()) {
            asked_peers_.insert_or_assign(identifier, now);
        }
        if (!sync_first_done_) {
            first_sync_started_event_.publish();
        }
    }

    responder.with_new_message_id().send_response(std::pair { records, sync_request },
                                                  MessageType::ActorsHash,
                                                  SendMode::Focused,
                                                  MessageStatus::Request);
}

// Three peers each sent the whole list at once on a phone's start, and their queues dropped most of it
void ActorIndex::request_actors_from(const Responder &responder) {
    {
        std::lock_guard lock(sync_mutex_);
        const auto      now = std::chrono::steady_clock::now();
        if (now < sync_quiet_after_) {
            return;
        }
        sync_quiet_after_  = now + ActorSyncQuiet;
        last_sync_request_ = now;
        round_batches_     = 0;
        round_saved_       = 0;
    }
    request_actors_hash(responder);
}

void ActorIndex::continue_sync() {
    tell_unseen_own_actors();
    std::string peer;
    {
        std::lock_guard lock(sync_mutex_);
        const auto      now = std::chrono::steady_clock::now();
        if (now < sync_quiet_after_ || (sync_first_done_ && now - last_sync_request_ < ActorReconcileInterval)) {
            return;
        }
        // A peer that sent its whole difference without one new actor has nothing more for this node, and neither
        // would the next: asking on sent the full list round and round. A peer that sent nothing is skipped
        if (!sync_first_done_ && round_batches_ != 0 && round_saved_ == 0) {
            sync_first_done_ = true;
            eLog("[ActorIndex] First sync ends at {} actors: the last peer had nothing new (peers hold {})",
                 records_,
                 synch_count_);
            node->account_controller()->dogenerate();
            first_sync_ended_event_.publish();
            return;
        }
        const auto peers = node->network()->active_full_peer_identifiers();
        if (peers.empty()) {
            return;
        }
        peer = peers[sync_peer_rotation_++ % peers.size()];
    }
    Responder responder(node->network());
    responder.add_identifier(peer);
    request_actors_from(responder);
}

void ActorIndex::note_network_count(std::uint64_t count) {
    std::lock_guard lock(sync_mutex_);
    synch_count_ = std::max(synch_count_, count);
}

void ActorIndex::network_actors_hash_request(std::uint64_t               count,
                                             const std::vector<uint8_t> &bits,
                                             const Responder            &responder) {
    std::vector<ActorId>  actor_ids;
    bool                  holds_all = false;
    std::shared_ptr<void> slot;
    {
        std::lock_guard lock(sync_mutex_);
        if (!responder.identifiers().empty()) {
            const auto peer = *responder.identifiers().begin();
            {
                std::lock_guard transfers(transfers_->mutex);
                if (transfers_->peers.size() >= MaximumActorTransfers || !transfers_->peers.insert(peer).second) {
                    return;
                }
            }
            slot = std::shared_ptr<void>(nullptr, [transfers = transfers_, peer](void *) {
                std::lock_guard lock(transfers->mutex);
                transfers->peers.erase(peer);
            });
        }
        synch_count_ = std::max(synch_count_, count);
        if (records_ + 1 >= count) {
            if (!sync_first_done_) {
                first_sync_ended_event_.publish();
            }

            sync_first_done_ = true;
            node->account_controller()->dogenerate();
        }
        holds_all = count >= records_ && count <= records_ + 15;
        // A peer that holds more actors learns nothing from this node: a phone sent each node its whole list on
        // every start
        if (count > records_) {
            eLog("[ActorIndex] Peer holds {} actors, this node {}: nothing to send", count, records_);
        } else {
            actor_ids = synch_.process_sync_request(bits);
            eLog("[ActorIndex] Diff size: {}, need: {}, local: {}", actor_ids.size(), count, records_);
        }
    }

    if (responder.identifiers().empty()) {
        return;
    }
    // A peer with as many actors as this node got no answer and asked node after node: its first sync ended only
    // when a node asked it, and none did in a quiet window after a restart: a phone kept "Loading actors"
    if (actor_ids.empty()) {
        if (holds_all) {
            responder.with_new_message_id().send_response(std::vector<Actor<KeyPublic>> {},
                                                          MessageType::Actors,
                                                          SendMode::Focused,
                                                          MessageStatus::Response);
        }
        return;
    }
    send_actor_batches(std::make_shared<ActorBatches>(ActorBatches {
        .responder = responder,
        .ids       = std::move(actor_ids),
        .next      = 0,
        .deadline  = std::chrono::steady_clock::now() + ActorSendDeadline,
        .slot      = std::move(slot),
    }));
}

// Batches go out as the peer's queue drains: the next ones wait on a timer rather than on a storage worker
void ActorIndex::send_actor_batches(std::shared_ptr<ActorBatches> batches) {
    node->post_storage([this, batches] {
        if (!node_enabled.load()) {
            return;
        }
        const auto peer = *batches->responder.identifiers().begin();
        while (batches->next < batches->ids.size()) {
            const auto queued = node->network()->queued_messages(peer);
            if (!queued.has_value() || std::chrono::steady_clock::now() > batches->deadline) {
                return;
            }
            if (queued.value() >= ActorSendQueueLimit) {
                auto timer = std::make_shared<boost::asio::steady_timer>(node->storage_executor(),
                                                                         std::chrono::milliseconds(200));
                timer->async_wait([this, batches, timer](const boost::system::error_code &error) {
                    if (!error) {
                        send_actor_batches(batches);
                    }
                });
                return;
            }
            std::vector<Actor<KeyPublic>> actors;
            actors.reserve(ActorBatchSize);
            while (batches->next < batches->ids.size() && actors.size() < ActorBatchSize) {
                auto actor = read_actor(batches->ids[batches->next++], ActorGetType::NoRequest);
                if (actor.has_value()) {
                    actors.push_back(std::move(actor.value()));
                }
            }
            if (!actors.empty()) {
                batches->responder.with_new_message_id().send_response(actors,
                                                                       MessageType::Actors,
                                                                       SendMode::Focused,
                                                                       MessageStatus::Response);
            }
        }
    });
}

bool ActorIndex::exists(const ActorId &actor_id) {
    auto actor = this->read_actor(actor_id, ActorGetType::NoRequest);
    return actor.has_value();
}

std::string ActorIndex::folder_path() const {
    return folder_path_;
}

std::filesystem::path ActorIndex::file_path(const ActorId &id) const {
    const auto name = id.to_string();
    return std::filesystem::path(folder_path_) / name.substr(name.size() - SECTION_NAME_SIZE) / name;
}

void ActorIndex::set_network_id(const ActorId &value) {
    std::lock_guard lock(network_id_mutex_);
    if (!network_id_.is_zero()) {
        if (network_id_ != value) {
            eFatal("Another network id: {} != {}", network_id_, value);
        }
        return;
    }

    eLog("[ActorIndex] Save network id: {}", value);
    network_id_ = value;
}

std::size_t ActorIndex::records() const {
    return records_;
}

ActorIndex::Stored ActorIndex::find(const ActorId &id) const {
    auto rows =
        database_.select("SELECT id, data FROM Actors WHERE id = ?", "Actors", { { "id", id.to_string() } });
    if (rows.empty()) {
        return {};
    }
    return { true, std::move(rows.front()["data"]) };
}

std::expected<void, ActorSaveError> ActorIndex::store(const Actor<KeyPublic> &actor) {
    const auto readable = [](const std::string &data) {
        return !data.empty() && !Actor<KeyPublic>::fromJson(data).empty();
    };
    const auto stored = find(actor.id());
    if (stored.indexed && readable(stored.data)) {
        return std::unexpected(ActorSaveError::AlreadyExists);
    }
    // A record that could not be read is written again over its row
    const bool known = files_left_ && readable(FileIo::read_all(file_path(actor.id())).value_or(std::string {}));
    if (!database_.replace(Config::DataStorage::actorsTable,
                           { { "id", actor.id().to_string() },
                             { "type", std::to_string(int(actor.type())) },
                             { "data", actor.toJson() } })) {
        eCritical("[ActorIndex] Can't save actor {}", actor.id());
        return std::unexpected(ActorSaveError::NotOpened);
    }
    if (!stored.indexed) {
        ++records_;
    }
    return known ? std::expected<void, ActorSaveError>(std::unexpected(ActorSaveError::AlreadyExists))
                 : std::expected<void, ActorSaveError>();
}

void ActorIndex::send_get_actor_message(const ActorId &actorId) {
    if (actorId.is_zero()) {
        eFatal("Can't get actor by zero id");
    }

    node->network()->send_message(actorId.to_string(),
                                  MessageType::Actor,
                                  SendMode::Neighbours,
                                  MessageStatus::Request);
}

std::string ActorIndex::read_by_id(const ActorId &id) const {
    auto data = find(id).data;
    if (!data.empty() || !files_left_) {
        return data;
    }
    auto text = FileIo::read_all(file_path(id));
    // Without a file here the move can have taken it a moment ago
    return text.has_value() ? std::string(text.value()) : find(id).data;
}

void ActorIndex::stop() {
    stopped_ = true;
}

void ActorIndex::move_files() {
    if (!files_left_ || stopped_) {
        return;
    }
    // A folder at a time: a phone has one thread for all the work with files
    node->post_storage([this] {
        if (!stopped_ && move_folder()) {
            move_files();
        }
    });
}

bool ActorIndex::move_folder() {
    std::error_code       error;
    std::filesystem::path folder;
    for (const auto &entry : std::filesystem::directory_iterator(folder_path_, error)) {
        if (entry.is_directory(error)) {
            folder = entry.path();
            break;
        }
    }
    if (folder.empty()) {
        files_left_ = false;
        eLog("[ActorIndex] The files of an earlier version are in the database now: {} actors", records_);
        return false;
    }
    std::vector<Actor<KeyPublic>> actors;
    for (const auto &entry : std::filesystem::directory_iterator(folder, error)) {
        auto actor = Actor<KeyPublic>::fromJson(FileIo::read_all(entry.path()).value_or(std::string {}));
        if (actor.has_valid_id()) {
            actors.push_back(std::move(actor));
        }
    }
    // The files go after this, so the rows have to be on the disk
    std::lock_guard      lock(sync_mutex_);
    std::vector<ActorId> added;
    bool                 written = false;
    {
        const auto transaction = database_.transaction_lock();
        static_cast<void>(database_.query("PRAGMA synchronous=FULL"));
        static_cast<void>(database_.query("BEGIN TRANSACTION"));
        const auto before = records_;
        for (const auto &actor : actors) {
            const auto indexed = records_;
            static_cast<void>(store(actor));
            if (records_ != indexed) {
                added.push_back(actor.id());
            }
        }
        written = database_.query("COMMIT");
        if (!written) {
            static_cast<void>(database_.query("ROLLBACK"));
            records_ = before;
        }
        static_cast<void>(database_.query("PRAGMA synchronous=NORMAL"));
    }
    if (!written) {
        eWarning("[ActorIndex] The files of {} stay where they are: the database does not take them",
                 folder.filename().string());
        return false;
    }
    if (!added.empty()) {
        forget_all_ids();
        std::erase_if(added, [this](const ActorId &id) {
            return unseen_own_actors_.contains(id);
        });
        synch_.apply_received_ids(added);
    }
    std::filesystem::remove_all(folder, error);
    // One that cannot be deleted would come up again and again
    return !std::filesystem::exists(folder, error);
}

std::expected<void, ActorSaveError> ActorIndex::store_new_actor(const Actor<KeyPublic> &actor) {
    auto result = this->keep_own_actor(actor);
    if (!result.has_value()) {
        return std::unexpected(result.error());
    }
    {
        std::lock_guard lock(sync_mutex_);
        own_actors_told_ = std::chrono::steady_clock::now();
    }

    new_actor_saved_event_.publish(actor.id());

    if (node->network()->is_active_connection_exists()) {
        node->network()->send_broadcast(actor, MessageType::NewActor);
    } else {
        node->queue_actor_broadcast(actor);
    }

    return result;
}

std::expected<void, ActorSaveError> ActorIndex::network_store_new_actor(const Actor<KeyPublic> &actor) {
    auto result = this->save_actor(actor);
    if (!result.has_value()) {
        return std::unexpected(result.error());
    }

    new_actor_saved_event_.publish(actor.id());
    return result;
}

std::expected<void, ActorSaveError> ActorIndex::save_actor(const Actor<KeyPublic> &actor) {
    std::lock_guard lock(sync_mutex_);
    if (!actor.has_valid_id()) {
        return std::unexpected(ActorSaveError::Undefined);
    }
    auto result = write_actor(actor);
    if (!result.has_value()) {
        // A peer sent it: the network has it
        if (result.error() == ActorSaveError::AlreadyExists) {
            see_own_actors({ actor.id() });
        }
        return std::unexpected(result.error());
    }
    synch_.apply_received_ids({ actor.id() });
    return {};
}

std::expected<void, ActorSaveError> ActorIndex::write_actor(const Actor<KeyPublic> &actor) {
    const auto stored = store(actor);
    if (!stored.has_value()) {
        return std::unexpected(stored.error());
    }
    forget_all_ids();
    actor_saved_event_.publish(actor.id());
    return {};
}

std::expected<std::size_t, ActorSaveError> ActorIndex::save_actor_batch(const std::vector<Actor<KeyPublic>> &actors) {
    std::lock_guard lock(sync_mutex_);
    const auto           before = records_;
    std::vector<ActorId> indexed;
    indexed.reserve(actors.size());
    {
        const auto transaction = database_.transaction_lock();
        static_cast<void>(database_.query("BEGIN TRANSACTION"));
        for (const auto &actor : actors) {
            if (!actor.has_valid_id()) {
                continue;
            }
            const auto written = store(actor);
            if (written.has_value() || written.error() == ActorSaveError::AlreadyExists) {
                indexed.push_back(actor.id());
            }
        }
        if (!database_.query("COMMIT")) {
            static_cast<void>(database_.query("ROLLBACK"));
            records_ = before;
            return std::unexpected(ActorSaveError::NotOpened);
        }
    }
    forget_all_ids();

    synch_.apply_received_ids(indexed);
    see_own_actors(indexed);
    const auto saved = records_ > before ? records_ - before : 0;
    if (saved != 0) {
        first_sync_progress_event_.publish(static_cast<int>(records_), static_cast<int>(synch_count_));
    }
    return saved;
}

void ActorIndex::forget_all_ids() {
    std::lock_guard lock(all_ids_mutex_);
    all_ids_.reset();
}

std::vector<ActorId> ActorIndex::read_all_actors_ids() {
    return *sorted_actor_ids();
}

std::shared_ptr<const std::vector<ActorId>> ActorIndex::sorted_actor_ids() {
    // Held while the rows load: a write that resets the copy then waits and is never lost under an older one
    std::lock_guard lock(all_ids_mutex_);
    if (all_ids_ != nullptr) {
        return all_ids_;
    }
    auto result = std::make_shared<std::vector<ActorId>>();
    auto actors = database_.select("SELECT id FROM Actors ORDER by id");
    result->reserve(actors.size());
    for (auto &actor : actors) {
        result->push_back(ActorId(actor["id"]));
    }
    all_ids_ = std::move(result);
    return all_ids_;
}

bool ActorIndex::is_prepare() {
    return sync_first_done_;
}
