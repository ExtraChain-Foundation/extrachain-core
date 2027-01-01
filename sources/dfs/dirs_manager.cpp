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

#include "dfs/dirs_manager.h"
#include "runtime/work_budget.h"
#include "runtime/runtime.h"
#include <boost/asio/post.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <map>
#include <set>

#include "utils/hash.h"

#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "dfs/dfs_service.h"
#include "dfs/load_manager.h"
#include "dfs/vector_index.h"
#include "dfs/legacy_catalog.h"
#include "utils/file_io.h"
#include "dfs/vector_descriptor.h"
#include "managers/account_controller.h"
#include "utils/exc_logs.h"
#include "chain/actor_index.h"

namespace {
    std::pair<std::string, std::uint64_t> local_vector_content(const ActorId &owner, const std::string &file_id) {
        const auto path = Dfs::Path::file_path(owner, file_id);
        if (!path.has_value())
            return { { }, 0 };
        DbConnector database(path.value());
        if (!database.open(false) || !database.table_exists("Vector"))
            return { { }, 0 };
        const auto columns = database.table_columns("Vector");
        if (columns.empty())
            return { { }, 0 };
        Dfs::VectorIndex index(database, columns.front().name);
        const auto       root = index.root();
        return root.has_value() ? std::pair { root.value().hash, root.value().tree.bytes }
                                : std::pair<std::string, std::uint64_t> { { }, 0 };
    }

    // The template a vector of the old network was created with, as this node keeps it
    std::string legacy_template_text(const ActorId &owner, const std::string &file_id) {
        const auto path = Dfs::Path::file_path(owner, file_id);
        if (!path.has_value())
            return { };
        const auto companion = FileIo::read_all(path.value().native().string() + Dfs::Basic::VECTOR_FILE);
        if (companion.has_value() && !companion.value().empty())
            return companion.value();
        DbConnector database(path.value());
        if (!database.open(false))
            return { };
        const auto descriptor = Dfs::read_vector_descriptor(database);
        return descriptor.has_value() && descriptor.value().has_value() ? descriptor.value().value().companion
                                                                        : std::string { };
    }

    // The size of the names of the table a vector of the old network keeps here
    std::optional<std::size_t> local_created_size(const ActorId &owner, const std::string &file_id) {
        const auto      path = Dfs::Path::file_path(owner, file_id);
        std::error_code absent;
        if (!path.has_value() || !std::filesystem::exists(path.value().native(), absent))
            return std::nullopt;
        DbConnector database(path.value());
        if (!database.open(false))
            return std::nullopt;
        std::vector<std::string> names;
        for (const auto &column : database.table_columns("Vector"))
            names.push_back(column.name);
        return names.empty() ? std::nullopt : std::optional(Dfs::legacy_created_size(names));
    }

    // Whether this node keeps a vector of the old network or its template
    bool local_vector_files(const ActorId &owner, const std::string &file_id) {
        const auto path = Dfs::Path::file_path(owner, file_id);
        if (!path.has_value()) {
            return false;
        }
        std::error_code absent;
        return std::filesystem::exists(path.value().native(), absent)
               || std::filesystem::exists(path.value().native().string() + Dfs::Basic::VECTOR_FILE, absent);
    }

    // What the owner's signature of a row of the old network covers
    std::string legacy_fingerprint(const Dfs::DirRow &row) {
        return row.calculate_legacy_hash(row.owner_id) + row.calculate_original_hash();
    }

    void use_local_vector_content(const ActorId &owner, Dfs::DirRow &row) {
        if (row.state == Dfs::FileState::Removed
            || (row.type != Dfs::FileType::Vector && row.type != Dfs::FileType::Dictionary))
            return;
        const auto [hash, bytes] = local_vector_content(owner, row.file_id);
        if (hash.empty()) {
            row.state = Dfs::FileState::Known;
            return;
        }
        row.hash  = hash;
        row.size  = bytes;
        row.state = Dfs::FileState::Ready;
    }
} // namespace

struct DirsManager::CatalogWork {
    enum class Kind {
        Rows,
        Digest,
        Held
    };
    struct Pending {
        Kind                                  kind;
        std::string                           peer;
        Dfs::CatalogRowsRequest               request;
        std::chrono::steady_clock::time_point expires;
        bool                                  in_flight = false;
        std::shared_ptr<std::atomic_bool>     answered;
    };
    explicit CatalogWork(boost::asio::any_io_executor executor)
        : strand(boost::asio::make_strand(executor)) {
    }
    boost::asio::strand<boost::asio::any_io_executor> strand;
    ExtraChain::Core::WorkBudget                      budget { { 16 * 1024 * 1024, 32, 8 * 1024 * 1024, 8 } };
    std::mutex                                        mutex;
    std::map<std::string, Pending>                    pending;
    std::map<std::string, std::size_t>                scope_cursor;
    std::map<std::string, Dfs::FileLink>              legacy_cursor;
    std::size_t                                       group_cursor = 0;
    std::map<std::string, std::int64_t>               held_cursor;
    std::atomic_bool                                  stopped { false };
    bool                                              track(const std::string                &id,
                                                            Kind                              kind,
                                                            const std::string                &peer,
                                                            const Dfs::CatalogRowsRequest    &request,
                                                            std::shared_ptr<std::atomic_bool> answered = {}) {
        std::lock_guard lock(mutex);
        const auto      now = std::chrono::steady_clock::now();
        std::erase_if(pending, [&](const auto &entry) {
            return !entry.second.in_flight && entry.second.expires <= now;
        });
        if (stopped.load() || pending.size() >= 64)
            return false;
        std::size_t same_peer = 0;
        for (const auto &[key, item] : pending) {
            if (item.peer != peer)
                continue;
            ++same_peer;
            if (item.kind == kind && item.request.owners == request.owners)
                return false;
        }
        if (same_peer >= 8)
            return false;
        return pending
            .emplace(id,
                     Pending { kind, peer, request, now + std::chrono::seconds(30), false, std::move(answered) })
            .second;
    }
    std::optional<Pending> begin(const std::string &id, Kind kind, const std::string &peer) {
        std::lock_guard lock(mutex);
        const auto      found = pending.find(id);
        if (stopped.load() || found == pending.end() || found->second.kind != kind || found->second.peer != peer
            || found->second.in_flight || found->second.expires <= std::chrono::steady_clock::now())
            return std::nullopt;
        found->second.in_flight = true;
        return found->second;
    }
    void finish(const std::string &id) {
        std::lock_guard lock(mutex);
        pending.erase(id);
    }
    struct Finish {
        CatalogWork &state;
        std::string  id;
        ~Finish() {
            state.finish(id);
        }
    };
};

DirsManager::DirsManager(ExtraChain::Core::ExtraChainNode *node)
    : work_(std::make_shared<CatalogWork>(node->storage_executor()))
    , node(node) {
    // create dfs folder
    std::filesystem::create_directories(DfsB::DFS_FOLDER);

    // basic creation of dirs file
    auto db_res = Dfs::Tables::DirsFile::DirsSpace::create_file();
    if (!db_res.has_value()) {
        eFatal("[DirsManager] Can't create basic .dirs file");
    }
    db_ = db_res.value();

    // OLD DFS -> NEW DFS converter
    old_dfs_to_new_dfs_converter();
}

DirsManager::~DirsManager() {
    stop();
    db_->close();
}

void DirsManager::stop() {
    work_->budget.stop();
    std::lock_guard lock(work_->mutex);
    work_->stopped.store(true);
    work_->pending.clear();
}

void DirsManager::old_dfs_to_new_dfs_converter() {
    auto copy_data = [&](const std::string &dir_file, const std::string &owner_id) -> bool {
        std::unique_ptr<DbConnector> db_old = std::make_unique<DbConnector>(dir_file);
        if (!db_old->open()) {
            eCritical("DirsManager::old_dfs_to_new_dfs_converter, Can't open .dir file");
            return false;
        }

        static const std::string select_old_query =
            "SELECT file_id, prev_file_id, actor_id, hash, folder, name, size, "
            "created, last_modified, type, encryption, state, sign FROM Files;";

        auto       old_db_data = db_old->select(select_old_query);
        const auto counted     = db_old->select("SELECT COUNT(*) AS total FROM Files;");
        db_old->close();
        // The file goes after the copy: a read that failed looked like an empty one, and the catalog went with it
        if (counted.size() != 1 || counted.front().at("total") != std::to_string(old_db_data.size())) {
            return false;
        }

        if (!db_->query("BEGIN TRANSACTION")) {
            return false;
        }
        for (auto &db_row : old_db_data) {
            db_row.emplace("owner_id", owner_id);
            if (auto it = db_row.find("prev_file_id"); it != db_row.end() && it->second.empty()) {
                db_row.erase(it);
            }
            const auto actor = ActorId::create(owner_id);
            // A row can be there from a copy that stopped half way
            if (!db_->insert(Dfs::Tables::DirsFile::TableNameActorsFiles, db_row)
                && (!actor.has_value()
                    || !Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_, actor.value(), db_row.at("file_id"))
                            .has_value())) {
                db_->query("ROLLBACK");
                return false;
            }
        }
        if (!db_->query("COMMIT")) {
            db_->query("ROLLBACK");
            return false;
        }
        return true;
    };
    try {
        static std::filesystem::path tempFileIsConverted = Dfs::Basic::DFS_FOLDER + "/.converted";
        if (std::filesystem::exists(tempFileIsConverted)) {
            eLog("DirsManager::old_dfs_to_new_dfs_converter, .converted file already exists.");
            return;
        }

        if (!std::filesystem::exists(Dfs::Basic::DFS_FOLDER)
            || !std::filesystem::is_directory(Dfs::Basic::DFS_FOLDER)) {
            eCritical("DirsManager::old_dfs_to_new_dfs_converter, directory {} not exist.",
                      Dfs::Basic::DFS_FOLDER);
            return;
        }

        int    processed_files = 0;
        int    deleted_files   = 0;
        size_t total           = std::distance(std::filesystem::directory_iterator(Dfs::Basic::DFS_FOLDER),
                                               std::filesystem::directory_iterator { });
        eLog("Total entries: {}", total);

        for (const auto &entry : std::filesystem::directory_iterator(Dfs::Basic::DFS_FOLDER)) {
            if (entry.is_directory()) {
                std::string sub_dir      = entry.path().string();
                std::string sub_dir_name = entry.path().filename().string();
                std::string dir_file     = sub_dir + "/.dir";

                if (std::filesystem::exists(dir_file)) {
                    processed_files++;

                    if (copy_data(dir_file, sub_dir_name)) {
                        try {
                            std::filesystem::remove(dir_file);
                            eLog("DirsManager::old_dfs_to_new_dfs_converter, file deleted {}.", dir_file);
                            deleted_files++;
                        } catch (const std::filesystem::filesystem_error &e) {
                            eCritical("DirsManager::old_dfs_to_new_dfs_converter, file deletion '{}' error: {}",
                                      dir_file,
                                      e.what());
                        }
                    } else {
                        eCritical(
                            "DirsManager::old_dfs_to_new_dfs_converter, copy data error. File is not deleted: {}",
                            dir_file);
                    }
                }

                if (std::filesystem::is_empty(sub_dir)) {
                    std::filesystem::remove(sub_dir);
                    eLog("DirsManager::old_dfs_to_new_dfs_converter, empty folder deleted {}.", sub_dir);
                }
            }
        }

        std::ofstream tempFile(tempFileIsConverted);
        if (tempFile) {
            tempFile << "DFS converted\n";
            tempFile.close();
            eLog("DirsManager::old_dfs_to_new_dfs_converter, .converted file created.");
        } else
            eLog("DirsManager::old_dfs_to_new_dfs_converter, .converted file cannot be created.");

        eLog("DirsManager::old_dfs_to_new_dfs_converter, work done. Proccessed files: {}, Deleted files: {}.",
             processed_files,
             deleted_files);

    } catch (const std::filesystem::filesystem_error &e) {
        eCritical("DirsManager::old_dfs_to_new_dfs_converter, filesystem error: {}", e.what());
    }
}

std::shared_ptr<DbConnector> DirsManager::get_db_instance() {
    return db_;
}

// ---------------------------------------------------------------------------
// Content-based catalog sync (#75)
// ---------------------------------------------------------------------------

DirsManager::CatalogDigests DirsManager::catalog_digests(const std::vector<ActorId> &only,
                                                         bool                        bounded,
                                                         CatalogDigests             *rows) {
    CatalogDigests                           digests;
    Dfs::CatalogRowsRequest                  request { .owners = only };
    std::optional<ActorId>                   current;
    std::uint64_t                            count = 0;
    blake3_hasher                            hasher;
    blake3_hasher                            rows_hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_init(&rows_hasher);
    const auto close = [&](blake3_hasher &owner_hasher, CatalogDigests &result) {
        std::array<std::uint8_t, BLAKE3_OUT_LEN> digest;
        blake3_hasher_finalize(&owner_hasher, digest.data(), digest.size());
        result.push_back({ .owner_id = current.value(),
                           .rows     = count,
                           .digest   = fmt::format("{:02x}", fmt::join(digest, "")) });
        blake3_hasher_init(&owner_hasher);
    };
    const auto flush = [&] {
        if (!current.has_value())
            return;
        close(hasher, digests);
        if (rows != nullptr) {
            close(rows_hasher, *rows);
        }
        count = 0;
    };
    const auto append = [&](std::string_view value) {
        blake3_hasher_update(&hasher, value.data(), value.size());
        blake3_hasher_update(&rows_hasher, value.data(), value.size());
    };
    while (true) {
        if (work_->stopped.load())
            return { };
        // Release the catalog read transaction before inspecting vector storage.
        // A blocked vector read must not prevent a catalog writer from committing.
        const auto page = Dfs::read_catalog_page(db_, request, [this](Dfs::DirRow &row) {
            return legacy_row(row);
        });
        if (!page.has_value())
            return { };
        for (const auto &row : page.value().rows) {
            if (work_->stopped.load())
                return { };
            if (row.owner_id.is_zero())
                continue;
            if (current.has_value() && current.value() != row.owner_id) {
                flush();
                if (bounded && digests.size() > Dfs::CatalogOwnerLimit)
                    return digests;
            }
            current = row.owner_id;
            append(row.file_id);
            append(std::string_view("\0", 1));
            append(Utils::to_base64(row.sign));
            append(std::string_view("\0", 1));
            // A row of the old network counts with the hash its owner signed, the same on every node
            if (row.metadata_revision != 0 && row.state != Dfs::FileState::Removed
                && (row.type == Dfs::FileType::Vector || row.type == Dfs::FileType::Dictionary)) {
                const auto content = local_vector_content(row.owner_id, row.file_id).first;
                blake3_hasher_update(&hasher, content.data(), content.size());
            } else {
                append(row.hash);
            }
            append("\n");
            ++count;
        }
        if (!page.value().next.has_value())
            break;
        request.after = page.value().next.value();
    }
    flush();
    return digests;
}

std::shared_ptr<const DirsManager::CatalogDigests> DirsManager::current_digests(bool contents) {
    // Not everything that a digest reads shows as a change: the actor of an old row, for one
    constexpr auto MaximumAge  = std::chrono::minutes(2);
    constexpr auto WorkShare   = 0.1;
    constexpr auto WorkReserve = std::chrono::duration<double>(2);

    std::lock_guard lock(digest_cache_mutex_);
    const auto      now     = std::chrono::steady_clock::now();
    const auto      changes = std::pair { static_cast<std::uint64_t>(sqlite3_total_changes64(db_->getDb())),
                                     Dfs::VectorIndex::changes() };
    digest_allowance_ =
        std::min<std::chrono::duration<double>>(WorkReserve,
                                                digest_allowance_ + (now - digest_allowance_at_) * WorkShare);
    digest_allowance_at_ = now;
    const auto chosen    = [contents](std::shared_ptr<const DigestSets> sets) {
        const auto *digests = contents ? &sets->contents : &sets->rows;
        return std::shared_ptr<const CatalogDigests>(std::move(sets), digests);
    };
    if (digest_cache_ != nullptr) {
        const bool current = changes == digest_cache_changes_ && now - digest_cache_at_ < MaximumAge;
        // Hundreds of clients ask while the catalog changes: they get the digests of a moment ago
        if (current || digest_allowance_.count() <= 0) {
            return chosen(digest_cache_);
        }
    }
    auto digests      = std::make_shared<DigestSets>();
    digests->contents = catalog_digests({}, false, &digests->rows);
    if (work_->stopped.load()) {
        return chosen(digests);
    }
    digest_allowance_ -= std::chrono::steady_clock::now() - now;
    digest_cache_         = digests;
    digest_cache_changes_ = changes;
    digest_cache_at_      = now;
    return chosen(digests);
}

bool DirsManager::legacy_row(Dfs::DirRow &row) {
    const auto                 key = std::pair { row.owner_id, row.file_id };
    std::optional<std::string> unsettled;
    {
        std::lock_guard lock(legacy_mutex_);
        const auto      found = legacy_signed_.find(key);
        if (found != legacy_signed_.end() && found->second.sign == row.sign) {
            unsettled = found->second.unsettled;
            if (!unsettled.has_value()) {
                if (!found->second.hash.has_value()) {
                    return false;
                }
                row.hash = found->second.hash.value();
                if (found->second.created_size.has_value()) {
                    row.size          = found->second.created_size.value();
                    row.last_modified = row.created;
                }
                return true;
            }
        }
    }
    const bool vector = row.type == Dfs::FileType::Vector;
    // A vector this node does not keep is checked again only once it or its template is here: four clients asking
    // a validator for digests at once verified two thousand signatures each time and held it for a second
    const bool local = vector && local_vector_files(row.owner_id, row.file_id);
    if (unsettled.has_value() && !local && unsettled.value() == legacy_fingerprint(row)) {
        return false;
    }
    const auto owner = node->actor_index()->read_actor(row.owner_id);
    if (!owner.has_value())
        return false;
    const auto text    = vector ? legacy_template_text(row.owner_id, row.file_id) : std::string { };
    const auto created = vector ? local_created_size(row.owner_id, row.file_id) : std::nullopt;
    std::optional<Actor<KeyPublic>> writer;
    if (row.actor_id != row.owner_id) {
        if (auto read = node->actor_index()->read_actor(row.actor_id); read.has_value()) {
            writer = std::move(read.value());
        }
    }
    const auto signed_row =
        Dfs::legacy_signed_row(row, owner.value(), text, created, writer.has_value() ? &writer.value() : nullptr);
    // The owner's actor, the template or the vector itself can still arrive: such an answer waits for them
    if (!signed_row.has_value() && vector && (text.empty() || !created.has_value())) {
        if (!local) {
            std::lock_guard lock(legacy_mutex_);
            if (legacy_signed_.size() >= 65536) {
                legacy_signed_.clear();
            }
            legacy_signed_[key] = { .sign = row.sign, .unsettled = legacy_fingerprint(row) };
        }
        return false;
    }
    // A vector of the original format travels as it was created: that is all its owner signed
    const bool as_created =
        signed_row.has_value() && vector && Dfs::legacy_original_row(signed_row.value(), owner.value());
    {
        std::lock_guard lock(legacy_mutex_);
        if (legacy_signed_.size() >= 65536)
            legacy_signed_.clear();
        legacy_signed_[key] = { row.sign,
                                signed_row.has_value() ? std::optional(signed_row.value().hash) : std::nullopt,
                                as_created ? std::optional(signed_row.value().size) : std::nullopt };
    }
    if (!signed_row.has_value())
        return false;
    row.hash = signed_row.value().hash;
    if (as_created) {
        row.size          = signed_row.value().size;
        row.last_modified = row.created;
    }
    return true;
}

namespace {
    bool catalog_peer(const Responder &responder) {
        return responder.identifiers().size() == 1 && !responder.identifiers().begin()->empty()
               && responder.identifiers().begin()->size() <= 64;
    }
    using Digests = std::vector<Dfs::Packets::CatalogDigest>;

    std::size_t catalog_group(const ActorId &owner) {
        static_assert(Dfs::CatalogGroups == 256);
        const auto &text  = owner.to_string();
        std::size_t group = 0;
        const auto  end   = text.data() + std::min<std::size_t>(2, text.size());
        std::from_chars(text.data(), end, group, 16);
        return group;
    }

    // The digests of the owners in scope; an empty scope is the whole catalog
    std::vector<const Dfs::Packets::CatalogDigest *> scoped(const Digests              &digests,
                                                            const std::vector<ActorId> &allowed) {
        const std::set<ActorId>                          scope(allowed.begin(), allowed.end());
        std::vector<const Dfs::Packets::CatalogDigest *> result;
        result.reserve(scope.empty() ? digests.size() : scope.size());
        for (const auto &digest : digests) {
            if (scope.empty() || scope.contains(digest.owner_id)) {
                result.push_back(&digest);
            }
        }
        return result;
    }

    std::vector<std::string> group_hashes(const std::vector<const Dfs::Packets::CatalogDigest *> &digests) {
        std::vector<std::string> groups(Dfs::CatalogGroups);
        for (const auto *digest : digests) {
            auto &text = groups[catalog_group(digest->owner_id)];
            text += digest->owner_id.to_string();
            text += digest->digest;
        }
        for (auto &group : groups) {
            group = Utils::calculate_hash(group, Utils::HashAlgorithm::Blake3).substr(0, 16);
        }
        return groups;
    }

    std::string root_hash(const std::vector<std::string> &groups) {
        std::string text;
        for (const auto &group : groups) {
            text += group;
        }
        return Utils::calculate_hash(text, Utils::HashAlgorithm::Blake3);
    }

    bool hex_text(std::string_view text, std::size_t size) {
        return text.size() == size && std::ranges::all_of(text, [](char c) {
                   return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
               });
    }

    bool valid_digests(const std::vector<Dfs::Packets::CatalogDigest> &digests) {
        if (digests.size() > Dfs::CatalogOwnerLimit)
            return false;
        std::set<ActorId> owners;
        for (const auto &digest : digests)
            if (digest.owner_id.is_zero() || !owners.insert(digest.owner_id).second || digest.digest.size() != 64
                || !std::ranges::all_of(digest.digest, [](char c) {
                       return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                   }))
                return false;
        return true;
    }
} // namespace

std::vector<ActorId> DirsManager::bounded_scope(const std::string &peer, const std::vector<ActorId> &owners) {
    auto ordered = owners;
    std::sort(ordered.begin(), ordered.end());
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
    std::erase_if(ordered, [](const auto &owner) {
        return owner.is_zero();
    });
    if (ordered.size() <= Dfs::CatalogOwnerLimit)
        return ordered;
    std::lock_guard lock(work_->mutex);
    if (work_->scope_cursor.size() >= 128 && !work_->scope_cursor.contains(peer))
        work_->scope_cursor.clear();
    auto &position = work_->scope_cursor[peer];
    position %= ordered.size();
    const auto           end = std::min(ordered.size(), position + Dfs::CatalogOwnerLimit);
    std::vector<ActorId> result(ordered.begin() + position, ordered.begin() + end);
    position = end == ordered.size() ? 0 : end;
    return result;
}

std::string DirsManager::request_catalog_rows(const Dfs::CatalogRowsRequest    &request,
                                              const Responder                  &target,
                                              std::shared_ptr<std::atomic_bool> answered) {
    if (!catalog_peer(target) || !Dfs::valid_catalog_request(request))
        return { };
    auto canonical = request;
    std::sort(canonical.owners.begin(), canonical.owners.end());
    const auto peer      = *target.identifiers().begin();
    const auto responder = target.with_new_message_id();
    if (!work_->track(responder.message_id(), CatalogWork::Kind::Rows, peer, canonical, std::move(answered)))
        return { };
    WireFormat::Scope scope(WireFormat::wire());
    if (responder.send_response(canonical, MessageType::DfsSyncDirRows, SendMode::Focused, MessageStatus::Request)
            .empty()) {
        work_->finish(responder.message_id());
        return { };
    }
    return responder.message_id();
}

std::string DirsManager::request_catalog_digest(const std::vector<ActorId>       &allowed,
                                                const Responder                  &target,
                                                std::shared_ptr<std::atomic_bool> answered) {
    if (!catalog_peer(target) || !Dfs::valid_catalog_request({ .owners = allowed }))
        return { };
    auto owners = allowed;
    std::sort(owners.begin(), owners.end());
    const auto peer      = *target.identifiers().begin();
    const auto responder = target.with_new_message_id();
    if (!work_->track(responder.message_id(),
                      CatalogWork::Kind::Digest,
                      peer,
                      { .owners = owners },
                      std::move(answered)))
        return { };
    // A phone keeps few vectors, and a digest with the contents of all never matched: the phone and the node sent
    // each other every row of the owners of such vectors twice a minute, 25 MB an hour each way
    const auto                         catalog = current_digests(!node->network()->compares_catalog_rows(peer));
    const auto                         local   = scoped(*catalog, owners);
    const auto                         meta    = node->network()->peer_meta_for(peer);
    Dfs::Packets::CatalogDigestRequest request { .allowed = owners };
    if (meta.has_value() && meta.value().capabilities.contains(std::string(DFS_CATALOG_ROOT_CAPABILITY))) {
        request.root = root_hash(group_hashes(local));
    } else if (local.size() <= Dfs::CatalogOwnerLimit) {
        for (const auto *digest : local) {
            request.owners.push_back(*digest);
        }
    } else {
        request.complete = false;
    }
    WireFormat::Scope                        scope(WireFormat::wire());
    if (responder.send_response(request, MessageType::DfsSyncDigest, SendMode::Focused, MessageStatus::Request)
            .empty()) {
        work_->finish(responder.message_id());
        return { };
    }
    return responder.message_id();
}

std::string DirsManager::request_group_digests(const std::vector<ActorId>     &allowed,
                                               const std::vector<std::string> &remote,
                                               const Responder                &target) {
    const auto peer    = *target.identifiers().begin();
    const auto catalog = current_digests(!node->network()->compares_catalog_rows(peer));
    const auto                                  local   = scoped(*catalog, allowed);
    const auto                                  own     = group_hashes(local);
    std::array<std::size_t, Dfs::CatalogGroups> sizes {};
    for (const auto *digest : local) {
        ++sizes[catalog_group(digest->owner_id)];
    }
    Dfs::Packets::CatalogDigestRequest request { .allowed = allowed };
    std::set<std::size_t>              chosen;
    std::size_t                        total = 0;
    {
        // From where the last request stopped: groups that stay different must not hide the others
        std::lock_guard lock(work_->mutex);
        const auto      first = work_->group_cursor;
        for (std::size_t step = 0; step < Dfs::CatalogGroups; ++step) {
            const auto group = (first + step) % Dfs::CatalogGroups;
            if (own[group] == remote[group]) {
                continue;
            }
            if (!chosen.empty() && total + sizes[group] > Dfs::CatalogOwnerLimit) {
                work_->group_cursor = group;
                break;
            }
            chosen.insert(group);
            total += sizes[group];
        }
    }
    if (chosen.empty()) {
        return {};
    }
    for (const auto group : chosen) {
        request.groups.push_back(static_cast<std::uint16_t>(group));
    }
    for (const auto *digest : local) {
        if (request.owners.size() < Dfs::CatalogOwnerLimit && chosen.contains(catalog_group(digest->owner_id))) {
            request.owners.push_back(*digest);
        }
    }
    const auto responder = target.with_new_message_id();
    if (!work_->track(responder.message_id(), CatalogWork::Kind::Digest, peer, { .owners = allowed })) {
        return {};
    }
    WireFormat::Scope scope(WireFormat::wire());
    if (responder.send_response(request, MessageType::DfsSyncDigest, SendMode::Focused, MessageStatus::Request)
            .empty()) {
        work_->finish(responder.message_id());
        return {};
    }
    return responder.message_id();
}

std::shared_ptr<const std::atomic_bool> DirsManager::sync_digest(const std::string          &identifier,
                                                                 const std::vector<ActorId> &allowed) {
    Responder target(node->network());
    target.add_identifier(identifier);
    auto answered = std::make_shared<std::atomic_bool>(false);
    if (request_catalog_digest(bounded_scope(identifier, allowed), target, answered).empty())
        return {};
    return answered;
}

void DirsManager::temp_sync_all(const std::string &identifier) {
    Responder target(node->network());
    target.add_identifier(identifier);
    request_catalog_rows({ }, target);
}

std::shared_ptr<const std::atomic_bool> DirsManager::temp_sync_actors(const std::string          &identifier,
                                                                      const std::vector<ActorId> &actors) {
    if (actors.empty())
        return {};
    Responder target(node->network());
    target.add_identifier(identifier);
    auto answered = std::make_shared<std::atomic_bool>(false);
    if (request_catalog_rows({ .owners = bounded_scope(identifier, actors) }, target, answered).empty())
        return {};
    return answered;
}

void DirsManager::network_request_catalog_rows(const Dfs::CatalogRowsRequest &request,
                                               const Responder               &responder) {
    if (!catalog_peer(responder) || !Dfs::valid_catalog_request(request))
        return;
    const auto ticket = work_->budget.reserve(*responder.identifiers().begin(), 256 * 1024);
    if (!ticket)
        return;
    auto work = [this, request, responder, ticket] {
        if (ticket->stopped())
            return;
        auto page = Dfs::read_catalog_page(db_, request, [this](Dfs::DirRow &row) {
            return legacy_row(row);
        });
        if (!page.has_value())
            return;
        for (auto &row : page.value().rows) {
            if (ticket->stopped())
                return;
            if (row.metadata_revision != 0)
                use_local_vector_content(row.owner_id, row);
        }
        WireFormat::Scope scope(WireFormat::wire());
        responder.send_response(page.value(),
                                MessageType::DfsSyncDirRows,
                                SendMode::Focused,
                                MessageStatus::Response);
    };
    boost::asio::post(work_->strand,
                      ExtraChain::Core::Runtime::guard_handler("catalog page request", std::move(work)));
}

void DirsManager::network_request_legacy_files(const std::vector<ActorId> &owners, const Responder &responder) {
    if (!catalog_peer(responder) || !Dfs::valid_catalog_request({ .owners = owners })
        || !node->account_controller()->has_current_profile())
        return;
    const auto peer   = *responder.identifiers().begin();
    const auto access = node->network()->peer_meta_for(peer);
    if (!access.has_value() || !access.value().update_required)
        return;
    const auto owner  = node->account_controller()->system_actor();
    const auto wanted = [&owners](const ActorId &actor) {
        return owners.empty() || std::ranges::find(owners, actor) != owners.end();
    };
    std::vector<ActorId> services;
    for (const auto &service : node->dfs()->startup_metadata_actors())
        if (wanted(service))
            services.push_back(service);
    const bool own = wanted(owner.id());
    if (!own && services.empty())
        return;
    const auto ticket = work_->budget.reserve(peer, Dfs::CatalogPageBytes);
    if (!ticket)
        return;
    auto work = [this, owner, own, services, peer, responder, ticket] {
        if (ticket->stopped())
            return;
        std::vector<std::pair<ActorId, std::vector<Dfs::LegacyFileRow>>> response;
        // An old client finds a service dictionary by its catalog row and asks for the content after; its messenger
        // waits for the Usernames template of the service as well
        for (const auto &service : services) {
            const auto rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(db_, service);
            if (!rows.has_value())
                continue;
            std::vector<Dfs::LegacyFileRow> vectors;
            for (const auto &row : rows.value()) {
                if (ticket->stopped())
                    return;
                if (vectors.size() >= Dfs::CatalogPageRows)
                    break;
                const auto converted = Dfs::legacy_public_row(row);
                if (converted.has_value())
                    vectors.push_back(converted.value());
            }
            if (!vectors.empty())
                response.emplace_back(service, std::move(vectors));
        }
        std::optional<Dfs::FileLink> next;
        if (own) {
            Dfs::CatalogRowsRequest request { .owners = { owner.id() } };
            {
                std::lock_guard lock(work_->mutex);
                if (work_->legacy_cursor.size() >= 128 && !work_->legacy_cursor.contains(peer))
                    work_->legacy_cursor.clear();
                request.after = work_->legacy_cursor[peer];
            }
            const auto page = Dfs::read_catalog_page(db_, request);
            if (!page.has_value())
                return;
            std::vector<Dfs::LegacyFileRow> files;
            for (const auto &row : page.value().rows) {
                if (ticket->stopped())
                    return;
                const auto converted = Dfs::legacy_public_file(row, owner);
                if (converted.has_value())
                    files.push_back(converted.value());
            }
            if (!files.empty())
                response.emplace_back(owner.id(), std::move(files));
            next = page.value().next.has_value() ? page.value().next.value() : Dfs::FileLink { };
        }
        if (responder
                .send_response(response, MessageType::DfsSyncDirRows, SendMode::Focused, MessageStatus::Response)
                .empty()
            || !next.has_value())
            return;
        std::lock_guard lock(work_->mutex);
        work_->legacy_cursor[peer] = next.value();
    };
    boost::asio::post(work_->strand,
                      ExtraChain::Core::Runtime::guard_handler("legacy public files", std::move(work)));
}

void DirsManager::merge_catalog_rows(const std::vector<Dfs::DirRow> &rows, const Responder &responder) {
    if (!node_enabled.load())
        return;
    const bool              selective = node->dfs()->mode() == DfsMode::Selective;
    const auto              allowed = selective ? node->dfs()->startup_sync_actors() : std::vector<ActorId> { };
    const std::set<ActorId> filter(allowed.begin(), allowed.end());
    std::vector<Dfs::DirRow> wanted;
    wanted.reserve(rows.size());
    for (const auto &row : rows)
        if (!selective || filter.contains(row.owner_id))
            wanted.push_back(row);
    const auto results = node->dfs()->accept_catalog_rows(wanted);
    if (!node_enabled.load())
        return;
    std::map<ActorId, std::vector<Dfs::DirRow>> downloads;
    for (std::size_t index = 0; index < wanted.size(); ++index) {
        if (!results[index].has_value())
            continue;
        const auto &row    = wanted[index];
        auto       &todo   = downloads[row.owner_id];
        const auto &stored = results[index].value().current;
        if (stored.state == Dfs::FileState::Removed)
            continue;
        const bool vector = stored.type == Dfs::FileType::Vector || stored.type == Dfs::FileType::Dictionary;
        if (stored.type == Dfs::FileType::File || stored.type == Dfs::FileType::Collection || vector) {
            const auto &target = vector ? row : stored;
            if (!node->dfs()->is_file_already_downloaded(row.owner_id, stored.file_id, target.hash))
                todo.push_back(target);
        }
        if (results[index].value().changed && node->dfs()->mode() == DfsMode::Full)
            node->dfs()->broadcast_stored(row.owner_id, stored);
    }
    for (const auto &[owner, todo] : downloads) {
        node->dfs()->download_manager().add_to_queue(owner, todo, *responder.identifiers().begin());
    }
}

void DirsManager::network_response_dir_rows(std::string_view data, const Responder &responder) {
    if (!catalog_peer(responder) || data.size() > Dfs::CatalogPageBytes)
        return;
    const auto pending =
        work_->begin(responder.message_id(), CatalogWork::Kind::Rows, *responder.identifiers().begin());
    if (!pending.has_value())
        return;
    const auto ticket = work_->budget.reserve(*responder.identifiers().begin(), data.size());
    if (!ticket) {
        work_->finish(responder.message_id());
        return;
    }
    auto work = [this, state = work_, pending = pending.value(), responder, ticket, data = std::string(data)] {
        CatalogWork::Finish finish { *state, responder.message_id() };
        if (ticket->stopped() || !MessagePack::has_bounded_structure(data, 32768, 4096, 8))
            return;
        const auto page = MessagePack::deserialize<Dfs::CatalogRowsPage>(data);
        if (!page.has_value() || !Dfs::valid_catalog_page(page.value(), pending.request))
            return;
        merge_catalog_rows(page.value().rows, responder);
        if (ticket->stopped())
            return;
        state->finish(responder.message_id());
        if (pending.answered)
            pending.answered->store(true);
        if (page.value().next.has_value())
            request_catalog_rows({ .owners = pending.request.owners, .after = page.value().next.value() },
                                 responder);
    };
    boost::asio::post(work_->strand,
                      ExtraChain::Core::Runtime::guard_handler("catalog page response", std::move(work)));
}

void DirsManager::network_request_digest(const Dfs::Packets::CatalogDigestRequest &request,
                                         const Responder                          &responder) {
    if (!catalog_peer(responder) || !valid_digests(request.owners)
        || !Dfs::valid_catalog_request({ .owners = request.allowed })
        || (!request.complete && !request.owners.empty())
        || (!request.root.empty() && (!hex_text(request.root, 64) || !request.owners.empty()))
        || request.groups.size() > Dfs::CatalogGroups)
        return;
    const std::set<std::size_t> groups(request.groups.begin(), request.groups.end());
    if (!groups.empty()
        && (*groups.rbegin() >= Dfs::CatalogGroups || std::ranges::any_of(request.owners, [&](const auto &digest) {
               return !groups.contains(catalog_group(digest.owner_id));
           })))
        return;
    const std::set<ActorId> allowed(request.allowed.begin(), request.allowed.end());
    for (const auto &digest : request.owners)
        if (!allowed.empty() && !allowed.contains(digest.owner_id))
            return;
    const auto ticket = work_->budget.reserve(*responder.identifiers().begin(), 1024 * 1024);
    if (!ticket)
        return;
    auto work = [this, request, groups, responder, ticket] {
        if (ticket->stopped())
            return;
        const auto catalog =
            current_digests(!node->network()->compares_catalog_rows(*responder.identifiers().begin()));
        auto                             local = scoped(*catalog, request.allowed);
        Dfs::Packets::CatalogDigestReply reply;
        std::vector<ActorId>             pull;
        if (!request.root.empty()) {
            auto own = group_hashes(local);
            if (root_hash(own) != request.root) {
                reply.groups = std::move(own);
            }
            WireFormat::Scope scope(WireFormat::wire());
            responder.send_response(reply,
                                    MessageType::DfsSyncDigestReply,
                                    SendMode::Focused,
                                    MessageStatus::Response);
            return;
        }
        if (!groups.empty()) {
            std::erase_if(local, [&](const auto *digest) {
                return !groups.contains(catalog_group(digest->owner_id));
            });
            // The next round goes on with the rest
            if (local.size() > Dfs::CatalogOwnerLimit) {
                local.resize(Dfs::CatalogOwnerLimit);
            }
        }
        const bool                       full_pull = !request.complete || local.size() > Dfs::CatalogOwnerLimit;
        if (local.size() > Dfs::CatalogOwnerLimit) {
            reply.full_catalog = true;
        } else {
            std::map<ActorId, std::string> remote;
            std::map<ActorId, std::string> own;
            for (const auto &digest : request.owners)
                remote.emplace(digest.owner_id, digest.digest);
            for (const auto *digest : local) {
                own.emplace(digest->owner_id, digest->digest);
                const auto found = remote.find(digest->owner_id);
                if (found == remote.end() || found->second != digest->digest)
                    reply.mismatched.push_back(*digest);
            }
            for (const auto &digest : request.owners) {
                const auto found = own.find(digest.owner_id);
                if (found == own.end())
                    reply.unknown.push_back(digest.owner_id);
                if (found == own.end() || found->second != digest.digest)
                    pull.push_back(digest.owner_id);
            }
        }
        if (ticket->stopped())
            return;
        WireFormat::Scope scope(WireFormat::wire());
        responder.send_response(reply,
                                MessageType::DfsSyncDigestReply,
                                SendMode::Focused,
                                MessageStatus::Response);
        if (full_pull)
            request_catalog_rows({ .owners = request.allowed }, responder);
        else if (!pull.empty())
            request_catalog_rows({ .owners = std::move(pull) }, responder);
    };
    boost::asio::post(work_->strand,
                      ExtraChain::Core::Runtime::guard_handler("catalog digest request", std::move(work)));
}

void DirsManager::network_response_digest(std::string_view data, const Responder &responder) {
    if (!catalog_peer(responder) || data.size() > 1024 * 1024)
        return;
    const auto pending =
        work_->begin(responder.message_id(), CatalogWork::Kind::Digest, *responder.identifiers().begin());
    if (!pending.has_value())
        return;
    const auto ticket = work_->budget.reserve(*responder.identifiers().begin(), data.size());
    if (!ticket) {
        work_->finish(responder.message_id());
        return;
    }
    auto work = [this, state = work_, pending = pending.value(), responder, ticket, data = std::string(data)] {
        CatalogWork::Finish finish { *state, responder.message_id() };
        if (ticket->stopped() || !MessagePack::has_bounded_structure(data, 65536, 8192, 8))
            return;
        auto decoded = MessagePack::deserialize<Dfs::Packets::CatalogDigestReply>(data);
        if (!decoded.has_value()) {
            auto legacy = MessagePack::deserialize<Dfs::Packets::LegacyCatalogDigestReply>(data);
            if (!legacy.has_value()) {
                return;
            }
            decoded = Dfs::Packets::CatalogDigestReply { .mismatched   = std::move(legacy.value().mismatched),
                                                         .unknown      = std::move(legacy.value().unknown),
                                                         .full_catalog = legacy.value().full_catalog };
        }
        const auto &reply = decoded.value();
        if (!valid_digests(reply.mismatched) || !Dfs::valid_catalog_request({ .owners = reply.unknown })
            || (reply.full_catalog && (!reply.mismatched.empty() || !reply.unknown.empty()))
            || (!reply.groups.empty()
                && (reply.groups.size() != Dfs::CatalogGroups || reply.full_catalog || !reply.mismatched.empty()
                    || !std::ranges::all_of(reply.groups, [](const auto &group) {
                           return hex_text(group, 16);
                       }))))
            return;
        const std::set<ActorId> allowed(pending.request.owners.begin(), pending.request.owners.end());
        std::vector<ActorId>    owners;
        for (const auto &digest : reply.mismatched) {
            if (!allowed.empty() && !allowed.contains(digest.owner_id))
                return;
            owners.push_back(digest.owner_id);
        }
        if (pending.answered)
            pending.answered->store(true);
        if (!reply.groups.empty()) {
            // The new request is for the same scope: this one must be over
            state->finish(responder.message_id());
            request_group_digests(pending.request.owners, reply.groups, responder);
        } else if (reply.full_catalog)
            request_catalog_rows({ .owners = pending.request.owners }, responder);
        else if (!owners.empty())
            request_catalog_rows({ .owners = std::move(owners) }, responder);
    };
    boost::asio::post(work_->strand,
                      ExtraChain::Core::Runtime::guard_handler("catalog digest response", std::move(work)));
}

std::vector<Dfs::Packets::HeldVector> DirsManager::held_vectors(const std::string &peer, bool all) {
    // A node holds the chats of many, an app those of its user
    const std::size_t round = node->runtime_profile() == RuntimeProfile::FullNode ? 64 : 16;
    std::int64_t      after = 0;
    if (!all) {
        // A place for each peer: with one for all a vector could meet the same peer each time, and only some of
        // the peers have it
        std::lock_guard lock(work_->mutex);
        if (work_->held_cursor.size() >= 128 && !work_->held_cursor.contains(peer)) {
            work_->held_cursor.clear();
        }
        after = work_->held_cursor[peer];
    }
    const auto rows =
        db_->select(fmt::format("SELECT rowid AS position, owner_id, file_id FROM {} WHERE type IN "
                                "({}, {}) AND state = {} AND rowid > {} ORDER BY {} LIMIT {}",
                                Dfs::Tables::DirsFile::TableNameActorsFiles,
                                std::to_underlying(Dfs::FileType::Vector),
                                std::to_underlying(Dfs::FileType::Dictionary),
                                std::to_underlying(Dfs::FileState::Ready),
                                after,
                                all ? "last_modified DESC" : "rowid",
                                all ? Dfs::HeldVectorLimit : round));
    if (!all) {
        std::lock_guard lock(work_->mutex);
        work_->held_cursor[peer] = rows.size() < round ? 0 : std::stoll(rows.back().at("position"));
    }
    std::vector<Dfs::Packets::HeldVector> vectors;
    for (const auto &row : rows) {
        const auto owner = ActorId::create(row.at("owner_id"));
        if (!owner.has_value()) {
            continue;
        }
        auto hash = local_vector_content(owner.value(), row.at("file_id")).first;
        if (!hash.empty()) {
            vectors.push_back(
                { .link = { .owner_id = owner.value(), .file_id = row.at("file_id") }, .hash = std::move(hash) });
        }
    }
    return vectors;
}

bool DirsManager::sync_held_vectors(const std::string &identifier, bool all) {
    if (node->dfs()->mode() == DfsMode::Full || !node->network()->compares_catalog_rows(identifier)
        || (node->runtime_profile() == RuntimeProfile::FullNode
            && !node->network()->peer_keeps_chain(identifier))) {
        return false;
    }
    const auto vectors = held_vectors(identifier, all);
    if (!vectors.empty()) {
        Responder target(node->network());
        target.add_identifier(identifier);
        request_held_vectors(vectors, target);
    }
    return true;
}

std::string DirsManager::request_held_vectors(const std::vector<Dfs::Packets::HeldVector> &vectors,
                                              const Responder                             &target) {
    if (!catalog_peer(target) || vectors.empty() || vectors.size() > Dfs::HeldVectorLimit) {
        return {};
    }
    const auto responder = target.with_new_message_id();
    if (!work_->track(responder.message_id(), CatalogWork::Kind::Held, *target.identifiers().begin(), {})) {
        return {};
    }
    WireFormat::Scope scope(WireFormat::wire());
    if (responder.send_response(vectors, MessageType::DfsHeldVectors, SendMode::Focused, MessageStatus::Request)
            .empty()) {
        work_->finish(responder.message_id());
        return {};
    }
    return responder.message_id();
}

std::optional<std::vector<Dfs::Packets::HeldVector>> DirsManager::compare_held_vectors(std::string_view   data,
                                                                                       const std::string &peer) {
    if (!MessagePack::has_bounded_structure(data, 4096, Dfs::HeldVectorLimit, 8)) {
        return std::nullopt;
    }
    const auto theirs = MessagePack::deserialize<std::vector<Dfs::Packets::HeldVector>>(data);
    if (!theirs.has_value() || !std::ranges::all_of(theirs.value(), [](const auto &vector) {
            return hex_text(vector.hash, 64);
        })) {
        return std::nullopt;
    }
    std::vector<Dfs::Packets::HeldVector> differing;
    for (const auto &[link, hash] : theirs.value()) {
        auto row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(db_, link.owner_id, link.file_id);
        if (!row.has_value() || row.value().state == Dfs::FileState::Removed
            || (row.value().type != Dfs::FileType::Vector && row.value().type != Dfs::FileType::Dictionary)) {
            continue;
        }
        auto own = local_vector_content(link.owner_id, link.file_id).first;
        if (own == hash) {
            continue;
        }
        if (!own.empty()) {
            differing.push_back({ .link = link, .hash = std::move(own) });
            // Light mode keeps few vectors, but the copy it has must not stay short: peers take it for a whole one
            if (node->dfs()->mode() != DfsMode::Full)
                node->dfs()->mark_forced_file(link);
        }
        // The queue drops what this node does not keep
        row.value().hash = hash;
        node->dfs()->download_manager().add_to_queue(link.owner_id, std::vector { row.value() }, peer);
    }
    return differing;
}

void DirsManager::network_request_held_vectors(std::string_view data, const Responder &responder) {
    if (!catalog_peer(responder) || data.size() > 128 * 1024 || !node_enabled.load()) {
        return;
    }
    const auto ticket = work_->budget.reserve(*responder.identifiers().begin(), data.size());
    if (!ticket) {
        return;
    }
    auto work = [this, responder, ticket, data = std::string(data)] {
        if (ticket->stopped()) {
            return;
        }
        const auto differing = compare_held_vectors(data, *responder.identifiers().begin());
        if (!differing.has_value()) {
            return;
        }
        WireFormat::Scope scope(WireFormat::wire());
        responder.send_response(differing.value(),
                                MessageType::DfsHeldVectors,
                                SendMode::Focused,
                                MessageStatus::Response);
    };
    boost::asio::post(work_->strand,
                      ExtraChain::Core::Runtime::guard_handler("held vectors request", std::move(work)));
}

void DirsManager::network_response_held_vectors(std::string_view data, const Responder &responder) {
    if (!catalog_peer(responder) || data.size() > 128 * 1024) {
        return;
    }
    if (!work_->begin(responder.message_id(), CatalogWork::Kind::Held, *responder.identifiers().begin())
             .has_value()) {
        return;
    }
    const auto ticket = work_->budget.reserve(*responder.identifiers().begin(), data.size());
    if (!ticket) {
        work_->finish(responder.message_id());
        return;
    }
    auto work = [this, state = work_, responder, ticket, data = std::string(data)] {
        CatalogWork::Finish finish { *state, responder.message_id() };
        if (!ticket->stopped()) {
            compare_held_vectors(data, *responder.identifiers().begin());
        }
    };
    boost::asio::post(work_->strand,
                      ExtraChain::Core::Runtime::guard_handler("held vectors response", std::move(work)));
}
