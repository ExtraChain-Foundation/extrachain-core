#pragma once

#include "dfs/dfs_utils.h"

#include <functional>

namespace Dfs {
    inline constexpr std::size_t CatalogPageRows   = 128;
    inline constexpr std::size_t CatalogOwnerLimit = 4096;
    // Two nodes with equal catalogs exchange one hash. When it differs they compare the hashes of the groups, and
    // then the digests of the owners of the groups that differ
    inline constexpr std::size_t CatalogGroups     = 256;
    inline constexpr std::size_t CatalogPageBytes  = 4 * 1024 * 1024;
    inline constexpr std::size_t HeldVectorLimit   = 256;

    struct CatalogRowsRequest {
        std::vector<ActorId> owners;
        FileLink             after;
    };
    BOOST_DESCRIBE_STRUCT(CatalogRowsRequest, (), (owners, after))

    struct CatalogRowsPage {
        std::vector<DirRow>     rows;
        std::optional<FileLink> next;
    };
    BOOST_DESCRIBE_STRUCT(CatalogRowsPage, (), (rows, next))

    bool valid_catalog_request(const CatalogRowsRequest &request);
    bool valid_catalog_page(const CatalogRowsPage &page, const CatalogRowsRequest &request);
    // Rows of the old network are left out, unless `legacy` is given: it keeps a row as its owner signed it
    // and refuses one whose signature does not hold, so a refused row neither travels nor breaks a page
    std::expected<CatalogRowsPage, std::string> read_catalog_page(
        const std::shared_ptr<DbConnector>   &database,
        const CatalogRowsRequest             &request,
        const std::function<bool(DirRow &)> &legacy = { });
} // namespace Dfs
