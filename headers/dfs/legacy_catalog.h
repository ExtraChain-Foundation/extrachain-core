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

    // The old network signed a vector's row with the hash of its template, then every node wrote the hash of
    // its rows there and kept the signature. The owner's signature still says who created the vector and with
    // what template: this returns the row as the owner signed it, or nothing
    inline std::optional<DirRow> legacy_signed_row(DirRow                  row,
                                                   const Actor<KeyPublic> &owner,
                                                   std::string_view        template_text = { }) {
        if (!legacy_catalog_row(row) || row.owner_id != owner.id())
            return std::nullopt;
        const auto signed_by_owner = [&](const DirRow &candidate) {
            const auto hash     = candidate.calculate_legacy_hash(owner.id());
            const auto verified = owner.key().verify(hash, candidate.sign);
            return verified.has_value() && verified.value();
        };
        if (signed_by_owner(row))
            return row;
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

    // A public vector or dictionary the old network created, as its clients store it: the row was never rewritten
    inline std::optional<LegacyFileRow> legacy_public_vector(const DirRow &row) {
        if (!legacy_catalog_row(row) || row.actor_id != row.owner_id || row.encryption || row.hash.empty()
            || row.state != FileState::Ready || (row.type != FileType::Vector && row.type != FileType::Dictionary))
            return std::nullopt;
        return LegacyFileRow { row.actor_id, row.owner_id,   row.file_id, row.prev_file_id, row.hash,
                               row.folder,   row.name,       row.size,    row.created,      row.last_modified,
                               row.type,     row.encryption, row.state,   row.sign };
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
