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
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/generator_iterator.hpp>
#include <boost/random.hpp>
#include <boost/signals2/connection.hpp>

#include "chain/actor_id.h"
#include "dfs/dirs_manager.h"
#include "dfs/dfs_vector.h"
#include "dfs/dfs_utils.h"
#include "dfs/catalog_metadata.h"
#include "dfs/historical_collection.h"
#include "dfs/load_manager.h"
#include "runtime/event.h"

namespace ExtraChain::Core {
    class ExtraChainNode;
}
class DirsManager;
class LoadManager;
namespace Dfs {
    class VectorSync;
}
namespace ExtraChain::Core {
    class DeadlineTask;
}
using FileId                   = std::string;
using ExpectedDirRow           = std::expected<Dfs::DirRow, Dfs::DfsError>;
using ExpectedDirHistoricalRow = std::expected<std::pair<Dfs::DirRow, HistoricalCollectionRow>, Dfs::DfsError>;

namespace Dfs {
    class CollectionTemplate;

    enum class ServiceFolder {
        Base,
        Collection,
        CollectionTemplate,
        Contracts,
        Chat
    };

    inline ServiceFolder toServiceFolder(int value) {
        switch (value) {
        case 0:
            return ServiceFolder::Base;
        case 1:
            return ServiceFolder::Collection;
        case 2:
            return ServiceFolder::CollectionTemplate;
        case 3:
            return ServiceFolder::Chat;
        default:
            throw std::invalid_argument("Invalid integer for ServiceFolder");
        }
    }

    inline int toInt(ServiceFolder folder) {
        return static_cast<int>(folder);
    }

    enum class NetworkStoreFile {
        Broadcast,
        Sync
    };

    struct DfsSize {
        std::size_t all   = 0;
        std::size_t local = 0;
    };
    BOOST_DESCRIBE_STRUCT(DfsSize, (), (all, local));
} // namespace Dfs

class ThreadAddFiles;

enum class ExportFileError {
    Unknown,
    DirRowNotExists,
    FileNotReadyState,
    IncorrectDfsPath,
    LocalFileNotExists,
    LocalFileNotValid,
    OutupDirNotExits,
    NoWritePermissions,
    OutputFileExists,
    CopyError
};

class EXTRACHAIN_EXPORT DfsService {
public:
    using FileEvent     = ExtraChain::Core::Event<const ActorId &, const Dfs::DirRow &>;
    using FileIdEvent   = ExtraChain::Core::Event<const ActorId &, const std::string &>;
    using ProgressEvent = ExtraChain::Core::Event<const ActorId &, const std::string &, int>;
    using CollectionEvent =
        ExtraChain::Core::Event<const ActorId &, const Dfs::DirRow &, const HistoricalCollectionRow &>;
    using VectorRowEvent = ExtraChain::Core::Event<const ActorId &, const Dfs::DirRow &, const DbRow &>;

private:
    ExtraChain::Core::ExtraChainNode *node;
    std::unique_ptr<Dfs::VectorSync>  vector_sync_;
    struct VectorWriteBudget;
    std::shared_ptr<VectorWriteBudget> vector_write_budget_;

    FileEvent                                       stored_event_;
    FileEvent                                       added_event_;
    FileEvent                                       updated_event_;
    FileIdEvent                                     removed_event_;
    FileIdEvent                                     local_removed_event_;
    FileEvent                                       uploaded_event_;
    ProgressEvent                                   upload_progress_event_;
    FileEvent                                       downloaded_event_;
    ProgressEvent                                   download_progress_event_;
    FileEvent                                       wait_downloaded_event_;
    ExtraChain::Core::Event<>                       collection_downloaded_event_;
    CollectionEvent                                 collection_changed_event_;
    VectorRowEvent                                  vector_row_added_event_;
    VectorRowEvent                                  vector_row_removed_event_;
    std::vector<boost::signals2::scoped_connection> event_connections_;

    std::uint64_t        m_bytesLimit = 10995116277760;
    std::atomic_uint64_t m_sizeTaken { 0 };
    std::atomic_uint64_t m_totalDfsSize { 0 };
    std::mutex           size_state_mutex_;

    std::atomic_bool                                             reconcile_scheduled_ { false };
    std::size_t                                                  reconcile_round_ = 0;
    std::mutex                                                   delayed_tasks_mutex_;
    bool                                                         delayed_tasks_stopped_ = false;
    std::vector<std::shared_ptr<ExtraChain::Core::DeadlineTask>> delayed_tasks_;

    // The files a scan of the catalog found missing or damaged, with the peers that wait for it
    struct FileScan {
        std::mutex                                           mutex;
        bool                                                 running = false;
        std::optional<std::chrono::steady_clock::time_point> at;
        // Only while a scan can be shared: a client kept 2 MB of rows here for good
        std::shared_ptr<const std::vector<std::pair<ActorId, Dfs::DirRow>>> missing;
        std::vector<std::string>                             waiting;
    };
    FileScan file_scan_;

    void schedule_after(std::chrono::steady_clock::duration delay, std::function<void()> callback);
    std::vector<std::pair<ActorId, Dfs::DirRow>> missing_files();
    void request_files(const std::vector<std::pair<ActorId, Dfs::DirRow>> &rows, const std::string &identifier);

public:
    explicit DfsService(ExtraChain::Core::ExtraChainNode *node);
    Dfs::VectorSync &vector_sync();
    virtual ~DfsService();

    DfsService(const DfsService &)            = delete;
    DfsService &operator=(const DfsService &) = delete;
    void        prepare_shutdown();

    [[nodiscard]] FileEvent                 &stored_event() noexcept;
    [[nodiscard]] FileEvent                 &added_event() noexcept;
    [[nodiscard]] FileEvent                 &updated_event() noexcept;
    [[nodiscard]] FileIdEvent               &removed_event() noexcept;
    [[nodiscard]] FileIdEvent               &local_removed_event() noexcept;
    [[nodiscard]] FileEvent                 &uploaded_event() noexcept;
    [[nodiscard]] ProgressEvent             &upload_progress_event() noexcept;
    [[nodiscard]] FileEvent                 &downloaded_event() noexcept;
    [[nodiscard]] ProgressEvent             &download_progress_event() noexcept;
    [[nodiscard]] FileEvent                 &wait_downloaded_event() noexcept;
    [[nodiscard]] ExtraChain::Core::Event<> &collection_downloaded_event() noexcept;
    [[nodiscard]] CollectionEvent           &collection_changed_event() noexcept;
    [[nodiscard]] VectorRowEvent            &vector_row_added_event() noexcept;
    [[nodiscard]] VectorRowEvent            &vector_row_removed_event() noexcept;

    void notify_stored(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void notify_added(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void notify_updated(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void notify_removed(const ActorId &owner_id, const std::string &file_id);
    void notify_local_removed(const ActorId &owner_id, const std::string &file_id);
    void notify_uploaded(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void notify_upload_progress(const ActorId &owner_id, const std::string &file_id, int progress);
    void notify_downloaded(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void notify_download_progress(const ActorId &owner_id, const std::string &file_id, int progress);
    void notify_wait_downloaded(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void notify_collection_downloaded();
    void notify_collection_changed(const ActorId                 &owner_id,
                                   const Dfs::DirRow             &dir_row,
                                   const HistoricalCollectionRow &historical_row);
    void notify_vector_row_added(const ActorId &owner_id, const Dfs::DirRow &dir_row, const DbRow &row);
    void notify_vector_row_removed(const ActorId &owner_id, const Dfs::DirRow &dir_row, const DbRow &row);

    // auto: + network id + local actors
    // raccoon stays in priority (its files are rank 1 in download order);
    // startup_metadata_actors_ additionally guarantees it participates in bootstrap sync.
    std::set<ActorId> priority_actors_ = { ActorId("46710a2d823c23db9fc2ac01e0f84212a8128373") };
    // actor -> {vectors_rank, files_rank}; -1 = default classification for that kind
    std::map<ActorId, std::pair<int, int>> download_rank_overrides_;
    // (actor, file name) -> rank; overrides that win over per-actor ranks
    std::map<std::pair<ActorId, std::string>, int> download_rank_name_overrides_;
    // Some service actors are needed during bootstrap for metadata discovery,
    // but their entire content must not become an eager download dependency.
    std::set<ActorId>       startup_metadata_actors_ = { ActorId("46710a2d823c23db9fc2ac01e0f84212a8128373") };
    std::set<Dfs::FileLink> priority_file_link_;
    // The chats add to both while the storage threads ask
    mutable std::mutex priority_mutex_;

    struct FileHash {
        std::uintmax_t                  size = 0;
        std::filesystem::file_time_type changed;
        std::string                     hash;
    };
    std::mutex                                file_hashes_mutex_;
    std::unordered_map<std::string, FileHash> file_hashes_;
    // Work that peers ask for, one piece after another on a storage thread
    struct PeerQueue {
        std::mutex                                                mutex;
        std::deque<std::pair<std::string, std::function<void()>>> waiting;
        std::map<std::string, std::size_t>                        by_peer;
        bool                                                      running = false;
    };
    // The first answer about a file reads the whole of it: these do not hold the others
    PeerQueue state_questions_;
    PeerQueue peer_work_;
    void      post_from_peer(PeerQueue &queue, const Responder &responder, std::function<void()> work);
    void      run_peer_queue(PeerQueue &queue);
    void answer_file_state(const ActorId &owner_id, const std::string &file_id, const Responder &responder);
    // Actors whose dirs were explicitly requested via refresh_actors() (e.g. chat owner-actors
    // after read_chats). Feeds startup_sync_actors(): without it the Selective filter
    // drops their catalog rows. Mutex-guarded: written from the node
    // thread, read from the DFS pool.
    mutable std::mutex requested_sync_actors_mutex_;
    std::set<ActorId>  requested_sync_actors_;
    DfsMode            dfs_mode_ = DfsMode::Full;

    std::shared_ptr<DbConnector> get_db_instance();

    std::set<ActorId> priority_actors() const {
        std::lock_guard lock(priority_mutex_);
        return priority_actors_;
    }

    const std::set<ActorId> &startup_metadata_actors() const {
        return startup_metadata_actors_;
    }

    void add_priority_actor(const ActorId &actor_id) {
        std::lock_guard lock(priority_mutex_);
        priority_actors_.insert(actor_id);
    }

    void remove_priority_actor(const ActorId &actor_id) {
        std::lock_guard lock(priority_mutex_);
        priority_actors_.erase(actor_id);
    }

    void clear_priority_actors() {
        std::lock_guard lock(priority_mutex_);
        priority_actors_.clear();
    }

    bool contains_priority_actor(const ActorId &actor_id) const {
        std::lock_guard lock(priority_mutex_);
        return priority_actors_.find(actor_id) != priority_actors_.end();
    }

    void add_priority_file_link(const Dfs::FileLink &file_link) {
        std::lock_guard lock(priority_mutex_);
        priority_file_link_.insert(file_link);
    }

    void remove_priority_file_link(const Dfs::FileLink &file_link) {
        std::lock_guard lock(priority_mutex_);
        priority_file_link_.erase(file_link);
    }

    void clear_priority_file_link() {
        std::lock_guard lock(priority_mutex_);
        priority_file_link_.clear();
    }

    bool contains_priority_file_link(const Dfs::FileLink &file_link) const {
        std::lock_guard lock(priority_mutex_);
        return priority_file_link_.find(file_link) != priority_file_link_.end();
    }

    bool is_priority(const ActorId &actor_id) const;
    bool is_priority(const Dfs::FileLink &file_link) const;

    // Download ordering (lower = first): 0 network-space vectors, 1 raccoon actor
    // files, 2 chat-actor vectors, 3 main-actor vectors, 4 other vectors, 5 files.
    // Vectors (0-4) are scheduled before plain files (5) — see LoadManager.
    // Per-actor overrides (set_download_rank) win over these defaults.
    static constexpr int RANK_OTHER_VECTORS = 4;
    static constexpr int RANK_FILES         = 5;

    int download_rank(const ActorId &owner_id, const Dfs::DirRow &dir_row) const;

    // Custom per-actor ranks: separate values for the actor's vectors and files;
    // -1 keeps the default classification for that kind.
    void set_download_rank(const ActorId &actor_id, int vectors_rank, int files_rank) {
        download_rank_overrides_[actor_id] = { vectors_rank, files_rank };
    }
    void clear_download_rank(const ActorId &actor_id) {
        download_rank_overrides_.erase(actor_id);
    }

    void request_vector_content(const ActorId &owner_id, const std::string &file_id, bool force = false);
    // How many forced snapshot retries a short vector may still ask for, and what
    // it looked like last time: a retry that does not grow the copy is pointless.
    struct VectorRepair {
        int                                   attempts_left = 0;
        std::size_t                           last_rows     = 0;
        std::chrono::steady_clock::time_point next_attempt {};
        int                                   idle_rounds = 0;
    };
    std::mutex                                     vector_repair_mutex_;
    std::map<Dfs::FileLink, VectorRepair>           vector_repair_;

    // Per-actor filename overrides win over per-actor ranks; used to pull a specific vector
    // off the critical path (e.g. the large network Usernames vector -> RANK_OTHER_VECTORS).
    void set_download_rank_by_name(const ActorId &actor_id, const std::string &name, int rank) {
        download_rank_name_overrides_[{ actor_id, name }] = rank;
    }
    void clear_download_rank_by_name(const ActorId &actor_id, const std::string &name) {
        download_rank_name_overrides_.erase({ actor_id, name });
    }

    DfsMode mode() const {
        return dfs_mode_;
    }

    void schedule_delayed(std::chrono::steady_clock::duration delay, std::function<void()> callback) {
        schedule_after(delay, std::move(callback));
    }

    void set_mode(DfsMode mode) {
        if (dfs_mode_ == mode) {
            // return;
        }

        eLog("[Dfs] Set mode to {}", mode);
        dfs_mode_ = mode;

        auto settings     = Utils::read_settings();
        settings.dfs_mode = this->dfs_mode_;
        Utils::write_settings(settings);
    }

    void mark_forced_file(const Dfs::FileLink &file_link) {
        std::lock_guard lock(forced_files_mutex_);
        forces_files_.insert(file_link);
    }
    bool is_forced_file(const Dfs::FileLink &file_link) const {
        std::lock_guard lock(forced_files_mutex_);
        return forces_files_.contains(file_link);
    }
    void consume_forced_file(const Dfs::FileLink &file_link) {
        std::lock_guard lock(forced_files_mutex_);
        forces_files_.erase(file_link);
    }

    std::set<Dfs::FileLink> forces_files_;
    mutable std::mutex      forced_files_mutex_;

    // Throttle for request_file: read paths (read_template, avatars, chat vectors)
    // re-request a missing file on EVERY failed read; without this the client spams
    // the network several times per second for files the node can't serve.
    std::map<Dfs::FileLink, std::chrono::steady_clock::time_point> request_file_times_;
    // Separate throttle for request_vector_content: a shared map ate into request_file's
    // window and blocked the state-response -> add_to_queue path.
    std::map<Dfs::FileLink, std::chrono::steady_clock::time_point> request_vector_times_;
    std::mutex                                                     request_times_mutex_;
    struct CollectionPending {
        Dfs::FileLink                         link;
        std::string                           peer;
        std::uint64_t                         after;
        std::chrono::steady_clock::time_point deadline;
    };
    std::map<std::string, CollectionPending> collection_pending_;
    struct CollectionSources {
        std::string                           last;
        std::set<std::string>                 attempted;
        std::uint64_t                         after = 0;
        std::chrono::steady_clock::time_point started;
    };
    std::map<Dfs::FileLink, CollectionSources> collection_sources_;
    std::uint64_t                            collection_source_cursor_ = 0;

    std::expected<Dfs::DirRow, Dfs::DfsError> store_file(
        const ActorId               &owner_id,
        const ActorId               &author_id,
        const std::filesystem::path &file_path,
        const std::string           &visual_folder,
        const std::string           &visual_name,
        Dfs::DataSecurity            data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    std::expected<Dfs::DirRow, Dfs::DfsError> store_file(
        const ActorId               &owner_id,
        const ActorId               &author_id,
        const std::filesystem::path &file_path,
        Dfs::ServiceFolder           service_folder,
        const std::string           &visual_name,
        Dfs::DataSecurity            data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    std::expected<Dfs::DirRow, Dfs::DfsError> store_data_as_file(
        const ActorId                  &owner_id,
        const ActorId                  &author_id,
        const std::vector<std::uint8_t> data,
        const std::string              &visual_folder,
        const std::string              &visual_name,
        Dfs::DataSecurity               data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData    &security_data = Dfs::DataSecurityData());

    std::expected<Dfs::DirRow, Dfs::DfsError> store_folder(
        const ActorId                    &owner_id,
        const std::string                &folder_name,
        const std::optional<std::string> &parent_folder_id = std::nullopt,
        Dfs::DataSecurity                 data_security    = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData      &security_data    = Dfs::DataSecurityData());

    std::expected<std::vector<Dfs::DirRow>, Dfs::DfsError> get_folders(const ActorId &owner_id);

    std::expected<std::vector<Dfs::DirRow>, Dfs::DfsError> get_folder_contents(const ActorId     &owner_id,
                                                                               const std::string &folder_file_id);

    std::expected<std::vector<Dfs::DirRow>, Dfs::DfsError> get_folder_path(const ActorId     &owner_id,
                                                                           const std::string &folder_file_id);

    std::expected<Dfs::DirRow, Dfs::DfsError> move_to_folder(const ActorId                    &owner_id,
                                                             const std::string                &file_id,
                                                             const std::optional<std::string> &new_folder_id);

    // TODO
    std::expected<Dfs::DirRow, Dfs::DfsError> store_folder_dapp(const ActorId &owner_id,
                                                                const ActorId &dmaster_id);

    std::expected<Dfs::DirRow, Dfs::DfsError> store_template(const ActorId                 &actor_id,
                                                             const Dfs::CollectionTemplate &collection_template);

    std::expected<Dfs::DirRow, Dfs::DfsError> store_collection(
        const ActorId               &owner_id,
        const ActorId               &author_id,
        const std::string           &visual_name,
        const ActorId               &template_actor_id,
        const std::string           &template_file_id,
        Dfs::DataSecurity            data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());
    std::expected<Dfs::DirRow, Dfs::DfsError> store_collection(
        const ActorId                 &owner_id,
        const ActorId                 &author_id,
        const std::string             &visual_name,
        const Dfs::CollectionTemplate &collection_template,
        Dfs::DataSecurity              data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData   &security_data = Dfs::DataSecurityData());

    std::expected<Dfs::DirRow, Dfs::DfsError> store_vector(
        const ActorId               &owner_id,
        const ActorId               &author_id,
        const std::string           &visual_name,
        const ActorId               &template_actor_id,
        const std::string           &template_file_id,
        Dfs::DataSecurity            data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());
    std::expected<Dfs::DirRow, Dfs::DfsError> store_vector(
        const ActorId                 &owner_id,
        const ActorId                 &author_id,
        const std::string             &visual_name,
        const Dfs::DfsTemplateVariant &vector_template,
        Dfs::DataSecurity              data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData   &security_data = Dfs::DataSecurityData());

    template <typename T>
    bool add_vector_row(const ActorId               &owner_id,
                        const std::string           &file_id,
                        T                            row,
                        const ActorId               &signer_id     = ActorId(),
                        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData(),
                        bool                         thothed       = false) {
        auto db_row  = Utils::to_dbrow(row);
        auto dir_row = this->add_vector_row(owner_id, file_id, db_row, signer_id, security_data, thothed);
        return dir_row;
    }

    bool add_vector_row(const ActorId               &owner_id,
                        const std::string           &file_id,
                        DbRow                        row,
                        const ActorId               &signer_id     = ActorId(),
                        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData(),
                        bool                         thothed       = false);

    bool rebroadcast_vector_row(const ActorId     &owner_id,
                                const std::string &file_id,
                                const std::string &primary_data);

    template <typename T>
    bool update_vector_row(const ActorId               &owner_id,
                           const std::string           &file_id,
                           T                            row,
                           const ActorId               &signer_id     = ActorId(),
                           const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData()) {
        return add_vector_row(owner_id, file_id, row, signer_id, security_data, false);
    }

    bool remove_vector_row(const ActorId     &owner_id,
                           const std::string &file_id,
                           const std::string &primary_data,
                           const ActorId     &signer_id = ActorId());

    std::optional<std::string> add_file_id(const ActorId     &network_id,
                                           const ActorId     &vector_owner_id,
                                           const std::string &vector_file_id,
                                           const ActorId     &owner_id,
                                           const std::string &file_id,
                                           const ActorId     &signer_id,
                                           int                state      = 0,
                                           Dfs::FileIdState   with_state = Dfs::FileIdState::Without);

    std::expected<DbRow, DfsVectorError> read_vector_row(
        const ActorId               &owner_id,
        const std::string           &file_id,
        const std::string           &primary_data,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData(),
        Dfs::FileType                file_type     = Dfs::FileType::Vector);

    std::expected<std::vector<DbRow>, DfsVectorError> read_vector_rows(
        const ActorId               &owner_id,
        const std::string           &file_id,
        const std::string           &where_statement = "",
        const Dfs::DataSecurityData &security_data   = Dfs::DataSecurityData(),
        Dfs::FileType                file_type       = Dfs::FileType::Vector,
        const DbRow                 &binds           = { });

    std::expected<Dfs::DirRow, Dfs::DfsError> store_dictionary(
        const ActorId               &owner_id,
        const ActorId               &author_id,
        const std::string           &visual_name,
        Dfs::DataSecurity            data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    bool dictionary_set_value(const ActorId               &owner_id,
                              const std::string           &file_id,
                              const std::string           &key,
                              const std::string           &value,
                              const ActorId               &author_id,
                              const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    std::optional<std::string> read_dictionary(
        const ActorId               &owner_id,
        const std::string           &file_id,
        const std::string           &key,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    bool dictionary_remove_value(const ActorId     &owner_id,
                                 const std::string &file_id,
                                 const std::string &key,
                                 const ActorId     &author_id);

    std::optional<std::map<std::string, std::string>> read_dictionary_rows(
        const ActorId               &owner_id,
        const std::string           &file_id,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    // TODO: function: get collection size

    std::expected<DbRow, CollectionError> get_collection_row(
        const ActorId               &owner_id,
        const std::string           &file_id,
        std::uint32_t                id,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    // TODO: get collection(from, to)
    std::expected<std::vector<DbRow>, CollectionError> get_collection_rows(
        const ActorId               &owner_id,
        const std::string           &file_id,
        const Dfs::DataSecurityData &security_data   = Dfs::DataSecurityData(),
        const std::string           &where_statement = "");

    template <typename T>
    ExpectedDirHistoricalRow add_collection_row(
        const ActorId               &owner_id,
        const std::string           &file_id,
        T                            row,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData()) {
        auto db_row  = Utils::to_dbrow(row);
        auto dir_row = this->add_collection_row(owner_id, file_id, db_row, security_data);
        return dir_row;
    }

    ExpectedDirHistoricalRow add_collection_row(
        const ActorId               &owner_id,
        const std::string           &file_id,
        DbRow                        row,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());
    ExpectedDirHistoricalRow update_collection_row(
        const ActorId               &owner_id,
        const std::string           &file_id,
        uint32_t                     id,
        DbRow                        row,
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());
    ExpectedDirHistoricalRow remove_collection_row(const ActorId     &owner_id,
                                                   const std::string &file_id,
                                                   uint32_t           id);

    void request_collection(const Dfs::FileLink &link,
                            const std::string   &preferred    = "",
                            bool                 continuation = false);
    void network_request_collection(const ActorId     &owner_id,
                                    const std::string &file_id,
                                    const Responder   &responder,
                                    std::uint64_t      after = 0);
    void network_response_historical_collection(const ActorId                              &owner_id,
                                                const std::string                          &file_id,
                                                const std::vector<HistoricalCollectionRow> &historical_rows,
                                                const Responder                            &responder);
    void network_response_content_collection(const ActorId            &owner_id,
                                             const std::string        &file_id,
                                             const std::vector<DbRow> &db_rows);
    void network_change_collection(const ActorId                 &owner_id,
                                   const std::string             &file_id,
                                   const HistoricalCollectionRow &row,
                                   const Responder               &responder);
    void network_remove_collection(const ActorId                 &owner_id,
                                   const std::string             &file_id,
                                   const HistoricalCollectionRow &row);

    std::expected<std::pair<Dfs::DirRow, DfsVector>, DfsVectorError> make_vector(
        const ActorId               &owner_id,
        const std::string           &file_id,
        bool                         is_network    = false,
        const ActorId               &signer_id     = ActorId(),
        const Dfs::DataSecurityData &security_data = Dfs::DataSecurityData());

    void network_request_vector(const ActorId &owner_id, const std::string &file_id, const Responder &responder);
    // A client of the old network takes a service vector whole and follows it row by row
    void network_request_legacy_vector(const ActorId     &owner_id,
                                       const std::string &file_id,
                                       const Responder   &responder);
    void forward_legacy_vector_row(const Dfs::DirRow &dir_row, const DbRow &row);
    void network_response_content_vector(const Dfs::Packets::DfsVectorContentPackage &dfs_vector_content);
    bool network_vector_add(const ActorId        &owner_id,
                            const std::string    &file_id,
                            const DbRow          &row,
                            std::string_view      peer        = { },
                            std::function<void()> on_accepted = { });

    void network_request_file_state(const ActorId     &owner_id,
                                    const std::string &file_id,
                                    const Responder   &responder);
    void network_request_file_existance(const Dfs::FileLink &file_link, const Responder &responder);
    // For the messages of peers that read or write the catalog: on the thread of the consensus each of them stood
    // behind the disk, and while many files came the votes were seconds late
    void post_from_peer(const Responder &responder, std::function<void()> work);
    void network_response_file_state(const Dfs::Packets::FileState &data, const Responder &responder);
    void network_file_exist_notification(const Dfs::Packets::FileState &data, const Responder &responder);

    // full file remove
    std::expected<void, bool> remove_stored_file(const ActorId &owner_id, const std::string &file_id);
    void                      network_remove_stored_file(const ActorId     &owner_id,
                                                         const std::string &file_id,
                                                         const Signature   &sign,
                                                         uint64_t           last_modified);

    // remove only local copy
    std::expected<void, bool> remove_local_file(const ActorId &owner_id, const std::string &file_id);

    // TODO: get rows from collection

    // TODO: need two function: remove LOCAL file and remove file from STORE

    // visualMoveFile
    void broadcast_stored(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    void sync_stored(const Dfs::FileData &file_data, const Responder &responder);

    // External interfaces
    std::expected<Dfs::CatalogUpdate, std::string> accept_catalog_row(const ActorId     &owner_id,
                                                                      const Dfs::DirRow &row);
    // Rows of a catalog page under one transaction; each result answers the row at its index
    std::vector<std::expected<Dfs::CatalogUpdate, std::string>> accept_catalog_rows(
        const std::vector<Dfs::DirRow> &rows);
    bool                                           network_store_file(const ActorId        &owner_id,
                                                                      const Dfs::DirRow    &row,
                                                                      Dfs::NetworkStoreFile origin,
                                                                      std::string_view      peer,
                                                                      std::function<void()> on_accepted = { });
    std::string getFileFromStorage(const ActorId &owner_id, const std::string &file_name);

    // Unique file ID: hash+msec+salt
    std::string   create_file_id(std::filesystem::path file);
    std::string   create_file_id_from(const std::string &data);
    std::uint64_t sizeTaken() const;
    std::uint64_t totalDfsSize() const;
    void          increaseSizeTaken(uintmax_t value);
    bool          completeDownloadedFile(const ActorId &owner_id, const Dfs::DirRow &dir_row);
    std::expected<void, ExportFileError> export_file(const ActorId                &owner_id,
                                                     const std::string            &file_id,
                                                     const FsPath                 &output_folder,
                                                     const std::optional<KeyPass> &key = std::nullopt);
    std::uint64_t calculateDataAmountStored(const std::string &folder = DfsB::DFS_FOLDER) const;

    DirsManager &dirs_manager();
    LoadManager &download_manager();
    size_t       load_manager_downloads_size();

    // `round`: a repeated comparison with a connected peer, not a new connection
    void sync(const std::string &identifier, bool round = false);

    // Full-catalog sync as it was before #75; the fallback for peers without digest sync.

    void request_catalog(const std::string &identifier);
    // Catalog reconciliation is otherwise a handshake-only event; a row lost to
    // gossip while the connection survived (a partition healed before TCP gave
    // up) was never repaired. One peer per tick, round-robin.
    void ensure_periodic_reconcile();
    void reconcile_tick();
    void                        check_legacy_vectors();
    std::atomic<std::int64_t>   legacy_check_position_ { 0 };
    void                        check_stored_file();
    std::atomic<std::int64_t>   stored_check_position_ { 0 };
    static std::chrono::seconds reconcile_period();
    bool refresh_actors(const std::vector<ActorId> &actors);
    bool is_file_already_downloaded(const ActorId &owner_id, const std::string &file_id, const std::string &hash);
    // The hash of a file, read again only when its size or its time changes
    std::optional<std::string> known_file_hash(const FsPath &path);
    void refresh_calculate();

    // TODO: use for store files?
    std::expected<Dfs::DirRow, Dfs::DfsError> find_file_self(const ActorId &owner_id, const std::string &dfs_name);
    std::expected<Dfs::DirRow, Dfs::DfsError> read_file_status_self(const std::string &dfs_name);

    std::expected<Dfs::DirRow, Dfs::DfsError> read_file_status(
        const ActorId     &owner_id,
        const std::string &dfs_name,
        const std::string &folder = Dfs::Basic::TEMPLATE_VECTOR);

    void add_to_waiting_file(const ActorId &owner_id, const std::string &file_id);
    void download_waiting_files();
    void request_file(const ActorId &owner_id, const std::string &file_id);
    // Asks the neighbours for the state of a queued file without making it urgent: a forced file takes extra
    // request slots and skips the vector gate
    void probe_file(const ActorId &owner_id, const std::string &file_id);

private:
    void send_file_request(const ActorId &owner_id, const std::string &file_id, bool forced);
    void request_catalog_actors(const std::string &identifier, const std::vector<ActorId> &actors, bool fallback);

    DirsManager dirs_manager_;
    LoadManager load_manager_;

    std::unordered_map<std::string, Dfs::DirRow> files_ready_status_;
    std::set<std::pair<ActorId, std::string>>    files_waiting_;
    std::mutex                                   files_waiting_mutex_;

    // The root of the rows here goes to the catalog; the row as it is stored now
    std::optional<Dfs::DirRow> store_vector_state(DfsVector         &vector,
                                                  const ActorId     &owner_id,
                                                  const std::string &file_id,
                                                  std::uint64_t      timestamp);

    void                 check_all_files(std::string identifier);
    bool                 requires_update(const std::string &identifier) const;
    std::vector<ActorId> startup_sync_actors() const;

    // for store_vector and store_dictionary
    std::expected<Dfs::DirRow, Dfs::DfsError> store_vector_impl(const ActorId                 &owner_id,
                                                                const ActorId                 &author_id,
                                                                const std::string             &visual_name,
                                                                const Dfs::CollectionTemplate &collection_template,
                                                                Dfs::DataSecurity              data_security,
                                                                const Dfs::DataSecurityData   &security_data,
                                                                Dfs::FileType                  file_type);

    ExpectedDirHistoricalRow universal_collection_row(const ActorId               &owner_id,
                                                      const std::string           &file_id,
                                                      DbRow                        row,
                                                      uint32_t                     id,
                                                      CollectionOperation          type,
                                                      const Dfs::DataSecurityData &security_data);

    Dfs::DfsSize calculate_size();

    void updateFileState(const ActorId &actorId, const std::string fileName, Dfs::FileState state);

    std::expected<std::pair<std::string, std::optional<std::string>>, Dfs::DfsError> encrypt_name(
        const std::string                &visual_name,
        const std::optional<std::string> &visual_folder,
        Dfs::DataSecurity                 data_security,
        const Dfs::DataSecurityData      &security_data);
    std::expected<std::pair<std::string, std::optional<std::string>>, Dfs::DfsError> decrypt_name(
        const std::string                &visual_name,
        const std::optional<std::string> &visual_folder,
        Dfs::DataSecurity                 data_security,
        const Dfs::DataSecurityData      &security_data);

public:
    void  sendSizeRequestMsg(const ActorId &actorId) const;
    void  sendSizeReponseMsg(const DfsP::RequestDfsSize &msg, const Responder &responder); // TODO: const
    float percentVerified(std::vector<DfsP::VerifyFileMessage> &fileList);

    std::uint64_t bytesLimit() const;
    std::uint64_t bytesAvailable();
    bool          writeAvailable(std::size_t = 10000);

    friend DirsManager;
    friend LoadManager;
};
