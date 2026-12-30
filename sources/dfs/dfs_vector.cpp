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

#include "dfs/dfs_vector.h"
#include "dfs/vector_index.h"
#include "dfs/legacy_catalog.h"
#include "managers/token_manager.h"

#include "dfs/dfs_service.h"
#include "core/extrachain_node.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"

#include <charconv>
#include <mutex>
#include <set>

namespace {
    constexpr std::size_t MAX_PACKAGE_ROWS  = 100000;
    constexpr std::size_t MAX_PACKAGE_BYTES = 64ULL * 1024ULL * 1024ULL;

    std::expected<std::string, DfsVectorError> read_companion(const FsPath &path) {
        std::ifstream input(path.native(), std::ios::binary);
        if (!input)
            return std::unexpected(DfsVectorError::Unknown);
        std::string            content;
        std::array<char, 4096> buffer;
        while (input) {
            input.read(buffer.data(), buffer.size());
            const auto count = static_cast<std::size_t>(input.gcount());
            if (count > Dfs::VectorDescriptorLimit - content.size())
                return std::unexpected(DfsVectorError::Unknown);
            content.append(buffer.data(), count);
        }
        if (!input.eof())
            return std::unexpected(DfsVectorError::Unknown);
        return content;
    }

    void cache_companion(const FsPath &path, const std::string &content) {
        const auto current = read_companion(path);
        if (current.has_value() && current.value() == content)
            return;
        if (!FileIo::write_atomic(path.native(), content).has_value())
            eWarning("[DfsVector] Cannot refresh template cache: {}", path.native());
    }

    std::optional<std::uint64_t> row_timestamp(const DbRow &row) {
        const auto it = row.find("timestamp");
        if (it == row.end() || it->second.empty()) {
            return std::nullopt;
        }

        std::uint64_t value     = 0;
        const auto [end, error] = std::from_chars(it->second.data(), it->second.data() + it->second.size(), value);
        if (error != std::errc() || end != it->second.data() + it->second.size()) {
            return std::nullopt;
        }
        return value;
    }

    std::string canonical_row_hash(const DbRow &row) {
        std::vector<std::pair<std::string_view, std::string_view>> fields;
        fields.reserve(row.size());
        for (const auto &[name, value] : row) {
            fields.emplace_back(name, value);
        }
        std::ranges::sort(fields, { }, &std::pair<std::string_view, std::string_view>::first);

        std::string canonical;
        for (const auto &[name, value] : fields) {
            canonical += std::to_string(name.size());
            canonical += ':';
            canonical += name;
            canonical += std::to_string(value.size());
            canonical += ':';
            canonical += value;
        }
        return Utils::calculate_hash(canonical);
    }

    bool package_size_is_valid(const std::vector<DbRow> &rows) {
        if (rows.size() > MAX_PACKAGE_ROWS) {
            return false;
        }

        std::size_t bytes = 0;
        for (const auto &row : rows) {
            for (const auto &[name, value] : row) {
                if (name.size() > MAX_PACKAGE_BYTES - bytes) {
                    return false;
                }
                bytes += name.size();
                if (value.size() > MAX_PACKAGE_BYTES - bytes) {
                    return false;
                }
                bytes += value.size();
            }
        }
        return true;
    }
} // namespace

int DfsVector::compare_row_revisions(const DbRow &lhs, const DbRow &rhs) {
    const auto lhs_timestamp = row_timestamp(lhs);
    const auto rhs_timestamp = row_timestamp(rhs);
    if (!lhs_timestamp.has_value() || !rhs_timestamp.has_value()) {
        return lhs_timestamp.has_value() ? 1 : (rhs_timestamp.has_value() ? -1 : 0);
    }
    if (lhs_timestamp.value() != rhs_timestamp.value()) {
        return lhs_timestamp.value() < rhs_timestamp.value() ? -1 : 1;
    }

    const auto lhs_hash = canonical_row_hash(lhs);
    const auto rhs_hash = canonical_row_hash(rhs);
    return lhs_hash.compare(rhs_hash);
}

DfsVector::DfsVector(ExtraChain::Core::ExtraChainNode *node,
                     const Actor<KeyPrivate>          &actor,
                     const ActorId                    &file_actor_id,
                     const std::string                &file_id,
                     Dfs::DataSecurity                 data_security,
                     const Dfs::DataSecurityData      &security_data,
                     Dfs::FileType                     file_type) {
    this->node       = node;
    this->file_path_ = Dfs::Path::file_path(file_actor_id, file_id).value();
    this->file_type_ = file_type;

    const std::string &extension =
        (file_type == Dfs::FileType::Dictionary) ? Dfs::Basic::DICTIONARY_FILE : Dfs::Basic::VECTOR_FILE;
    this->vector_path_ = FsPath::create(this->file_path_.native().string() + extension).value();

    this->actor_         = actor;
    this->file_actor_id_ = file_actor_id;
    this->file_id_       = file_id;
    this->data_security_ = data_security;
    this->security_data_ = security_data;
    this->is_encrypted_ =
        data_security != Dfs::DataSecurity::Public || !std::holds_alternative<std::monostate>(security_data_);
}

// std::expected<DfsVector, DfsVectorError> DfsVector::create(ExtraChain::Core::ExtraChainNode*node,
//                                                            const Actor<KeyPrivate>     &main_actor,
//                                                            const ActorId               &file_actor_id,
//                                                            const std::string           &file_id,
//                                                            const ActorId               &template_actor_id,
//                                                            const std::string           &template_file_id,
//                                                            Dfs::DataSecurity            data_security,
//                                                            const Dfs::DataSecurityData &security_data) {
//     auto vector_template =
//         Dfs::Tables::ActorDirFile::get_collection_template_file_id(template_actor_id, template_file_id);
//     if (!vector_template.has_value()) {
//         return std::unexpected(DfsVectorError::Unknown);
//     }

//     auto dfs_vector = create(node,
//                              main_actor,
//                              file_actor_id,
//                              file_id,
//                              vector_template.value(),
//                              data_security,
//                              security_data,
//                              false);

//     if (!dfs_vector.has_value()) {
//         return std::unexpected(DfsVectorError::Unknown);
//     }

//     auto link     = CollectionTemplateLink { .actor_id = template_actor_id,
//                                              .file_id  = template_file_id,
//                                              .name     = vector_template->name() };
//     auto json     = Json::serialize(link);
//     auto res_json = Utils::write_file_content(dfs_vector->vector_path_, std::move(json));
//     if (!res_json.has_value()) {
//         return std::unexpected(DfsVectorError::Unknown);
//     }

//     return std::unexpected(DfsVectorError::Unknown);
// }

std::expected<DfsVector, DfsVectorError> DfsVector::create(ExtraChain::Core::ExtraChainNode *node,
                                                           const Actor<KeyPrivate>          &main_actor,
                                                           const ActorId                    &file_actor_id,
                                                           const std::string                &file_id,
                                                           const Dfs::DfsTemplateVariant    &variant_template,
                                                           Dfs::DataSecurity                 data_security,
                                                           const Dfs::DataSecurityData      &security_data,
                                                           Dfs::FileType                     file_type) {
    if (!Dfs::Path::file_path(file_actor_id, file_id).has_value())
        return std::unexpected(DfsVectorError::Unknown);
    DfsVector dfs_vector(node, main_actor, file_actor_id, file_id, data_security, security_data, file_type);

    // Own the directory this vector lives in rather than relying on someone having
    // pre-created a folder for the actor. That pre-creation exists for every *known*
    // actor, which is what we want to stop doing — a folder should mean "we store
    // something for this actor", not "we have heard of them" (see docs/TODO.md 0.46).
    if (auto parent = dfs_vector.file_path_.native().parent_path(); !parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            eWarning("[DfsVector] create: cannot create {}: {}", parent.string(), ec.message());
            return std::unexpected(DfsVectorError::Unknown);
        }
    }

    // TODO: if vector template has actor, status, timestamp or sign -> error

    auto from_template_result = read_template_from_variant(variant_template);
    if (!from_template_result.has_value()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    auto [vector_template, is_link] = from_template_result.value();
    dfs_vector.collection_template_ = vector_template;

    const auto storage = Dfs::vector_storage_template(vector_template, dfs_vector.is_encrypted_);
    if (!storage.has_value())
        return std::unexpected(DfsVectorError::StructuralCreation);
    auto schema = storage.value().to_db_schema();
    if (!schema.has_value())
        return std::unexpected(DfsVectorError::StructuralCreation);
    schema.value().set_table_name("Vector");
    std::string companion = Json::serialize(vector_template);
    if (is_link && std::holds_alternative<Dfs::CollectionTemplateLink>(variant_template)) {
        auto link = std::get<Dfs::CollectionTemplateLink>(variant_template);
        link.name = vector_template.name();
        companion = Json::serialize(link);
    }
    DbConnector db(dfs_vector.file_path_);
    if (!db.open() || !db.query("BEGIN IMMEDIATE"))
        return std::unexpected(DfsVectorError::Unknown);
    if (!db.create_table(schema.value()).has_value()
        || !Dfs::store_vector_descriptor(db,
                                         { .schema = vector_template, .companion = companion },
                                         dfs_vector.is_encrypted_)
                .has_value()
        || !db.query("COMMIT")) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::Unknown);
    }
    if (file_type != Dfs::FileType::Dictionary) {
        const auto saved = Dfs::read_vector_descriptor(db);
        if (saved.has_value() && saved.value().has_value())
            cache_companion(dfs_vector.vector_path_, saved.value().value().companion);
    }

    return dfs_vector;
}

std::expected<DfsVector, DfsVectorError> DfsVector::load(ExtraChain::Core::ExtraChainNode *node,
                                                         const Actor<KeyPrivate>          &actor,
                                                         const ActorId                    &file_actor_id,
                                                         const std::string                &file_id,
                                                         Dfs::DataSecurity                 data_security,
                                                         const Dfs::DataSecurityData      &security_data,
                                                         Dfs::FileType                     file_type) {
    if (file_actor_id.is_zero() || file_id.empty()) {
        return std::unexpected(DfsVectorError::Unknown);
    }

    if (!Dfs::Path::file_path(file_actor_id, file_id).has_value())
        return std::unexpected(DfsVectorError::Unknown);
    DfsVector dfs_vector(node, actor, file_actor_id, file_id, data_security, security_data, file_type);

    // Dictionary uses static template, no need to read from file
    if (file_type == Dfs::FileType::Dictionary) {
        dfs_vector.collection_template_ = Dfs::dictionary_template();
    } else {
        auto vector_template = dfs_vector.read_template();
        if (!vector_template.has_value()) {
            return std::unexpected(DfsVectorError::Unknown);
        }
        dfs_vector.collection_template_ = vector_template.value();
    }
    // checks

    return dfs_vector;
}

std::expected<DfsVector, DfsVectorError> DfsVector::load_network(ExtraChain::Core::ExtraChainNode *node,
                                                                 const Actor<KeyPrivate>          &actor,
                                                                 const ActorId                    &file_actor_id,
                                                                 const std::string                &file_id,
                                                                 Dfs::DataSecurity                 data_security,
                                                                 const Dfs::DataSecurityData      &security_data,
                                                                 Dfs::FileType                     file_type) {
    if (!Dfs::Path::file_path(file_actor_id, file_id).has_value())
        return std::unexpected(DfsVectorError::Unknown);
    DfsVector dfs_vector(node, actor, file_actor_id, file_id, data_security, security_data, file_type);
    return dfs_vector;
}

std::expected<DbRow, DfsVectorError> DfsVector::read_row(const std::string &primary_data) {
    DbConnector db(file_path_);
    db.open(/*create_if_missing*/ false);
    if (!db.is_open()) {
        return std::unexpected(DfsVectorError::CollectionNotFound);
    }

    std::string field = "actor";
    if (collection_template_.primary.has_value()) {
        field = collection_template_.primary.value().name();
    }

    auto               query   = fmt::format("SELECT * FROM {} WHERE {} = ? AND status = '1'", "Vector", field);
    std::vector<DbRow> db_rows = db.select(query, "Vector", { { field, row_key(primary_data) } });

    if (db_rows.empty()) {
        return std::unexpected(DfsVectorError::CollectionEmpty);
    }

    db.close();

    auto row = db_rows.front();

    auto decryption_res = decrypt_data(row, security_data_);
    if (!decryption_res.has_value()) {
        return std::unexpected(DfsVectorError::CollectionEmpty);
    }
    if (!decryption_res.value().empty()) {
        row = decryption_res.value();
    }

    return row;
}

std::expected<std::vector<DbRow>, DfsVectorError> DfsVector::read_rows(const std::string &where_statement,
                                                                       const DbRow       &binds) {
    DbConnector db(file_path_);
    db.open(/*create_if_missing*/ false);
    if (!db.is_open()) {
        return std::unexpected(DfsVectorError::CollectionNotFound);
    }

    auto               query   = fmt::format("SELECT * FROM {} {}", "Vector", where_statement);
    std::vector<DbRow> db_rows = db.select(query, "Vector", binds);
    db.close();

    if (db_rows.empty()) {
        return std::unexpected(DfsVectorError::CollectionEmpty);
    }

    std::vector<DbRow> readable;
    readable.reserve(db_rows.size());
    for (auto &row : db_rows) {
        // TODO: make security_data_ unique for actor / current (security_data_.receiver)
        Dfs::DataSecurityData adjusted_security_data = security_data_;

        if (auto *actor_data = std::get_if<Dfs::DataSecurityActor>(&adjusted_security_data)) {
            if (actor_data->sender_id.is_zero()) {
                const auto author = row.find("actor");
                if (author == row.end()) {
                    continue;
                }
                const auto actor = ActorId::create(author->second);
                if (!actor.has_value()) {
                    continue;
                }
                actor_data->sender_id = actor.value();
            }
        }

        auto decryption_res = decrypt_data(row, adjusted_security_data);
        if (!decryption_res.has_value()) {
            continue;
        }
        if (!decryption_res.value().empty()) {
            row = std::move(decryption_res.value());
        }
        readable.push_back(std::move(row));
    }

    return readable;
}

std::expected<Dfs::VectorDescriptor, DfsVectorError> DfsVector::load_descriptor() {
    DbConnector database(file_path_);
    const bool  opened = database.open(false);
    if (opened) {
        const auto stored = Dfs::read_vector_descriptor(database);
        if (!stored.has_value())
            return std::unexpected(DfsVectorError::Unknown);
        if (stored.value().has_value())
            return stored.value().value();
    }
    Dfs::VectorDescriptor descriptor;
    if (file_type_ == Dfs::FileType::Dictionary) {
        descriptor.schema    = Dfs::dictionary_template();
        descriptor.companion = Json::serialize(descriptor.schema);
    } else {
        const auto content = read_companion(vector_path_);
        if (!content.has_value())
            return std::unexpected(content.error());
        descriptor.companion = content.value();
        const auto schema    = Json::deserialize<Dfs::CollectionTemplate>(content.value());
        if (schema.has_value() && !schema.value().fields().empty()) {
            descriptor.schema = schema.value();
        } else {
            const auto link = Json::deserialize<Dfs::CollectionTemplateLink>(content.value());
            if (!link.has_value()
                || !Dfs::Path::file_path(link.value().owner_id, link.value().file_id).has_value())
                return std::unexpected(DfsVectorError::Unknown);
            const auto resolved =
                Dfs::Tables::DirsFile::ActorSpace::get_collection_template_file_id(link.value().owner_id,
                                                                                   link.value().file_id);
            if (!resolved.has_value())
                return std::unexpected(DfsVectorError::Unknown);
            descriptor.schema = resolved.value();
        }
    }
    if (!Dfs::vector_storage_template(descriptor.schema, is_encrypted_).has_value())
        return std::unexpected(DfsVectorError::StructuralCreation);
    if (opened && database.table_exists("Vector")) {
        if (!database.query("BEGIN IMMEDIATE"))
            return std::unexpected(DfsVectorError::Unknown);
        if (!Dfs::store_vector_descriptor(database, descriptor, is_encrypted_).has_value()
            || !database.query("COMMIT")) {
            database.query("ROLLBACK");
            return std::unexpected(DfsVectorError::Unknown);
        }
    }
    return descriptor;
}

std::expected<Dfs::CollectionTemplate, DfsVectorError> DfsVector::read_template() {
    const auto descriptor = load_descriptor();
    if (descriptor.has_value())
        return descriptor.value().schema;
    node->dfs()->request_vector_content(file_actor_id_, file_id_);
    node->dfs()->request_file(file_actor_id_, file_id_);
    return std::unexpected(descriptor.error());
}

std::expected<Dfs::Packets::DfsVectorContentPackage, DfsVectorError> DfsVector::generate_content_package(
    const std::string &where_statement) {
    auto package = generate_content_package_empty();
    if (!package.has_value())
        return std::unexpected(package.error());
    const auto rows = read_rows(where_statement);
    if (rows.has_value())
        package.value().content = rows.value();
    else if (rows.error() != DfsVectorError::CollectionEmpty)
        return std::unexpected(rows.error());
    return package;
}

std::expected<Dfs::Packets::DfsVectorContentPackage, DfsVectorError> DfsVector::generate_content_package_empty() {
    const auto descriptor = load_descriptor();
    if (!descriptor.has_value())
        return std::unexpected(descriptor.error());
    return Dfs::Packets::DfsVectorContentPackage { .owner_id        = file_actor_id_,
                                                   .file_id         = file_id_,
                                                   .vector_template = descriptor.value().schema,
                                                   .vector_file     = file_type_ == Dfs::FileType::Dictionary
                                                                          ? ""
                                                                          : descriptor.value().companion };
}

bool DfsVector::knows_authors(const std::vector<DbRow> &rows) {
    constexpr std::size_t MaximumAskedAuthors = 64;
    std::set<std::string> authors;
    for (const auto &row : rows) {
        if (const auto author = row.find("actor"); author != row.end()) {
            authors.insert(author->second);
        }
    }
    std::vector<ActorId> unknown;
    for (const auto &author : authors) {
        const auto id = ActorId::create(author);
        if (id.has_value() && !id.value().is_zero() && !node->actor_index()->exists(id.value())) {
            unknown.push_back(id.value());
            if (unknown.size() == MaximumAskedAuthors) {
                break;
            }
        }
    }
    if (unknown.empty()) {
        return true;
    }
    for (const auto &id : unknown) {
        static_cast<void>(node->actor_index()->read_actor(id, ActorGetType::Request));
    }
    waits_for_authors_ = !node->actor_index()->is_prepare();
    eLog("[DfsVector] handle_package: {} authors are not known here yet, asked for them: {} / {} ({} rows)",
         unknown.size(),
         file_actor_id_,
         file_id_,
         rows.size());
    return false;
}

bool DfsVector::handle_package(const Dfs::Packets::DfsVectorContentPackage &dfs_vector_content) {
    waits_for_authors_ = false;
    if (dfs_vector_content.owner_id != file_actor_id_ || dfs_vector_content.file_id != file_id_
        || dfs_vector_content.vector_file.size() > Dfs::VectorDescriptorLimit
        || !package_size_is_valid(dfs_vector_content.content)) {
        eWarning("[DfsVector] handle_package: package is for another vector: {} / {}", file_actor_id_, file_id_);
        return false;
    }

    auto vector_template = dfs_vector_content.vector_template;
    if (vector_template.fields().size() == 0) {
        eWarning("[DfsVector] handle_package: package template has no fields: {} / {}", file_actor_id_, file_id_);
        return false;
    }

    const auto catalog =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->dirs_manager().get_db_instance(),
                                                       file_actor_id_,
                                                       file_id_);
    if (!catalog.has_value() || catalog.value().state == Dfs::FileState::Removed
        || !schema_matches_catalog(catalog.value(), vector_template, dfs_vector_content.vector_file)) {
        eLog("[DfsVector] handle_package: the catalog row does not match the package: {} / {}",
             file_actor_id_,
             file_id_);
        return false;
    }
    if (!Dfs::vector_storage_template(vector_template, is_encrypted_).has_value()) {
        eLog("[DfsVector] handle_package: no storage template: {} / {}", file_actor_id_, file_id_);
        return false;
    }
    if (file_path_.exists()) {
        const auto existing = load_descriptor();
        if (existing.has_value() && Json::serialize(existing.value().schema) != Json::serialize(vector_template)) {
            eLog("[DfsVector] handle_package: the local schema differs: {} / {}", file_actor_id_, file_id_);
            return false;
        }
    }
    auto verifier                 = *this;
    verifier.collection_template_ = vector_template;

    std::string primary_field = "actor";
    if (vector_template.primary.has_value()) {
        primary_field = vector_template.primary.value().name();
    }

    std::unordered_set<std::string> allowed_fields { "actor", "sign", "timestamp", "status" };
    allowed_fields.insert(primary_field);
    for (const auto &field : vector_template.fields()) {
        allowed_fields.insert(field.name());
    }

    // All of them at once: with one per try a new phone took the package again for each unknown author, and after
    // the third the vector waited a minute as if our catalog refused it
    if (!knows_authors(dfs_vector_content.content)) {
        return false;
    }
    for (const auto &row : dfs_vector_content.content) {
        const auto status = row.find("status");
        if (!row.contains(primary_field) || !row.contains("actor") || !row.contains("sign")
            || !row_timestamp(row).has_value() || status == row.end()
            || (status->second != "0" && status->second != "1")
            || std::ranges::any_of(row,
                                   [&](const auto &field) {
                                       return !allowed_fields.contains(field.first);
                                   })
            || !verifier.verify(row)) {
            eWarning("[DfsVector] handle_package: a row failed validation, package dropped: {} / {} ({} rows)",
                     file_actor_id_,
                     file_id_,
                     dfs_vector_content.content.size());
            return false;
        }
    }

    const auto storage_template = Dfs::vector_storage_template(vector_template, is_encrypted_);
    if (!storage_template.has_value())
        return false;
    auto schema = storage_template.value().to_db_schema();
    if (!schema.has_value())
        return false;
    schema.value().set_table_name("Vector");

    auto write_lock =
        node->dfs()->download_manager().lock_file({ .owner_id = file_actor_id_, .file_id = file_id_ });
    const auto current =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->dirs_manager().get_db_instance(),
                                                       file_actor_id_,
                                                       file_id_);
    if (!current.has_value() || current.value().state == Dfs::FileState::Removed
        || !schema_matches_catalog(current.value(), vector_template, dfs_vector_content.vector_file))
        return false;

    // The owner's directory may not exist yet: vector content can arrive before anything
    // else has created it, and sqlite then fails to open the file — 300 such failures on
    // one node during seeding, each one a vector that never arrived. This used to be
    // masked by a folder being pre-created for every known actor; that is gone now, so
    // the write path owns its directory. Placed after validation, so a rejected package
    // still leaves nothing behind.
    if (auto parent = file_path_.native().parent_path(); !parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }

    DbConnector db(file_path_);
    if (!db.open()) {
        eWarning("[DfsVector] Can't open vector db {}, package will be retried", file_path_.string());
        return false;
    }
    if (!db.query("BEGIN IMMEDIATE")) {
        return false;
    }
    if (!db.create_table(schema.value()).has_value()) {
        db.query("ROLLBACK");
        return false;
    }

    const auto companion =
        dfs_vector_content.vector_file.empty() ? Json::serialize(vector_template) : dfs_vector_content.vector_file;
    if (!Dfs::store_vector_descriptor(db, { .schema = vector_template, .companion = companion }, is_encrypted_)
             .has_value()) {
        db.query("ROLLBACK");
        return false;
    }
    Dfs::VectorIndex index(db, primary_field);
    if (!index.root().has_value()) {
        db.query("ROLLBACK");
        return false;
    }

    std::size_t refused = 0;
    for (const auto &db_row : dfs_vector_content.content) {
        auto existing = db.select(fmt::format("SELECT * FROM Vector WHERE {} = ?", primary_field),
                                  "Vector",
                                  { { primary_field, db_row.at(primary_field) } });
        // One row that another one here stands against took the thousand of its page with it, for good
        if (!existing.empty() && !may_replace(existing.front(), db_row)) {
            ++refused;
            continue;
        }
        if (!existing.empty() && !outranks(existing.front(), db_row)
            && compare_row_revisions(db_row, existing.front()) <= 0) {
            continue;
        }
        if (!db.query("SAVEPOINT vector_page_row")) {
            db.query("ROLLBACK");
            return false;
        }
        const bool written = Dfs::upsert_vector_row(db, primary_field, db_row);
        if ((!written && !db.query("ROLLBACK TO vector_page_row")) || !db.query("RELEASE vector_page_row")) {
            db.query("ROLLBACK");
            return false;
        }
        if (!written) {
            ++refused;
            continue;
        }
        const auto stored = db.select(fmt::format("SELECT * FROM Vector WHERE {} = ?", primary_field),
                                      "Vector",
                                      { { primary_field, db_row.at(primary_field) } });
        if (stored.size() != 1 || !verifier.verify_signature(stored.front())
            || !index.update(db_row.at(primary_field)).has_value()) {
            db.query("ROLLBACK");
            return false;
        }
    }

    if (!db.query("COMMIT")) {
        db.query("ROLLBACK");
        return false;
    }
    Dfs::VectorIndex::note_change();

    if (refused != 0) {
        eLog("[DfsVector] {} of {} rows stay out, a row here stands against them: {} / {}",
             refused,
             dfs_vector_content.content.size(),
             file_actor_id_,
             file_id_);
    }

    if (file_type_ != Dfs::FileType::Dictionary) {
        const auto saved = Dfs::read_vector_descriptor(db);
        if (saved.has_value() && saved.value().has_value())
            cache_companion(vector_path_, saved.value().value().companion);
    }

    collection_template_ = std::move(vector_template);
    return true;
}

bool DfsVector::store_add(DbRow &row, bool as_stored) {
    if (collection_template_.primary.has_value()) {
        const auto &primary = collection_template_.primary.value().name();
        if (row.contains(primary))
            row[primary] = row_key(row.at(primary));
    }

    row["timestamp"] = std::to_string(Utils::current_date_ms());
    row["status"]    = row.contains("status") && row.at("status") == "0" ? "0" : "1";
    row["actor"] = actor_.id().to_string();
    row["sign"]      = std::string(crypto_sign_BYTES, '\0');
    if (!as_stored) {
        auto encrypted = encrypt_data(row, security_data_);
        if (!encrypted.has_value())
            return false;
        if (!encrypted.value().empty())
            row = std::move(encrypted.value());
    }

    if (!authorized(row))
        return false;
    const auto result = persist_row(row, true, true);
    return result.has_value() && result.value();
}

std::expected<bool, DfsVectorError> DfsVector::local_add(const DbRow &row, bool check) {
    if (!verify(row))
        return std::unexpected(DfsVectorError::Adding);
    auto candidate = row;
    return persist_row(candidate, false, check);
}

std::expected<bool, DfsVectorError> DfsVector::persist_row(DbRow &row, bool local, bool check) {
    auto write_lock =
        node->dfs()->download_manager().lock_file({ .owner_id = file_actor_id_, .file_id = file_id_ });
    const auto catalog =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->dirs_manager().get_db_instance(),
                                                       file_actor_id_,
                                                       file_id_);
    if (!catalog.has_value() || catalog.value().state == Dfs::FileState::Removed
        || !schema_matches_catalog(catalog.value(), collection_template_))
        return std::unexpected(DfsVectorError::Adding);
    if (!local && !verify_signature(row)) {
        eWarning("[DfsVector] local_add refused, row does not verify: {} / {}", file_actor_id_, file_id_);
        return std::unexpected(DfsVectorError::Adding);
    }

    std::string field = "actor";
    if (collection_template_.primary.has_value()) {
        field = collection_template_.primary.value().name();
    }
    if (!row.contains(field) || !row_timestamp(row).has_value()) {
        eWarning("[DfsVector] local_add refused, no primary field or timestamp: {} / {}",
                 file_actor_id_,
                 file_id_);
        return std::unexpected(DfsVectorError::Adding);
    }

    DbConnector db(file_path_);
    if (!db.open()) {
        eWarning("[DfsVector] local_add refused, cannot open {}", file_path_.string());
        return std::unexpected(DfsVectorError::WriteUnavailable);
    }

    if (!db.query("BEGIN IMMEDIATE")) {
        return std::unexpected(DfsVectorError::WriteUnavailable);
    }
    Dfs::VectorIndex index(db, field);
    if (!index.root().has_value()) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::Adding);
    }
    const auto existing =
        db.select(fmt::format("SELECT * FROM Vector WHERE {} = ?", field), "Vector", { { field, row.at(field) } });
    if (!existing.empty() && !may_replace(existing.front(), row)) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::Adding);
    }
    if (check && (existing.empty() || !outranks(existing.front(), row))) {
        if (local && !existing.empty()) {
            const auto previous = row_timestamp(existing.front());
            if (!previous.has_value() || previous.value() >= std::numeric_limits<std::int64_t>::max()) {
                db.query("ROLLBACK");
                return std::unexpected(DfsVectorError::Adding);
            }
            row["timestamp"] = std::to_string(std::max(row_timestamp(row).value(), previous.value() + 1));
        }
        if (!local && !existing.empty() && compare_row_revisions(row, existing.front()) <= 0) {
            if (!db.query("COMMIT"))
                return std::unexpected(DfsVectorError::Adding);
            return false;
        }
    }
    if (local && !db.query("SAVEPOINT vector_row_prepare")) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::Adding);
    }
    if (!Dfs::upsert_vector_row(db, field, row)) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::Adding);
    }
    const auto stored =
        db.select(fmt::format("SELECT * FROM Vector WHERE {} = ?", field), "Vector", { { field, row.at(field) } });
    if (stored.size() != 1) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::Adding);
    }
    auto canonical = stored.front();
    if (local) {
        const auto hash = calculate_hash(canonical);
        if (hash.first.empty() || hash.second) {
            db.query("ROLLBACK");
            return std::unexpected(DfsVectorError::Adding);
        }
        // A vector of the old network keeps that network's row signature: its clients verify no other
        const auto legacy    = Dfs::legacy_catalog_row(catalog.value()) ? legacy_row_hash(canonical) : "";
        const auto signature = actor_.key().sign(legacy.empty() ? hash.first : legacy);
        if (!signature.has_value()) {
            db.query("ROLLBACK");
            return std::unexpected(DfsVectorError::Adding);
        }
        canonical["sign"] = ByteArray(signature.value()).toString();
        if (!db.query("ROLLBACK TO vector_row_prepare") || !db.query("RELEASE vector_row_prepare")
            || !Dfs::upsert_vector_row(db, field, canonical)) {
            db.query("ROLLBACK");
            return std::unexpected(DfsVectorError::Adding);
        }
    }
    if (!verify_signature(canonical)) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::Adding);
    }
    if (!index.update(canonical.at(field)).has_value() || !db.query("COMMIT")) {
        db.query("ROLLBACK");
        return std::unexpected(DfsVectorError::WriteUnavailable);
    }
    Dfs::VectorIndex::note_change();
    row = std::move(canonical);
    return true;
}

std::optional<DbRow> DfsVector::remove(const std::string &primary_data) {
    auto row_result = read_row(primary_data);
    if (!row_result.has_value()) {
        return std::nullopt;
    }

    auto row = std::move(row_result.value());

    if (!may_replace(row, { { "actor", actor_.id().to_string() } })) {
        return std::nullopt;
    }

    // Retain valid field values so a tombstone still satisfies its schema constraints.
    row["status"] = "0";

    // Without the key of an encrypted vector its row is read as it is stored, and the tombstone keeps it so: a
    // message could not be deleted for everyone
    auto res = store_add(row, is_encrypted_ && std::holds_alternative<std::monostate>(security_data_));
    if (!res) {
        return std::nullopt;
    }

    return row;
}

std::pair<std::string, bool> DfsVector::calculate_hash(const DbRow &row) {
    const auto status    = row.find("status");
    const auto timestamp = row_timestamp(row);
    const auto author    = row.find("actor");
    if (status == row.end() || (status->second != "0" && status->second != "1") || !timestamp.has_value()
        || timestamp.value() > std::numeric_limits<std::int64_t>::max()
        || row.at("timestamp") != std::to_string(timestamp.value()) || author == row.end())
        return { "", true };
    const auto actor = ActorId::create(author->second);
    if (!actor.has_value() || actor.value().is_zero() || actor.value().to_string() != author->second)
        return { "", true };

    std::set<std::string> names { "actor", "sign", "timestamp", "status" };
    const auto            primary =
        collection_template_.primary.has_value() ? collection_template_.primary.value().name() : "actor";
    if (!row.contains(primary) || row.at(primary).empty())
        return { "", true };
    names.insert(primary);
    for (const auto &field : collection_template_.fields())
        names.insert(field.name());
    if (std::ranges::any_of(row, [&](const auto &field) {
            return !names.contains(field.first);
        }))
        return { "", true };

    std::string canonical = "extrachain-vector-row-v1:";
    const auto  append    = [&](std::string_view value) {
        canonical += std::to_string(value.size());
        canonical += ':';
        canonical += value;
    };
    append(file_actor_id_.to_string());
    append(file_id_);
    append(Dfs::vector_template_hash(collection_template_));
    names.erase("sign");
    for (const auto &name : names) {
        append(name);
        const auto value = row.find(name);
        canonical += value == row.end() ? '0' : '1';
        if (value != row.end())
            append(value->second);
    }
    return { Utils::calculate_hash(canonical), false };
}

std::optional<std::pair<std::string, std::size_t>> DfsVector::calculate_template_file_hash() {
    const auto descriptor = load_descriptor();
    if (!descriptor.has_value())
        return std::nullopt;
    const auto &content = descriptor.value().companion;
    return std::pair { Utils::calculate_hash(content), content.size() };
}

std::expected<Dfs::VectorIndexRoot, std::string> DfsVector::index_root() {
    DbConnector db(file_path_.native());
    if (!db.open(/*create_if_missing*/ false)) {
        return std::unexpected("Cannot open vector index");
    }

    const auto field =
        collection_template_.primary.has_value() ? collection_template_.primary.value().name() : "actor";
    Dfs::VectorIndex index(db, field);
    return index.root();
}

std::optional<std::pair<std::string, uint64_t>> DfsVector::data_hash_size() {
    const auto root = index_root();
    if (!root.has_value()) {
        eWarning("[DfsVector] Cannot read the content index: {} / {}", file_actor_id_, file_id_);
        return std::nullopt;
    }
    const auto catalog  = node->dfs()->dirs_manager().get_db_instance();
    const auto old_hash = [&]() -> std::optional<std::string> {
        const auto row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(catalog, file_actor_id_, file_id_);
        if (!row.has_value() || row.value().state == Dfs::FileState::Removed
            || row.value().hash == root.value().hash) {
            return std::nullopt;
        }
        bool migrate = !root.value().legacy_hash.empty() && row.value().hash == root.value().legacy_hash;
        if (!migrate && root.value().tree.rows == 0) {
            const auto companion = calculate_template_file_hash();
            migrate              = companion.has_value() && row.value().hash == companion.value().first;
        }
        return migrate ? std::optional(row.value().hash) : std::nullopt;
    };
    if (old_hash().has_value()) {
        // Threads that compared the same vector at once each replaced the old hash: the later one found no row
        // with it, passed for a vector that cannot be read, and the node asked for content that it had
        static std::mutex     replacing;
        const std::lock_guard lock(replacing);
        if (const auto hash = old_hash(); hash.has_value()) {
            // The root is that of the content, whatever became of the row
            catalog->update(Dfs::Tables::DirsFile::TableNameActorsFiles,
                            { { "hash", root.value().hash }, { "size", std::to_string(root.value().tree.bytes) } },
                            { { "owner_id", file_actor_id_.to_string() },
                              { "file_id", file_id_ },
                              { "hash", hash.value() } });
        }
    }
    return std::pair { root.value().hash, root.value().tree.bytes };
}

std::string DfsVector::row_key(const std::string &key) const {
    if (collection_template_.write_policy() == Dfs::VectorWritePolicy::ActorNamespace
        && collection_template_.primary.has_value() && key.find(':') == std::string::npos)
        return actor_.id().to_string() + ':' + key;
    return key;
}

bool DfsVector::authorized(const DbRow &row) {
    const auto author = row.find("actor");
    if (author == row.end())
        return false;
    const auto actor = ActorId::create(author->second);
    if (!actor.has_value() || actor.value().is_zero())
        return false;
    switch (collection_template_.write_policy()) {
    case Dfs::VectorWritePolicy::OwnerOnly:
        // TODO: proper DFS permission system. Until it (owner 18.12) any account writes its own rows, each signed
        // by its author and changed only by it: the network works on rows of others, and the vectors of the old
        // network have such rows that new clients refused
        return true;
    case Dfs::VectorWritePolicy::ActorNamespace:
        if (!collection_template_.primary.has_value())
            return true;
        if (const auto primary = row.find(collection_template_.primary.value().name()); primary != row.end()) {
            const auto prefix = actor.value().to_string() + ':';
            return primary->second.size() > prefix.size() && primary->second.size() <= 512
                   && primary->second.starts_with(prefix);
        }
        return false;
    case Dfs::VectorWritePolicy::TokenRegistry:
        return file_actor_id_ == node->network_id() && !is_encrypted_ && collection_template_.primary.has_value()
               && collection_template_.primary.value().name() == "token_id"
               && node->token_manager()->validate_registry_row(row);
    }
    return false;
}

// A dictionary always has the core's own schema, so a catalog from before template hashes still identifies it.
// The owner of a vector from the old network signed its template file instead of a template hash
bool DfsVector::schema_matches_catalog(const Dfs::DirRow            &catalog,
                                       const Dfs::CollectionTemplate &schema,
                                       std::string_view               companion) {
    if (file_type_ == Dfs::FileType::Dictionary)
        return Json::serialize(schema) == Json::serialize(Dfs::dictionary_template());
    if (!Dfs::legacy_catalog_row(catalog))
        return catalog.template_hash == Dfs::vector_template_hash(schema);
    const auto owner = node->actor_index()->read_actor(file_actor_id_);
    if (!owner.has_value())
        return false;
    // Before 23.04.2025 the owner signed no template, only the size of the names of the columns
    if (const auto storage = Dfs::vector_storage_template(schema, is_encrypted_); storage.has_value()) {
        std::vector<std::string> names;
        for (const auto &field : storage.value().fields())
            names.push_back(field.name());
        if (Dfs::legacy_original_vector(catalog, owner.value(), Dfs::legacy_created_size(names)).has_value())
            return true;
    }
    std::string text(companion);
    if (text.empty()) {
        const auto descriptor = load_descriptor();
        if (!descriptor.has_value())
            return false;
        text = descriptor.value().companion;
    }
    if (!Dfs::legacy_template_signed(catalog, owner.value(), text))
        return false;
    const auto parsed = Json::deserialize<Dfs::CollectionTemplate>(text);
    if (parsed.has_value() && !parsed.value().fields().empty())
        return Json::serialize(parsed.value()) == Json::serialize(schema);
    // Its owner signed a link to the template file instead (FilesListState, Thoth): no client of the new
    // network could take such a vector. The template is the one of that file, which arrives as a ready file
    const auto link = Json::deserialize<Dfs::CollectionTemplateLink>(text);
    if (!link.has_value() || link.value().name != schema.name())
        return false;
    const auto row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->dirs_manager().get_db_instance(),
                                                                    link.value().owner_id,
                                                                    link.value().file_id);
    if (!row.has_value() || row.value().state != Dfs::FileState::Ready)
        return false;
    const auto linked = Dfs::Tables::DirsFile::ActorSpace::get_collection_template_file_id(link.value().owner_id,
                                                                                           link.value().file_id);
    return linked.has_value() && Json::serialize(linked.value()) == Json::serialize(schema);
}

// A row is changed by its author, and a dictionary row by the dictionary's creator as well
bool DfsVector::may_replace(const DbRow &existing, const DbRow &row) const {
    const auto author = existing.find("actor");
    const auto writer = row.find("actor");
    if (author == existing.end() || writer == row.end())
        return false;
    return author->second == writer->second
           || (file_type_ == Dfs::FileType::Dictionary && writer->second == file_actor_id_.to_string());
}

// The owner of a dictionary has the last word on its keys: a stranger who wrote one first, dated for the end of
// time, had it for good
bool DfsVector::outranks(const DbRow &existing, const DbRow &row) const {
    const auto owner = file_actor_id_.to_string();
    return file_type_ == Dfs::FileType::Dictionary && existing.contains("actor") && row.contains("actor")
           && row.at("actor") == owner && existing.at("actor") != owner;
}

bool DfsVector::verify(const DbRow &row) {
    return verify_signature(row) && authorized(row);
}

bool DfsVector::verify_signature(const DbRow &row) {
    if (!row.contains("actor") || !row.contains("sign") || !row.contains("status")
        || row.at("sign").size() != crypto_sign_BYTES || !row_timestamp(row).has_value()) {
        return false;
    }

    auto actor_id = ActorId::create(row.at("actor"));
    if (!actor_id.has_value()) {
        eWarning("[DfsVector] verify: malformed actor id in row: {} / {}", file_actor_id_, file_id_);
        return false;
    }

    auto      actor = node->actor_index()->read_actor_old(actor_id.value());
    Signature sign  = ByteArray(row.at("sign")).toArray<crypto_sign_BYTES>();

    auto [hash, all_empty] = calculate_hash(row);
    if (hash.empty() || all_empty) {
        eWarning("[DfsVector] verify: row has no hashable content: {} / {}", file_actor_id_, file_id_);
        return false;
    }

    auto verify = actor.key().verify(hash, sign);
    if (!verify.has_value()) {
        eWarning("[DfsVector] verify: signature check errored for actor {} (actor {}): {} / {}",
                 actor_id.value(),
                 actor.empty() ? "not in index" : "loaded",
                 file_actor_id_,
                 file_id_);
        return false;
    }
    if (verify.value())
        return true;
    // A vector from before template hashes keeps the rows its network signed the old way
    if (const auto legacy = legacy_row_hash(row); !legacy.empty() && legacy_catalog()) {
        const auto old = actor.key().verify(legacy, sign);
        if (old.has_value() && old.value())
            return true;
        if (const auto original = original_row_hash(row); !original.empty()) {
            const auto first = actor.key().verify(original, sign);
            if (first.has_value() && first.value())
                return true;
        }
    }
    eWarning("[DfsVector] verify: signature mismatch for actor {} (actor {}): {} / {}",
             actor_id.value(),
             actor.empty() ? "not in index" : "loaded",
             file_actor_id_,
             file_id_);
    return false;
}

// The row hash before "extrachain-vector-row-v1": status, timestamp, owner, file and the values, joined
std::string DfsVector::legacy_row_hash(const DbRow &row) const {
    const auto status    = row.find("status");
    const auto timestamp = row.find("timestamp");
    if (status == row.end() || timestamp == row.end())
        return { };
    std::string joined = status->second + timestamp->second + file_actor_id_.to_string() + file_id_;
    if (joined.size() != 1 + 13 + ActorId::SIZE + 64)
        return { };
    if (collection_template_.primary.has_value()) {
        const auto primary = row.find(collection_template_.primary->name());
        if (primary == row.end())
            return { };
        joined += primary->second;
    }
    bool all_empty = true;
    for (const auto &field : collection_template_.fields()) {
        const auto found = row.find(field.name());
        if (found == row.end())
            continue;
        all_empty = all_empty && found->second.empty();
        joined += found->second;
    }
    return all_empty ? std::string { } : Utils::calculate_hash(joined);
}

// The first vectors, until 05.03.2025, signed a row without its vector: status, timestamp and the values. Such
// a row would stand in any vector with the same fields, so only rows of that time, before 23.04.2025, pass
std::string DfsVector::original_row_hash(const DbRow &row) const {
    constexpr std::uint64_t OriginalFormatEnd = 1745452800000;
    const auto              status            = row.find("status");
    const auto              timestamp         = row_timestamp(row);
    if (status == row.end() || !timestamp.has_value() || timestamp.value() >= OriginalFormatEnd
        || collection_template_.primary.has_value())
        return { };
    std::string joined = status->second + row.at("timestamp");
    if (joined.size() != 1 + 13)
        return { };
    bool all_empty = true;
    for (const auto &field : collection_template_.fields()) {
        const auto found = row.find(field.name());
        if (found == row.end())
            continue;
        all_empty = all_empty && found->second.empty();
        joined += found->second;
    }
    return all_empty ? std::string { } : Utils::calculate_hash(joined);
}

bool DfsVector::legacy_catalog() const {
    const auto catalog =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->dirs_manager().get_db_instance(),
                                                       file_actor_id_,
                                                       file_id_);
    return catalog.has_value() && catalog.value().metadata_revision == 0 && catalog.value().template_hash.empty();
}

std::expected<DbRow, DfsVectorError> DfsVector::encrypt_data(const DbRow                 &row,
                                                             const Dfs::DataSecurityData &security_data) {
    std::function<Cryptography::CryptoResult(const ByteArray &)> encryptor;

    if (const auto *security_self = std::get_if<Dfs::DataSecuritySelf>(&security_data)) {
        auto myself = node->account_controller()->current_profile().get_actor(security_self->my_actor);
        if (myself.has_value()) {
            encryptor = [myself = myself.value()](const ByteArray &data) {
                return myself.get().key().encrypt_self(data.toBytes());
            };
        }
    } else if (const auto *security_actor = std::get_if<Dfs::DataSecurityActor>(&security_data)) {
        auto sender   = node->account_controller()->current_profile().get_actor(security_actor->sender_id);
        auto receiver = node->actor_index()->read_actor(security_actor->receiver_id);
        if (sender.has_value() && receiver.has_value()) {
            encryptor = [s = sender.value(), r = receiver.value()](const ByteArray &data) {
                return s.get().key().encrypt(data.toBytes(), r.key().public_key());
            };
        }
    } else if (const auto *security_key = std::get_if<Dfs::DataSecurityKey>(&security_data)) {
        encryptor = [key = security_key->key](const ByteArray &data) {
            return Cryptography::symmetric_encrypt(data.toBytes(), key);
        };
    }

    if (!encryptor) {
        if (is_encrypted_)
            return std::unexpected(DfsVectorError::IncorrectEncryption);
        return DbRow { };
    }

    const auto storage = Dfs::vector_storage_template(collection_template_, false);
    if (!storage.has_value())
        return std::unexpected(DfsVectorError::StructuralCreation);
    auto schema = storage.value().to_db_schema();
    if (!schema.has_value())
        return std::unexpected(DfsVectorError::StructuralCreation);
    schema.value().set_table_name("Vector");
    DbConnector temporary(std::string(":memory:"));
    const auto  primary =
        collection_template_.primary.has_value() ? collection_template_.primary.value().name() : "actor";
    if (!temporary.open() || !temporary.create_table(schema.value()).has_value()
        || !Dfs::upsert_vector_row(temporary, primary, row))
        return std::unexpected(DfsVectorError::Adding);
    const auto normalized = temporary.select("SELECT * FROM Vector");
    if (normalized.size() != 1)
        return std::unexpected(DfsVectorError::Adding);

    DbRow encrypted_row;
    for (const auto &[key, value] : normalized.front()) {
        if (value.empty()) {
            encrypted_row[key] = "";
            continue;
        }

        if (collection_template_.primary.has_value() && key == collection_template_.primary->name()) {
            encrypted_row[key] = value;
            continue;
        }

        if (key == "actor" || key == "status" || key == "timestamp" || key == "sign") {
            encrypted_row[key] = value;
            continue;
        }

        auto res = encryptor(ByteArray(value));

        if (!res.has_value()) {
            return std::unexpected(DfsVectorError::IncorrectEncryption);
        }

        encrypted_row[key] = ByteArray(res.value()).toString();
    }

    return encrypted_row;
}

std::expected<DbRow, DfsVectorError> DfsVector::decrypt_data(const DbRow                 &row,
                                                             const Dfs::DataSecurityData &security_data) {
    std::function<Cryptography::CryptoResult(const ByteArray &)> decryptor;

    if (const auto *security_self = std::get_if<Dfs::DataSecuritySelf>(&security_data)) {
        auto myself = node->account_controller()->current_profile().get_actor(security_self->my_actor);
        if (myself.has_value()) {
            decryptor = [myself = myself.value()](const ByteArray &data) {
                return myself.get().key().decrypt_self(data.toBytes());
            };
        }
    } else if (const auto *security_actor = std::get_if<Dfs::DataSecurityActor>(&security_data)) {
        auto sender   = node->account_controller()->current_profile().get_actor(security_actor->sender_id);
        auto receiver = node->actor_index()->read_actor(security_actor->receiver_id);

        if (sender.has_value() && receiver.has_value()) {
            decryptor = [s = sender.value(), r = receiver.value()](const ByteArray &data) {
                return s.get().key().decrypt(data.toBytes(), r.key().public_key());
            };
        } else if (!sender.has_value() && receiver.has_value()) {
            auto receiver_private =
                node->account_controller()->current_profile().get_actor(security_actor->receiver_id);
            auto sender_public = node->actor_index()->read_actor(security_actor->sender_id);

            if (receiver_private.has_value() && sender_public.has_value()) {
                decryptor = [r = receiver_private.value(), s = sender_public.value()](const ByteArray &data) {
                    return r.get().key().decrypt(data.toBytes(), s.key().public_key());
                };
            }
        }
    } else if (const auto *security_key = std::get_if<Dfs::DataSecurityKey>(&security_data)) {
        decryptor = [key = security_key->key](const ByteArray &data) {
            return Cryptography::symmetric_decrypt(data.toBytes(), key);
        };
    }

    if (!decryptor) {
        return DbRow { };
    }

    DbRow decrypted_row;

    for (const auto &[key, value] : row) {
        if (value.empty()) {
            decrypted_row[key] = "";
            continue;
        }

        if (collection_template_.primary.has_value() && key == collection_template_.primary->name()) {
            decrypted_row[key] = value;
            continue;
        }

        if (key == "actor" || key == "status" || key == "timestamp" || key == "sign") {
            decrypted_row[key] = value;
            continue;
        }

        auto res = decryptor(ByteArray(value).toBytes());
        if (!res.has_value()) {
            return std::unexpected(DfsVectorError::IncorrectEncryption);
        }

        decrypted_row[key] = ByteArray(res.value()).toString();
    }

    return decrypted_row;
}
