#pragma once

#include "chain/actor.h"
#include "dfs/dfs_utils.h"

namespace Dfs {
    struct CatalogUpdate {
        std::optional<DirRow> previous;
        DirRow                current;
        bool                  changed = false;
    };

    bool   valid_catalog_metadata(const DirRow &row, const Actor<KeyPublic> &signer);
    DirRow catalog_tombstone(const ActorId     &owner,
                             const std::string &file_id,
                             std::uint64_t      revision,
                             const Signature   &signature);
    std::expected<CatalogUpdate, std::string> store_catalog_metadata(const std::shared_ptr<DbConnector> &database,
                                                                     const DirRow                       &row,
                                                                     const Actor<KeyPublic>             &signer,
                                                                     bool local_payload = false);
    // A row of the old network, accepted with its owner's original signature. One this node holds stays as it is
    std::expected<CatalogUpdate, std::string> store_legacy_catalog_row(
        const std::shared_ptr<DbConnector> &database,
        const DirRow                       &row,
        const Actor<KeyPublic>             &owner);

    // Rows stored under one transaction: a page of a first sync costs one commit, not one per row
    class CatalogTransaction {
    public:
        explicit CatalogTransaction(std::shared_ptr<DbConnector> database);
        ~CatalogTransaction();
        CatalogTransaction(const CatalogTransaction &)            = delete;
        CatalogTransaction &operator=(const CatalogTransaction &) = delete;

        std::expected<CatalogUpdate, std::string> store(const DirRow           &row,
                                                        const Actor<KeyPublic> &signer,
                                                        bool                    local_payload = false);
        std::expected<CatalogUpdate, std::string> store_legacy(const DirRow           &row,
                                                               const Actor<KeyPublic> &owner,
                                                               const Actor<KeyPublic> *writer = nullptr);
        // Nothing stored stays until this succeeds; a failed write fails the whole transaction
        bool commit();

    private:
        bool begin();

        std::shared_ptr<DbConnector>           database_;
        std::unique_lock<std::recursive_mutex> lock_;
        std::shared_ptr<DbConnector>           connection_;
        bool                                   active_ = false;
        bool                                   failed_ = false;
    };
} // namespace Dfs
