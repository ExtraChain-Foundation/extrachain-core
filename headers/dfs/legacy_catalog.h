#pragma once

#include "dfs/dfs_utils.h"
#include "utils/hash.h"

#include <string_view>

namespace Dfs {
    // Outgoing update metadata only. Current catalog admission never uses this format.
    struct LegacyFileRow {
        ActorId                    actor_id;
        ActorId                    owner_id;
        std::string                file_id;
        std::optional<std::string> prev_file_id;
        std::string                hash;
        std::optional<std::string> folder;
        std::string                name;
        std::size_t                size          = 0;
        std::uint64_t              created       = 0;
        std::uint64_t              last_modified = 0;
        FileType                   type          = FileType::File;
        bool                       encryption    = false;
        FileState                  state         = FileState::Known;
        Signature                  sign { };
    };
    BOOST_DESCRIBE_STRUCT(LegacyFileRow,
                          (),
                          (actor_id,
                           owner_id,
                           file_id,
                           prev_file_id,
                           hash,
                           folder,
                           name,
                           size,
                           created,
                           last_modified,
                           type,
                           encryption,
                           state,
                           sign))

    // A catalog row from before the metadata revisions: the old network wrote no other kind
    inline bool legacy_catalog_row(const DirRow &row) {
        return row.metadata_revision == 0 && row.template_hash.empty() && row.state != FileState::Removed;
    }

    // The dictionary template as the old network serialized it, before the write policy existed
    inline const std::string &legacy_dictionary_template() {
        static const std::string json = R"({"name":"Dictionary",)"
                                        R"("fields":[{"name":"value","type":6,"required":true}],)"
                                        R"("primary":{"name":"id","type":5,"required":true,"unique":true}})";
        return json;
    }

    // The size the old network gave a vector as it created it: the names of its table and of its columns
    inline std::size_t legacy_created_size(const std::vector<std::string> &columns) {
        std::size_t size = std::string_view("Vector").size();
        for (const auto &column : columns)
            size += column.size();
        return size;
    }

    // Before 23.04.2025 the owner signed who created a file, its names, size and times, but not its content
    // hash, and no dictionary existed yet. Such a row only stands in its creator's own space
    inline bool legacy_original_row(const DirRow &row, const Actor<KeyPublic> &owner) {
        if (!legacy_catalog_row(row) || row.owner_id != owner.id() || row.actor_id != owner.id()
            || (row.type != FileType::File && row.type != FileType::Vector))
            return false;
        const auto verified = owner.key().verify(row.calculate_original_hash(), row.sign);
        return verified.has_value() && verified.value();
    }

    // A vector's row was signed as the vector was created, without a row in it: its size was the size of its
    // names and its last change was its creation. This returns the row as signed then, or nothing
    inline std::optional<DirRow> legacy_original_vector(DirRow                  row,
                                                        const Actor<KeyPublic> &owner,
                                                        std::size_t             created_size) {
        if (row.type != FileType::Vector)
            return std::nullopt;
        row.size          = created_size;
        row.last_modified = row.created;
        return legacy_original_row(row, owner) ? std::optional<DirRow>(std::move(row)) : std::nullopt;
    }

    // The old network signed a vector's row with the hash of its template, then every node wrote the hash of
    // its rows there and kept the signature. The owner's signature still says who created the vector and with
    // what template: this returns the row as the owner signed it, or nothing. created_size is the size of the
    // names of the vector this node holds, for a row of the original format
    // An account that wrote a file into the space of another one signed its row itself: `writer` is that account
    inline std::optional<DirRow> legacy_signed_row(DirRow                     row,
                                                   const Actor<KeyPublic>    &owner,
                                                   std::string_view           template_text = { },
                                                   std::optional<std::size_t> created_size  = std::nullopt,
                                                   const Actor<KeyPublic>    *writer        = nullptr) {
        if (!legacy_catalog_row(row) || row.owner_id != owner.id())
            return std::nullopt;
        const auto signed_by = [&](const Actor<KeyPublic> &signer, const DirRow &candidate) {
            const auto hash     = candidate.calculate_legacy_hash(owner.id());
            const auto verified = signer.key().verify(hash, candidate.sign);
            return verified.has_value() && verified.value();
        };
        const auto signed_by_owner = [&](const DirRow &candidate) {
            return signed_by(owner, candidate);
        };
        if (signed_by_owner(row))
            return row;
        // The old network let any account write into another's space, and its nodes keep such rows: new clients
        // never got them
        if (writer != nullptr && row.actor_id != row.owner_id && writer->id() == row.actor_id
            && signed_by(*writer, row))
            return row;
        auto original = legacy_original_row(row, owner) ? std::optional<DirRow>(row) : std::nullopt;
        if (!original.has_value() && created_size.has_value())
            original = legacy_original_vector(row, owner, created_size.value());
        if (original.has_value()) {
            // A vector's hash was never signed then: every node sends the hash of its template, as later
            if (original.value().type == FileType::Vector && !template_text.empty())
                original.value().hash = Utils::calculate_hash(std::string(template_text));
            return original;
        }
        if (row.type == FileType::Dictionary)
            row.hash = Utils::calculate_hash(legacy_dictionary_template());
        else if (row.type == FileType::Vector && !template_text.empty())
            row.hash = Utils::calculate_hash(std::string(template_text));
        else
            return std::nullopt;
        return signed_by_owner(row) ? std::optional<DirRow>(std::move(row)) : std::nullopt;
    }

    // Whether the owner created this vector of the old network with exactly this template
    inline bool legacy_template_signed(DirRow row, const Actor<KeyPublic> &owner, std::string_view template_text) {
        if (!legacy_catalog_row(row) || row.owner_id != owner.id() || row.type != FileType::Vector
            || template_text.empty())
            return false;
        row.hash            = Utils::calculate_hash(std::string(template_text));
        const auto verified = owner.key().verify(row.calculate_legacy_hash(owner.id()), row.sign);
        return verified.has_value() && verified.value();
    }

    // A public file, vector or dictionary of the old network, as its clients store it: the row was never rewritten
    inline std::optional<LegacyFileRow> legacy_public_row(const DirRow &row) {
        if (!legacy_catalog_row(row) || row.actor_id != row.owner_id || row.encryption || row.hash.empty()
            || row.state != FileState::Ready
            || (row.type != FileType::File && row.type != FileType::Vector && row.type != FileType::Dictionary))
            return std::nullopt;
        return LegacyFileRow { row.actor_id, row.owner_id,   row.file_id, row.prev_file_id, row.hash,
                               row.folder,   row.name,       row.size,    row.created,      row.last_modified,
                               row.type,     row.encryption, row.state,   row.sign };
    }

    inline std::optional<LegacyFileRow> legacy_public_vector(const DirRow &row) {
        if (row.type != FileType::Vector && row.type != FileType::Dictionary)
            return std::nullopt;
        return legacy_public_row(row);
    }

    // The only vector an old client writes to: the public user names, where its messenger stops until one is set
    inline bool legacy_writable_vector(const DirRow &row) {
        return row.type == FileType::Vector && row.folder == Basic::TEMPLATE_VECTOR && row.name == "Usernames"
               && legacy_public_row(row).has_value();
    }

    inline std::optional<LegacyFileRow> legacy_public_file(const DirRow &row, const Actor<KeyPrivate> &owner) {
        if (row.owner_id != owner.id() || row.actor_id != owner.id() || row.type != FileType::File
            || row.encryption || row.state != FileState::Ready || row.metadata_revision == 0)
            return std::nullopt;
        const auto verified = owner.key().verify(row.calculate_hash(owner.id()), row.sign);
        if (!verified.has_value() || !verified.value())
            return std::nullopt;
        const auto signature = owner.key().sign(row.calculate_legacy_hash(owner.id()));
        if (!signature.has_value())
            return std::nullopt;
        return LegacyFileRow { row.actor_id, row.owner_id,   row.file_id, row.prev_file_id, row.hash,
                               row.folder,   row.name,       row.size,    row.created,      row.last_modified,
                               row.type,     row.encryption, row.state,   signature.value() };
    }
} // namespace Dfs
