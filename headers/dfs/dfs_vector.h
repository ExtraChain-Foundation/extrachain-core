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

#include "dfs/dfs_utils.h"
#include "dfs/vector_index.h"
#include "dfs/vector_descriptor.h"

namespace ExtraChain::Core {
    class ExtraChainNode;
}

enum class DfsVectorError {
    Unknown,
    CollectionNotFound,
    CollectionEmpty,
    HistoryNotFound,
    StructuralCreation,
    Adding,
    Updating,
    Deleting,
    IncorrectEncryption,
    WriteUnavailable
};

class DfsVector {
private:
    ExtraChain::Core::ExtraChainNode* node;
    FsPath                  file_path_;
    FsPath                  vector_path_;
    Actor<KeyPrivate>       actor_;
    ActorId                 file_actor_id_;
    std::string             file_id_;
    Dfs::DataSecurity       data_security_;
    Dfs::DataSecurityData   security_data_;
    Dfs::CollectionTemplate collection_template_;
    Dfs::FileType           file_type_;
    bool                    is_encrypted_;
    bool                              waits_for_authors_ = false;

    DfsVector() = default;
    std::expected<bool, DfsVectorError>                  persist_row(DbRow& row, bool local, bool check);
    bool                                                 authorized(const DbRow& row);
    bool                                                 verify_signature(const DbRow& row);
    // Asks the network for the authors of the rows that are not known here
    bool                                                 knows_authors(const std::vector<DbRow>& rows);
    std::string                                          row_key(const std::string& key) const;
    std::expected<Dfs::VectorDescriptor, DfsVectorError> load_descriptor();

    bool schema_matches_catalog(const Dfs::DirRow&            catalog,
                                const Dfs::CollectionTemplate& schema,
                                std::string_view               companion = { });
    bool may_replace(const DbRow& existing, const DbRow& row) const;
    [[nodiscard]] bool outranks(const DbRow& existing, const DbRow& row) const;

    std::string legacy_row_hash(const DbRow& row) const;
    std::string original_row_hash(const DbRow& row) const;
    bool        legacy_catalog() const;

    DfsVector(ExtraChain::Core::ExtraChainNode* node,
              const Actor<KeyPrivate>&          actor,
              const ActorId&                    file_actor_id,
              const std::string&                file_id,
              Dfs::DataSecurity                 data_security,
              const Dfs::DataSecurityData&      security_data,
              Dfs::FileType                     file_type = Dfs::FileType::Vector);

public:
    // Returns a negative value when lhs is older, zero when rows are equal,
    // and a positive value when lhs must replace rhs. Equal timestamps use a
    // canonical BLAKE3 digest so delivery order cannot change the final row.
    static int compare_row_revisions(const DbRow& lhs, const DbRow& rhs);

    // static std::expected<DfsVector, DfsVectorError> create(
    //     ExtraChain::Core::ExtraChainNode*              node,
    //     const Actor<KeyPrivate>&     main_actor,
    //     const ActorId&               file_actor_id,
    //     const std::string&           file_id,
    //     const ActorId&               template_actor_id,
    //     const std::string&           template_file_id,
    //     Dfs::DataSecurity            data_security = Dfs::DataSecurity::Public,
    //     const Dfs::DataSecurityData& security_data = Dfs::DataSecurityData());
    static std::expected<DfsVector, DfsVectorError> create(
        ExtraChain::Core::ExtraChainNode* node,
        const Actor<KeyPrivate>&          main_actor,
        const ActorId&                    file_actor_id,
        const std::string&                file_id,
        const Dfs::DfsTemplateVariant&    variant_template,
        Dfs::DataSecurity                 data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData&      security_data = Dfs::DataSecurityData(),
        Dfs::FileType                     file_type     = Dfs::FileType::Vector);

    static std::expected<DfsVector, DfsVectorError> load(
        ExtraChain::Core::ExtraChainNode* node,
        const Actor<KeyPrivate>&          actor,
        const ActorId&                    file_actor_id,
        const std::string&                file_id,
        Dfs::DataSecurity                 data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData&      security_data = Dfs::DataSecurityData(),
        Dfs::FileType                     file_type     = Dfs::FileType::Vector);

    static std::expected<DfsVector, DfsVectorError> load_network(
        ExtraChain::Core::ExtraChainNode* node,
        const Actor<KeyPrivate>&          actor,
        const ActorId&                    file_actor_id,
        const std::string&                file_id,
        Dfs::DataSecurity                 data_security = Dfs::DataSecurity::Public,
        const Dfs::DataSecurityData&      security_data = Dfs::DataSecurityData(),
        Dfs::FileType                     file_type     = Dfs::FileType::Vector);

    std::expected<DbRow, DfsVectorError> read_row(const std::string& primary_data);

    std::expected<std::vector<DbRow>, DfsVectorError> read_rows(
        const std::string& where_statement = "where status = '1'",
        const DbRow&       binds           = { });

    std::expected<Dfs::CollectionTemplate, DfsVectorError> read_template();

    std::expected<Dfs::Packets::DfsVectorContentPackage, DfsVectorError> generate_content_package(
        const std::string& where_statement = "");

    // Template and .vector file with an explicitly empty row set, for answering a request
    // for a vector that has no rows yet. A package without the template is undeliverable:
    // handle_package rejects it before writing anything.
    std::expected<Dfs::Packets::DfsVectorContentPackage, DfsVectorError>
    generate_content_package_empty();

    bool handle_package(const Dfs::Packets::DfsVectorContentPackage& dfs_vector_content);
    // The last package was not taken only because the accounts of the network are still on their way here
    [[nodiscard]] bool waits_for_authors() const noexcept {
        return waits_for_authors_;
    }

    bool                                store_add(DbRow& row, bool as_stored = false);
    std::expected<bool, DfsVectorError> local_add(const DbRow& row, bool check);
    std::optional<DbRow> remove(const std::string& primary_data);

    std::pair<std::string, bool> calculate_hash(const DbRow& row);

    std::optional<std::pair<std::string, std::size_t>> calculate_template_file_hash();

    std::optional<std::pair<std::string, uint64_t>> data_hash_size();
    std::expected<Dfs::VectorIndexRoot, std::string> index_root();

    bool verify(const DbRow& row);

    std::expected<DbRow, DfsVectorError> encrypt_data(const DbRow&                 row,
                                                      const Dfs::DataSecurityData& security_data);

    std::expected<DbRow, DfsVectorError> decrypt_data(const DbRow&                 row,
                                                      const Dfs::DataSecurityData& security_data);
};
