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

#include "utils/file_io.h"
#include "dfs/dfs_service.h"
#include "dfs/catalog_metadata.h"
#include "dfs/legacy_catalog.h"
#include "dfs/vector_descriptor.h"
#include "dfs/vector_sync.h"

#include "chain/actor_index.h"
#include "dfs/dfs_utils.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "managers/thoth_manager.h"
#include "network/network_service.h"
#include "dfs/name_validator.h"
#include "dfs/collection_template.h"
#include "dfs/dirs_manager.h"
#include "dfs/load_manager.h"

#include "runtime/deadline_task.h"
#include "runtime/work_budget.h"

#include <algorithm>
#include <charconv>

#include <boost/asio/post.hpp>

namespace {
    constexpr std::size_t request_history_limit = 4096;
    constexpr auto        request_history_ttl   = std::chrono::minutes(5);

    void prune_request_history(std::map<Dfs::FileLink, std::chrono::steady_clock::time_point> &history,
                               const std::chrono::steady_clock::time_point                     now) {
        if (history.size() < request_history_limit) {
            return;
        }

        std::erase_if(history, [now](const auto &entry) {
            return now - entry.second > request_history_ttl;
        });
        if (history.size() >= request_history_limit) {
            const auto oldest =
                std::min_element(history.begin(), history.end(), [](const auto &left, const auto &right) {
                    return left.second < right.second;
                });
            history.erase(oldest);
        }
    }
} // namespace

struct DfsService::VectorWriteBudget {
    explicit VectorWriteBudget(boost::asio::any_io_executor executor)
        : strand(boost::asio::make_strand(executor)) {
    }
    boost::asio::strand<boost::asio::any_io_executor> strand;
    // Counted by size: with eight rows a peer a burst of files or messages lost the rest, and the catalog brought
    // them back half a minute later
    ExtraChain::Core::WorkBudget budget { { 32 * 1024 * 1024, 1024, 8 * 1024 * 1024, 256 } };
};

DfsService::DfsService(ExtraChain::Core::ExtraChainNode *node)
    : node(node)
    , vector_sync_(std::make_unique<Dfs::VectorSync>(node))
    , vector_write_budget_(std::make_shared<VectorWriteBudget>(node->storage_executor()))
    , dirs_manager_(DirsManager(node))
    , load_manager_(LoadManager(node)) {
    // Default download rank for the raccoon actor (vectors and files) is 1.
    // Chat/main actors register in ExtraChainNode::start(), network in download_rank.
    set_download_rank(ActorId("46710a2d823c23db9fc2ac01e0f84212a8128373"), 1, 1);

    refresh_calculate();
    // loadBytesLimit();
    eLog("[Dfs] Started. Current size: {}, available: {}", m_sizeTaken, bytesAvailable());

    // Deliberately not creating a folder per saved actor. A node knows hundreds of
    // actors and stores files for a handful of them, so this made an empty directory
    // for almost every one. Directories are now created where content actually lands
    // (see handle_package / the load manager), so an empty actor leaves no trace on
    // disk — which is also what makes "does this actor have data" answerable by
    // looking at the filesystem.

    event_connections_.emplace_back(
        downloaded_event_.subscribe([this](const ActorId &owner_id, const Dfs::DirRow &dir_row) {
            bool was_waiting = false;
            {
                std::lock_guard lock(files_waiting_mutex_);
                was_waiting = files_waiting_.erase(std::make_pair(owner_id, dir_row.file_id)) != 0;
            }
            if (was_waiting) {
                notify_wait_downloaded(owner_id, dir_row);
            }
        }));

#ifdef IS_APP_UI_CLIENT
    // Light, not Selective: a client keeps the full catalogue and fetches payloads on
    // demand. Narrowing the catalogue itself is opt-in (Selective) and must not be the
    // default — a node that never learns a vector exists cannot repair itself.
    set_mode(DfsMode::Light);
#endif

    // #ifdef IS_RC
    //     set_mode(DfsMode::Light);
    // #endif

    //     auto settings = Utils::read_settings();
    //     if (settings.dfs_mode.has_value()) {
    //         if (settings.dfs_mode.value() == DfsMode::Light) {
    //             set_mode(DfsMode::Light);
    //         } /*else {
    //             settings.dfs_mode = this->dfs_mode_;
    //             Utils::write_settings(settings);
    //         }*/
    //     }
}

DfsService::~DfsService() {
    prepare_shutdown();
    eLog("DfsService::~DfsService()");
}

Dfs::VectorSync &DfsService::vector_sync() {
    return *vector_sync_;
}

DfsService::FileEvent &DfsService::stored_event() noexcept {
    return stored_event_;
}

DfsService::FileEvent &DfsService::added_event() noexcept {
    return added_event_;
}

DfsService::FileEvent &DfsService::updated_event() noexcept {
    return updated_event_;
}

DfsService::FileIdEvent &DfsService::removed_event() noexcept {
    return removed_event_;
}

DfsService::FileIdEvent &DfsService::local_removed_event() noexcept {
    return local_removed_event_;
}

DfsService::FileEvent &DfsService::uploaded_event() noexcept {
    return uploaded_event_;
}

DfsService::ProgressEvent &DfsService::upload_progress_event() noexcept {
    return upload_progress_event_;
}

DfsService::FileEvent &DfsService::downloaded_event() noexcept {
    return downloaded_event_;
}

DfsService::ProgressEvent &DfsService::download_progress_event() noexcept {
    return download_progress_event_;
}

DfsService::FileEvent &DfsService::wait_downloaded_event() noexcept {
    return wait_downloaded_event_;
}

ExtraChain::Core::Event<> &DfsService::collection_downloaded_event() noexcept {
    return collection_downloaded_event_;
}

DfsService::CollectionEvent &DfsService::collection_changed_event() noexcept {
    return collection_changed_event_;
}

DfsService::VectorRowEvent &DfsService::vector_row_added_event() noexcept {
    return vector_row_added_event_;
}

DfsService::VectorRowEvent &DfsService::vector_row_removed_event() noexcept {
    return vector_row_removed_event_;
}

bool DfsService::is_priority(const ActorId &actor_id) const {
    // The genesis namespace holds the shared templates. It is synced first, but it has no write right.
    if (actor_id == node->network_id()) {
        return true;
    }

    const auto actor_ids = node->account_controller()->accounts_ids();
    return std::ranges::find(actor_ids, actor_id) != actor_ids.end() || contains_priority_actor(actor_id);
}

bool DfsService::is_priority(const Dfs::FileLink &file_link) const {
    return is_priority(file_link.owner_id) || contains_priority_file_link(file_link);
}

void DfsService::notify_stored(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    stored_event_.publish(owner_id, dir_row);
}

void DfsService::notify_added(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    added_event_.publish(owner_id, dir_row);
}

void DfsService::notify_updated(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    updated_event_.publish(owner_id, dir_row);
}

void DfsService::notify_removed(const ActorId &owner_id, const std::string &file_id) {
    removed_event_.publish(owner_id, file_id);
}

void DfsService::notify_local_removed(const ActorId &owner_id, const std::string &file_id) {
    local_removed_event_.publish(owner_id, file_id);
}

void DfsService::notify_uploaded(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    uploaded_event_.publish(owner_id, dir_row);
}

void DfsService::notify_upload_progress(const ActorId &owner_id, const std::string &file_id, int progress) {
    upload_progress_event_.publish(owner_id, file_id, progress);
}

void DfsService::notify_downloaded(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    downloaded_event_.publish(owner_id, dir_row);
}

void DfsService::notify_download_progress(const ActorId &owner_id, const std::string &file_id, int progress) {
    download_progress_event_.publish(owner_id, file_id, progress);
}

void DfsService::notify_wait_downloaded(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    wait_downloaded_event_.publish(owner_id, dir_row);
}

void DfsService::notify_collection_downloaded() {
    collection_downloaded_event_.publish();
}

void DfsService::notify_collection_changed(const ActorId                 &owner_id,
                                           const Dfs::DirRow             &dir_row,
                                           const HistoricalCollectionRow &historical_row) {
    collection_changed_event_.publish(owner_id, dir_row, historical_row);
}

void DfsService::notify_vector_row_added(const ActorId &owner_id, const Dfs::DirRow &dir_row, const DbRow &row) {
    vector_row_added_event_.publish(owner_id, dir_row, row);
}

void DfsService::notify_vector_row_removed(const ActorId &owner_id, const Dfs::DirRow &dir_row, const DbRow &row) {
    vector_row_removed_event_.publish(owner_id, dir_row, row);
}

void DfsService::prepare_shutdown() {
    {
        std::lock_guard lock(delayed_tasks_mutex_);
        delayed_tasks_stopped_ = true;
        for (const auto &task : delayed_tasks_) {
            task->cancel();
        }
        delayed_tasks_.clear();
    }
    dirs_manager_.stop();
    vector_write_budget_->budget.stop();
    vector_sync_->stop();
    load_manager_.stop();
}

void DfsService::schedule_after(std::chrono::steady_clock::duration delay, std::function<void()> callback) {
    // Arm timers before inactive-task cleanup can discard their pending registration.
    boost::asio::dispatch(node->serial_executor(), [this, delay, callback = std::move(callback)]() mutable {
        std::lock_guard lock(delayed_tasks_mutex_);
        if (delayed_tasks_stopped_)
            return;
        auto task = ExtraChain::Core::DeadlineTask::create(node->serial_executor(), std::move(callback));
        task->schedule_after(delay);
        std::erase_if(delayed_tasks_, [](const auto &pending) {
            return !pending->active();
        });
        delayed_tasks_.push_back(task);
    });
}

std::shared_ptr<DbConnector> DfsService::get_db_instance() {
    return dirs_manager_.get_db_instance();
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_file(const ActorId               &owner_id,
                                                                 const ActorId               &author_id,
                                                                 const std::filesystem::path &file_path,
                                                                 const std::string           &visual_folder,
                                                                 const std::string           &visual_name,
                                                                 Dfs::DataSecurity            data_security,
                                                                 const Dfs::DataSecurityData &security_data) {
    const auto author_actor = node->account_controller()->current_profile().get_actor(author_id);
    const auto owner_actor  = node->account_controller()->current_profile().get_actor(owner_id);
    if (!author_actor.has_value())
        return std::unexpected(Dfs::DfsError::NoAuthorActor);
    if (!owner_actor.has_value()
        && !(data_security == Dfs::DataSecurity::Actor && visual_folder == ":DApp:Chat:Invite"))
        return std::unexpected(Dfs::DfsError::NoOwnerActor);
    // TODO: move this checks to fn
    if (visual_folder.contains("'") || visual_name.contains("'")) {
        return std::unexpected(Dfs::DfsError::InvalidName);
    }
    // if (!visual_folder.empty()) {
    //     if (visual_folder.front() == ':') {
    //         if (visual_folder == Dfs::Basic::TEMPLATE_COLLECTION
    //             || visual_folder == Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE)
    //             return std::unexpected(Dfs::DfsError::WrongTemplate);
    //         if (visual_folder != Dfs::Basic::TEMPLATE_CHAT)
    //             return std::unexpected(Dfs::DfsError::WrongTemplate);
    //         // if (:DApp) -> Check if :ActorId is DAppMaster && allow to create his folder everyone
    //     }
    // }

    if (data_security == Dfs::DataSecurity::Self) {
        auto search_result = find_file_self(owner_id, visual_name);
        if (search_result.has_value() && search_result->folder == visual_folder) {
            return std::unexpected(Dfs::DfsError::DirDuplicate);
        }
    } else {
        auto search_result =
            Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(dirs_manager_.get_db_instance(),
                                                                              owner_id,
                                                                              visual_folder,
                                                                              visual_name);
        if (search_result.has_value()) {
            return std::unexpected(Dfs::DfsError::DirDuplicate);
        }
    }

    auto fpath_result = FsPath::create(file_path);
    if (!fpath_result.has_value()) {
        return std::unexpected(Dfs::DfsError::NotFile);
    }

    auto fpath         = fpath_result.value();
    auto new_file_path = fpath;

    auto has_read_perm = fpath.has_read_permission();
    if (!has_read_perm.has_value()) {
        return std::unexpected(Dfs::DfsError::NotReadable);
    }
    if (!has_read_perm.value()) {
        return std::unexpected(Dfs::DfsError::NotReadable);
    }

    if (fpath.is_directory()) {
    }

    auto file_size_ = fpath.file_size();
    if (!file_size_.has_value()) {
        return std::unexpected(Dfs::DfsError::NotFile);
    }

    constexpr uintmax_t MB_700 = 700ULL * 1024 * 1024; // 734'003'200
    // constexpr uintmax_t GB_10 = 10ULL * 1024 * 1024 * 1024; // 10'737'418'240
    if (file_size_.value() > MB_700) {
        return std::unexpected(Dfs::DfsError::MaxFileSize);
    }

    // TODO: check path, check :***
    auto name_res = NameValidator::validate(visual_name);
    if (!name_res.has_value()) {
        eLog("[Dfs] Can't load file: invalid name");
        return std::unexpected(Dfs::DfsError::InvalidName);
    }

    if (!new_file_path.exists()) {
        eLog("[Dfs] Can't load file: file doesn't exist");
        return std::unexpected(Dfs::DfsError::NotExists);
    }

    if (!new_file_path.is_regular_file()) {
        eLog("[Dfs] This is not a file");
        return std::unexpected(Dfs::DfsError::NotFile);
    }

    std::ifstream my_file(new_file_path.native());
    if (!my_file) {
        eLog("[Dfs] Can't read file");
        return std::unexpected(Dfs::DfsError::NotReadable);
    }
    my_file.close();

    auto file_size_result = new_file_path.file_size();
    if (!file_size_result.has_value()) {
        eWarning("[Dfs] Can't size file");
        return std::unexpected(Dfs::DfsError::NotReadable);
    }
    auto file_size = file_size_result.value();
    // if size == 0 -> return
    // if (!writeAvailable(file_size)) {
    //     return std::unexpected(Dfs::DfsError::StorageFull);
    // }

    std::string file_id      = create_file_id(file_path);
    auto        dfs_path     = Dfs::Path::file_path(owner_id, file_id).value();
    const auto  place_in_dfs = dfs_path.native().parent_path();

    try {
        std::filesystem::create_directories(place_in_dfs);
    } catch (const std::exception &e) {
        eWarning("[Dfs] Failed to create directory: {}", e.what());
        return std::unexpected(Dfs::DfsError::NotWritable);
    }

    if (dfs_path.exists()) {
        // TODO: maybe just regen id?
        // TODO: check from dir rows
        // auto dfs_path_file_size = dfs_path.file_size();
        // if (dfs_path_file_size.has_value()) {
        //     if (dfs_path_file_size.value() == fileSize) {
        //         return std::unexpected(Dfs::DfsError::Unknown);
        //     }
        // }

        // std::string dfs_file_hash = Utils::calculate_hash_file(dfs_path).value();
        // if (file_hash == dfs_file_hash) {
        //     eWarning("[Dfs] File already in dfs");
        //     return std::unexpected(Dfs::DfsError::AlreadyExists);
        // }
    }

    if (data_security == Dfs::DataSecurity::Public) {
        try {
            std::filesystem::create_directories(place_in_dfs.c_str());
            std::filesystem::copy(new_file_path.native(), dfs_path.native());
        } catch (std::filesystem::filesystem_error const &err) {
            eWarning("[Dfs] Copy error: {}", err.what());
            return std::unexpected(Dfs::DfsError::NotWritable);
        }
    } else {
        //  eLog("security_data = {}", security_data);
    }

    if (data_security == Dfs::DataSecurity::Self) {
        if (auto *security_self = std::get_if<Dfs::DataSecuritySelf>(&security_data)) {
            auto actor = node->account_controller()->current_profile().get_actor(security_self->my_actor);
            if (!actor.has_value()) {
                return std::unexpected(Dfs::DfsError::Unknown);
            }

            auto res = actor->get().key().encrypt_self_file(new_file_path, dfs_path);
            if (!res.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    if (data_security == Dfs::DataSecurity::Actor) {
        if (auto *security_actor = std::get_if<Dfs::DataSecurityActor>(&security_data)) {
            auto sender   = node->account_controller()->current_profile().get_actor(security_actor->sender_id);
            auto receiver = node->actor_index()->read_actor_old(security_actor->receiver_id);
            if (!sender.has_value() || receiver.empty()) {
                return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
            }
            auto res = sender->get().key().encrypt_file(new_file_path, dfs_path, receiver.key().public_key());
            if (!res.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    if (data_security == Dfs::DataSecurity::Key) {
        if (auto *security_key = std::get_if<Dfs::DataSecurityKey>(&security_data)) {
            auto res = Cryptography::symmetric_encrypt_file(new_file_path, dfs_path, security_key->key);
            if (!res.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    auto names_result =
        this->encrypt_name(visual_name,
                           visual_folder.empty() ? std::nullopt : std::make_optional(visual_folder),
                           data_security,
                           security_data);
    if (!names_result.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }
    auto [visual_name_new, visual_folder_new] = names_result.value();

    const auto file_hash_result = Utils::calculate_hash_file(dfs_path);
    if (!file_hash_result.has_value() || !FileIo::sync(dfs_path.native()).has_value()) {
        std::error_code error;
        std::filesystem::remove(dfs_path.native(), error);
        return std::unexpected(Dfs::DfsError::NotReadable);
    }
    std::string file_hash     = file_hash_result.value();
    auto        file_size_dfs = dfs_path.file_size();
    if (!file_size_dfs.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    // auto search_result2 = Dfs::Tables::ActorDirFile::search_file_by_folder_and_name(owner_id,
    //                                                                                 visual_folder_new.has_value()
    //                                                                                     ?
    //                                                                                     visual_folder_new.value()
    //                                                                                     : "",
    //                                                                                 visual_name_new);
    // if (search_result2.has_value()) {
    //     return std::unexpected(Dfs::DfsError::DirDuplicate);
    // }

    // if (Dfs::Tables::ActorDirFile::search_file_by_hash(owner_id, file_hash).has_value()) {
    //     try {
    //         std::filesystem::remove(dfs_path.native());
    //     } catch (const std::exception &) {
    //     }
    //     return std::unexpected(Dfs::DfsError::DirDuplicate);
    // }

    // create new dir row
    Dfs::DirRow dir_row = { .actor_id      = author_id,
                            .owner_id      = owner_id,
                            .file_id       = file_id,
                            .prev_file_id  = "",
                            .hash          = file_hash,
                            .folder        = visual_folder_new,
                            .name          = visual_name_new,
                            .size          = file_size_dfs.value(),
                            .created       = 0,
                            .last_modified = 0,
                            .type          = Dfs::FileType::File,
                            .encryption    = data_security != Dfs::DataSecurity::Public,
                            .state         = Dfs::FileState::Ready };

    const auto &metadata_actor = owner_actor.has_value() ? owner_actor.value().get() : author_actor.value().get();
    auto        res            = Dfs::Tables::DirsFile::ActorSpace::add_dir_row(dirs_manager_.get_db_instance(),
                                                                                owner_id,
                                                                                dir_row,
                                                                                metadata_actor);
    if (!res) {
        std::error_code error;
        std::filesystem::remove(dfs_path.native(), error);
        return std::unexpected(Dfs::DfsError::DirError);
    }

    increaseSizeTaken(dir_row.size);
    m_totalDfsSize += dir_row.size; // TODO: is need at this place?

    // TODO: Fragments: create

    // insertToFiles(dir_row);
    notify_stored(owner_id, dir_row);
    notify_added(owner_id, dir_row);

    broadcast_stored(owner_id, dir_row);

    // load_manager_.broadcast_stored_file(owner_id, dir_row.file_id);
    load_manager_.broadcast_file_exist(owner_id, dir_row.file_id);

    notify_upload_progress(owner_id, file_id, 0);

    return dir_row;
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_file(const ActorId               &owner_id,
                                                                 const ActorId               &author_id,
                                                                 const std::filesystem::path &file_path,
                                                                 Dfs::ServiceFolder           service_folder,
                                                                 const std::string           &visual_name,
                                                                 Dfs::DataSecurity            data_security,
                                                                 const Dfs::DataSecurityData &security_data) {
    std::string visual_path;

    switch (service_folder) {
    case Dfs::ServiceFolder::Collection:
        visual_path = Dfs::Basic::TEMPLATE_COLLECTION;
        break;
    case Dfs::ServiceFolder::CollectionTemplate:
        visual_path = Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE;
        break;
    case Dfs::ServiceFolder::Chat:
        visual_path = Dfs::Basic::TEMPLATE_CHAT;
        break;
    case Dfs::ServiceFolder::Contracts:
        visual_path = Dfs::Basic::TEMPLATE_CONTRACTS;
        break;
    case Dfs::ServiceFolder::Base:
        break;
    }

    return store_file(owner_id, author_id, file_path, visual_path, visual_name, data_security, security_data);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_data_as_file(
    const ActorId                  &owner_id,
    const ActorId                  &author_id,
    const std::vector<std::uint8_t> data,
    const std::string              &visual_folder,
    const std::string              &visual_name,
    Dfs::DataSecurity               data_security,
    const Dfs::DataSecurityData    &security_data) {
    std::string file_temp = create_file_id("data");
    std::string temp_path = fmt::format("tmp/{}", file_temp);

    std::ofstream temp_file(temp_path, std::ios::binary);
    if (!temp_file) {
        eWarning("[Dfs] Can't create temp file {}", temp_path);
        return std::unexpected(Dfs::DfsError::NotWritable);
    }

    temp_file.write(reinterpret_cast<const char *>(data.data()), data.size());
    temp_file.close();

    auto result =
        store_file(owner_id, author_id, temp_path, visual_folder, visual_name, data_security, security_data);

    std::filesystem::remove(temp_path);

    return result;
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_folder(
    const ActorId                    &owner_id,
    const std::string                &folder_name,
    const std::optional<std::string> &parent_folder_id,
    Dfs::DataSecurity                 data_security,
    const Dfs::DataSecurityData      &security_data) {
    if (folder_name.empty() || folder_name.contains("'")) {
        return std::unexpected(Dfs::DfsError::InvalidFolderName);
    }

    auto name_res = NameValidator::validate(folder_name);
    if (!name_res.has_value()) {
        eLog("[Dfs] Can't create folder: invalid name");
        return std::unexpected(Dfs::DfsError::InvalidName);
    }

    auto db_instance = dirs_manager_.get_db_instance();

    if (parent_folder_id.has_value() && !parent_folder_id->empty()) {
        auto is_folder_res =
            DfsT::DirsFile::ActorSpace::is_folder(db_instance, owner_id, parent_folder_id.value());
        if (!is_folder_res.has_value()) {
            return std::unexpected(Dfs::DfsError::FolderNotFound);
        }
        if (!is_folder_res.value()) {
            return std::unexpected(Dfs::DfsError::ParentNotFolder);
        }
    }

    auto search_result = DfsT::DirsFile::ActorSpace::search_file_by_folder_and_name(db_instance,
                                                                                    owner_id,
                                                                                    parent_folder_id.value_or(""),
                                                                                    folder_name);
    if (search_result.has_value()) {
        return std::unexpected(Dfs::DfsError::DirDuplicate);
    }

    std::string file_id = create_file_id_from("folder:" + folder_name);

    auto author_actor = node->account_controller()->current_profile().get_actor(owner_id);
    if (!author_actor.has_value()) {
        return std::unexpected(Dfs::DfsError::NoOwnerActor);
    }

    std::string stored_name = folder_name;
    bool        encrypted   = false;

    if (data_security == Dfs::DataSecurity::Self) {
        if (auto *security_self = std::get_if<Dfs::DataSecuritySelf>(&security_data)) {
            auto actor = node->account_controller()->current_profile().get_actor(security_self->my_actor);
            if (!actor.has_value()) {
                return std::unexpected(Dfs::DfsError::NoOwnerActor);
            }
            auto encrypted_name = actor->get().key().encrypt_self(ByteArray(folder_name).toBytes());
            if (!encrypted_name.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
            stored_name = Utils::to_base64(encrypted_name.value());
            encrypted   = true;
        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    std::string folder_hash = Utils::calculate_hash(
        fmt::format("folder:{}:{}:{}", owner_id.to_string(), folder_name, parent_folder_id.value_or("")));

    Dfs::DirRow dir_row = { .actor_id      = owner_id,
                            .owner_id      = owner_id,
                            .file_id       = file_id,
                            .prev_file_id  = std::nullopt,
                            .hash          = folder_hash,
                            .folder        = parent_folder_id,
                            .name          = stored_name,
                            .size          = 0,
                            .created       = 0,
                            .last_modified = 0,
                            .type          = Dfs::FileType::Folder,
                            .encryption    = encrypted,
                            .state         = Dfs::FileState::Ready };

    auto res = DfsT::DirsFile::ActorSpace::add_dir_row(db_instance, owner_id, dir_row, author_actor->get());
    if (!res) {
        return std::unexpected(Dfs::DfsError::DirError);
    }

    notify_stored(owner_id, dir_row);
    notify_added(owner_id, dir_row);

    broadcast_stored(owner_id, dir_row);

    eLog("[Dfs] Folder '{}' created with file_id {}", folder_name, file_id);
    return dir_row;
}

std::expected<std::vector<Dfs::DirRow>, Dfs::DfsError> DfsService::get_folders(const ActorId &owner_id) {
    return DfsT::DirsFile::ActorSpace::get_folders(dirs_manager_.get_db_instance(), owner_id);
}

std::expected<std::vector<Dfs::DirRow>, Dfs::DfsError> DfsService::get_folder_contents(
    const ActorId     &owner_id,
    const std::string &folder_file_id) {
    return DfsT::DirsFile::ActorSpace::get_folder_contents(dirs_manager_.get_db_instance(),
                                                           owner_id,
                                                           folder_file_id);
}

std::expected<std::vector<Dfs::DirRow>, Dfs::DfsError> DfsService::get_folder_path(
    const ActorId     &owner_id,
    const std::string &folder_file_id) {
    return DfsT::DirsFile::ActorSpace::get_folder_path(dirs_manager_.get_db_instance(), owner_id, folder_file_id);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::move_to_folder(
    const ActorId                    &owner_id,
    const std::string                &file_id,
    const std::optional<std::string> &new_folder_id) {
    auto db_instance = dirs_manager_.get_db_instance();

    auto dir_row_res = DfsT::DirsFile::ActorSpace::get_dir_row(db_instance, owner_id, file_id, "file_id");
    if (!dir_row_res.has_value()) {
        return std::unexpected(Dfs::DfsError::NotExists);
    }
    auto dir_row = dir_row_res.value();

    if (new_folder_id.has_value() && !new_folder_id->empty()) {
        auto is_folder = DfsT::DirsFile::ActorSpace::is_folder(db_instance, owner_id, new_folder_id.value());
        if (!is_folder.has_value()) {
            return std::unexpected(Dfs::DfsError::FolderNotFound);
        }
        if (!is_folder.value()) {
            return std::unexpected(Dfs::DfsError::ParentNotFolder);
        }

        if (dir_row.is_folder()) {
            auto valid = DfsT::DirsFile::ActorSpace::validate_folder_hierarchy(db_instance,
                                                                               owner_id,
                                                                               file_id,
                                                                               new_folder_id.value());
            if (!valid.has_value() || !valid.value()) {
                return std::unexpected(Dfs::DfsError::FolderCycle);
            }
        }
    }

    auto author_actor = node->account_controller()->current_profile().get_actor(owner_id);
    if (!author_actor.has_value()) {
        return std::unexpected(Dfs::DfsError::NoOwnerActor);
    }

    if (dir_row.state == Dfs::FileState::Removed
        || dir_row.metadata_revision >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return std::unexpected(Dfs::DfsError::NotExists);
    dir_row.folder            = new_folder_id;
    dir_row.metadata_revision = std::max<std::uint64_t>(Utils::current_date_ms(), dir_row.metadata_revision + 1);
    dir_row.last_modified     = dir_row.metadata_revision;

    auto sign = author_actor->get().key().sign(dir_row.calculate_hash(owner_id));
    if (!sign.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }
    dir_row.sign = sign.value();

    auto updated = Dfs::store_catalog_metadata(db_instance, dir_row, author_actor.value().get().to_public());
    if (!updated.has_value() || !updated.value().changed) {
        return std::unexpected(Dfs::DfsError::DirError);
    }

    notify_stored(owner_id, dir_row);

    broadcast_stored(owner_id, dir_row);

    eLog("[Dfs] File {} moved to folder {}", file_id, new_folder_id.value_or("root"));
    return dir_row;
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_folder_dapp(const ActorId &owner_id,
                                                                        const ActorId &dmaster_id) {
    eUnimplemented;
    return { };
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_template(
    const ActorId                 &owner_id,
    const Dfs::CollectionTemplate &collection_template) {
    if (!collection_template.to_db_schema().has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    // TODO: check if another dublicate template exists
    // need new function in utils

    auto schema = collection_template.to_db_schema();
    if (!schema.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }
    auto sql = schema->to_sql();
    if (!sql.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    auto json = Json::serialize(collection_template);
    return store_data_as_file(owner_id,
                              owner_id,
                              ByteArray(json).toVector(),
                              Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                              collection_template.name(),
                              Dfs::DataSecurity::Public);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_collection(
    const ActorId                 &owner_id,
    const ActorId                 &author_id,
    const std::string             &visual_name,
    const Dfs::CollectionTemplate &collection_template,
    Dfs::DataSecurity              data_security,
    const Dfs::DataSecurityData   &security_data) {
    auto db_instance = dirs_manager_.get_db_instance();
    auto search_result =
        Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(db_instance,
                                                                          owner_id,
                                                                          Dfs::Basic::TEMPLATE_COLLECTION,
                                                                          visual_name);
    if (search_result.has_value()) {
        return std::unexpected(Dfs::DfsError::DirDuplicate);
    }

    auto author_actor = node->account_controller()->current_profile().get_actor(author_id);
    if (!author_actor.has_value()) {
        return std::unexpected(Dfs::DfsError::NoAuthorActor);
    }

    std::string file_id  = create_file_id_from("db");
    auto        dfs_path = Dfs::Path::file_path(owner_id, file_id).value();
    auto        actor    = node->account_controller()->current_profile().get_actor(owner_id);
    if (!actor.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    // TODO: add author, not only owner
    auto chain = HistoricalCollection::create(node,
                                              actor.value(),
                                              owner_id,
                                              file_id,
                                              collection_template,
                                              data_security,
                                              security_data);
    if (!chain.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    auto [collection_hash, collection_size] =
        Dfs::Tables::DirsFile::ActorSpace::calculate_collection_hash_size(owner_id, file_id);

    Dfs::DirRow dir_row = { .actor_id      = author_id,
                            .owner_id      = owner_id,
                            .file_id       = file_id,
                            .prev_file_id  = "",
                            .hash          = collection_hash,
                            .folder        = Dfs::Basic::TEMPLATE_COLLECTION,
                            .name          = visual_name,
                            .size          = collection_size,
                            .created       = 0,
                            .last_modified = 0,
                            .type          = Dfs::FileType::Collection,
                            .encryption    = data_security != Dfs::DataSecurity::Public,
                            .state         = Dfs::FileState::Ready };

    bool add_dir_row_result =
        Dfs::Tables::DirsFile::ActorSpace::add_dir_row(db_instance, owner_id, dir_row, actor.value());
    if (!add_dir_row_result) {
        return std::unexpected(Dfs::DfsError::DirError);
    }

    // insertToFiles(dir_row);
    notify_stored(owner_id, dir_row);
    broadcast_stored(owner_id, dir_row);

    return dir_row;
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_collection(
    const ActorId               &owner_id,
    const ActorId               &author_id,
    const std::string           &visual_name,
    const ActorId               &template_actor_id,
    const std::string           &template_file_id,
    Dfs::DataSecurity            data_security,
    const Dfs::DataSecurityData &security_data) {
    // if visual_name empty -> return
    // if template not exists -> return
    auto collection_template =
        Dfs::Tables::DirsFile::ActorSpace::get_collection_template_file_id(template_actor_id, template_file_id);

    if (!collection_template.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    return store_collection(owner_id,
                            author_id,
                            visual_name,
                            collection_template.value(),
                            data_security,
                            security_data);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_vector(const ActorId                 &owner_id,
                                                                   const ActorId                 &author_id,
                                                                   const std::string             &visual_name,
                                                                   const Dfs::DfsTemplateVariant &vector_template,
                                                                   Dfs::DataSecurity              data_security,
                                                                   const Dfs::DataSecurityData   &security_data) {
    auto template_result = Dfs::read_template_from_variant(vector_template);
    if (!template_result.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }
    return store_vector_impl(owner_id,
                             author_id,
                             visual_name,
                             template_result->first,
                             data_security,
                             security_data,
                             Dfs::FileType::Vector);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_vector_impl(
    const ActorId                 &owner_id,
    const ActorId                 &author_id,
    const std::string             &visual_name,
    const Dfs::CollectionTemplate &collection_template,
    Dfs::DataSecurity              data_security,
    const Dfs::DataSecurityData   &security_data,
    Dfs::FileType                  file_type) {
    auto db_instance = dirs_manager_.get_db_instance();

    const std::string &folder_template =
        (file_type == Dfs::FileType::Dictionary) ? Dfs::Basic::TEMPLATE_DICTIONARY : Dfs::Basic::TEMPLATE_VECTOR;

    if (data_security == Dfs::DataSecurity::Self) {
        auto search_result = find_file_self(owner_id, visual_name);
        if (search_result.has_value() && search_result->folder == folder_template) {
            return std::unexpected(Dfs::DfsError::DirDuplicate);
        }
    } else {
        auto search_result = Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(db_instance,
                                                                                               owner_id,
                                                                                               folder_template,
                                                                                               visual_name);
        if (search_result.has_value()) {
            return std::unexpected(Dfs::DfsError::DirDuplicate);
        }
    }

    std::string file_id  = create_file_id_from("db");
    auto        dfs_path = Dfs::Path::file_path(owner_id, file_id).value();
    auto        actor    = node->account_controller()->current_profile().get_actor(owner_id);
    if (!actor.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    try {
        auto parent_dir = dfs_path.parent_path();
        if (!parent_dir.has_value()) {
            return std::unexpected(Dfs::DfsError::NotWritable);
        }
        std::filesystem::create_directories(parent_dir->native());
    } catch (const std::exception &e) {
        eWarning("[Dfs] Failed to create directory: {}", e.what());
        return std::unexpected(Dfs::DfsError::NotWritable);
    }

    auto dfs_vector = DfsVector::create(node,
                                        actor.value(),
                                        owner_id,
                                        file_id,
                                        collection_template,
                                        data_security,
                                        security_data,
                                        file_type);
    if (!dfs_vector.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    auto author_actor = node->account_controller()->current_profile().get_actor(author_id);
    if (!author_actor.has_value()) {
        return std::unexpected(Dfs::DfsError::NoAuthorActor);
    }

    auto names_result = this->encrypt_name(visual_name, std::nullopt, data_security, security_data);
    if (!names_result.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }
    auto [visual_name_new, _] = names_result.value();

    auto vector_hash = dfs_vector->data_hash_size();
    if (!vector_hash.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    const auto schema = dfs_vector->read_template();
    if (!schema.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }
    Dfs::DirRow dir_row = { .actor_id      = author_id,
                            .owner_id      = owner_id,
                            .file_id       = file_id,
                            .prev_file_id  = "",
                            .hash          = vector_hash.value().first,
                            .template_hash = Dfs::vector_template_hash(schema.value()),
                            .folder        = folder_template,
                            .name          = visual_name_new,
                            .size          = vector_hash.value().second,
                            .created       = 0,
                            .last_modified = 0,
                            .type          = file_type,
                            .encryption    = data_security != Dfs::DataSecurity::Public,
                            .state         = Dfs::FileState::Ready };

    bool add_dir_row_result =
        Dfs::Tables::DirsFile::ActorSpace::add_dir_row(db_instance, owner_id, dir_row, actor.value());
    if (!add_dir_row_result) {
        return std::unexpected(Dfs::DfsError::DirError);
    }

    notify_stored(owner_id, dir_row);
    broadcast_stored(owner_id, dir_row);

    std::expected<Dfs::Packets::DfsVectorContentPackage, DfsVectorError> rows =
        dfs_vector->generate_content_package();
    if (!rows.has_value()) {
        if (rows.error() == DfsVectorError::CollectionEmpty) {
            Dfs::Packets::DfsVectorContentPackage empty_package;
            empty_package.owner_id = owner_id;
            empty_package.file_id  = file_id;
            node->network()->send_broadcast(empty_package, MessageType::DfsVectorCreation);
            return dir_row;
        }
        eCritical("[DfsCollection] Can't find row for {} and {}", owner_id, file_id);
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    node->network()->send_broadcast(rows.value(), MessageType::DfsVectorCreation);

    return dir_row;
}

// The root is read and stored under the lock of the rows: of two threads that write a row each, the slower one
// must not put back the root of before the other row
std::optional<Dfs::DirRow> DfsService::store_vector_state(DfsVector         &vector,
                                                          const ActorId     &owner_id,
                                                          const std::string &file_id,
                                                          std::uint64_t      timestamp) {
    const auto lock     = load_manager_.lock_file({ .owner_id = owner_id, .file_id = file_id });
    const auto root     = vector.data_hash_size();
    const auto database = dirs_manager_.get_db_instance();
    auto       dir_row  = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(database, owner_id, file_id);
    if (!root.has_value() || !dir_row.has_value() || dir_row.value().state == Dfs::FileState::Removed) {
        return std::nullopt;
    }
    dir_row.value().hash          = root.value().first;
    dir_row.value().size          = root.value().second;
    dir_row.value().last_modified = std::max(dir_row.value().last_modified, timestamp);
    if (!Dfs::Tables::DirsFile::ActorSpace::update_file_metadata(database, owner_id, dir_row.value(), false)) {
        return std::nullopt;
    }
    return std::move(dir_row.value());
}

bool DfsService::add_vector_row(const ActorId               &owner_id,
                                const std::string           &file_id,
                                DbRow                        row,
                                const ActorId               &signer_id,
                                const Dfs::DataSecurityData &security_data,
                                bool                         thothed) {
    eLog("[Dfs] add_vector_row: owner={}, file_id={}", owner_id.to_string(), file_id);
    auto res = this->make_vector(owner_id, file_id, false, signer_id, security_data);
    if (!res.has_value()) {
        eWarning("[Dfs] Can't find vector {} / {}", owner_id, file_id);
        return false;
    }

    auto &[dir_row, dfs_vector] = res.value();
    auto operation_res          = dfs_vector.store_add(row);
    if (!operation_res) {
        eWarning("[Dfs] Can't store to vector {} / {}", owner_id, file_id);
        return false;
    }
    // get and exists check id?

    if (auto stored = store_vector_state(dfs_vector, owner_id, file_id, std::stoull(row.at("timestamp")));
        stored.has_value()) {
        dir_row = std::move(stored.value());
    }

    if (row.at("status") == "1") {
        notify_vector_row_added(owner_id, dir_row, row);
    } else {
        notify_vector_row_removed(owner_id, dir_row, row);
    }

    auto package =
        Dfs::Packets::VectorRowAdd { .owner_id = owner_id, .file_id = file_id, .row = row, .thothed = thothed };
    node->network()->send_broadcast(package, MessageType::DfsVectorAdd);
    forward_legacy_vector_row(dir_row, row);

    return operation_res;
}

bool DfsService::rebroadcast_vector_row(const ActorId     &owner_id,
                                        const std::string &file_id,
                                        const std::string &primary_data) {
    if (!node || !node->network()->is_active_connection_exists()) {
        return false;
    }

    auto row = read_vector_row(owner_id, file_id, primary_data);
    if (!row.has_value()) {
        return false;
    }

    auto package = Dfs::Packets::VectorRowAdd {
        .owner_id = owner_id,
        .file_id  = file_id,
        .row      = row.value(),
    };
    return !node->network()->send_broadcast(package, MessageType::DfsVectorAdd).empty();
}

std::optional<std::string> DfsService::add_file_id(const ActorId     &network_id,
                                                   const ActorId     &vector_owner_id,
                                                   const std::string &vector_file_id,
                                                   const ActorId     &owner_id,
                                                   const std::string &file_id,
                                                   const ActorId     &signer_id,
                                                   int                state,
                                                   Dfs::FileIdState   with_state) {
    auto file_row = read_file_status(network_id,
                                     with_state == Dfs::FileIdState::With ? "FilesListState" : "FilesList",
                                     Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE);
    if (!file_row.has_value()) {
        return std::nullopt;
    }

    if (file_row->state != Dfs::FileState::Ready) {
        add_to_waiting_file(network_id, file_row->file_id);
        request_file(network_id, file_row->file_id);
        return std::nullopt;
    }

    auto files_id_data = Dfs::FileIdData { .id        = Utils::generate_random_hex(20),
                                           .timestamp = 0,
                                           .actor     = signer_id,
                                           .owner     = owner_id,
                                           .file_id   = file_id,
                                           .state     = state };

    auto db_row = Utils::to_dbrow(files_id_data);
    if (with_state == Dfs::FileIdState::Without) {
        db_row.erase("state");
    }

    auto res = add_vector_row(vector_owner_id, vector_file_id, db_row, signer_id);
    if (!res) {
        return std::nullopt;
    }

    return files_id_data.id;
}

bool DfsService::remove_vector_row(const ActorId     &owner_id,
                                   const std::string &file_id,
                                   const std::string &primary_data,
                                   const ActorId     &signer_id) {
    auto res = make_vector(owner_id, file_id, false, signer_id);
    if (!res.has_value()) {
        return false;
    }

    auto &[dir_row, dfs_vector] = res.value();
    auto row                    = dfs_vector.remove(primary_data);
    if (!row.has_value()) {
        return false;
    }

    if (auto stored = store_vector_state(dfs_vector, owner_id, file_id, std::stoull(row->at("timestamp")));
        stored.has_value()) {
        dir_row = std::move(stored.value());
    }

    auto package = Dfs::Packets::VectorRowAdd { .owner_id = owner_id, .file_id = file_id, .row = row.value() };
    node->network()->send_broadcast(package, MessageType::DfsVectorAdd);
    forward_legacy_vector_row(dir_row, row.value());

    // emit vectorRowRemoved(owner_id, dir_row, row);

    // auto package = Dfs::Packets::VectorRowRemove { .owner_id = owner_id, .file_id = file_id, .row = row };
    // node->network()->send_broadcast(package, MessageType::DfsVectorRemove);

    return true;
}

std::expected<DbRow, DfsVectorError> DfsService::read_vector_row(const ActorId               &owner_id,
                                                                 const std::string           &file_id,
                                                                 const std::string           &primary_data,
                                                                 const Dfs::DataSecurityData &security_data,
                                                                 Dfs::FileType                file_type) {
    if (!node_enabled.load()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    auto v = DfsVector::load(node,
                             node->account_controller()->current_profile().main()->get(),
                             owner_id,
                             file_id,
                             Dfs::DataSecurity::Encrypted,
                             security_data,
                             file_type);
    if (!v.has_value()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    auto row = v->read_row(primary_data);
    if (!row.has_value()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    return row;
}

std::expected<std::vector<DbRow>, DfsVectorError> DfsService::read_vector_rows(
    const ActorId               &owner_id,
    const std::string           &file_id,
    const std::string           &where_statement,
    const Dfs::DataSecurityData &security_data,
    Dfs::FileType                file_type,
    const DbRow                 &binds) {
    if (!node_enabled.load()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    auto v = DfsVector::load(node,
                             node->account_controller()->system_actor(),
                             owner_id,
                             file_id,
                             Dfs::DataSecurity::Public,
                             security_data,
                             file_type);

    if (!v.has_value()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    auto row = v->read_rows(where_statement.empty() ? "where status = '1'" : where_statement, binds);
    if (!row.has_value()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    return row;
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_vector(const ActorId               &owner_id,
                                                                   const ActorId               &author_id,
                                                                   const std::string           &visual_name,
                                                                   const ActorId               &template_actor_id,
                                                                   const std::string           &template_file_id,
                                                                   Dfs::DataSecurity            data_security,
                                                                   const Dfs::DataSecurityData &security_data) {
    auto vector_template =
        Dfs::Tables::DirsFile::ActorSpace::get_collection_template_file_id(template_actor_id, template_file_id);
    if (!vector_template.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    auto link =
        Dfs::CollectionTemplateLink { .owner_id = template_actor_id, .file_id = template_file_id, .name = "" };
    return store_vector(owner_id, author_id, visual_name, link, data_security, security_data);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::store_dictionary(
    const ActorId               &owner_id,
    const ActorId               &author_id,
    const std::string           &visual_name,
    Dfs::DataSecurity            data_security,
    const Dfs::DataSecurityData &security_data) {
    auto templ = Dfs::dictionary_template();
    return store_vector_impl(owner_id,
                             author_id,
                             visual_name,
                             templ,
                             data_security,
                             security_data,
                             Dfs::FileType::Dictionary);
}

bool DfsService::dictionary_set_value(const ActorId               &owner_id,
                                      const std::string           &file_id,
                                      const std::string           &key,
                                      const std::string           &value,
                                      const ActorId               &author_id,
                                      const Dfs::DataSecurityData &security_data) {
    DbRow row;
    row["id"]    = key;
    row["value"] = value;
    return add_vector_row(owner_id, file_id, row, author_id, security_data);
}

std::optional<std::string> DfsService::read_dictionary(const ActorId               &owner_id,
                                                       const std::string           &file_id,
                                                       const std::string           &key,
                                                       const Dfs::DataSecurityData &security_data) {
    auto rows = read_vector_rows(owner_id, file_id, "", security_data, Dfs::FileType::Dictionary);
    if (!rows.has_value()) {
        return std::nullopt;
    }

    for (const auto &row : rows.value()) {
        auto it = row.find("id");
        if (it != row.end() && it->second == key) {
            auto val_it = row.find("value");
            if (val_it != row.end()) {
                return val_it->second;
            }
        }
    }
    return std::nullopt;
}

bool DfsService::dictionary_remove_value(const ActorId     &owner_id,
                                         const std::string &file_id,
                                         const std::string &key,
                                         const ActorId     &author_id) {
    return remove_vector_row(owner_id, file_id, key, author_id);
}

std::optional<std::map<std::string, std::string>> DfsService::read_dictionary_rows(
    const ActorId               &owner_id,
    const std::string           &file_id,
    const Dfs::DataSecurityData &security_data) {
    auto rows = read_vector_rows(owner_id, file_id, "", security_data, Dfs::FileType::Dictionary);
    if (!rows.has_value()) {
        return std::nullopt;
    }

    std::map<std::string, std::string> result;
    for (const auto &row : rows.value()) {
        auto id_it  = row.find("id");
        auto val_it = row.find("value");
        if (id_it != row.end() && val_it != row.end()) {
            result[id_it->second] = val_it->second;
        }
    }
    return result;
}

namespace {
    Dfs::DataSecurity collection_security(const Dfs::DataSecurityData &data) {
        if (std::holds_alternative<Dfs::DataSecuritySelf>(data))
            return Dfs::DataSecurity::Self;
        if (std::holds_alternative<Dfs::DataSecurityActor>(data))
            return Dfs::DataSecurity::Actor;
        if (std::holds_alternative<Dfs::DataSecurityKey>(data))
            return Dfs::DataSecurity::Key;
        return Dfs::DataSecurity::Public;
    }
} // namespace

std::expected<DbRow, CollectionError> DfsService::get_collection_row(const ActorId               &owner_id,
                                                                     const std::string           &file_id,
                                                                     uint32_t                     id,
                                                                     const Dfs::DataSecurityData &security_data) {
    auto main_actor = node->account_controller()->system_actor();
    auto chain      = HistoricalCollection::load(node,
                                                 main_actor,
                                                 owner_id,
                                                 file_id,
                                                 collection_security(security_data),
                                                 security_data);
    if (!chain.has_value())
        return std::unexpected(chain.error());
    auto row = chain.value().get_collection_rows("WHERE id=" + std::to_string(id));
    if (!row.has_value())
        return std::unexpected(row.error());
    if (row.value().size() != 1)
        return std::unexpected(CollectionError::CollectionEmpty);
    return row.value().front();
}

std::expected<std::vector<DbRow>, CollectionError> DfsService::get_collection_rows(
    const ActorId               &owner_id,
    const std::string           &file_id,
    const Dfs::DataSecurityData &security_data,
    const std::string           &where_statement) {
    auto main_actor = node->account_controller()->system_actor();
    auto chain      = HistoricalCollection::load(node,
                                                 main_actor,
                                                 owner_id,
                                                 file_id,
                                                 collection_security(security_data),
                                                 security_data);

    if (!chain.has_value()) {
        return std::unexpected(CollectionError::CollectionNotFound);
    }

    auto row = chain->get_collection_rows(where_statement);
    return row;
}

ExpectedDirHistoricalRow DfsService::universal_collection_row(const ActorId               &owner_id,
                                                              const std::string           &file_id,
                                                              DbRow                        row,
                                                              std::uint32_t                id,
                                                              CollectionOperation          type,
                                                              const Dfs::DataSecurityData &security_data) {
    auto db_instance    = dirs_manager_.get_db_instance();
    auto dir_row_result = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_instance, owner_id, file_id);
    if (!dir_row_result.has_value()) {
        return std::unexpected(dir_row_result.error());
    }
    auto owner = node->account_controller()->current_profile().get_actor(owner_id);
    if (!owner.has_value() || dir_row_result.value().state == Dfs::FileState::Removed
        || dir_row_result.value().metadata_revision
               >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return std::unexpected(Dfs::DfsError::NoOwnerActor);
    auto chain = HistoricalCollection::load(node,
                                            owner.value().get(),
                                            owner_id,
                                            file_id,
                                            collection_security(security_data),
                                            security_data);
    if (!chain.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    std::expected<HistoricalCollectionRow, CollectionError> historical_row;
    switch (type) {
    case CollectionOperation::Add:
        historical_row = chain->add_row(row, collection_security(security_data), security_data);
        break;
    case CollectionOperation::Update:
        historical_row = chain->update_row(id, row, collection_security(security_data), security_data);
        break;
    case CollectionOperation::Remove:
        historical_row = chain->remove_row(id);
        break;
    default:
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    if (!historical_row.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }

    auto dir_row          = dir_row_result.value();
    dir_row.last_modified = historical_row.value().timestamp;
    auto [hash, size]     = Dfs::Tables::DirsFile::ActorSpace::calculate_collection_hash_size(owner_id, file_id);
    dir_row.hash          = hash;
    dir_row.size          = size;

    dir_row.metadata_revision = std::max<std::uint64_t>(Utils::current_date_ms(), dir_row.metadata_revision + 1);
    auto sign                 = owner.value().get().key().sign(dir_row.calculate_hash(owner_id));
    if (!sign.has_value()) {
        return std::unexpected(Dfs::DfsError::Unknown);
    }
    dir_row.sign      = sign.value();
    const auto stored = Dfs::store_catalog_metadata(db_instance, dir_row, owner.value().get().to_public(), true);
    if (!stored.has_value() || !stored.value().changed)
        return std::unexpected(Dfs::DfsError::DirError);

    node->network()->send_message(std::make_tuple(owner_id, file_id, historical_row.value()),
                                  MessageType::DfsCollectionRowChange,
                                  SendMode::Neighbours);

    broadcast_stored(owner_id, dir_row);
    return std::pair { dir_row, historical_row.value() };
}

// A small request had the whole file read, on the thread of every message: each answer took seconds of a large one
std::optional<std::string> DfsService::known_file_hash(const FsPath &path) {
    const auto      native = path.native();
    std::error_code error;
    const auto      size = std::filesystem::file_size(native, error);
    const auto      changed =
        error ? std::filesystem::file_time_type {} : std::filesystem::last_write_time(native, error);
    if (error) {
        return std::nullopt;
    }
    {
        std::lock_guard lock(file_hashes_mutex_);
        const auto      known = file_hashes_.find(native.string());
        if (known != file_hashes_.end() && known->second.size == size && known->second.changed == changed) {
            return known->second.hash;
        }
    }
    const auto hash = Utils::calculate_hash_file(path);
    if (!hash.has_value()) {
        return std::nullopt;
    }
    std::lock_guard lock(file_hashes_mutex_);
    if (file_hashes_.size() >= 4096) {
        file_hashes_.clear();
    }
    file_hashes_.insert_or_assign(native.string(),
                                  FileHash { .size = size, .changed = changed, .hash = hash.value() });
    return hash.value();
}

bool DfsService::is_file_already_downloaded(const ActorId     &owner_id,
                                            const std::string &file_id,
                                            const std::string &hash) {
    const auto path = Dfs::Path::file_path(owner_id, file_id);
    if (!path.has_value()) {
        eWarning("[Dfs] Add file from network: incorrect dir row for owner {} and hash '{}'", owner_id, hash);
        return false;
    }

    auto dir_row =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(), owner_id, file_id);
    if (!dir_row.has_value()) {
        return false; // TODO: temp, need expected
    }
    if (dir_row->hash == hash && dir_row->state != Dfs::FileState::Ready) {
        // return true; // TODO: that's all
    }

    if (dir_row->type == Dfs::FileType::Folder) {
        return dir_row->hash == hash && dir_row->state == Dfs::FileState::Ready;
    }

    bool exists = path->exists();
    if (exists) {
        if (dir_row->type == Dfs::FileType::File) {
            if (known_file_hash(path.value()) == hash) {
                return true;
            }
            // if (dir_row->hash == hash) {
            // }
        }

        if (dir_row.value().type == Dfs::FileType::Vector || dir_row.value().type == Dfs::FileType::Dictionary) {
            // A copy that never completed is not here, whatever its rows hash to: an empty copy of an old vector
            // passed for the whole one, and a light client never asked for Usernames again
            if (dir_row.value().state != Dfs::FileState::Ready) {
                return false;
            }
            auto vector = make_vector(owner_id, file_id);
            if (vector.has_value()) {
                const auto root = vector.value().second.data_hash_size();
                return root.has_value() && root.value().first == hash;
            }
            return false;
        }
        if (dir_row.value().type == Dfs::FileType::Collection) {
            auto [collection_hash, collection_size] =
                Dfs::Tables::DirsFile::ActorSpace::calculate_collection_hash_size(owner_id, file_id);
            if (collection_hash == hash) {
                return true;
            }
        }
    }

    return false;
}

void DfsService::refresh_calculate() {
    auto dfs_size  = calculate_size();
    m_sizeTaken    = dfs_size.local;
    m_totalDfsSize = dfs_size.all;
    // TODO: update prepare status
    eLog("[Dfs] Size: {}", dfs_size);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::find_file_self(const ActorId     &owner_id,
                                                                     const std::string &dfs_name) {
    auto db_instance = dirs_manager_.get_db_instance();
    auto row         = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_instance, owner_id, dfs_name);
    if (row.has_value()) {
        return row;
    }

    auto actor = node->account_controller()->current_profile().get_actor(owner_id);
    if (!actor.has_value()) {
        return std::unexpected(Dfs::DfsError::NoOwnerActor);
    }

    auto rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(db_instance, owner_id);
    if (!rows.has_value()) {
        return std::unexpected(Dfs::DfsError::NotExists);
    }

    for (const auto &row : rows.value()) {
        if (row.name == dfs_name) {
            return row;
        }

        auto decoded = ByteArray::fromBase64(row.name);
        if (!decoded.has_value()) {
            continue;
        }

        auto res = actor->get().key().decrypt_self(decoded->toBytes());
        if (!res.has_value()) {
            continue;
        }

        auto result = ByteArray(res.value()).toString();

        if (result == dfs_name) {
            return row;
        }
    }

    // TODO: select 50-100

    return std::unexpected(Dfs::DfsError::NotExists);
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::read_file_status(const ActorId     &owner_id,
                                                                       const std::string &dfs_name,
                                                                       const std::string &folder) {
    // eLog("read_file_status {} {} {}", owner_id, dfs_name, folder);
    return Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(dirs_manager_.get_db_instance(),
                                                                             owner_id,
                                                                             folder,
                                                                             dfs_name);
}

void DfsService::add_to_waiting_file(const ActorId &owner_id, const std::string &file_id) {
    std::lock_guard lock(files_waiting_mutex_);
    files_waiting_.insert({ owner_id, file_id });
}

void DfsService::download_waiting_files() {
    std::vector<std::pair<ActorId, std::string>> waiting;
    {
        std::lock_guard lock(files_waiting_mutex_);
        waiting.assign(files_waiting_.begin(), files_waiting_.end());
    }
    for (const auto &el : waiting) {
        const auto &owner_id  = el.first;
        const auto &file_id   = el.second;
        auto        file_link = Dfs::FileLink { .owner_id = owner_id, .file_id = file_id };

        this->node->network()->send_message(file_link,
                                            MessageType::DfsFileState,
                                            SendMode::Neighbours,
                                            MessageStatus::Request);
    }
}

int DfsService::download_rank(const ActorId &owner_id, const Dfs::DirRow &dir_row) const {
    // Vector class = the DBs themselves (Vector/Dictionary/Collection) plus their templates
    // (File type under :CollectionTemplate — no template means the vector can't be read).
    // Classifying by folder doesn't work: chat attachments live under :DApp:Chat:*.
    const bool is_vector =
        dir_row.type == Dfs::FileType::Vector || dir_row.type == Dfs::FileType::Dictionary
        || dir_row.type == Dfs::FileType::Collection
        || (dir_row.folder.has_value() && dir_row.folder.value() == Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE);

    // Name-based overrides (owner+name) have top priority in the registry: let a specific
    // vector (e.g. the network Usernames vector) be demoted off the critical path.
    if (auto it = download_rank_name_overrides_.find({ owner_id, dir_row.name });
        it != download_rank_name_overrides_.end()) {
        return it->second;
    }

    // Rank registry (raccoon from the constructor, chat/main actors from
    // ExtraChainNode::start(), custom via set_download_rank from the app).
    if (auto it = download_rank_overrides_.find(owner_id); it != download_rank_overrides_.end()) {
        const int rank = is_vector ? it->second.first : it->second.second;
        if (rank >= 0) {
            return rank;
        }
    }

    if (owner_id == node->network_id() && is_vector) {
        return 0;
    }
    return is_vector ? RANK_OTHER_VECTORS : RANK_FILES;
}

void DfsService::request_vector_content(const ActorId &owner_id, const std::string &file_id, bool force) {
    auto file_link = Dfs::FileLink { .owner_id = owner_id, .file_id = file_id };

    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(request_times_mutex_);
        prune_request_history(request_vector_times_, now);
        auto it = request_vector_times_.find(file_link);
        // A forced retry follows a merge that left the copy short, so the throttle
        // must not swallow it: without this the vector was asked for exactly once
        // per 30 s window and, in practice, exactly once per run.
        if (!force && it != request_vector_times_.end() && now - it->second < std::chrono::seconds(30)) {
            return;
        }
        request_vector_times_[file_link] = now;
    }

    vector_sync_->request(file_link, { }, force);
}

void DfsService::request_file(const ActorId &owner_id, const std::string &file_id) {
    send_file_request(owner_id, file_id, true);
}

void DfsService::probe_file(const ActorId &owner_id, const std::string &file_id) {
    send_file_request(owner_id, file_id, false);
}

void DfsService::send_file_request(const ActorId &owner_id, const std::string &file_id, bool forced) {
    auto file_link = Dfs::FileLink { .owner_id = owner_id, .file_id = file_id };

    // First request goes out immediately, retries at most every 30s per file. Opening a vector without its
    // template asks for it each time, and every ask goes to all neighbours: for a file that no peer had the last
    // rounds once in 5 minutes is enough, a peer that gets it says so
    const auto now    = std::chrono::steady_clock::now();
    const auto window = load_manager_.is_cooling_down(file_link)
                            ? std::chrono::steady_clock::duration(std::chrono::minutes(5))
                            : std::chrono::steady_clock::duration(std::chrono::seconds(30));
    {
        std::lock_guard lock(request_times_mutex_);
        prune_request_history(request_file_times_, now);
        auto it = request_file_times_.find(file_link);
        if (it != request_file_times_.end() && now - it->second < window) {
            return;
        }
        // A probe leaves the window to a request: a tap right after it still makes the file urgent
        if (forced) {
            request_file_times_[file_link] = now;
        }
    }

    eLog("[Dfs] {} file: {} / {}", forced ? "Request" : "Probe", owner_id, file_id);
    if (forced) {
        mark_forced_file(file_link);
    }

    this->node->network()->send_message(file_link,
                                        MessageType::DfsFileState,
                                        SendMode::Neighbours,
                                        MessageStatus::Request);

    // Do not wait for a state response. Old nodes do not respond when they do
    // not have the file. LoadManager probes the available peers from this queue.
    auto row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(), owner_id, file_id);
    if (row.has_value()) {
        load_manager_.add_to_queue(owner_id, row.value(), std::string { }, false);
    } else {
        // A new profile may not have this actor's directory. Request it before
        // the next file attempt. refresh_actors handles retries and fallback.
        eLog("[Dfs] Request file: no dir_row for {}; refreshing actor dirs", owner_id);
        refresh_actors({ owner_id });
    }
}

std::expected<Dfs::DirRow, Dfs::DfsError> DfsService::read_file_status_self(const std::string &dfs_name) {
    auto it = files_ready_status_.find(dfs_name);
    if (it != files_ready_status_.end()) {
        return it->second;
    }

    auto row = this->find_file_self(node->account_controller()->current_profile().main_id(), dfs_name);
    if (row.has_value()) {
        if (row->state != Dfs::FileState::Ready) {
            return row;
        }

        files_ready_status_[dfs_name] = row.value();
        return row;
    } else {
        return std::unexpected(row.error());
    }
}

ExpectedDirHistoricalRow DfsService::add_collection_row(const ActorId               &owner_id,
                                                        const std::string           &file_id,
                                                        DbRow                        row,
                                                        const Dfs::DataSecurityData &security_data) {
    auto res = universal_collection_row(owner_id, file_id, row, 0, CollectionOperation::Add, security_data);
    if (res.has_value()) {
        auto &res_ = res.value();

        notify_collection_changed(owner_id, res_.first, res_.second);
    }
    return res;
}

ExpectedDirHistoricalRow DfsService::update_collection_row(const ActorId               &owner_id,
                                                           const std::string           &file_id,
                                                           uint32_t                     id,
                                                           DbRow                        row,
                                                           const Dfs::DataSecurityData &security_data) {
    auto res = universal_collection_row(owner_id, file_id, row, id, CollectionOperation::Update, security_data);
    if (res.has_value()) {
        auto &res_ = res.value();

        notify_collection_changed(owner_id, res_.first, res_.second);
    }
    return res;
}

ExpectedDirHistoricalRow DfsService::remove_collection_row(const ActorId     &owner_id,
                                                           const std::string &file_id,
                                                           uint32_t           id) {
    auto res =
        universal_collection_row(owner_id, file_id, { }, id, CollectionOperation::Remove, Dfs::DataSecurityData());
    if (res.has_value()) {
        auto &res_ = res.value();

        notify_collection_changed(owner_id, res_.first, res_.second);
    }
    return res;
}

void DfsService::request_collection(const Dfs::FileLink &link, const std::string &preferred, bool continuation) {
    if (!Dfs::Path::file_path(link.owner_id, link.file_id).has_value())
        return;
    const auto ticket = vector_write_budget_->budget.reserve(preferred, 4096);
    if (!ticket)
        return;
    boost::asio::post(vector_write_budget_->strand,
                      ExtraChain::Core::Runtime::
                          guard_handler("request collection", [this, link, preferred, continuation, ticket] {
                              if (ticket->stopped())
                                  return;
                              auto catalog = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(get_db_instance(),
                                                                                            link.owner_id,
                                                                                            link.file_id);
                              if (!catalog.has_value() || catalog.value().type != Dfs::FileType::Collection
                                  || catalog.value().state == Dfs::FileState::Removed)
                                  return;
                              auto peers = node->network()->active_data_peer_identifiers();
                              if (peers.empty())
                                  return;
                              std::ranges::sort(peers);
                              std::uint64_t after = 0;
                              auto chain = HistoricalCollection::load(node,
                                                                      node->account_controller()->system_actor(),
                                                                      link.owner_id,
                                                                      link.file_id);
                              if (chain.has_value()) {
                                  auto head = chain.value().get_last_row();
                                  if (head.has_value())
                                      after = std::uint64_t(head.value().id) + 1;
                              }
                              Responder target(node->network());
                              {
                                  std::lock_guard lock(request_times_mutex_);
                                  const auto      now = std::chrono::steady_clock::now();
                                  std::erase_if(collection_pending_, [now](const auto &item) {
                                      return item.second.deadline <= now;
                                  });
                                  if (collection_pending_.size() >= 32
                                      || std::ranges::any_of(collection_pending_, [&link](const auto &item) {
                                             return item.second.link == link;
                                         }))
                                      return;
                                  if (!collection_sources_.contains(link) && collection_sources_.size() >= 4096)
                                      collection_sources_.erase(collection_sources_.begin());
                                  auto &sources = collection_sources_[link];
                                  if (sources.after != after
                                      || now - sources.started >= std::chrono::seconds(10)) {
                                      sources.attempted.clear();
                                      sources.started = now;
                                      sources.after   = after;
                                  }
                                  if (!continuation && sources.attempted.size() >= 32)
                                      return;
                                  auto found = std::ranges::find(peers, preferred);
                                  if (!continuation && !sources.last.empty()) {
                                      const auto last = std::ranges::find(peers, sources.last);
                                      if (last != peers.end())
                                          found = peers.begin() + (last - peers.begin() + 1) % peers.size();
                                  }
                                  const auto  start = found == peers.end()
                                                          ? collection_source_cursor_++ % peers.size()
                                                          : static_cast<std::size_t>(found - peers.begin());
                                  std::string peer;
                                  for (std::size_t offset = 0; offset < peers.size(); ++offset) {
                                      const auto &candidate = peers[(start + offset) % peers.size()];
                                      if ((!continuation && sources.attempted.contains(candidate))
                                          || std::ranges::count_if(collection_pending_,
                                                                   [&candidate](const auto &item) {
                                                                       return item.second.peer == candidate;
                                                                   })
                                                 >= 8)
                                          continue;
                                      peer = candidate;
                                      break;
                                  }
                                  if (peer.empty())
                                      return;
                                  sources.last = peer;
                                  sources.attempted.insert(peer);
                                  target.add_identifier(peer);
                                  target = target.with_new_message_id();
                                  collection_pending_.emplace(target.message_id(),
                                                              CollectionPending {
                                                                  link,
                                                                  peer,
                                                                  after,
                                                                  now + std::chrono::seconds(10) });
                              }
                              eLog("[HistorySync] Request {} / {} at {} from {}",
                                   link.owner_id,
                                   link.file_id,
                                   after,
                                   *target.identifiers().begin());
                              node->network()->send_message(std::make_tuple(link.owner_id, link.file_id, after),
                                                            MessageType::DfsCollectionRequest,
                                                            SendMode::Focused,
                                                            MessageStatus::Request,
                                                            target);
                          }));
}

void DfsService::network_request_collection(const ActorId     &owner,
                                            const std::string &file,
                                            const Responder   &responder,
                                            std::uint64_t      after) {
    if (responder.identifiers().size() != 1 || responder.message_id().empty()
        || !Dfs::Path::file_path(owner, file).has_value() || after > std::uint64_t(UINT32_MAX) + 1)
        return;
    const auto ticket = vector_write_budget_->budget.reserve(*responder.identifiers().begin(), 4096);
    if (!ticket)
        return;
    boost::asio::post(vector_write_budget_->strand,
                      ExtraChain::Core::Runtime::
                          guard_handler("serve collection history", [this, owner, file, responder, after, ticket] {
                              if (ticket->stopped())
                                  return;
                              std::vector<HistoricalCollectionRow> rows;
                              auto                                 catalog =
                                  Dfs::Tables::DirsFile::ActorSpace::get_dir_row(get_db_instance(), owner, file);
                              if (catalog.has_value() && catalog.value().type == Dfs::FileType::Collection
                                  && catalog.value().state != Dfs::FileState::Removed) {
                                  auto chain =
                                      HistoricalCollection::load(node,
                                                                 node->account_controller()->system_actor(),
                                                                 owner,
                                                                 file);
                                  if (chain.has_value()) {
                                      auto page = chain.value().get_historical_rows(after);
                                      if (page.has_value())
                                          rows = std::move(page.value());
                                  }
                              }
                              responder.send_response(std::make_tuple(owner, file, rows),
                                                      MessageType::DfsCollectionHistory,
                                                      SendMode::Focused,
                                                      MessageStatus::Response);
                          }));
}

void DfsService::network_response_historical_collection(const ActorId                              &owner,
                                                        const std::string                          &file,
                                                        const std::vector<HistoricalCollectionRow> &rows,
                                                        const Responder                            &responder) {
    if (responder.identifiers().size() != 1 || rows.size() > HistoricalCollection::MaxPageRows)
        return;
    std::size_t weight = 4096;
    for (const auto &row : rows) {
        if (row.data.size() > HistoricalCollection::MaxEventBytes
            || row.data.size() + 1024 > HistoricalCollection::MaxPageBytes + 4096 - weight)
            return;
        weight += row.data.size() + 1024;
    }
    const auto       peer = *responder.identifiers().begin();
    std::unique_lock lock(request_times_mutex_);
    auto             pending = collection_pending_.find(responder.message_id());
    if (pending == collection_pending_.end() || pending->second.link != Dfs::FileLink { owner, file }
        || pending->second.peer != peer || pending->second.deadline <= std::chrono::steady_clock::now())
        return;
    auto next = pending->second.after;
    for (const auto &row : rows)
        if (row.id != next++)
            return;
    const auto ticket = vector_write_budget_->budget.reserve(peer, weight);
    if (!ticket)
        return;
    collection_pending_.erase(pending);
    lock.unlock();
    boost::asio::post(vector_write_budget_->strand,
                      ExtraChain::Core::Runtime::
                          guard_handler("receive collection history", [this, owner, file, rows, peer, ticket] {
                              if (ticket->stopped())
                                  return;
                              if (!rows.empty()
                                  && !HistoricalCollection::accept(node, owner, file, rows).has_value())
                                  return;
                              auto catalog =
                                  Dfs::Tables::DirsFile::ActorSpace::get_dir_row(get_db_instance(), owner, file);
                              if (!catalog.has_value() || catalog.value().state == Dfs::FileState::Removed)
                                  return;
                              auto [hash, size] =
                                  Dfs::Tables::DirsFile::ActorSpace::calculate_collection_hash_size(owner, file);
                              if (hash == catalog.value().hash && size == catalog.value().size) {
                                  {
                                      std::lock_guard lock(request_times_mutex_);
                                      collection_sources_.erase({ owner, file });
                                  }
                                  load_manager_.finish_him(owner, catalog.value());
                              } else {
                                  request_collection({ owner, file }, peer, !rows.empty());
                              }
                          }));
}

void DfsService::network_response_content_collection(const ActorId &,
                                                     const std::string &,
                                                     const std::vector<DbRow> &) {
    // Only owner-signed history can construct a collection projection.
}

void DfsService::network_change_collection(const ActorId                 &owner,
                                           const std::string             &file,
                                           const HistoricalCollectionRow &row,
                                           const Responder               &responder) {
    if (responder.identifiers().size() != 1 || row.data.size() > HistoricalCollection::MaxEventBytes)
        return;
    const auto peer   = *responder.identifiers().begin();
    const auto ticket = vector_write_budget_->budget.reserve(peer, row.data.size() + 4096);
    if (!ticket)
        return;
    boost::asio::post(vector_write_budget_->strand,
                      ExtraChain::Core::Runtime::
                          guard_handler("collection change", [this, owner, file, row, responder, peer, ticket] {
                              if (ticket->stopped() || !HistoricalCollection::verify(node, owner, file, row))
                                  return;
                              const auto result = HistoricalCollection::accept(node, owner, file, { row });
                              if (!result.has_value()) {
                                  if (result.error() == CollectionError::Conflict)
                                      request_collection({ owner, file }, peer);
                                  return;
                              }
                              if (!result.value())
                                  return;
                              auto catalog =
                                  Dfs::Tables::DirsFile::ActorSpace::get_dir_row(get_db_instance(), owner, file);
                              if (!catalog.has_value() || catalog.value().state == Dfs::FileState::Removed)
                                  return;
                              responder.send_response(std::make_tuple(owner, file, row),
                                                      MessageType::DfsCollectionRowChange,
                                                      SendMode::Except,
                                                      MessageStatus::NoStatus);
                              boost::asio::post(node->serial_executor(),
                                                ExtraChain::Core::Runtime::
                                                    guard_handler("collection changed",
                                                                  [this,
                                                                   owner,
                                                                   metadata = catalog.value(),
                                                                   row,
                                                                   ticket] {
                                                                      if (!ticket->stopped())
                                                                          notify_collection_changed(owner,
                                                                                                    metadata,
                                                                                                    row);
                                                                  }));
                          }));
}

void DfsService::network_request_vector(const ActorId     &owner_id,
                                        const std::string &file_id,
                                        const Responder   &responder) {
    if (responder.identifiers().size() == 1) {
        const auto access = node->network()->peer_meta_for(*responder.identifiers().begin());
        if (access.has_value() && access.value().update_required) {
            network_request_legacy_vector(owner_id, file_id, responder);
            return;
        }
    }
    vector_sync_->receive_request(MessagePack::serialize(Dfs::VectorSyncRequest { .link = { owner_id, file_id } }),
                                  responder);
}

// The old client checks no row of a package, and its app trusts any row of a dictionary. So it gets only a public
// vector the old network created for a service actor, and of a dictionary only the rows its owner wrote
void DfsService::network_request_legacy_vector(const ActorId     &owner_id,
                                               const std::string &file_id,
                                               const Responder   &responder) {
    if (responder.identifiers().size() != 1 || !startup_metadata_actors_.contains(owner_id)
        || !Dfs::Path::file_path(owner_id, file_id).has_value())
        return;
    const auto ticket = vector_write_budget_->budget.reserve(*responder.identifiers().begin(), 256 * 1024);
    if (!ticket)
        return;
    auto work = [this, owner_id, file_id, responder, ticket] {
        if (ticket->stopped())
            return;
        // Opening a vector we lack asks every peer for it: an old client polling it kept the nodes asking
        const auto path = Dfs::Path::file_path(owner_id, file_id);
        if (!path.has_value() || !path->exists()) {
            return;
        }
        auto vector = make_vector(owner_id, file_id);
        if (!vector.has_value() || !Dfs::legacy_public_vector(vector.value().first).has_value())
            return;
        const auto owned   = vector.value().first.type == Dfs::FileType::Dictionary
                                 ? fmt::format("WHERE actor = '{}'", owner_id.to_string())
                                 : std::string { };
        const auto package = vector.value().second.generate_content_package(owned);
        if (!package.has_value())
            return;
        std::size_t bytes = package.value().vector_file.size();
        for (const auto &row : package.value().content)
            for (const auto &[name, value] : row)
                bytes += name.size() + value.size();
        if (bytes > Dfs::CatalogPageBytes) {
            eWarning("[Dfs] Vector {} / {} is too large for a client of the old network: {} bytes",
                     owner_id,
                     file_id,
                     bytes);
            return;
        }
        responder.send_response(package.value(),
                                MessageType::DfsVectorContent,
                                SendMode::Focused,
                                MessageStatus::Response);
    };
    boost::asio::post(vector_write_budget_->strand,
                      ExtraChain::Core::Runtime::guard_handler("legacy vector content", std::move(work)));
}

// Broadcasts never reach a client of the old network, so the node addresses these rows to it itself
void DfsService::forward_legacy_vector_row(const Dfs::DirRow &dir_row, const DbRow &row) {
    const auto author = row.find("actor");
    if (!startup_metadata_actors_.contains(dir_row.owner_id) || !Dfs::legacy_public_vector(dir_row).has_value()
        || author == row.end()
        || (dir_row.type == Dfs::FileType::Dictionary && author->second != dir_row.owner_id.to_string()))
        return;
    const auto package =
        Dfs::Packets::VectorRowAdd { .owner_id = dir_row.owner_id, .file_id = dir_row.file_id, .row = row };
    for (const auto &peer : node->network()->restricted_peers()) {
        Responder target(node->network());
        target.add_identifier(peer);
        node->network()->send_message(package,
                                      MessageType::DfsVectorAdd,
                                      SendMode::Focused,
                                      MessageStatus::NoStatus,
                                      target);
    }
}

std::expected<std::pair<Dfs::DirRow, DfsVector>, DfsVectorError> DfsService::make_vector(
    const ActorId               &owner_id,
    const std::string           &file_id,
    bool                         is_network,
    const ActorId               &signer_id,
    const Dfs::DataSecurityData &security_data) {
    auto dir_row =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(), owner_id, file_id);

    if (!dir_row.has_value()) {
        eLog("[Dfs] make_vector: no dir_row for {} / {}", owner_id, file_id);
        return std::unexpected(DfsVectorError::Unknown);
    }
    // if (dir_row->state == Dfs::FileState::Ready) {
    //     return std::unexpected(DfsVectorError::Unknown);
    // }

    auto &profile      = node->account_controller()->current_profile();
    auto  signer_actor = profile.get_actor(signer_id.is_zero() ? owner_id : signer_id);
    if (!signer_actor.has_value() && signer_id.is_zero())
        signer_actor = profile.get_actor(profile.main_id());
    auto encryption = dir_row->encryption ? Dfs::DataSecurity::Encrypted : Dfs::DataSecurity::Public;

    if (!signer_actor.has_value()) {
        eLog("[Dfs] make_vector: no signer actor for {} / {}", owner_id, file_id);
        return std::unexpected(DfsVectorError::Unknown);
    }

    auto dfs_vector = !is_network ? DfsVector::load(node,
                                                    signer_actor.value(),
                                                    owner_id,
                                                    file_id,
                                                    encryption,
                                                    security_data,
                                                    dir_row->type)
                                  : DfsVector::load_network(node,
                                                            signer_actor.value(),
                                                            owner_id,
                                                            file_id,
                                                            encryption,
                                                            security_data,
                                                            dir_row->type);

    if (!dfs_vector.has_value()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    return std::pair { dir_row.value(), dfs_vector.value() };
}

void DfsService::network_response_content_vector(
    const Dfs::Packets::DfsVectorContentPackage &dfs_vector_content) { // check hash
    node->post_storage([this, dfs_vector_content] {
        eLog("[Dfs] Vector content package: {} / {}", dfs_vector_content.owner_id, dfs_vector_content.file_id);
        auto dfs_vector_result = make_vector(dfs_vector_content.owner_id, dfs_vector_content.file_id, true);
        if (!dfs_vector_result.has_value()) {
            eWarning("[Dfs] Vector content package: make_vector failed for {} / {}",
                     dfs_vector_content.owner_id,
                     dfs_vector_content.file_id);
            return;
        }

        auto &[dir_row, dfs_vector] = dfs_vector_result.value();

        bool res_handle = dfs_vector.handle_package(dfs_vector_content);
        if (res_handle) {
            const auto index_now = dfs_vector.index_root();
            eLog("[Dfs] Vector content package merged: {} / {} package={} rows, local={} rows",
                 dfs_vector_content.owner_id,
                 dfs_vector_content.file_id,
                 dfs_vector_content.content.size(),
                 index_now.has_value() ? index_now.value().tree.rows : 0);

            // A snapshot from a peer that is itself short leaves us short: merging
            // 1670 rows into a vector whose owner has 2000 is progress, not an end
            // state. Nothing used to notice — the download was simply closed — so a
            // vector stayed incomplete for the rest of the run. Compare the merged
            // content against the catalog row and ask again while they differ; the
            // load manager rotates to another source on each attempt.
            const auto [content_hash, content_size] =
                Dfs::Tables::DirsFile::ActorSpace::calculate_collection_hash_size(dfs_vector_content.owner_id,
                                                                                  dfs_vector_content.file_id);
            // A row of the old network carries the hash of the template its owner signed, not of the rows
            if (!Dfs::legacy_catalog_row(dir_row) && content_hash != dir_row.hash) {
                // A source can be publishing while this snapshot is transferred.
                // Back off when a new snapshot adds no rows.
                const Dfs::FileLink  link { .owner_id = dfs_vector_content.owner_id,
                                            .file_id  = dfs_vector_content.file_id };
                const auto           rows  = index_now.has_value() ? index_now.value().tree.rows : 0;
                constexpr int        RoundsWithoutRows = 3;
                bool                 retry             = false;
                bool                 whole             = false;
                std::chrono::seconds delay { 5 };
                {
                    std::lock_guard lock(vector_repair_mutex_);
                    auto           &state = vector_repair_[link];
                    if (rows > state.last_rows) {
                        // Progress: keep asking briskly, the source has more to give.
                        state.idle_rounds = 0;
                        delay             = std::chrono::seconds(5);
                    } else {
                        // No progress: back off, the peer may be mid-publication and complete a minute from now
                        ++state.idle_rounds;
                        delay = std::chrono::seconds(15 * state.idle_rounds);
                    }
                    state.last_rows = rows;
                    const auto now  = std::chrono::steady_clock::now();
                    if (state.idle_rounds > RoundsWithoutRows) {
                        whole = true;
                        vector_repair_.erase(link);
                    } else if (now >= state.next_attempt) {
                        state.next_attempt = now + delay;
                        retry              = true;
                    }
                }
                // No peer has more, so the hash of the catalog is the older one: rows that came with a sync left
                // it behind, and the scan of missing files asked for this vector every 30 s for good. A peer that
                // gets more differs in its digest
                if (whole) {
                    if (auto stored = store_vector_state(dfs_vector, link.owner_id, link.file_id, 0);
                        stored.has_value()) {
                        dir_row = std::move(stored.value());
                    }
                }
                if (retry) {
                    eLog("[Dfs] Vector still short after merge, will ask again in {}s: {} / {} ({} rows)",
                         delay.count(),
                         dfs_vector_content.owner_id,
                         dfs_vector_content.file_id,
                         rows);
                    schedule_after(delay,
                                   [this,
                                    owner_id = dfs_vector_content.owner_id,
                                    file_id  = dfs_vector_content.file_id] {
                                       request_vector_content(owner_id, file_id, /*force=*/true);
                                   });
                }
            } else {
                std::lock_guard lock(vector_repair_mutex_);
                vector_repair_.erase(Dfs::FileLink { .owner_id = dfs_vector_content.owner_id,
                                                     .file_id  = dfs_vector_content.file_id });
            }
        }
        if (!res_handle) {
            eWarning("[Dfs] Vector content package: handle failed for {} / {}",
                     dfs_vector_content.owner_id,
                     dfs_vector_content.file_id);
            Dfs::FileLinkFragment failed_fragment;
            failed_fragment.file_link =
                Dfs::FileLink { .owner_id = dfs_vector_content.owner_id, .file_id = dfs_vector_content.file_id };
            failed_fragment.fragment_numbers.emplace(1);
            load_manager_.remove_active_download(failed_fragment);
            schedule_after(std::chrono::seconds(30),
                           [this, owner_id = dfs_vector_content.owner_id, file_id = dfs_vector_content.file_id] {
                               request_vector_content(owner_id, file_id);
                           });
            return;
        }

        Dfs::FileLinkFragment completed_fragment;
        completed_fragment.file_link =
            Dfs::FileLink { .owner_id = dfs_vector_content.owner_id, .file_id = dfs_vector_content.file_id };
        completed_fragment.fragment_numbers.emplace(1);
        load_manager_.remove_active_download(completed_fragment);
        load_manager_.finish_him(dfs_vector_content.owner_id, dir_row);
    });
}

bool DfsService::network_vector_add(const ActorId        &owner_id,
                                    const std::string    &file_id,
                                    const DbRow          &row,
                                    std::string_view      peer,
                                    std::function<void()> on_accepted) {
    if (owner_id.is_zero() || !Dfs::Path::file_path(owner_id, file_id).has_value() || peer.size() > 64
        || row.size() > 2048 || !row.contains("actor") || !row.contains("sign") || !row.contains("timestamp")
        || !row.contains("status") || row.at("sign").size() != crypto_sign_BYTES
        || (row.at("status") != "0" && row.at("status") != "1") || !ActorId::create(row.at("actor")).has_value())
        return false;
    // A peer awaiting an update writes only a row of the public user names of a service
    if (requires_update(std::string(peer))) {
        const auto catalog =
            Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(), owner_id, file_id);
        if (!startup_metadata_actors_.contains(owner_id) || !catalog.has_value()
            || !Dfs::legacy_writable_vector(catalog.value()))
            return false;
    }
    const auto   &text      = row.at("timestamp");
    std::uint64_t timestamp = 0;
    const auto    parsed    = std::from_chars(text.data(), text.data() + text.size(), timestamp);
    if (text.empty() || parsed.ec != std::errc() || parsed.ptr != text.data() + text.size())
        return false;
    std::size_t bytes = 0;
    for (const auto &[name, value] : row) {
        if (name.size() > 1024 * 1024 - bytes)
            return false;
        bytes += name.size();
        if (value.size() > 1024 * 1024 - bytes)
            return false;
        bytes += value.size();
    }
    const auto ticket = vector_write_budget_->budget.reserve(peer, bytes);
    if (!ticket) {
        // The row is lost here, so the vector is compared with a peer once the burst is over
        schedule_after(std::chrono::seconds(5), [this, owner_id, file_id] {
            request_vector_content(owner_id, file_id);
        });
        return false;
    }
    auto work = [this,
                 owner_id,
                 file_id,
                 row,
                 timestamp,
                 ticket,
                 on_accepted =
                     std::move(on_accepted)](auto &again, unsigned retries, bool written) mutable -> void {
        if (ticket->stopped())
            return;
        const auto retry = [&](bool persisted) {
            if (retries == 0) {
                eWarning("[Dfs] Vector row storage still unavailable: {} / {}", owner_id, file_id);
                schedule_after(std::chrono::seconds(1), [this, owner_id, file_id] {
                    request_vector_content(owner_id, file_id);
                });
                return;
            }
            schedule_after(std::chrono::seconds(1), [this, again, retries, persisted]() mutable {
                boost::asio::post(vector_write_budget_->strand,
                                  ExtraChain::Core::Runtime::guard_handler("vector row retry",
                                                                           [again = std::move(again),
                                                                            retries,
                                                                            persisted]() mutable {
                                                                               again(again,
                                                                                     retries - 1,
                                                                                     persisted);
                                                                           }));
            });
        };
        auto res = make_vector(owner_id, file_id);
        if (!res.has_value()) {
            auto repair = [this, owner_id, file_id, ticket] {
                if (!ticket->stopped())
                    request_vector_content(owner_id, file_id);
            };
            boost::asio::post(node->serial_executor(),
                              ExtraChain::Core::Runtime::guard_handler("vector repair", std::move(repair)));
            return;
        }
        auto &[dir_row, dfs_vector] = res.value();
        if (dir_row.state == Dfs::FileState::Removed)
            return;
        // Not loaded yet: the row comes with the rest of them, and there is no table to put it into
        if (dir_row.state == Dfs::FileState::Known) {
            if (mode() == DfsMode::Full
                || is_priority(Dfs::FileLink { .owner_id = owner_id, .file_id = file_id })) {
                boost::asio::post(node->serial_executor(),
                                  ExtraChain::Core::Runtime::guard_handler("vector content",
                                                                           [this, owner_id, file_id, ticket] {
                                                                               if (!ticket->stopped())
                                                                                   request_vector_content(owner_id,
                                                                                                          file_id);
                                                                           }));
            }
            return;
        }
        if (!written) {
            const auto result = dfs_vector.local_add(row, true);
            if (!result.has_value()) {
                if (result.error() == DfsVectorError::WriteUnavailable)
                    retry(false);
                return;
            }
            if (!result.value())
                return;
        }
        auto stored = store_vector_state(dfs_vector, owner_id, file_id, timestamp);
        if (!stored.has_value()) {
            retry(true);
            return;
        }
        dir_row = std::move(stored.value());
        if (row.at("status") == "1")
            notify_vector_row_added(owner_id, dir_row, row);
        else
            notify_vector_row_removed(owner_id, dir_row, row);
        node->thoth_manager()->dfs_vector_add_check(owner_id, file_id, row);
        forward_legacy_vector_row(dir_row, row);
        if (on_accepted) {
            auto accepted = [ticket, on_accepted = std::move(on_accepted)] {
                if (!ticket->stopped())
                    on_accepted();
            };
            boost::asio::post(node->serial_executor(),
                              ExtraChain::Core::Runtime::guard_handler("accepted vector row",
                                                                       std::move(accepted)));
        }
    };
    boost::asio::post(vector_write_budget_->strand,
                      ExtraChain::Core::Runtime::guard_handler("vector row ingress",
                                                               [work = std::move(work)]() mutable {
                                                                   work(work, 2, false);
                                                               }));
    return true;
}

// A new client with all files asks about thousands of them at once, and the first answer about a file reads the
// whole of it. On the thread of the consensus that stopped all four validators for a second, and a block was lost
void DfsService::network_request_file_state(const ActorId     &owner_id,
                                            const std::string &file_id,
                                            const Responder   &responder) {
    post_from_peer(state_questions_, responder, [this, owner_id, file_id, responder] {
        answer_file_state(owner_id, file_id, responder);
    });
}

void DfsService::post_from_peer(const Responder &responder, std::function<void()> work) {
    post_from_peer(peer_work_, responder, std::move(work));
}

void DfsService::post_from_peer(PeerQueue &queue, const Responder &responder, std::function<void()> work) {
    constexpr std::size_t Maximum       = 32'768;
    constexpr std::size_t MaximumOfPeer = 8'192;
    if (responder.identifiers().size() != 1) {
        return;
    }
    const auto &peer = *responder.identifiers().begin();
    {
        std::lock_guard lock(queue.mutex);
        auto           &of_peer = queue.by_peer[peer];
        if (queue.waiting.size() >= Maximum || of_peer >= MaximumOfPeer) {
            return;
        }
        ++of_peer;
        queue.waiting.emplace_back(peer, std::move(work));
        if (std::exchange(queue.running, true)) {
            return;
        }
    }
    node->post_storage([this, &queue] {
        run_peer_queue(queue);
    });
}

void DfsService::run_peer_queue(PeerQueue &queue) {
    // Other work of the storage gets its turn in between
    constexpr int Turn = 64;
    for (int index = 0; index < Turn; ++index) {
        std::function<void()> work;
        {
            std::lock_guard lock(queue.mutex);
            if (queue.waiting.empty() || !node_enabled.load()) {
                queue.waiting.clear();
                queue.by_peer.clear();
                queue.running = false;
                return;
            }
            work               = std::move(queue.waiting.front().second);
            const auto of_peer = queue.by_peer.find(queue.waiting.front().first);
            if (of_peer != queue.by_peer.end() && --of_peer->second == 0) {
                queue.by_peer.erase(of_peer);
            }
            queue.waiting.pop_front();
        }
        ExtraChain::Core::Runtime::guard_handler("work of a peer", std::move(work))();
    }
    node->post_storage([this, &queue] {
        run_peer_queue(queue);
    });
}

void DfsService::answer_file_state(const ActorId     &owner_id,
                                   const std::string &file_id,
                                   const Responder   &responder) {
    auto dir_row =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(), owner_id, file_id);

    if (!dir_row.has_value()) {
        auto file_state =
            Dfs::Packets::FileState { .owner_id = owner_id, .file_id = file_id, .state = Dfs::FileState::Unknown };
        responder.send_response(file_state, MessageType::DfsFileState, SendMode::Focused, MessageStatus::Response);
        return;
    }

    auto available_state = dir_row->state;
    if (available_state == Dfs::FileState::Ready) {
        // Metadata can arrive before content. Do not advertise such a row as
        // a usable source: the requester would otherwise retry a peer that
        // cannot serve the file.
        //
        // A vector or dictionary is served as a snapshot and merged by row
        // revisions, so "can I serve it" is "is the database here", not "does the
        // content hash equal the catalog hash right now". The hash check raced
        // with every row being written and answered Known so often under load
        // that requesters exhausted all their sources and partial copies were
        // never repaired (stand, 2000-row vectors).
        const bool mutable_content =
            dir_row->type == Dfs::FileType::Vector || dir_row->type == Dfs::FileType::Dictionary;
        bool serviceable = false;
        if (mutable_content) {
            const auto path = Dfs::Path::file_path(owner_id, file_id);
            serviceable     = path.has_value() && path->exists();
            // Without its .vector companion the copy cannot be opened, so not served: answering Ready sent every
            // peer back to it at once, ending the cooldown it was waiting out
            if (serviceable && dir_row->type == Dfs::FileType::Vector) {
                std::error_code error;
                const auto      main = std::filesystem::path(Dfs::Path::filePath(owner_id, file_id));
                serviceable          = std::filesystem::exists(main.string() + ".vector", error);
            }
        } else {
            serviceable = is_file_already_downloaded(owner_id, file_id, dir_row->hash);
        }
        if (!serviceable) {
            available_state = Dfs::FileState::Known;
        }
    }

    auto file_state = Dfs::Packets::FileState { .owner_id = owner_id,
                                                .file_id  = file_id,
                                                .state    = available_state,
                                                .hash     = dir_row->hash };
    responder.send_response(file_state, MessageType::DfsFileState, SendMode::Focused, MessageStatus::Response);
}

void DfsService::network_request_file_existance(const Dfs::FileLink &file_link, const Responder &responder) {
    auto dir_row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(),
                                                                  file_link.owner_id,
                                                                  file_link.file_id);

    if (!dir_row.has_value())
        return;

    responder.send_response(file_link,
                            MessageType::DfsFileRequestContinueUpload,
                            SendMode::Focused,
                            MessageStatus::Response);
}

void DfsService::network_response_file_state(const Dfs::Packets::FileState &data, const Responder &responder) {
    if (responder.identifiers().size() != 1) {
        return;
    }
    const auto file_link = Dfs::FileLink { .owner_id = data.owner_id, .file_id = data.file_id };
    const auto source    = *responder.identifiers().begin();
    if (data.state != Dfs::FileState::Ready) {
        // Not a holder (or not a whole one): stop asking it for this file. Most answers are so: not logged
        load_manager_.drop_source(file_link, source);
        return;
    }
    eLog("[Dfs] File state response: {}/{} state={}", data.owner_id, data.file_id, data.state);

    auto dir_row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(),
                                                                  data.owner_id,
                                                                  data.file_id);
    if (!dir_row.has_value()) {
        load_manager_.remember_holder(file_link, source);
        return;
    }
    if (dir_row.value().state == Dfs::FileState::Removed) {
        return;
    }

    if (dir_row.value().type == Dfs::FileType::File && dir_row.value().hash != data.hash) {
        load_manager_.drop_source(file_link, source);
        return;
    }
    load_manager_.add_to_queue(data.owner_id, dir_row.value(), source, data.notify_neighbours);
    // Confirmed holder: ahead of the sources guessed from the connection list.
    load_manager_.prefer_source(file_link, source);
}

void DfsService::network_file_exist_notification(const Dfs::Packets::FileState &data, const Responder &responder) {
    // TODO: check light node or not and some logic do we want to download new file or not
    //  auto dir_row = Dfs::Tables::ActorDirFile::get_dir_row(data.owner_id, data.file_id);

    // if (!dir_row.has_value()) {
    //     return;
    // }

    // if (data.state == Dfs::FileState::Ready) {
    //     dir_row->state = data.state;
    //     dir_row->hash  = data.hash;
    //     load_manager_.add_to_queue(data.owner_id, dir_row.value(), *responder.identifiers().begin());
    // }
}

std::expected<void, bool> DfsService::remove_stored_file(const ActorId &owner_id, const std::string &file_id) {
    auto db_instance = dirs_manager_.get_db_instance();
    auto dir_row     = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_instance, owner_id, file_id);
    if (!dir_row.has_value()) {
        return std::unexpected(false);
    }

    auto actor = node->account_controller()->current_profile().get_actor(owner_id);
    if (!actor.has_value()) {
        eWarning("[Dfs] Can't remove file, because no owner");
        return std::unexpected(false);
    }

    if (dir_row.value().state == Dfs::FileState::Removed)
        return { };
    if (dir_row.value().metadata_revision >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return std::unexpected(false);
    const auto revision = std::max<std::uint64_t>(Utils::current_date_ms(), dir_row.value().metadata_revision + 1);
    auto       removed  = Dfs::catalog_tombstone(owner_id, file_id, revision, { });
    auto       signature = actor.value().get().key().sign(removed.calculate_hash(owner_id));
    if (!signature.has_value())
        return std::unexpected(false);
    removed.sign      = signature.value();
    const auto result = accept_catalog_row(owner_id, removed);
    if (!result.has_value() || !result.value().changed)
        return std::unexpected(false);
    const auto packet = Dfs::Packets::RemoveFile { .owner_id      = owner_id,
                                                   .file_id       = file_id,
                                                   .sign          = removed.sign,
                                                   .last_modified = revision };
    node->network()->send_broadcast(packet, MessageType::DfsFileRemove);
    return { };
}

void DfsService::network_remove_stored_file(const ActorId     &owner_id,
                                            const std::string &file_id,
                                            const Signature   &sign,
                                            std::uint64_t      last_modified) {
    static_cast<void>(
        accept_catalog_row(owner_id, Dfs::catalog_tombstone(owner_id, file_id, last_modified, sign)));
}

std::expected<void, bool> DfsService::remove_local_file(const ActorId &owner_id, const std::string &file_id) {
    const Dfs::FileLink link { .owner_id = owner_id, .file_id = file_id };
    auto                lock = load_manager_.lock_file(link);
    load_manager_.cancel_download(link);
    auto file_path = Dfs::Path::file_path(owner_id, file_id);
    if (!file_path.has_value()) {
        return std::unexpected(false);
    }

    bool removed = false;
    for (const auto &suffix :
         { std::string {}, std::string(".parts"), std::string(".vector"), Dfs::Basic::COLLECTION_FILE }) {
        std::error_code error;
        removed =
            std::filesystem::remove(std::filesystem::path(file_path.value().native().string() + suffix), error)
            || removed;
        if (error) {
            eWarning("[Dfs] Cannot remove local file {} / {}: {}", owner_id, file_id, error.message());
            return std::unexpected(false);
        }
    }
    Dfs::Tables::DirsFile::ActorSpace::update_file_state(dirs_manager_.get_db_instance(),
                                                         owner_id,
                                                         file_id,
                                                         Dfs::FileState::Known);
    if (removed)
        notify_local_removed(owner_id, file_id);

    return { };
}

void DfsService::broadcast_stored(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    auto file_data = Dfs::FileData { .owner_id = owner_id, .dir_row = dir_row };
    node->network()->send_broadcast(file_data, MessageType::DfsStoreFile);
}

void DfsService::sync_stored(const Dfs::FileData &file_data, const Responder &responder) {
    responder.send_response(file_data, MessageType::DfsStoreFile, SendMode::Focused, MessageStatus::Response);
}

std::expected<Dfs::CatalogUpdate, std::string> DfsService::accept_catalog_row(const ActorId     &owner_id,
                                                                              const Dfs::DirRow &row) {
    if (owner_id != row.owner_id)
        return std::unexpected("Catalog owner differs");
    return std::move(accept_catalog_rows({ row }).front());
}

std::vector<std::expected<Dfs::CatalogUpdate, std::string>> DfsService::accept_catalog_rows(
    const std::vector<Dfs::DirRow> &rows) {
    // A page carries the rows of few owners: each is read once
    std::map<ActorId, std::optional<Actor<KeyPublic>>> actors;
    const auto actor = [&](const ActorId &id) -> const Actor<KeyPublic> * {
        auto found = actors.find(id);
        if (found == actors.end()) {
            auto                            read = node->actor_index()->read_actor(id);
            std::optional<Actor<KeyPublic>> known;
            if (read.has_value())
                known = std::move(read.value());
            found = actors.emplace(id, std::move(known)).first;
        }
        return found->second.has_value() ? &found->second.value() : nullptr;
    };
    struct Signed {
        const Actor<KeyPublic> *signer = nullptr;
        bool                    legacy = false;
        std::string             error;
        const Actor<KeyPublic> *writer = nullptr;
    };
    std::vector<Signed> signers;
    signers.reserve(rows.size());
    for (const auto &row : rows) {
        Signed item { .signer = actor(row.owner_id), .legacy = Dfs::legacy_catalog_row(row) };
        if (item.legacy) {
            if (row.actor_id != row.owner_id)
                item.writer = actor(row.actor_id);
            if (item.signer == nullptr)
                item.error = "Catalog owner unavailable";
        } else if (item.signer == nullptr || !Dfs::valid_catalog_metadata(row, *item.signer)) {
            item.signer = nullptr;
            if (row.state == Dfs::FileState::Removed || row.type != Dfs::FileType::File || !row.encryption
                || row.folder != ":DApp:Chat:Invite" || row.size > 1024 * 1024) {
                item.error = "Catalog owner signature unavailable or invalid";
            } else {
                item.signer = actor(row.actor_id);
                if (item.signer == nullptr || !Dfs::valid_catalog_metadata(row, *item.signer)) {
                    item.signer = nullptr;
                    item.error  = "Invite author signature unavailable or invalid";
                }
            }
        }
        signers.push_back(std::move(item));
    }

    std::vector<std::expected<Dfs::CatalogUpdate, std::string>> results;
    results.reserve(rows.size());
    std::unique_lock         lock(size_state_mutex_);
    Dfs::CatalogTransaction transaction(dirs_manager_.get_db_instance());
    for (std::size_t index = 0; index < rows.size(); ++index) {
        const auto &item = signers[index];
        if (item.signer == nullptr)
            results.emplace_back(std::unexpected(item.error));
        else
            results.push_back(item.legacy ? transaction.store_legacy(rows[index], *item.signer, item.writer)
                                          : transaction.store(rows[index], *item.signer));
    }
    if (!transaction.commit()) {
        for (auto &result : results)
            if (result.has_value())
                result = std::unexpected("Catalog update failed");
        return results;
    }
    const auto adjust = [](std::atomic_uint64_t &counter, std::uint64_t before, std::uint64_t after) {
        auto old = counter.load();
        for (;;) {
            const auto base  = old >= before ? old - before : 0;
            const auto value = after > std::numeric_limits<std::uint64_t>::max() - base
                                   ? std::numeric_limits<std::uint64_t>::max()
                                   : base + after;
            if (counter.compare_exchange_weak(old, value))
                break;
        }
    };
    for (const auto &result : results) {
        if (!result.has_value() || !result.value().changed)
            continue;
        const auto &update         = result.value();
        const auto  previous_total = update.previous.has_value() ? update.previous.value().size : 0;
        const auto  previous_local =
            update.previous.has_value() && update.previous.value().state == Dfs::FileState::Ready
                ? update.previous.value().size
                : 0;
        const auto current_local = update.current.state == Dfs::FileState::Ready ? update.current.size : 0;
        adjust(m_totalDfsSize, previous_total, update.current.size);
        adjust(m_sizeTaken, previous_local, current_local);
    }
    lock.unlock();
    for (std::size_t index = 0; index < rows.size(); ++index) {
        if (!results[index].has_value())
            continue;
        const auto &update   = results[index].value();
        const auto &owner_id = rows[index].owner_id;
        if (!update.changed) {
            if (update.current.state == Dfs::FileState::Removed)
                static_cast<void>(remove_local_file(owner_id, rows[index].file_id));
        } else if (update.current.state == Dfs::FileState::Removed) {
            // Persist the signed deletion before touching the payload. A delayed
            // download cannot change this terminal catalog state.
            if (!remove_local_file(owner_id, rows[index].file_id).has_value())
                eWarning("[Dfs] Removed catalog entry still has a local payload: {} / {}",
                         owner_id,
                         rows[index].file_id);
            notify_removed(owner_id, rows[index].file_id);
        } else {
            notify_added(owner_id, update.current);
        }
    }
    return results;
}

bool DfsService::network_store_file(const ActorId        &owner_id,
                                    const Dfs::DirRow    &row,
                                    Dfs::NetworkStoreFile origin,
                                    std::string_view      peer,
                                    std::function<void()> on_accepted) {
    if (owner_id != row.owner_id || owner_id.is_zero() || peer.size() > 64
        || !Dfs::Path::file_path(owner_id, row.file_id).has_value() || row.name.size() > 4096
        || row.folder.value_or("").size() > 4096 || row.prev_file_id.value_or("").size() > 64
        || row.hash.size() > 64 || row.template_hash.size() > 64 || row.sign.size() != crypto_sign_BYTES)
        return false;
    const auto ticket = vector_write_budget_->budget.reserve(peer, 16 * 1024);
    if (!ticket)
        return false;
    auto work = [this,
                 owner_id,
                 row,
                 origin,
                 ticket,
                 peer        = std::string(peer),
                 on_accepted = std::move(on_accepted)]() mutable {
        if (ticket->stopped())
            return;
        auto result = accept_catalog_row(owner_id, row);
        if (!result.has_value() || !result.value().changed)
            return;
        const auto &stored = result.value().current;
        if (stored.state != Dfs::FileState::Removed && stored.type == Dfs::FileType::File
            && origin == Dfs::NetworkStoreFile::Broadcast) {
            notify_stored(owner_id, stored);
            if (mode() == DfsMode::Full && stored.state != Dfs::FileState::Ready)
                request_file(owner_id, stored.file_id);
        }
        const Dfs::FileLink link { owner_id, stored.file_id };
        if (stored.state != Dfs::FileState::Removed && stored.type == Dfs::FileType::Collection
            && (mode() == DfsMode::Full || is_priority(link) || is_forced_file(link))
            && !is_file_already_downloaded(owner_id, stored.file_id, stored.hash))
            request_collection(link, peer);
        if (on_accepted) {
            boost::asio::post(node->serial_executor(),
                              ExtraChain::Core::Runtime::guard_handler("accepted catalog metadata",
                                                                       [ticket,
                                                                        on_accepted = std::move(on_accepted)] {
                                                                           if (!ticket->stopped())
                                                                               on_accepted();
                                                                       }));
        }
    };
    boost::asio::post(vector_write_budget_->strand,
                      ExtraChain::Core::Runtime::guard_handler("catalog ingress", std::move(work)));
    return true;
}

// TODO: remove?
std::string DfsService::getFileFromStorage(const ActorId &owner_id, const std::string &file_name) {
    auto localOwner = node->account_controller()->current_profile().get_actor(owner_id);
    if (!localOwner.has_value()) {
        // eFatal("Can't get actor: {}", owner_id);
    }
    std::string           pathDelim    = Utils::platformDelimeter();
    const std::string     ownerPath    = DfsB::DFS_FOLDER + pathDelim + owner_id.to_string() + pathDelim;
    std::filesystem::path realFilePath = fmt::format("{}{}", ownerPath, file_name);

    std::vector<DbRow> actrDirData =
        DfsT::DirsFile::ActorSpace::getFileDataByName(dirs_manager_.get_db_instance(), owner_id, file_name);
    std::filesystem::path tempFilePath = fmt::format("temp{}{}", pathDelim, owner_id.to_string());
    if (!actrDirData.empty()) {
        std::filesystem::path virtualFilePath = actrDirData.at(0).at("file_id");
        if ((virtualFilePath.end()--)->string() == "secured") {
            if (!localOwner->get().empty()) {
                std::filesystem::create_directories(tempFilePath);
                tempFilePath /= virtualFilePath.filename();
                // localOwner->key().decrypt_self_file(realFilePath, tempFilePath);
                return tempFilePath.string();
            }
        }
    }

    return realFilePath.string();
}

std::string DfsService::create_file_id(std::filesystem::path file) {
    return create_file_id_from(file.string());
}

std::string DfsService::create_file_id_from(const std::string &data) {
    int64_t                                   time = std::chrono::system_clock::now().time_since_epoch().count();
    boost::mt11213b                           rng(time);
    boost::random::uniform_int_distribution<> dist(0, INT_MAX);
    std::string                               salt = Tools::typeToStdStringBytes<int>(dist(rng));

    std::string file_id =
        Utils::calculate_hash(fmt::format("{}{}{}", data, std::to_string(time), salt)).substr(0, 64);
    return file_id;
}

std::uint64_t DfsService::sizeTaken() const {
    return m_sizeTaken.load();
}

std::uint64_t DfsService::totalDfsSize() const {
    return m_totalDfsSize.load();
}

void DfsService::increaseSizeTaken(uintmax_t value) {
    m_sizeTaken.fetch_add(value);
}

bool DfsService::completeDownloadedFile(const ActorId &owner_id, const Dfs::DirRow &dir_row) {
    std::lock_guard lock(size_state_mutex_);
    const auto      current =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(), owner_id, dir_row.file_id);
    if (!current.has_value() || current.value().state == Dfs::FileState::Removed
        || current.value().hash != dir_row.hash)
        return false;
    if (current.value().state != Dfs::FileState::Ready) {
        Dfs::Tables::DirsFile::ActorSpace::update_file_state(dirs_manager_.get_db_instance(),
                                                             owner_id,
                                                             dir_row.file_id,
                                                             Dfs::FileState::Ready);
        refresh_calculate();
    }
    return true;
}

std::expected<void, ExportFileError> DfsService::export_file(const ActorId                &owner_id,
                                                             const std::string            &file_id,
                                                             const FsPath                 &output_folder,
                                                             const std::optional<KeyPass> &key) {
    if (!output_folder.exists()) {
        return std::unexpected(ExportFileError::OutupDirNotExits);
    }

    auto is_dir = output_folder.is_directory();
    if (!is_dir.has_value()) {
        return std::unexpected(ExportFileError::OutupDirNotExits);
    }
    if (!is_dir.value()) {
        return std::unexpected(ExportFileError::OutupDirNotExits);
    }

    auto has_write_perm = output_folder.has_write_permission();
    if (!has_write_perm.has_value()) {
        return std::unexpected(ExportFileError::NoWritePermissions);
    }
    if (!has_write_perm.value()) {
        return std::unexpected(ExportFileError::NoWritePermissions);
    }

    auto dir_row_result =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(), owner_id, file_id);

    if (!dir_row_result.has_value()) {
        return std::unexpected(ExportFileError::DirRowNotExists);
    }

    if (dir_row_result->state != Dfs::FileState::Ready) {
        return std::unexpected(ExportFileError::FileNotReadyState);
    }

    auto dfs_path_result = Dfs::Path::file_path(owner_id, file_id);
    if (!dfs_path_result.has_value()) {
        return std::unexpected(ExportFileError::IncorrectDfsPath);
    }

    auto dfs_path = dfs_path_result.value();
    if (!dfs_path.exists()) {
        return std::unexpected(ExportFileError::LocalFileNotExists);
    }

    bool is_downloaded = is_file_already_downloaded(owner_id, file_id, dir_row_result->hash);
    if (!is_downloaded) {
        return std::unexpected(ExportFileError::LocalFileNotValid);
    }

    auto output_path = output_folder;

    if (dir_row_result->encryption) {
        auto encrypted_name = Utils::from_base64(dir_row_result->name);

        if (key.has_value()) {
            if (!encrypted_name.has_value()) {
                return std::unexpected(ExportFileError::Unknown);
            }

            auto res = Cryptography::symmetric_decrypt(ByteArray(encrypted_name.value()).toBytes(), key.value());
            if (res.has_value()) {
                auto name = ByteArray(res.value()).toString();
                if (!output_path.append(name).has_value()) {
                    return std::unexpected(ExportFileError::Unknown);
                }

                if (output_path.exists()) {
                    return std::unexpected(ExportFileError::OutputFileExists);
                }
            }

            auto decrypt_result = Cryptography::symmetric_decrypt_file(dfs_path, output_path, key.value());
            if (!decrypt_result.has_value()) {
                return std::unexpected(ExportFileError::Unknown);
            }
            return { };
        } else {
            auto actor = node->account_controller()->current_profile().get_actor(owner_id);
            if (!actor.has_value()) {
                return std::unexpected(ExportFileError::Unknown);
            }

            if (actor.has_value() && encrypted_name.has_value()) {
                auto res = actor->get().key().decrypt_self(ByteArray(encrypted_name.value()).toBytes());
                if (res.has_value()) {
                    auto name = ByteArray(res.value()).toString();
                    if (!output_path.append(name).has_value()) {
                        return std::unexpected(ExportFileError::Unknown);
                    }

                    if (output_path.exists()) {
                        return std::unexpected(ExportFileError::OutputFileExists);
                    }
                }
            }

            auto decrypt_result = actor->get().key().decrypt_self_file(dfs_path, output_path);
            if (!decrypt_result.has_value()) {
                return std::unexpected(ExportFileError::Unknown);
            }
            return { };
        }
    }

    if (!output_path.append(dir_row_result->name).has_value()) {
        return std::unexpected(ExportFileError::Unknown);
    }
    if (output_path.exists()) {
        return std::unexpected(ExportFileError::OutputFileExists);
    }

    try {
        std::filesystem::copy(dfs_path.native(), output_path.native());
    } catch (const std::filesystem::filesystem_error &e) {
        return std::unexpected(ExportFileError::CopyError);
    }

    return { };
}

Dfs::DfsSize DfsService::calculate_size() {
    Dfs::DfsSize result;
    auto rows = dirs_manager_.get_db_instance()->select_while("SELECT size,state FROM ActorsFiles", "ActorsFiles");
    if (!rows)
        return result;
    const auto add = [](std::size_t &total, std::uint64_t size) {
        total = size > std::numeric_limits<std::size_t>::max() - total ? std::numeric_limits<std::size_t>::max()
                                                                       : total + size;
    };
    while (rows->next()) {
        const auto    text   = rows->getString(0);
        std::uint64_t size   = 0;
        const auto    parsed = std::from_chars(text.data(), text.data() + text.size(), size);
        if (text.empty() || parsed.ec != std::errc() || parsed.ptr != text.data() + text.size())
            continue;
        const auto state = rows->getString(1);
        if (state == std::to_string(std::to_underlying(Dfs::FileState::Removed)))
            continue;
        add(result.all, size);
        if (state == std::to_string(std::to_underlying(Dfs::FileState::Ready)))
            add(result.local, size);
    }
    if (rows->failed())
        return { .all = m_totalDfsSize, .local = m_sizeTaken };
    m_totalDfsSize = result.all;
    m_sizeTaken    = result.local;
    return result;
}

std::expected<std::pair<std::string, std::optional<std::string>>, Dfs::DfsError> DfsService::encrypt_name(
    const std::string                &visual_name,
    const std::optional<std::string> &visual_folder,
    Dfs::DataSecurity                 data_security,
    const Dfs::DataSecurityData      &security_data) {
    std::string                visual_name_new   = visual_name;
    std::optional<std::string> visual_folder_new = visual_folder;

    if (data_security == Dfs::DataSecurity::Self) {
        if (auto *security_self = std::get_if<Dfs::DataSecuritySelf>(&security_data)) {
            auto actor = node->account_controller()->current_profile().get_actor(security_self->my_actor);
            if (!actor.has_value()) {
                return std::unexpected(Dfs::DfsError::Unknown);
            }

            auto encrypted_name = actor->get().key().encrypt_self(ByteArray(visual_name_new).toBytes());
            if (!encrypted_name.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
            visual_name_new = Utils::to_base64(encrypted_name.value());

            // Don't encrypt folder if it's a file_id (hex string) - folder name is encrypted in its own DirRow
            // Only encrypt if it's a visual path (legacy behavior)
            if (visual_folder_new.has_value() && !visual_folder_new.value().empty()
                && visual_folder_new.value().front() != ':' && !Utils::is_hex_string(visual_folder_new.value())) {
                auto encrypted_folder =
                    actor->get().key().encrypt_self(ByteArray(visual_folder_new.value()).toBytes());
                if (!encrypted_folder.has_value()) {
                    return std::unexpected(Dfs::DfsError::IncorrectEncryption);
                }
                visual_folder_new = Utils::to_base64(encrypted_folder.value());
            }

        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    if (data_security == Dfs::DataSecurity::Actor) {
        if (auto *security_actor = std::get_if<Dfs::DataSecurityActor>(&security_data)) {
            auto sender   = node->account_controller()->current_profile().get_actor(security_actor->sender_id);
            auto receiver = node->actor_index()->read_actor_old(security_actor->receiver_id);

            auto encrypted_name =
                sender->get().key().encrypt(ByteArray(visual_name_new).toBytes(), receiver.key().public_key());
            if (!encrypted_name.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
            visual_name_new = Utils::to_base64(encrypted_name.value());

            if (visual_folder_new.has_value() && !visual_folder_new.value().empty()
                && visual_folder_new.value().front() != ':') {
                auto encrypted_folder = sender->get().key().encrypt(ByteArray(visual_folder_new.value()).toBytes(),
                                                                    receiver.key().public_key());
                if (!encrypted_folder.has_value()) {
                    return std::unexpected(Dfs::DfsError::IncorrectEncryption);
                }
                visual_folder_new = Utils::to_base64(encrypted_folder.value());
            }

        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    if (data_security == Dfs::DataSecurity::Key) {
        if (auto *security_key = std::get_if<Dfs::DataSecurityKey>(&security_data)) {
            auto encrypted_name =
                Cryptography::symmetric_encrypt(ByteArray(visual_name_new).toBytes(), security_key->key);
            if (!encrypted_name.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
            visual_name_new = Utils::to_base64(encrypted_name.value());

            if (visual_folder_new.has_value() && !visual_folder_new.value().empty()
                && visual_folder_new.value().front() != ':') {
                auto encrypted_folder =
                    Cryptography::symmetric_encrypt(ByteArray(visual_folder_new.value()).toBytes(),
                                                    security_key->key);

                if (!encrypted_folder.has_value()) {
                    return std::unexpected(Dfs::DfsError::IncorrectEncryption);
                }
                visual_folder_new = Utils::to_base64(encrypted_folder.value());
            }

        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    return std::pair { visual_name_new, visual_folder_new };
}

std::expected<std::pair<std::string, std::optional<std::string>>, Dfs::DfsError> DfsService::decrypt_name(
    const std::string                &visual_name,
    const std::optional<std::string> &visual_folder,
    Dfs::DataSecurity                 data_security,
    const Dfs::DataSecurityData      &security_data) {
    std::string                visual_name_new   = visual_name;
    std::optional<std::string> visual_folder_new = visual_folder;

    if (data_security == Dfs::DataSecurity::Self) {
        if (auto *security_self = std::get_if<Dfs::DataSecuritySelf>(&security_data)) {
            auto actor = node->account_controller()->current_profile().get_actor(security_self->my_actor);
            if (!actor.has_value()) {
                return std::unexpected(Dfs::DfsError::Unknown);
            }

            auto decrypted_name = actor->get().key().decrypt_self(ByteArray(visual_name_new).toBytes());
            if (!decrypted_name.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
            visual_name_new = Utils::to_base64(decrypted_name.value());

            if (visual_folder_new.has_value() && !visual_folder_new.value().empty()
                && visual_folder_new.value().front() != ':') {
                auto decrypted_folder =
                    actor->get().key().decrypt_self(ByteArray(visual_folder_new.value()).toBytes());
                if (!decrypted_folder.has_value()) {
                    return std::unexpected(Dfs::DfsError::IncorrectEncryption);
                }
                visual_folder_new = Utils::to_base64(decrypted_folder.value());
            }

        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    if (data_security == Dfs::DataSecurity::Actor) {
        if (auto *security_actor = std::get_if<Dfs::DataSecurityActor>(&security_data)) {
            auto sender   = node->account_controller()->current_profile().get_actor(security_actor->sender_id);
            auto receiver = node->actor_index()->read_actor_old(security_actor->receiver_id);

            auto decrypted_name =
                sender->get().key().decrypt(ByteArray(visual_name_new).toBytes(), receiver.key().public_key());
            if (!decrypted_name.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
            visual_name_new = Utils::to_base64(decrypted_name.value());

            if (visual_folder_new.has_value() && !visual_folder_new.value().empty()
                && visual_folder_new.value().front() != ':') {
                auto decrypted_folder = sender->get().key().decrypt(ByteArray(visual_folder_new.value()).toBytes(),
                                                                    receiver.key().public_key());
                if (!decrypted_folder.has_value()) {
                    return std::unexpected(Dfs::DfsError::IncorrectEncryption);
                }
                visual_folder_new = Utils::to_base64(decrypted_folder.value());
            }

        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    if (data_security == Dfs::DataSecurity::Key) {
        if (auto *security_key = std::get_if<Dfs::DataSecurityKey>(&security_data)) {
            auto decrypted_name =
                Cryptography::symmetric_decrypt(ByteArray(visual_name_new).toBytes(), security_key->key);
            if (!decrypted_name.has_value()) {
                return std::unexpected(Dfs::DfsError::IncorrectEncryption);
            }
            visual_name_new = Utils::to_base64(decrypted_name.value());

            if (visual_folder_new.has_value() && !visual_folder_new.value().empty()
                && visual_folder_new.value().front() != ':') {
                auto decrypted_folder =
                    Cryptography::symmetric_decrypt(ByteArray(visual_folder_new.value()).toBytes(),
                                                    security_key->key);

                if (!decrypted_folder.has_value()) {
                    return std::unexpected(Dfs::DfsError::IncorrectEncryption);
                }
                visual_folder_new = Utils::to_base64(decrypted_folder.value());
            }

        } else {
            return std::unexpected(Dfs::DfsError::IncorrectSecurityData);
        }
    }

    return std::pair { visual_name_new, visual_folder_new };
}

std::uint64_t DfsService::calculateDataAmountStored(const std::string &folder) const {
    std::size_t size = 0;

    // TODO: Fragments: Use new style
    // for (std::filesystem::directory_entry const &entry : std::filesystem::directory_iterator(folder)) {
    //     if (entry.is_regular_file() && entry.path().extension() == DfsF::Extension) {
    //         const auto actorId = ActorId(entry.path().parent_path().filename().string());
    //         size += DfsT::ActorDirFile::dataAmountStoredSize(actorId, entry.path().filename().string());
    //     } else if (entry.is_directory()) {
    //         size += calculateDataAmountStored(entry.path().string());
    //     }
    // }
    return size;
}

DirsManager &DfsService::dirs_manager() {
    return dirs_manager_;
}

LoadManager &DfsService::download_manager() {
    return load_manager_;
}

size_t DfsService::load_manager_downloads_size() {
    return load_manager_.active_downloads_size();
}

void DfsService::check_all_files(std::string identifier) {
    // Peers that connect together share one scan: it hashes every vector of the catalog, and four clients at once
    // ran four that took every storage thread for ~3 s, so the catalog digest of one went unanswered
    constexpr auto                                                      FileScanReuse = std::chrono::seconds(10);
    std::shared_ptr<const std::vector<std::pair<ActorId, Dfs::DirRow>>> missing;
    bool                                                                scanning = false;
    {
        std::lock_guard lock(file_scan_.mutex);
        if (file_scan_.running) {
            file_scan_.waiting.push_back(std::move(identifier));
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (file_scan_.missing && file_scan_.at.has_value() && now - file_scan_.at.value() < FileScanReuse) {
            missing = file_scan_.missing;
        } else {
            file_scan_.running = true;
            scanning           = true;
        }
    }
    if (scanning) {
        try {
            missing = std::make_shared<const std::vector<std::pair<ActorId, Dfs::DirRow>>>(missing_files());
        } catch (...) {
            std::lock_guard lock(file_scan_.mutex);
            file_scan_.running = false;
            file_scan_.waiting.clear();
            throw;
        }
        std::vector<std::string> waiting;
        {
            std::lock_guard lock(file_scan_.mutex);
            file_scan_.missing = missing;
            file_scan_.at      = std::chrono::steady_clock::now();
            file_scan_.running = false;
            waiting.swap(file_scan_.waiting);
        }
        schedule_delayed(FileScanReuse, [this, shared = std::weak_ptr(missing)] {
            std::lock_guard lock(file_scan_.mutex);
            if (file_scan_.missing == shared.lock()) {
                file_scan_.missing.reset();
            }
        });
        for (const auto &peer : waiting) {
            request_files(*missing, peer);
        }
    }
    request_files(*missing, identifier);
}

std::vector<std::pair<ActorId, Dfs::DirRow>> DfsService::missing_files() {
    std::vector<std::pair<ActorId, Dfs::DirRow>> missing;
    auto db_instance = dirs_manager_.get_db_instance();

    for (const auto &owner_id : Dfs::Tables::DirsFile::ActorSpace::get_owners(db_instance)) {
        const bool owner_needed = mode() == DfsMode::Full || is_priority(owner_id);

        const auto dir_rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(db_instance, owner_id);
        if (!dir_rows.has_value()) {
            continue;
        }

        for (const auto &row : dir_rows.value()) {
            if (row.state == Dfs::FileState::Removed || row.type == Dfs::FileType::Folder) {
                continue;
            }
            const bool need_load =
                owner_needed || contains_priority_file_link({ .owner_id = owner_id, .file_id = row.file_id });

            if (row.state == Dfs::FileState::Ready) {
                // A Ready row is a promise this node kept once. If the payload is gone
                // (disk loss) or stale (a vector that missed rows), fetch it again. The
                // catalog digest (#75) cannot notice this: both catalogs
                // agree, so no rows travel and the row handler that used to re-queue
                // such payloads on every full dump is never reached.
                auto file_path = Dfs::Path::file_path(owner_id, row.file_id);
                if (!file_path.has_value()) {
                    continue;
                }

                bool intact = false;
                if (file_path->exists()) {
                    if (row.type == Dfs::FileType::File) {
                        const auto size = file_path->file_size();
                        intact          = size.has_value() && size.value() == row.size;
                    } else if (row.type == Dfs::FileType::Vector || row.type == Dfs::FileType::Dictionary) {
                        auto vector = make_vector(owner_id, row.file_id);
                        if (vector.has_value()) {
                            const auto root = vector.value().second.data_hash_size();
                            // A row of the old network carries the hash of the template its owner signed: every
                            // sync asked the neighbours for 254 such vectors again
                            intact = root.has_value()
                                     && (root.value().first == row.hash || Dfs::legacy_catalog_row(row));
                            // The queue refuses what this mode does not pull, so the rows here are all there is
                            if (!intact && !need_load && root.has_value()) {
                                store_vector_state(vector.value().second, owner_id, row.file_id, 0);
                                intact = true;
                            }
                        }
                    } else {
                        const auto [hash, size] =
                            Dfs::Tables::DirsFile::ActorSpace::calculate_collection_hash_size(owner_id,
                                                                                              row.file_id);
                        intact = hash == row.hash;
                    }
                }
                if (intact) {
                    continue;
                }
                // The queue refuses it here, and a peer was asked about it at each sync for good: the file is not
                // held until someone opens it. A collection goes past the queue
                if (!need_load && row.type != Dfs::FileType::Collection) {
                    Dfs::Tables::DirsFile::ActorSpace::update_file_state(db_instance,
                                                                         owner_id,
                                                                         row.file_id,
                                                                         Dfs::FileState::Known);
                    continue;
                }
            } else if (!need_load) {
                // Never held it, and this mode does not pull it.
                continue;
            }
            missing.emplace_back(owner_id, row);
        }
    }
    return missing;
}

void DfsService::request_files(const std::vector<std::pair<ActorId, Dfs::DirRow>> &rows,
                               const std::string                                  &identifier) {
    for (const auto &[owner_id, row] : rows) {
        auto file_link = Dfs::FileLink { .owner_id = owner_id, .file_id = row.file_id };

        // A one-shot state request can arrive before the neighbour finishes
        // its copy. Restore retries before asking whether it can serve us.
        load_manager_.add_to_queue(owner_id, row, identifier);
        // Content no peer had waits out its cooldown, and a peer that gets it says so: four clients syncing
        // with a validator at once asked it about 7 600 such files every two minutes
        if (load_manager_.is_cooling_down(file_link)) {
            continue;
        }

        // TODO: insert to queue

        // TODO: process from queue
        // search file
        if (identifier.empty()) {
            this->node->network()->send_message(file_link,
                                                MessageType::DfsFileState,
                                                SendMode::Neighbours,
                                                MessageStatus::Request);
        } else {
            Responder responder(nullptr);
            responder.add_identifier(identifier);
            this->node->network()->send_message(file_link,
                                                MessageType::DfsFileState,
                                                SendMode::Focused,
                                                MessageStatus::Request,
                                                responder);
        }
    }
}

std::vector<ActorId> DfsService::startup_sync_actors() const {
    std::set<ActorId> actors;

    actors.insert(node->network_id());
    actors.insert(startup_metadata_actors_.begin(), startup_metadata_actors_.end());
    {
        std::lock_guard lock(priority_mutex_);
        actors.insert(priority_actors_.begin(), priority_actors_.end());
        for (const auto &file_link : priority_file_link_) {
            actors.insert(file_link.owner_id);
        }
    }
    {
        std::lock_guard lock(requested_sync_actors_mutex_);
        actors.insert(requested_sync_actors_.begin(), requested_sync_actors_.end());
    }

    for (const auto &actor_id : node->account_controller()->accounts_ids()) {
        actors.insert(actor_id);
    }

    // The chat actor owns the chat list, invites and chat vectors; without it the
    // Light-mode filter drops its dirs rows and chats never appear on a clean profile.
    if (auto chat_actor = node->account_controller()->chat_actor(); chat_actor.has_value()) {
        actors.insert(chat_actor->get().id());
    }

    std::erase_if(actors, [](const ActorId &actor_id) {
        return actor_id.is_zero();
    });

    return { actors.begin(), actors.end() };
}

void DfsService::sync(const std::string &identifier, bool round) {
    ensure_periodic_reconcile();
    if (requires_update(identifier)) {
        return;
    }
    node->post_storage([this, identifier, round]() {
        // No digest for a peer that left while this waited in the queue: a phone that changed networks warned on
        // the node
        if (const auto connected = node->network()->active_connection_identifiers();
            std::ranges::find(connected, identifier) != connected.end()) {
            // Equal catalogs need no row transfer. A timed-out digest exchange
            // can use the same authenticated page protocol to recover.
            // Asked first: the scan of files below takes seconds on a node with many vectors
            const auto allowed = mode() == DfsMode::Selective ? startup_sync_actors() : std::vector<ActorId> { };
            const auto answered = dirs_manager_.sync_digest(identifier, allowed);
            if (!dirs_manager_.sync_held_vectors(identifier, !round) && round) {
                check_legacy_vectors();
            }

            // A phone that starts takes catalog pages first and answered after 3 s: each such start sent the
            // whole catalog of the phone again and warned on the node
            if (answered) {
                constexpr auto digestFallbackDelay = std::chrono::seconds(10);
                schedule_after(digestFallbackDelay, [this, identifier, answered] {
                    if (answered->load())
                        return;
                    eInfo("[Dfs] Catalog digest sync unanswered: identifier={}", identifier);
                    request_catalog(identifier);
                });
            }
        }

        // Not once-per-process: a file left in a non-final state (peer had it only
        // as Known when we first asked, or our queue was lost to a restart mid-
        // download) gets re-offered on every sync until it actually lands.
        check_all_files(identifier);
    });
}

bool DfsService::requires_update(const std::string &identifier) const {
    // An outdated peer has restricted data access: each of its sync rounds sent thousands of file requests nowhere
    const auto meta = node->network()->peer_meta_for(identifier);
    return meta.has_value() && meta->update_required;
}

void DfsService::ensure_periodic_reconcile() {
    bool expected = false;
    if (!reconcile_scheduled_.compare_exchange_strong(expected, true)) {
        return;
    }
    schedule_after(reconcile_period(), [this]() {
        reconcile_tick();
    });
}

// A disk loses bytes, and a power loss used to leave files of zeros: such a copy says Ready and is served to
// everyone. A node that keeps files for others reads one of them again in each round, and takes a new copy of a
// broken one
void DfsService::check_stored_file() {
    if (node->runtime_profile() != RuntimeProfile::FullNode) {
        return;
    }
    node->post_storage([this] {
        const auto rows =
            dirs_manager_.get_db_instance()->select(fmt::format("SELECT rowid AS position, owner_id, file_id, "
                                                                "hash FROM {} WHERE type = {} AND state = {} AND "
                                                                "rowid > {} ORDER BY rowid LIMIT 1",
                                                                Dfs::Tables::DirsFile::TableNameActorsFiles,
                                                                std::to_underlying(Dfs::FileType::File),
                                                                std::to_underlying(Dfs::FileState::Ready),
                                                                stored_check_position_.load()));
        if (rows.empty()) {
            stored_check_position_ = 0;
            return;
        }
        const auto &row        = rows.front();
        stored_check_position_ = std::stoll(row.at("position"));
        const auto owner       = ActorId::create(row.at("owner_id"));
        if (!owner.has_value()) {
            return;
        }
        const auto &file_id = row.at("file_id");
        const auto  path    = Dfs::Path::file_path(owner.value(), file_id);
        if (!path.has_value() || !path->exists()) {
            // The scan of the missing files asks for it
            return;
        }
        const auto hash = Utils::calculate_hash_file(path.value());
        if (!hash.has_value() || hash.value() == row.at("hash")) {
            return;
        }
        const auto now = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dirs_manager_.get_db_instance(),
                                                                        owner.value(),
                                                                        file_id);
        if (!now.has_value() || now.value().state != Dfs::FileState::Ready || now.value().hash != row.at("hash")) {
            return;
        }
        eWarning("[Dfs] The copy of {} / {} is damaged: it is taken again", owner.value(), file_id);
        // Not deleted: it can be the only one there is, and a sound copy is written over it
        Dfs::Tables::DirsFile::ActorSpace::update_file_state(dirs_manager_.get_db_instance(),
                                                             owner.value(),
                                                             file_id,
                                                             Dfs::FileState::Known);
        request_file(owner.value(), file_id);
    });
}

// The catalog row of an old vector names its template, not its rows: two copies with different rows look the same,
// and a message sent while a phone was off never reached it. A few of them are compared with a peer in each round
void DfsService::check_legacy_vectors() {
    node->post_storage([this] {
        constexpr std::size_t VectorsPerRound = 2;
        const auto            rows            = dirs_manager_.get_db_instance()->select(
            fmt::
                format("SELECT rowid AS position, owner_id, file_id FROM {} WHERE type IN ({}, {}) AND state = {} "
                                             "AND metadata_revision = 0 AND template_hash = '' AND rowid > {} ORDER BY rowid LIMIT {}",
                       Dfs::Tables::DirsFile::TableNameActorsFiles,
                       std::to_underlying(Dfs::FileType::Vector),
                       std::to_underlying(Dfs::FileType::Dictionary),
                       std::to_underlying(Dfs::FileState::Ready),
                       legacy_check_position_.load(),
                       VectorsPerRound));
        if (rows.empty()) {
            legacy_check_position_ = 0;
            return;
        }
        for (const auto &row : rows) {
            const auto owner = ActorId::create(row.at("owner_id"));
            if (owner.has_value()) {
                vector_sync_->check({ .owner_id = owner.value(), .file_id = row.at("file_id") });
            }
            legacy_check_position_ = std::stoll(row.at("position"));
        }
    });
}

std::chrono::seconds DfsService::reconcile_period() {
    // Seen on the stand (#75): a 28 s partition during a multi-writer burst lost one
    // gossiped row on a connection that never re-handshook; nothing repaired it.
    // Digest requests are a few KB per peer when catalogs agree, so a short period
    // is affordable; EXC_DFS_RECONCILE_S overrides it.
    const char *env     = std::getenv("EXC_DFS_RECONCILE_S");
    const auto  seconds = env ? std::strtoul(env, nullptr, 10) : 30UL;
    return std::chrono::seconds(seconds > 0 ? seconds : 30UL);
}

void DfsService::reconcile_tick() {
    if (!node_enabled.load()) {
        return;
    }
    auto identifiers = node->network()->active_connection_identifiers();
    std::erase_if(identifiers, [this](const std::string &identifier) {
        return requires_update(identifier);
    });

    if (!identifiers.empty()) {
        const auto &pick = identifiers[reconcile_round_++ % identifiers.size()];
        eLog("[Dfs] Periodic catalog reconcile: identifier={}, peers={}", pick, identifiers.size());
        sync(pick, true);
        check_stored_file();
    } else {
        eLog("[Dfs] Periodic catalog reconcile: no eligible peer");
    }
    schedule_after(reconcile_period(), [this]() {
        reconcile_tick();
    });
}

void DfsService::request_catalog(const std::string &identifier) {
    node->post_storage([this, identifier]() {
        // Light pulls the whole catalogue exactly like Full: it saves on payloads, not
        // on knowing what exists. Only Selective asks for a narrowed actor list.
        if (mode() != DfsMode::Selective) {
            dirs_manager_.temp_sync_all(identifier);
            return;
        }

        request_catalog_actors(identifier, startup_sync_actors(), true);
    });
}

void DfsService::request_catalog_actors(const std::string          &identifier,
                                        const std::vector<ActorId> &actors,
                                        bool                        fallback) {
    const auto answered = dirs_manager_.temp_sync_actors(identifier, actors);
    if (!answered || !fallback)
        return;

    constexpr auto stagedFallbackDelay = std::chrono::seconds(3);
    schedule_after(stagedFallbackDelay, [this, identifier, answered] {
        node->post_storage([this, identifier, answered] {
            if (answered->load())
                return;
            eWarning("[Dfs] Scoped catalog request unanswered, full sync: identifier={}", identifier);
            dirs_manager_.temp_sync_all(identifier);
        });
    });
}

bool DfsService::refresh_actors(const std::vector<ActorId> &actors) {
    std::set<ActorId> uniqueActors;
    for (const auto &actor : actors) {
        if (!actor.is_zero()) {
            uniqueActors.insert(actor);
        }
    }

    if (uniqueActors.empty()) {
        return false;
    }

    // Retain the scope even while offline so the next connection asks for these actors.
    bool has_new_actors = false;
    {
        std::lock_guard lock(requested_sync_actors_mutex_);
        for (const auto &actor : uniqueActors) {
            has_new_actors = requested_sync_actors_.insert(actor).second || has_new_actors;
        }
    }

    auto identifiers = node->network()->active_data_peer_identifiers();
    if (identifiers.empty()) {
        eLog("[Dfs] Targeted actor refresh deferred: no active connections");
        return false;
    }

    node->post_storage([this,
                        identifiers = std::move(identifiers),
                        actors      = std::vector<ActorId>(uniqueActors.begin(), uniqueActors.end()),
                        has_new_actors] {
        for (const auto &identifier : identifiers) {
            eLog("[Dfs] Targeted actor refresh: identifier={}, actors={}", identifier, actors.size());
            // A periodic refresh of an existing actor should not pull the whole catalog.
            request_catalog_actors(identifier, actors, has_new_actors);
        }
    });
    return true;
}

// TODO: use dfs size
void DfsService::sendSizeRequestMsg(const ActorId &actorId) const {
    DfsP::RequestDfsSize msg { .actorId = actorId };
    node->network()->send_message(msg, MessageType::RequestDfsSize, SendMode::Neighbours, MessageStatus::Request);
}

void DfsService::sendSizeReponseMsg(const Dfs::Packets::RequestDfsSize &msg, const Responder &responder) {
    const auto            dfsSize = m_sizeTaken.load(); // calculate_size().local;
    DfsP::ResponseDfsSize response { .actorId = msg.actorId, .size = dfsSize };
    responder.send_response(response, MessageType::ResponseDfsSize, SendMode::Focused, MessageStatus::Response);
}

float DfsService::percentVerified(std::vector<Dfs::Packets::VerifyFileMessage> &fileList) {
    float result             = 0.0;
    int   countFilesVerified = 0;
    for (const auto &msg : fileList) {
        if (msg.verified) {
            countFilesVerified++;
        }
    }
    result = ((float)countFilesVerified / (float)fileList.size()) * 100;
    return result;
}

std::uint64_t DfsService::bytesLimit() const {
    return m_bytesLimit;
}

std::uint64_t DfsService::bytesAvailable() {
    auto          freeDfs  = m_bytesLimit <= m_sizeTaken ? Dfs::Basic::minDfsLimit : m_bytesLimit - m_sizeTaken;
    std::uint64_t freeDisk = Utils::diskFreeMemory();
    auto          min      = m_bytesLimit == 0 ? freeDisk : std::min(freeDfs, freeDisk);
    return min;
}

bool DfsService::writeAvailable(std::size_t size) {
    return bytesAvailable() > size + 10000;
}
