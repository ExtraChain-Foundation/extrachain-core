#include "dfs/catalog_metadata.h"

#include "dfs/legacy_catalog.h"
#include "utils/exc_utils_base64.h"

#include <limits>

namespace {
    bool digest(std::string_view value) {
        return value.size() == 64 && std::ranges::all_of(value, [](char c) {
                   return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
               });
    }

    bool mutable_vector(const Dfs::DirRow &row) {
        return row.type == Dfs::FileType::Vector || row.type == Dfs::FileType::Dictionary;
    }

    // JSON carries only UTF-8, and one row it cannot read back stopped the sync of the whole catalog
    bool valid_catalog_text(const Dfs::DirRow &row) {
        return Utils::is_utf8(row.name) && Utils::is_utf8(row.folder.value_or(""))
               && (row.type != Dfs::FileType::Folder || row.hash.empty() || digest(row.hash));
    }

    // The fields every live row carries, whatever its revision says
    bool valid_catalog_fields(const Dfs::DirRow &row) {
        const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        return valid_catalog_text(row) && !row.owner_id.is_zero() && digest(row.file_id) && !row.actor_id.is_zero()
               && !row.name.empty() && row.name.size() <= 4096
               && (!row.folder.has_value() || row.folder.value().size() <= 4096)
               && (!row.prev_file_id.has_value() || row.prev_file_id.value().empty()
                   || digest(row.prev_file_id.value()))
               && (row.type == Dfs::FileType::File || row.type == Dfs::FileType::Folder
                   || row.type == Dfs::FileType::Collection || row.type == Dfs::FileType::Vector
                   || row.type == Dfs::FileType::Dictionary)
               && row.size <= maximum && row.created <= maximum && row.last_modified <= maximum
               && (row.type == Dfs::FileType::Folder || digest(row.hash)) && row.sign.size() == crypto_sign_BYTES;
    }

    bool write_catalog_row(DbConnector &transaction, const Dfs::DirRow &row) {
        auto fields = Utils::to_dbrow(row);
        if (!row.prev_file_id.has_value() || row.prev_file_id.value().empty()) {
            fields.erase("prev_file_id");
        }
        std::string columns, values, updates;
        for (const auto &[name, value] : fields) {
            if (!columns.empty()) {
                columns += ',';
                values += ',';
            }
            columns += '"' + name + '"';
            values += ':' + name;
            if (name != "owner_id" && name != "file_id") {
                if (!updates.empty()) {
                    updates += ',';
                }
                updates += '"' + name + "\"=excluded.\"" + name + '"';
            }
        }
        if (!fields.contains("prev_file_id")) {
            updates += ",prev_file_id=excluded.prev_file_id";
        }
        return transaction.query("INSERT INTO ActorsFiles(" + columns + ") VALUES(" + values
                                     + ") ON CONFLICT(owner_id,file_id) DO UPDATE SET " + updates,
                                 Dfs::Tables::DirsFile::TableNameActorsFiles,
                                 fields);
    }
} // namespace

bool Dfs::valid_catalog_metadata(const DirRow &row, const Actor<KeyPublic> &signer) {
    const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (row.owner_id.is_zero() || !digest(row.file_id) || row.metadata_revision == 0
        || row.metadata_revision > maximum || row.sign.size() != crypto_sign_BYTES) {
        return false;
    }
    if (row.state == FileState::Removed) {
        if (signer.id() != row.owner_id) {
            return false;
        }
    } else {
        const bool invite = row.type == FileType::File && row.encryption && row.folder == ":DApp:Chat:Invite"
                            && row.size <= 1024 * 1024;
        if (row.actor_id.is_zero() || (signer.id() != row.owner_id && !(invite && signer.id() == row.actor_id))
            || !valid_catalog_text(row) || row.name.empty() || row.name.size() > 4096
            || (row.folder.has_value() && row.folder.value().size() > 4096)
            || (row.prev_file_id.has_value() && !row.prev_file_id.value().empty()
                && !digest(row.prev_file_id.value()))
            || (row.type != FileType::File && row.type != FileType::Folder && row.type != FileType::Collection
                && row.type != FileType::Vector && row.type != FileType::Dictionary)
            || row.size > maximum || row.created > maximum || row.last_modified > maximum
            || (row.type != FileType::Folder && !digest(row.hash))
            || (mutable_vector(row) ? !digest(row.template_hash) : !row.template_hash.empty())
            || (row.state != FileState::Known && row.state != FileState::Ready && row.state != FileState::Partial
                && row.state != FileState::Processing)) {
            return false;
        }
    }
    const auto verified = signer.key().verify(row.calculate_hash(row.owner_id), row.sign);
    return verified.has_value() && verified.value();
}

Dfs::DirRow Dfs::catalog_tombstone(const ActorId     &owner,
                                   const std::string &file_id,
                                   std::uint64_t      revision,
                                   const Signature   &signature) {
    DirRow row { };
    row.owner_id          = owner;
    row.actor_id          = owner;
    row.file_id           = file_id;
    row.metadata_revision = revision;
    row.last_modified     = revision;
    row.state             = FileState::Removed;
    row.sign              = signature;
    return row;
}

Dfs::CatalogTransaction::CatalogTransaction(std::shared_ptr<DbConnector> database)
    : database_(std::move(database)) { }

Dfs::CatalogTransaction::~CatalogTransaction() {
    if (active_) {
        connection_->query("ROLLBACK");
    }
}

bool Dfs::CatalogTransaction::begin() {
    if (failed_) {
        return false;
    }
    if (active_) {
        return true;
    }
    // Serialize catalog writers before SQLite's busy timeout starts. Keep the
    // separate connection so the transaction cannot include shared-connection work.
    lock_       = database_->transaction_lock();
    connection_ = std::make_shared<DbConnector>(database_->file());
    active_     = connection_->open(false) && connection_->query("BEGIN IMMEDIATE");
    failed_     = !active_;
    return active_;
}

bool Dfs::CatalogTransaction::commit() {
    if (failed_) {
        return false;
    }
    if (!active_) {
        return true;
    }
    if (!connection_->query("COMMIT")) {
        failed_ = true;
        return false;
    }
    // Other catalog writers wait on this lock: what follows a commit must not hold it
    active_ = false;
    connection_.reset();
    lock_.unlock();
    return true;
}

std::expected<Dfs::CatalogUpdate, std::string> Dfs::CatalogTransaction::store(const DirRow           &received,
                                                                             const Actor<KeyPublic> &signer,
                                                                             bool local_payload) {
    if (!valid_catalog_metadata(received, signer)) {
        return std::unexpected("Invalid catalog signature or fields");
    }
    auto row =
        received.state == FileState::Removed
            ? catalog_tombstone(received.owner_id, received.file_id, received.metadata_revision, received.sign)
            : received;
    if (!begin()) {
        return std::unexpected("Catalog transaction unavailable");
    }
    const auto    found = Tables::DirsFile::ActorSpace::get_dir_row(connection_, row.owner_id, row.file_id);
    CatalogUpdate result { found.has_value() ? std::optional(found.value()) : std::nullopt, row, false };
    if (found.has_value()) {
        const auto &previous = found.value();
        // An invite is signed by its author: it makes a new file or renews that author's own one, and takes the
        // place of nothing else. The rows of the old network have no revision and lost their owner this way
        if (signer.id() != row.owner_id && previous.actor_id != signer.id()) {
            return std::unexpected("Another account holds this file");
        }
        // Deletion is terminal for this file ID. Replaying its valid signature
        // cannot resurrect the entry or repeat a state change.
        if (previous.state == FileState::Removed && previous.metadata_revision != 0
            && (row.state != FileState::Removed || row.metadata_revision <= previous.metadata_revision)) {
            result.current = previous;
            return result;
        }
        if (row.state != FileState::Removed && previous.metadata_revision != 0) {
            if (row.actor_id != previous.actor_id || row.type != previous.type
                || row.encryption != previous.encryption || row.template_hash != previous.template_hash
                || row.created != previous.created) {
                return std::unexpected("Immutable catalog identity differs");
            }
            if (row.metadata_revision < previous.metadata_revision
                || (row.metadata_revision == previous.metadata_revision
                    && row.calculate_hash(row.owner_id) <= previous.calculate_hash(previous.owner_id))) {
                result.current = previous;
                return result;
            }
        }
        if (row.state != FileState::Removed && mutable_vector(row) && previous.state == FileState::Ready) {
            row.hash          = previous.hash;
            row.size          = previous.size;
            row.last_modified = previous.last_modified;
            row.state         = FileState::Ready;
        } else if (row.state != FileState::Removed) {
            row.state =
                (local_payload || row.type == FileType::Folder
                 || (previous.state == FileState::Ready && row.hash == previous.hash && row.size == previous.size))
                    ? FileState::Ready
                    : FileState::Known;
        }
    } else if (row.state != FileState::Removed) {
        row.state = local_payload || row.type == FileType::Folder ? FileState::Ready : FileState::Known;
    }
    if (!write_catalog_row(*connection_, row)) {
        failed_ = true;
        return std::unexpected("Catalog update failed");
    }
    result.current = std::move(row);
    result.changed = true;
    return result;
}

std::expected<Dfs::CatalogUpdate, std::string> Dfs::CatalogTransaction::store_legacy(
    const DirRow           &received,
    const Actor<KeyPublic> &owner,
    const Actor<KeyPublic> *writer) {
    if (!valid_catalog_fields(received)) {
        return std::unexpected("Invalid legacy catalog fields");
    }
    auto row = legacy_signed_row(received, owner, { }, std::nullopt, writer);
    if (!row.has_value()) {
        return std::unexpected("Invalid legacy catalog signature");
    }
    if (!begin()) {
        return std::unexpected("Catalog transaction unavailable");
    }
    // A row from the old network never changes: the copy this node holds, and its local state, stay. Only a
    // copy whose hash the rows replaced takes back the hash its owner signed, so it is served and counted again.
    // The original format signed no hash, so there is none to take back
    const auto found =
        Tables::DirsFile::ActorSpace::get_dir_row(connection_, row.value().owner_id, row.value().file_id);
    if (found.has_value()) {
        auto       current  = found.value();
        const auto verified = owner.key().verify(current.calculate_legacy_hash(owner.id()), current.sign);
        if (!legacy_catalog_row(current) || current.sign != row.value().sign
            || (verified.has_value() && verified.value()) || legacy_original_row(row.value(), owner)) {
            return CatalogUpdate { found.value(), found.value(), false };
        }
        current.hash = row.value().hash;
        if (!write_catalog_row(*connection_, current)) {
            failed_ = true;
            return std::unexpected("Catalog update failed");
        }
        return CatalogUpdate { found.value(), std::move(current), false };
    }
    row.value().state = row.value().type == FileType::Folder ? FileState::Ready : FileState::Known;
    if (!write_catalog_row(*connection_, row.value())) {
        failed_ = true;
        return std::unexpected("Catalog update failed");
    }
    return CatalogUpdate { std::nullopt, std::move(row.value()), true };
}

std::expected<Dfs::CatalogUpdate, std::string> Dfs::store_catalog_metadata(
    const std::shared_ptr<DbConnector> &database,
    const DirRow                       &received,
    const Actor<KeyPublic>             &signer,
    bool                                local_payload) {
    CatalogTransaction transaction(database);
    auto               result = transaction.store(received, signer, local_payload);
    if (result.has_value() && !transaction.commit()) {
        return std::unexpected("Catalog update failed");
    }
    return result;
}

std::expected<Dfs::CatalogUpdate, std::string> Dfs::store_legacy_catalog_row(
    const std::shared_ptr<DbConnector> &database,
    const DirRow                       &received,
    const Actor<KeyPublic>             &owner) {
    CatalogTransaction transaction(database);
    auto               result = transaction.store_legacy(received, owner);
    if (result.has_value() && !transaction.commit()) {
        return std::unexpected("Catalog update failed");
    }
    return result;
}
