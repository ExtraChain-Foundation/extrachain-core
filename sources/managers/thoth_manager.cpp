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

#include "managers/thoth_manager.h"

#include "chat/chat_manager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

#include <boost/asio/ip/host_name.hpp>
#include <boost/asio/post.hpp>

#if defined(__APPLE__)
    #include <TargetConditionals.h>
#endif

#include "extrachain_version.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "dfs/dfs_service.h"
#include "network/network_runtime.h"
#include "runtime/deadline_task.h"
#include "runtime/periodic_task.h"
#include "utils/file_io.h"

namespace {
constexpr std::string_view THOTH_DATABASE         = "ThothDevicesV3";
constexpr std::size_t      MAX_DEVICE_TOKEN_BYTES = 4096;
struct StoredDeviceToken {
    int         version = 0;
    ActorId     profile;
    std::string token;
};
BOOST_DESCRIBE_STRUCT(StoredDeviceToken, (), (version, profile, token))

std::uint64_t unix_time_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}
}

ThothManager::ThothManager(ExtraChain::Core::ExtraChainNode* node, std::string application_version)
    : node(node)
    , application_version_(application_version.empty() ? extrachain_node_version
                                                       : std::move(application_version)) {
    // Registry watchdog: periodically pull the network actor's dirs so sibling
    // writes (including a revocation of this device) arrive within a minute
    // even when no broadcast reaches us. Created here so the timer keeps the
    // node's serial Core executor (reconcile can also run on pool threads).
    revocation_watchdog_ =
        ExtraChain::Core::PeriodicTask::create(node->serial_executor(), std::chrono::minutes(1), [this]() {
            std::scoped_lock lock(state_mutex_);
            if (stopping_.load(std::memory_order_acquire) || revoked_
                || !enabled_watchdog_.load(std::memory_order_acquire) || this->node->account_controller()->empty()
                || ios_token_.empty()) {
                return;
            }
            if (!file_id_.empty()) {
                this->node->dfs()->request_file(owner_id_, file_id_);
            }
            verify_self_registration();
        });
    registration_verifier_ = ExtraChain::Core::DeadlineTask::create(node->serial_executor(), [this]() {
        std::scoped_lock lock(state_mutex_);
        if (!stopping_.load(std::memory_order_acquire)) {
            verify_self_registration();
        }
    });
    revocation_watchdog_->start();
    if (const char* service = std::getenv("EXC_THOTH_SERVICE"); service != nullptr) {
        if (const auto actor = ActorId::create(service); actor.has_value())
            service_id_ = actor.value();
    }
}

void ThothManager::set_service_actor(const ActorId& service_id) {
    std::scoped_lock lock(state_mutex_);
    if (service_id_ == service_id) {
        return;
    }
    // The registry is encrypted for the service: a new service needs a new write.
    service_id_           = service_id;
    force_registry_write_ = true;
    flush_pending_records();
}

ActorId ThothManager::service_actor() const {
    std::scoped_lock lock(state_mutex_);
    return service_id_;
}

ThothManager::~ThothManager() {
    prepare_shutdown();
}

void ThothManager::prepare_shutdown() {
    if (stopping_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::scoped_lock lock(state_mutex_);
    enabled_watchdog_.store(false, std::memory_order_release);
    if (revocation_watchdog_) {
        revocation_watchdog_->stop();
        revocation_watchdog_.reset();
    }
    if (registration_verifier_) {
        registration_verifier_->cancel();
        registration_verifier_.reset();
    }
    send_success_event_.disconnect_all();
    send_failed_event_.disconnect_all();
    device_revoked_event_.disconnect_all();
}

void ThothManager::on_registry_file_downloaded(const ActorId& owner_id, const Dfs::DirRow& dir_row) {
    std::scoped_lock lock(state_mutex_);
    if (dir_row.name != THOTH_DATABASE || dir_row.folder != Dfs::Basic::TEMPLATE_DICTIONARY) {
        return;
    }
    if (enabled_) {
        registry_files_.insert(Dfs::FileLink { .owner_id = owner_id, .file_id = dir_row.file_id });
        read_registry(owner_id, dir_row.file_id);
    }
    if (node->account_controller()->empty() || owner_id != node->account_controller()->system_actor().id()) {
        return;
    }
    owner_id_ = owner_id;
    file_id_  = dir_row.file_id;
    read_all(true);
    flush_pending_records();
    verify_self_registration();
}

void ThothManager::start() {
    std::scoped_lock lock(state_mutex_);
    if (node->account_controller()->empty()) {
        return;
    }
    enabled_    = true;
    service_id_ = node->account_controller()->system_actor().id();
    this->read_all(false);
    this->flush_pending_records();
}

void ThothManager::stop() {
    std::scoped_lock lock(state_mutex_);
    enabled_ = false;
    registry_files_.clear();
    infos_.clear();
}

bool ThothManager::create_thoth_dictionary() {
    std::scoped_lock lock(state_mutex_);
    if (node->account_controller()->empty()) {
        return false;
    }
    const auto system_id = node->account_controller()->system_actor().id();
    if (node->dfs()
            ->read_file_status(system_id, std::string(THOTH_DATABASE), Dfs::Basic::TEMPLATE_DICTIONARY)
            .has_value()) {
        return true;
    }

    auto store_res = node->dfs()->store_dictionary(system_id, system_id, std::string(THOTH_DATABASE));
    if (!store_res.has_value()) {
        eCritical("Can't create Thoth device registry, because {}", store_res.error());
        return false;
    }

    return true;
}

bool ThothManager::read_all(bool is_my) {
    std::scoped_lock lock(state_mutex_);
    if (node->account_controller()->empty()) {
        return false;
    }
    if (is_my) {
        const auto system_id = node->account_controller()->system_actor().id();
        auto       file_row =
            node->dfs()->read_file_status(system_id, std::string(THOTH_DATABASE), Dfs::Basic::TEMPLATE_DICTIONARY);
        if (!file_row.has_value()) {
            return false;
        }
        owner_id_ = system_id;
        file_id_  = file_row->file_id;
        if (file_row->state != Dfs::FileState::Ready) {
            node->dfs()->add_to_waiting_file(system_id, file_row->file_id);
            node->dfs()->request_file(system_id, file_row->file_id);
            return false;
        }
        return true;
    }

    // A push service reads the registry of each account that it keeps.
    infos_.clear();
    registry_files_.clear();
    const auto db = node->dfs()->get_db_instance();
    for (const auto& owner : Dfs::Tables::DirsFile::ActorSpace::get_owners(db)) {
        const auto row =
            Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(db,
                                                                              owner,
                                                                              Dfs::Basic::TEMPLATE_DICTIONARY,
                                                                              std::string(THOTH_DATABASE));
        if (!row.has_value()) {
            continue;
        }
        registry_files_.insert(Dfs::FileLink { .owner_id = owner, .file_id = row->file_id });
        if (row->state != Dfs::FileState::Ready) {
            node->dfs()->request_file(owner, row->file_id);
            continue;
        }
        read_registry(owner, row->file_id);
    }
    return true;
}

// The rows that the account wrote for this service. A row for another service does not decrypt.
void ThothManager::read_registry(const ActorId& owner_id, const std::string& file_id) {
    auto security_key = Dfs::DataSecurityActor { .sender_id = owner_id, .receiver_id = service_id_ };
    auto rows         = node->dfs()->read_vector_rows(owner_id,
                                              file_id,
                                              fmt::format("where status = '1' AND actor = '{}'", owner_id),
                                              security_key,
                                              Dfs::FileType::Dictionary);
    if (!rows.has_value()) {
        return;
    }
    for (const auto& row : *rows) {
        apply_thoth_row(row);
    }
}

// One dictionary key per account: opaque, carries no plaintext owner/file_id/token.
std::string ThothManager::registry_key() {
    if (!registry_key_.empty()) {
        return registry_key_;
    }
    if (node->account_controller()->empty()) {
        return {};
    }
    auto actor = node->account_controller()->derive_local_actor("Thoth", ActorType::User);
    if (actor.id().is_zero()) {
        return {};
    }
    registry_key_ = actor.id().to_string().substr(0, 20);
    return registry_key_;
}

bool ThothManager::add_thoth_record(const ActorId&     owner_id,
                                    const std::string& file_id,
                                    const std::string& custom) {
    std::scoped_lock lock(state_mutex_);
    enqueue_thoth_record(owner_id, file_id, custom);
    flush_pending_records();
    return true;
}

void ThothManager::enqueue_thoth_record(const ActorId&     owner_id,
                                        const std::string& file_id,
                                        const std::string& custom) {
    auto it = std::find_if(pending_records_.begin(),
                           pending_records_.end(),
                           [&owner_id, &file_id, &custom](const ThothPendingRecord& record) {
                               return record.owner_id == owner_id && record.file_id == file_id
                                   && record.custom == custom;
                           });
    if (it == pending_records_.end()) {
        pending_records_.push_back({ .owner_id = owner_id, .file_id = file_id, .custom = custom });
    }
}

// The single registry writer: read the whole merged JSON, merge this device's records,
// write it back. Never erases sibling devices or other chats. Keeps queue/flags on bail.
void ThothManager::flush_pending_records() {
    if (revoked_) {
        return;
    }
    if (node->account_controller()->empty() || ios_token_.empty() || registry_key().empty()) {
        return;
    }

    if (pending_records_.empty() && !force_registry_write_) {
        return;
    }

    if (service_id_.is_zero()) {
        return; // no push service: keep the records until the application sets one
    }
    auto system_id = node->account_controller()->system_actor().id();
    auto file_row =
        node->dfs()->read_file_status(system_id, std::string(THOTH_DATABASE), Dfs::Basic::TEMPLATE_DICTIONARY);
    if (!file_row.has_value()) {
        if (!create_thoth_dictionary()) {
            return;
        }
        file_row =
            node->dfs()->read_file_status(system_id, std::string(THOTH_DATABASE), Dfs::Basic::TEMPLATE_DICTIONARY);
        if (!file_row.has_value()) {
            return;
        }
    }
    if (file_row->state != Dfs::FileState::Ready) {
        node->dfs()->add_to_waiting_file(system_id, file_row->file_id);
        node->dfs()->request_file(system_id, file_row->file_id);
        return;
    }

    owner_id_ = system_id;
    file_id_  = file_row->file_id;

    load_or_create_device_id();

    // Same system actor for all of an account's devices: decrypts values written by siblings.
    auto security_key = Dfs::DataSecurityActor { .sender_id = system_id, .receiver_id = service_id_ };

    ThothRegistry reg;
    auto          row =
        node->dfs()->read_vector_row(system_id, file_id_, registry_key(), security_key, Dfs::FileType::Dictionary);
    if (row.has_value()) {
        auto value_it = row->find("value");
        if (value_it != row->end()) {
            auto parsed = Json::deserialize<ThothRegistry>(value_it->second);
            if (parsed.has_value()) {
                reg = std::move(parsed.value());
            } else {
                // Never rewrite a registry we could not read: starting from empty
                // would erase every sibling device (e.g. an older app meeting a
                // newer format). Bail and retry after the next sync/update.
                eWarning("[Thoth] registry parse failed, refusing to overwrite it");
                return;
            }
        }
    }

    if (check_revocation(reg)) {
        return; // signed out remotely: never re-register
    }

    const std::string os = detect_os();

    bool changed = enforce_my_revocations(reg);
    for (const auto& record : pending_records_) {
        auto  chat_key = fmt::format("{}:{}", record.owner_id, record.file_id);
        auto& chat     = reg.chats[chat_key];
        chat.owner     = record.owner_id;
        chat.file_id   = record.file_id;

        auto  name       = effective_device_name();
        auto  app        = application_version_;
        auto  new_record = ThothDeviceRecord { .os = os, .token = ios_token_, .custom = record.custom, .name = name, .app = app };
        auto  dev_it     = chat.devices.find(device_id_);
        // updated_at is intentionally excluded from the change test: it must not, by itself,
        // force a rewrite. But whenever we do write, we refresh it.
        if (dev_it == chat.devices.end() || dev_it->second.os != new_record.os
            || dev_it->second.token != new_record.token || dev_it->second.custom != new_record.custom
            || dev_it->second.name != new_record.name || dev_it->second.app != new_record.app) {
            new_record.updated_at    = unix_time_ms();
            chat.devices[device_id_] = new_record;
            changed                  = true;
        }
    }

    // Refresh this device's entry in every chat it already occupies: a token/name
    // rotation must propagate even when nothing new is pending.
    for (auto& [chat_key, chat] : reg.chats) {
        auto dev_it = chat.devices.find(device_id_);
        if (dev_it == chat.devices.end()) {
            continue;
        }
        auto name = effective_device_name();
        if (dev_it->second.os != os || dev_it->second.token != ios_token_ || dev_it->second.name != name) {
            dev_it->second.os         = os;
            dev_it->second.token      = ios_token_;
            dev_it->second.name       = name;
            dev_it->second.updated_at = unix_time_ms();
            changed                   = true;
        }
    }

    // A force write must also refresh this device's identity fields (os/name/app/token)
    // in records that already exist: pending may be empty when read_chats() ran before
    // set_device_token(), and the loop above only touches enqueued records.
    if (force_registry_write_) {
        auto name = effective_device_name();
        auto app  = application_version_;
        for (auto& [chat_key, chat] : reg.chats) {
            auto dev_it = chat.devices.find(device_id_);
            if (dev_it == chat.devices.end()) {
                continue;
            }
            auto& rec = dev_it->second;
            if (rec.os != os || rec.token != ios_token_ || rec.name != name || rec.app != app) {
                rec.os         = os;
                rec.token      = ios_token_;
                rec.name       = name;
                rec.app        = app;
                rec.updated_at = unix_time_ms();
                changed        = true;
            }
        }
    }

    if (!changed && !force_registry_write_) {
        pending_records_.clear();
        return;
    }

    auto reg_json = Json::serialize(reg);
    auto res =
        node->dfs()->dictionary_set_value(system_id, file_id_, registry_key(), reg_json, system_id, security_key);
    if (!res) {
        return; // keep pending, retry later
    }

    // Keep the startup force flag until a write that carried real chat records:
    // early flushes from DFS callbacks can be lost to the file-sync race, and the
    // first reconcile (chats ready) must still be able to force its self-heal write.
    if (!pending_records_.empty()) {
        force_registry_write_ = false;
    }
    pending_records_.clear();
}

void ThothManager::dfs_vector_add_check(const ActorId& owner_id, const std::string& file_id, const DbRow& row) {
    std::scoped_lock lock(state_mutex_);
    // Live registry-row update: even pure clients (enabled_ is server-only)
    // must notice immediately when a sibling device revoked this one.
    if (!node->account_controller()->empty() && !service_id_.is_zero()
        && owner_id == node->account_controller()->system_actor().id() && file_id == file_id_) {
        auto id_it = row.find("id");
        if (id_it != row.end() && !registry_key().empty() && id_it->second == registry_key()) {
            auto security_key = Dfs::DataSecurityActor { .sender_id = owner_id, .receiver_id = service_id_ };
            auto current      = node->dfs()->read_vector_row(owner_id, file_id, id_it->second,
                                                             security_key, Dfs::FileType::Dictionary);
            if (current.has_value()) {
                auto value_it = current->find("value");
                if (value_it != current->end()) {
                    auto parsed = Json::deserialize<ThothRegistry>(value_it->second);
                    if (parsed.has_value()) {
                        check_revocation(parsed.value());
                    }
                }
            }
        }
    }

    if (!enabled_) {
        return;
    }

    if (registry_files_.contains(Dfs::FileLink { .owner_id = owner_id, .file_id = file_id })) {
        this->service_thoth_record(owner_id, file_id, row);
        return;
    }

    auto status_it = row.find("status");
    if (status_it == row.end() || status_it->second != "1") {
        return;
    }

    auto file_link = Dfs::FileLink { .owner_id = owner_id, .file_id = file_id };
    const auto infos = infos_.find(file_link);
    if (infos == infos_.end()) {
        return;
    }

    std::set<std::string> sent_tokens;
    for (const auto& el : std::as_const(infos_[file_link])) {
        auto actor_id = ActorId(row.at("actor"));
        if (el.ignored.contains(actor_id)) {
            continue;
        }
        if (!sent_tokens.insert(el.token).second) {
            continue;
        }

        auto username = this->read_username(actor_id);
        this->send_to_service(el, username);
    }
}

void ThothManager::service_thoth_record(const ActorId& owner_id, const std::string& file_id, const DbRow& row) {
    std::scoped_lock lock(state_mutex_);
    auto id_it = row.find("id");
    if (id_it == row.end()) {
        return;
    }

    auto status_it = row.find("status");
    if (status_it != row.end() && status_it->second == "0") {
        remove_thoth_info(id_it->second);
        return;
    }

    // Only the account writes its registry.
    auto actor_it = row.find("actor");
    if (actor_it == row.end() || actor_it->second != owner_id.to_string()) {
        return;
    }
    auto security_key = Dfs::DataSecurityActor { .sender_id = owner_id, .receiver_id = service_id_ };
    auto current = node->dfs()->read_vector_row(owner_id,
                                                 file_id,
                                                 id_it->second,
                                                 security_key,
                                                 Dfs::FileType::Dictionary);
    if (!current.has_value()) {
        return;
    }

    // Live update of my own account's registry row (written by a sibling
    // device): check immediately whether it revoked this device.
    if (!registry_key().empty() && id_it->second == registry_key()) {
        auto value_it = current->find("value");
        if (value_it != current->end()) {
            auto parsed = Json::deserialize<ThothRegistry>(value_it->second);
            if (parsed.has_value()) {
                check_revocation(parsed.value());
            }
        }
    }

    apply_thoth_row(current.value());
}

void ThothManager::apply_thoth_row(const DbRow& row) {
    auto id_it = row.find("id");
    if (id_it == row.end()) {
        return;
    }

    // id is the opaque registry key: drop every ThothInfo previously built from it.
    remove_thoth_info(id_it->second);

    auto value_it = row.find("value");
    if (value_it == row.end()) {
        return;
    }
    auto registry = Json::deserialize<ThothRegistry>(value_it->second);
    if (!registry.has_value()) {
        return;
    }

    for (const auto& [chat_key, chat] : registry->chats) {
        auto file_link = Dfs::FileLink { .owner_id = chat.owner, .file_id = chat.file_id };
        for (const auto& [device_id, record] : chat.devices) {
            auto custom     = Json::deserialize<ThothCustom>(record.custom);
            auto thoth_info = ThothInfo { .id      = id_it->second,
                                          .os      = record.os,
                                          .token   = record.token,
                                          .ignored = custom.has_value() ? custom->ignored : std::set<ActorId>({}) };
            infos_[file_link].insert(thoth_info);
        }
    }
}

void ThothManager::remove_thoth_info(const std::string& id) {
    for (auto info_it = infos_.begin(); info_it != infos_.end();) {
        for (auto thoth_it = info_it->second.begin(); thoth_it != info_it->second.end();) {
            if (thoth_it->id == id) {
                thoth_it = info_it->second.erase(thoth_it);
            } else {
                ++thoth_it;
            }
        }

        if (info_it->second.empty()) {
            info_it = infos_.erase(info_it);
        } else {
            ++info_it;
        }
    }
}

bool ThothManager::send_to_service(const ThothInfo& info, const std::string& username) {
    std::scoped_lock lock(state_mutex_);
    auto service_message =
        ThothServiceMessage { .device_token = info.token,
                              .title        = "Messenger",
                              .body         = username.empty() ? "Raccoon brings word from the shadows"
                                                               : fmt::format("Message from @{}", username) };

    eLog("[Thoth] Send local push request on port {}", port_);
    node->network_runtime().async_http_post("localhost",
                                            port_,
                                            "/send",
                                            "application/json",
                                            Json::serialize(service_message),
                                            std::chrono::seconds(10),
                                            [this](ExtraChain::Core::NetworkRuntime::HttpResult response) {
                                                if (response.has_value()) {
                                                    send_success_event_.publish(std::move(response.value()));
                                                } else {
                                                    send_failed_event_.publish(std::move(response.error()));
                                                }
                                            });

    return true;
}

ExtraChain::Core::Event<std::string>& ThothManager::send_success_event() noexcept {
    return send_success_event_;
}

ExtraChain::Core::Event<std::string>& ThothManager::send_failed_event() noexcept {
    return send_failed_event_;
}

ExtraChain::Core::Event<>& ThothManager::device_revoked_event() noexcept {
    return device_revoked_event_;
}

void ThothManager::set_device_token(const std::string& token) {
    std::scoped_lock lock(state_mutex_);
    if (revoked_ || token.empty() || token.size() > MAX_DEVICE_TOKEN_BYTES
        || token.find('\0') != std::string::npos) {
        return;
    }

    if (ios_token_.empty()) {
        // Fresh process: recover this device's token history from disk.
        load_persisted_device_tokens();
    }

    load_or_create_device_id();

    // Same token still needs the startup reconciliation: it repairs a stale remote value.
    if (token == ios_token_) {
        persist_device_tokens();
        flush_pending_records();
        reconcile_after_token_change();
        return;
    }
    ios_token_ = token;
    persist_device_tokens();

    // Reset the guard so the next read_chats() re-registers under the new token.
    reconciled_token_.clear();
    reconciled_chats_count_ = 0;
    force_registry_write_   = true;

    flush_pending_records();
    reconcile_after_token_change();
}

void ThothManager::set_ios_token(const std::string& token) {
    set_device_token(token);
}

// read_chats() often runs before the platform delivers the push token; its reconcile
// no-ops on an empty token and is never retried. Re-run it with the already-loaded list.
void ThothManager::reconcile_after_token_change() {
    if (node->chat_manager() && !node->chat_manager()->chats().empty()) {
        reconcile_tokens_for_chats(node->chat_manager()->chats());
    }
}

void ThothManager::set_device_id(const std::string& id) {
    std::scoped_lock lock(state_mutex_);
    if (id.empty() || id == device_id_) {
        return;
    }
    device_id_            = id;
    // Rewrite the registry under the new device id even if nothing else changed.
    force_registry_write_ = true;
}

void ThothManager::set_device_name(const std::string& name) {
    std::scoped_lock lock(state_mutex_);
    if (name.empty() || name == device_name_) {
        return;
    }
    device_name_          = name;
    // Rewrite so the new name lands in the registry even if nothing else changed.
    force_registry_write_ = true;
    // Live rename: re-enqueue the reconciled records so the new name is written
    // immediately, not only on the next read_chats().
    for (const auto& record : last_reconciled_records_) {
        enqueue_thoth_record(record.owner_id, record.file_id, record.custom);
    }
    if (!last_reconciled_records_.empty()) {
        flush_pending_records();
    }
}

std::string ThothManager::detect_os() {
#if defined(__APPLE__)
    #if TARGET_OS_IPHONE
    return "iOS";
    #else
    return "macOS";
    #endif
#elif defined(__ANDROID__)
    return "Android";
#elif defined(_WIN32)
    return "Windows";
#elif defined(__linux__)
    return "Linux";
#else
    return "Unknown";
#endif
}

namespace {
    std::string trim(std::string value) {
        const auto begin = value.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos) {
            return {};
        }
        const auto end = value.find_last_not_of(" \t\r\n");
        return value.substr(begin, end - begin + 1);
    }

    std::string lowercase(std::string value) {
        std::ranges::transform(value, value.begin(), [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        });
        return value;
    }

    bool starts_with_case_insensitive(const std::string& value, const std::string& prefix) {
        return value.size() >= prefix.size() && lowercase(value.substr(0, prefix.size())) == lowercase(prefix);
    }

    bool is_placeholder_hardware_name(const std::string& value) {
        static const std::array<std::string, 5> junk       = { "system product name",
                                                               "to be filled by o.e.m.",
                                                               "default string",
                                                               "system manufacturer",
                                                               "invalid" };
        const auto                              normalized = lowercase(value);
        return std::ranges::find(junk, normalized) != junk.end();
    }

// Hardware model from DMI/SMBIOS ("Lenovo ThinkPad X1 Carbon"); empty when
// the vendor left placeholder junk (custom-built PCs) or the platform has none.
std::string desktop_hardware_model() {
#if defined(__linux__) && !defined(__ANDROID__)
    auto read_dmi = [](std::string_view name) {
        std::ifstream input(std::filesystem::path("/sys/class/dmi/id") / name);
        std::string   value;
        std::getline(input, value);
        return trim(std::move(value));
    };
    std::string vendor  = read_dmi("sys_vendor");
    std::string product = read_dmi("product_name");
    // Lenovo puts the machine-type code in product_name; the human name lives in product_version.
    if (lowercase(vendor) == "lenovo") {
        auto version = read_dmi("product_version");
        if (!version.empty()) {
            product = version;
        }
    }
#else
    std::string vendor;
    std::string product;
#endif
    if (product.empty() || is_placeholder_hardware_name(product)) {
        return {};
    }
    if (vendor.empty() || is_placeholder_hardware_name(vendor)) {
        return product;
    }
    // Normalize shouty/legal vendor spellings.
    if (lowercase(vendor) == "lenovo") {
        vendor = "Lenovo";
    } else if (starts_with_case_insensitive(vendor, "Dell")) {
        vendor = "Dell";
    } else if (starts_with_case_insensitive(vendor, "Hewlett") || lowercase(vendor) == "hp") {
        vendor = "HP";
    } else if (starts_with_case_insensitive(vendor, "ASUS")) {
        vendor = "ASUS";
    }
    if (starts_with_case_insensitive(product, vendor)) {
        return product;
    }
    return vendor + " " + product;
}
} // namespace

std::string ThothManager::effective_device_name() {
    if (!device_name_.empty()) {
        return device_name_;
    }
    // Windows/Linux: hardware model from DMI ("Lenovo ThinkPad X1 Carbon").
    auto model = desktop_hardware_model();
    if (!model.empty()) {
        device_name_ = std::move(model);
        return device_name_;
    }
    // Host name identifies the concrete machine ("MacBook-Pro-Alex"), unlike
    // prettyProductName which is just the OS version and repeats across devices.
    // Mobile hostnames are meaningless ("localhost") — the app supplies the
    // model via set_device_name there; until it does, fall back to the OS name.
    boost::system::error_code error;
    auto                      host = boost::asio::ip::host_name(error);
    if (host.ends_with(".local")) {
        host.resize(host.size() - 6);
    }
    if (!error && !host.empty() && host != "localhost") {
        device_name_ = std::move(host);
    } else {
        device_name_ = detect_os();
    }
    return device_name_;
}

const std::string& ThothManager::device_id() {
    std::scoped_lock lock(state_mutex_);
    load_or_create_device_id();
    return device_id_;
}

// Reads this account's own registry (system-actor sender) and aggregates by device id.
std::vector<ThothDeviceInfo> ThothManager::my_devices() {
    std::scoped_lock             lock(state_mutex_);
    std::vector<ThothDeviceInfo> result;

    if (node->account_controller()->empty() || registry_key().empty()) {
        return result;
    }

    auto file_row = node->dfs()->read_file_status(node->account_controller()->system_actor().id(),
                                                  std::string(THOTH_DATABASE),
                                                  Dfs::Basic::TEMPLATE_DICTIONARY);
    if (!file_row.has_value() || file_row->state != Dfs::FileState::Ready) {
        return result;
    }

    load_or_create_device_id();

    auto system_id    = node->account_controller()->system_actor().id();
    auto security_key = Dfs::DataSecurityActor { .sender_id = system_id, .receiver_id = service_id_ };

    auto row = node->dfs()->read_vector_row(system_id,
                                            file_row->file_id,
                                            registry_key(),
                                            security_key,
                                            Dfs::FileType::Dictionary);
    if (!row.has_value()) {
        return result;
    }
    auto value_it = row->find("value");
    if (value_it == row->end()) {
        return result;
    }
    auto parsed = Json::deserialize<ThothRegistry>(value_it->second);
    if (!parsed.has_value()) {
        return result;
    }

    // deviceId -> aggregated info (newest record wins for name/os).
    std::map<std::string, ThothDeviceInfo> agg;
    for (const auto& [chat_key, chat] : parsed->chats) {
        for (const auto& [dev_id, record] : chat.devices) {
            auto& info = agg[dev_id];
            info.device_id = dev_id;
            info.chats += 1;
            if (record.updated_at >= info.updated_at) {
                info.updated_at = record.updated_at;
                info.name       = record.name;
                info.os         = record.os;
                info.app        = record.app;
            }
            info.is_current = (dev_id == device_id_);
        }
    }

    result.reserve(agg.size());
    for (auto& [dev_id, info] : agg) {
        result.push_back(std::move(info));
    }
    return result;
}

// Read->merge->write erasing exactly one device id from every chat. Chats left with no
// devices are dropped. Other device ids are never touched.
void ThothManager::load_my_revocations() {
    if (my_revocations_loaded_) {
        return;
    }
    my_revocations_loaded_ = true;
    const auto content     = FileIo::read_all(".thoth_revoked");
    if (!content.has_value()) {
        return;
    }
    std::istringstream lines(content.value());
    std::string        id;
    std::uint64_t      timestamp = 0;
    while (lines >> id >> timestamp) {
        if (!id.empty()) {
            my_revocations_[id] = timestamp;
        }
    }
}

void ThothManager::persist_my_revocations() {
    std::ostringstream content;
    for (const auto& [id, ms] : my_revocations_) {
        content << id << ' ' << ms << '\n';
    }
    if (!FileIo::write_atomic(".thoth_revoked", content.str()).has_value()) {
        eWarning("[Thoth] Cannot persist local revocations");
    }
}

// Symmetric responsibility: this device re-asserts the deletions it made, the
// same way every device re-asserts its own registration after a stale sync.
bool ThothManager::enforce_my_revocations(ThothRegistry& reg) {
    load_my_revocations();
    if (my_revocations_.empty()) {
        return false;
    }
    auto                    now              = unix_time_ms();
    constexpr std::uint64_t TOMBSTONE_TTL_MS = 30ull * 24 * 60 * 60 * 1000;
    if (std::erase_if(my_revocations_, [now](const auto& kv) { return now - kv.second > TOMBSTONE_TTL_MS; })) {
        persist_my_revocations();
    }

    bool changed = false;
    for (const auto& [dev_id, ms] : my_revocations_) {
        for (auto chat_it = reg.chats.begin(); chat_it != reg.chats.end();) {
            if (chat_it->second.devices.erase(dev_id)) {
                changed = true;
            }
            if (chat_it->second.devices.empty()) {
                chat_it = reg.chats.erase(chat_it);
            } else {
                ++chat_it;
            }
        }
        if (!reg.revoked.contains(dev_id)) {
            reg.revoked[dev_id] = ms;
            changed             = true;
        }
    }
    return changed;
}

bool ThothManager::check_revocation(const ThothRegistry& reg) {
    if (device_id_.empty() || !reg.revoked.contains(device_id_)) {
        return revoked_;
    }
    if (!revoked_) {
        revoked_ = true;
        // Stop every re-registration path: a revoked device must not resurrect.
        force_registry_write_ = false;
        pending_records_.clear();
        last_reconciled_records_.clear();
        reconciled_token_.clear();
        eWarning("[Thoth] this device was revoked remotely, signing out");
        // Dead client until exit: cut the network (no reconnects) and end the
        // session — but do NOT wipe user data: profiles and keys stay on disk
        // (password-protected) so the owner can simply log in again. Only the
        // autologin hash and the Thoth device identity go, so the next login
        // starts as a fresh device that no old tombstone can match.
        if (node->network()) {
            boost::asio::post(node->serial_executor(), [node = node] {
                if (node->network()) {
                    node->network()->go_offline();
                }
            });
        }
        std::error_code error;
        if (const auto token_path = device_token_path(); token_path.has_value()) {
            std::filesystem::remove(token_path.value(), error);
            if (error) {
                eWarning("[Thoth] Cannot remove protected device token after revocation");
            }
        }
        for (const auto& path : { ".auth_hash", ".thoth_device_id", ".thoth_device_token", ".thoth_revoked" }) {
            error.clear();
            std::filesystem::remove(path, error);
            if (error) {
                eWarning("[Thoth] Cannot remove {} after device revocation: {}", path, error.message());
            }
        }
        node->account_controller()->clear();
        revocation_watchdog_->stop();
        registration_verifier_->cancel();
        device_revoked_event_.publish();
    }
    return true;
}

bool ThothManager::remove_device(const std::string& device_id) {
    std::scoped_lock lock(state_mutex_);
    if (device_id.empty() || node->account_controller()->empty() || registry_key().empty()) {
        return false;
    }

    auto file_row = node->dfs()->read_file_status(node->account_controller()->system_actor().id(),
                                                  std::string(THOTH_DATABASE),
                                                  Dfs::Basic::TEMPLATE_DICTIONARY);
    if (!file_row.has_value() || file_row->state != Dfs::FileState::Ready) {
        return false;
    }

    load_or_create_device_id();

    auto system_id    = node->account_controller()->system_actor().id();
    auto security_key = Dfs::DataSecurityActor { .sender_id = system_id, .receiver_id = service_id_ };

    auto row = node->dfs()->read_vector_row(system_id,
                                            file_row->file_id,
                                            registry_key(),
                                            security_key,
                                            Dfs::FileType::Dictionary);
    if (!row.has_value()) {
        return false;
    }
    auto value_it = row->find("value");
    if (value_it == row->end()) {
        return false;
    }
    auto parsed = Json::deserialize<ThothRegistry>(value_it->second);
    if (!parsed.has_value()) {
        return false;
    }
    ThothRegistry reg = std::move(parsed.value());

    bool erased_any = false;
    for (auto chat_it = reg.chats.begin(); chat_it != reg.chats.end();) {
        auto dev_it = chat_it->second.devices.find(device_id);
        if (dev_it != chat_it->second.devices.end()) {
            chat_it->second.devices.erase(dev_it);
            erased_any = true;
        }
        if (chat_it->second.devices.empty()) {
            chat_it = reg.chats.erase(chat_it);
        } else {
            ++chat_it;
        }
    }

    auto now               = unix_time_ms();
    bool tombstoned = !reg.revoked.contains(device_id);
    reg.revoked[device_id] = reg.revoked.contains(device_id) ? reg.revoked[device_id] : now;
    // Remember the deletion: I keep re-asserting it until every stale copy dies out.
    load_my_revocations();
    my_revocations_[device_id] = reg.revoked[device_id];
    persist_my_revocations();
    // Prune stale tombstones: a wiped device gets a fresh id and can never match again.
    constexpr std::uint64_t TOMBSTONE_TTL_MS = 30ull * 24 * 60 * 60 * 1000;
    std::erase_if(reg.revoked, [now](const auto& kv) { return now - kv.second > TOMBSTONE_TTL_MS; });

    if (!erased_any && !tombstoned) {
        return true; // nothing to remove: registry already lacks this device
    }

    // Removing the current device: drop any state that would re-register it on the next flush.
    // (Clear before/independently of the write so a queued flush after logout stays a no-op.)
    if (device_id == device_id_) {
        force_registry_write_ = false;
        pending_records_.clear();
        last_reconciled_records_.clear();
        reconciled_token_.clear();
    }

    auto res = node->dfs()->dictionary_set_value(system_id,
                                                 file_row->file_id,
                                                 registry_key(),
                                                 Json::serialize(reg),
                                                 system_id,
                                                 security_key);
    return bool(res);
}

std::optional<std::string> ThothManager::device_token_path() const {
    if (node->account_controller()->empty()) {
        return std::nullopt;
    }
    return fmt::format(".thoth_device_token.{}", node->account_controller()->system_actor().id());
}

void ThothManager::persist_device_tokens() {
    const auto path = device_token_path();
    if (revoked_ || !path.has_value() || ios_token_.empty()
        || (persisted_token_path_ == path.value() && persisted_token_ == ios_token_)) {
        return;
    }
    const auto&             actor = node->account_controller()->system_actor();
    const StoredDeviceToken record { .version = 1, .profile = actor.id(), .token = ios_token_ };
    const auto              encrypted = actor.key().encrypt_self(ByteArray(Json::serialize(record)).toBytes());
    if (!encrypted.has_value()
        || !FileIo::write_private_atomic(path.value(), "ECTH1" + ByteArray(encrypted.value()).toString())
                .has_value()) {
        eWarning("[Thoth] Cannot persist protected device token");
        return;
    }
    persisted_token_path_ = path.value();
    persisted_token_      = ios_token_;
    std::error_code error;
    std::filesystem::remove(".thoth_device_token", error);
    if (error) {
        eWarning("[Thoth] Cannot remove legacy device token after encryption");
    }
}

void ThothManager::load_persisted_device_tokens() {
    const auto path = device_token_path();
    if (revoked_ || !path.has_value()) {
        return;
    }
    std::ifstream input(path.value(), std::ios::binary);
    if (!input) {
        return;
    }
    std::array<char, 8192> buffer;
    input.read(buffer.data(), buffer.size());
    if (!input.eof()) {
        return;
    }
    const std::string content(buffer.data(), static_cast<std::size_t>(input.gcount()));
    if (!content.starts_with("ECTH1")) {
        return;
    }
    const auto& actor     = node->account_controller()->system_actor();
    const auto  decrypted = actor.key().decrypt_self(ByteArray(content.substr(5)).toBytes());
    if (!decrypted.has_value()) {
        return;
    }
    const auto record = Json::deserialize<StoredDeviceToken>(ByteArray(decrypted.value()).toString());
    if (!record.has_value() || record.value().version != 1 || record.value().profile != actor.id()
        || record.value().token.empty() || record.value().token.size() > MAX_DEVICE_TOKEN_BYTES
        || record.value().token.find('\0') != std::string::npos) {
        return;
    }
    ios_token_            = record.value().token;
    persisted_token_      = ios_token_;
    persisted_token_path_ = path.value();
}

void ThothManager::load_or_create_device_id() {
    if (!device_id_.empty()) {
        return;
    }

    const auto saved_id = FileIo::read_all(".thoth_device_id");
    if (saved_id.has_value()) {
        device_id_ = trim(saved_id.value());
    }
    if (!device_id_.empty()) {
        return;
    }

    device_id_ = Utils::generate_random_hex(10);
    if (!FileIo::write_atomic(".thoth_device_id", device_id_).has_value()) {
        eWarning("[Thoth] Cannot persist generated device identifier");
    }
}

// Called by read_chats() with a ready chat list; registers the token per chat (deduped).
void ThothManager::reconcile_tokens_for_chats(const std::vector<Chat::Chat>& chats) {
    std::scoped_lock lock(state_mutex_);
    if (ios_token_.empty()) {
        load_persisted_device_tokens();
    }
    persist_device_tokens();
    if (revoked_ || ios_token_.empty()) {
        return;
    }
    enabled_watchdog_ = true;

    // Logged in and chats ready: retry anything deferred from before login.
    flush_pending_records();

    // The first ready chat list after startup (or after a token/device-id change) rewrites
    // every key. This wins a stale file-level sync race without a tombstone for the old token.
    if (!force_registry_write_ && ios_token_ == reconciled_token_ && chats.size() == reconciled_chats_count_) {
        return;
    }
    reconciled_token_       = ios_token_;
    reconciled_chats_count_ = chats.size();

    last_reconciled_records_.clear();
    for (const auto& chat : chats) {
        // Ignore my own per-chat identity so I don't push myself; fall back to the chat
        // main id exactly like create_dialogue/subscribe_channel so dedup keys match.
        auto my_id  = chat.my_per_chat_id.value_or(node->chat_manager()->my_chat_main_id());
        auto custom = Json::serialize(ThothCustom { .ignored = std::set<ActorId> { my_id } });
        last_reconciled_records_.push_back({ .owner_id = chat.owner_id, .file_id = chat.file_id, .custom = custom });
        enqueue_thoth_record(chat.owner_id, chat.file_id, custom);
    }
    flush_pending_records();

    // The write above can be clobbered by a concurrent full-file sync (file-level
    // LWW, row merge is still a DFS TODO). Verify after the dust settles; the
    // downloaded-event verifies don't cover a clobber that happens before login.
    registration_verifier_->schedule_after(std::chrono::seconds(7));
}

// A freshly synced registry file may be a stale full-file copy that lost this device's
// records (send_broadcast is not guaranteed; file-level sync is last-writer-wins).
// Re-enqueue and rewrite whenever our reconciled records are missing.
void ThothManager::verify_self_registration() {
    if (revoked_) {
        return;
    }
    if (ios_token_.empty() || last_reconciled_records_.empty()) {
        return;
    }
    if (node->account_controller()->empty() || registry_key().empty()) {
        return;
    }
    auto file_row = node->dfs()->read_file_status(node->account_controller()->system_actor().id(),
                                                  std::string(THOTH_DATABASE),
                                                  Dfs::Basic::TEMPLATE_DICTIONARY);
    if (!file_row.has_value() || file_row->state != Dfs::FileState::Ready) {
        return;
    }
    load_or_create_device_id();
    auto system_id    = node->account_controller()->system_actor().id();
    auto          security_key = Dfs::DataSecurityActor { .sender_id = system_id, .receiver_id = service_id_ };
    auto          row          = node->dfs()->read_vector_row(system_id,
                                            file_row->file_id,
                                            registry_key(),
                                            security_key,
                                            Dfs::FileType::Dictionary);
    ThothRegistry reg;
    if (row.has_value()) {
        auto value_it = row->find("value");
        if (value_it != row->end()) {
            auto parsed = Json::deserialize<ThothRegistry>(value_it->second);
            if (parsed.has_value()) {
                reg = std::move(parsed.value());
            }
        }
    }
    if (check_revocation(reg)) {
        return; // signed out remotely: do not self-heal back
    }
    bool missing = false;
    {
        auto probe = reg;
        if (enforce_my_revocations(probe)) {
            missing = true; // a deletion of mine was undone by a stale copy
        }
    }
    for (const auto& record : last_reconciled_records_) {
        auto chat_it = reg.chats.find(fmt::format("{}:{}", record.owner_id, record.file_id));
        auto ok      = chat_it != reg.chats.end() && chat_it->second.devices.contains(device_id_)
                  && chat_it->second.devices.at(device_id_).token == ios_token_
                  && chat_it->second.devices.at(device_id_).name == effective_device_name()
                  && chat_it->second.devices.at(device_id_).os == detect_os()
                  && chat_it->second.devices.at(device_id_).app == application_version_;
        if (!ok) {
            enqueue_thoth_record(record.owner_id, record.file_id, record.custom);
            missing = true;
        }
    }
    if (missing) {
        // Rate-limit: a stale-copy ping-pong with file-level sync must not spin.
        auto now = unix_time_ms();
        if (now - last_self_heal_ms_ < 15000) {
            return;
        }
        last_self_heal_ms_ = now;
        eLog("[Thoth] self registration lost after sync, rewriting");
        force_registry_write_ = true;
        flush_pending_records();
    }
}

std::string ThothManager::read_username(const ActorId& actor_id) {
    std::scoped_lock lock(state_mutex_);
    if (actor_id.is_zero()) {
        return "";
    }

    const auto usernames_actor = ActorId(CHAT_SERVICE_ACTOR);
    if (usernames_file_id_.empty()) {
        auto search_result =
            Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(node->dfs()->get_db_instance(),
                                                                              usernames_actor,
                                                                              Dfs::Basic::TEMPLATE_VECTOR,
                                                                              "Usernames");

        if (!search_result.has_value()) {
            return "";
        }

        if (search_result->state == Dfs::FileState::Ready) {
            this->usernames_file_id_ = search_result->file_id;
        } else {
            return "";
        }
    }

    auto row = node->dfs()->read_vector_row(usernames_actor, usernames_file_id_, actor_id.to_string());
    if (!row.has_value()) {
        return "";
    }

    if (row->find("name") == row->end()) {
        return "";
    }

    return row->at("name").c_str();
}
