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

#include <string>
#include <chrono>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

#include "chain/actor_id.h"
#include "dfs/dfs_utils.h"
#include "dfs/catalog_sync.h"

namespace ExtraChain::Core {
    class ExtraChainNode;
}
class LoadManager;
class Responder;

enum class DirsError {
    FileSystemError,
    ParseError,
    DownloadManagerError
};

class DirsManager {
public:
    DirsManager(ExtraChain::Core::ExtraChainNode* node);
    ~DirsManager();

    void        stop();
    void        temp_sync_all(const std::string &identifier);
    std::shared_ptr<const std::atomic_bool> temp_sync_actors(const std::string          &identifier,
                                                             const std::vector<ActorId> &actors);
    std::string                             request_catalog_rows(const Dfs::CatalogRowsRequest    &request,
                                                                 const Responder                  &target,
                                                                 std::shared_ptr<std::atomic_bool> answered = {});
    std::string                             request_catalog_digest(const std::vector<ActorId>       &allowed,
                                                                   const Responder                  &target,
                                                                   std::shared_ptr<std::atomic_bool> answered = {});
    void        network_request_catalog_rows(const Dfs::CatalogRowsRequest &request, const Responder &responder);
    void        network_response_dir_rows(std::string_view data, const Responder &responder);
    void        network_request_legacy_files(const std::vector<ActorId> &owners, const Responder &responder);

    std::shared_ptr<DbConnector> get_db_instance();

    // Content-based catalog sync (#75). Storage thread only.
    using CatalogDigests = std::vector<Dfs::Packets::CatalogDigest>;
    // `rows` gets the same digests without the contents of vectors
    CatalogDigests catalog_digests(const std::vector<ActorId> &only    = {},
                                   bool                        bounded = true,
                                   CatalogDigests             *rows    = nullptr);
    // The digests of the whole catalog, shared by all requests: each used to read every row and open every
    // vector, which took a fifth of a second for one client
    std::shared_ptr<const CatalogDigests> current_digests(bool contents = true);
    std::shared_ptr<const std::atomic_bool> sync_digest(const std::string          &identifier,
                                                        const std::vector<ActorId> &allowed);
    void network_request_digest(const Dfs::Packets::CatalogDigestRequest& request, const Responder& responder);
    void network_response_digest(std::string_view data, const Responder &responder);
    // A node that does not keep every vector names those that it holds: all of them to a new peer, then a few in
    // each round. False when the pair compares contents in the digests, or the peer does the naming
    bool                                  sync_held_vectors(const std::string &identifier, bool all);
    std::vector<Dfs::Packets::HeldVector> held_vectors(const std::string &peer, bool all);
    std::string request_held_vectors(const std::vector<Dfs::Packets::HeldVector> &vectors,
                                     const Responder                             &target);
    void        network_request_held_vectors(std::string_view data, const Responder &responder);
    void        network_response_held_vectors(std::string_view data, const Responder &responder);

private:
    void old_dfs_to_new_dfs_converter();
    void                 merge_catalog_rows(const std::vector<Dfs::DirRow> &rows, const Responder &responder);
    std::vector<ActorId> bounded_scope(const std::string &peer, const std::vector<ActorId> &owners);
    std::string          request_group_digests(const std::vector<ActorId>     &allowed,
                                               const std::vector<std::string> &remote,
                                               const Responder                &target);
    // Asks the peer for the vectors whose content differs, and returns them with the hashes that this node has
    std::optional<std::vector<Dfs::Packets::HeldVector>> compare_held_vectors(std::string_view   data,
                                                                              const std::string &peer);
    struct CatalogWork;
    std::shared_ptr<CatalogWork> work_;

    std::shared_ptr<DbConnector> db_;

    std::mutex                              digest_cache_mutex_;
    struct DigestSets {
        CatalogDigests contents;
        CatalogDigests rows;
    };
    std::shared_ptr<const DigestSets>       digest_cache_;
    std::pair<std::uint64_t, std::uint64_t> digest_cache_changes_;
    std::chrono::steady_clock::time_point   digest_cache_at_;
    // The time that the digests may still take while the catalog keeps changing
    std::chrono::duration<double>         digest_allowance_ { 0 };
    std::chrono::steady_clock::time_point digest_allowance_at_;

    // Rows of the old network as their owners signed them; a row without the hash is refused
    bool legacy_row(Dfs::DirRow &row);
    struct LegacySignature {
        Signature                  sign;
        std::optional<std::string> hash;
        std::optional<std::size_t> created_size;
        // The hashes of a row whose vector is not here yet: it waits for the vector or its template
        std::optional<std::string> unsettled;
    };
    std::mutex                                                     legacy_mutex_;
    std::map<std::pair<ActorId, std::string>, LegacySignature> legacy_signed_;
    ExtraChain::Core::ExtraChainNode* node;
};
