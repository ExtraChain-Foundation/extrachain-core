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

#include <source_location>
#include <memory>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <vector>
#include <optional>

#include "utils/bignumber.h"
#include "chain/transaction.h"
#include "contracts/contract_types.h"
#include "utils/exc_utils.h"

namespace ExtraChain::Core {
    class ExtraChainNode;
}
class Dag;
struct Section;
class DbConnector;

// Cache configuration constants
constexpr int CACHE_LAG_SECTIONS = 15; // Safe lag between current section and persistent cache

using Balances = std::map<std::pair<ActorId, TokenId>, BigNumberFloat>;

// ROCC minted at or after this time (2025-03-31 22:00:00 UTC) stays frozen: the receiver cannot
// spend it. The chain keeps the frozen amount as the balance of the receiver in the frozen token,
// so it comes from the history of each node and the account state root covers it.
constexpr std::uint64_t FrozenMintSince = 1'743'458'400'000;
// The balance key of the frozen ROCC. It is not a token: no transaction can move it.
const TokenId& frozen_mint_token();

struct CacheResult {
    bool      result;
    SectionId from;
    SectionId to;
};
BOOST_DESCRIBE_STRUCT(CacheResult, (), (result, from, to))

struct StateTransitionViolation {
    SectionId   section;
    std::string transaction_hash;
};

/**
 * @brief DagCache - Manages caching of actor balances for chain
 *
 * This class handles database caching of actor balances
 * to accelerate balance calculations and support light mode.
 */

class DagCache {
public:
    /**
     * @brief Construct a new DagCache object
     *
     * @param node The ExtraChainNode reference
     */
    DagCache(ExtraChain::Core::ExtraChainNode* node, Dag* dag);

    /**
     * @brief Destroy the DagCache object
     */
    ~DagCache();

    /**
     * @brief Get the current section id of the cache
     *
     * @return BigNumber The section id
     */
    BigNumber section() const;

    /**
     * @brief Read all cached balances from the database
     *
     * Retrieves all actor-token balances stored in the cache database.
     * Returns an empty map if database initialization fails.
     *
     * @return Balances Map of actor-token pairs to their balances
     */
    std::pair<SectionId, Balances>                read_cached_balances();
    std::optional<std::pair<SectionId, Balances>> read_cached_balances(
        const std::vector<std::pair<ActorId, TokenId>>& actor_token_pairs);

    std::optional<Balances> get_cached_balances_for_actors(const std::vector<ActorId>& actor_ids);

    /**
     * @brief Write all balances to the cache database
     *
     * Stores multiple actor-token balances in the database.
     * Zero balances are removed from the database to save space.
     * Uses a database transaction for efficiency when writing multiple entries.
     * The balances and their section are committed as one snapshot.
     * @param balances Map of actor-token pairs to their balances
     * @param section_id Section represented by the snapshot
     */
    bool write_cached_balances(const Balances& balances, const SectionId& section_id);

    /**
     * @brief Read the balance for a specific actor-token pair from cache
     *
     * @param actor_id The actor id
     * @param token_id The token id
     * @return BigNumberFloat The balance
     */
    BigNumberFloat read_cached_balance(const ActorId& actor_id, const TokenId& token_id);

    /**
     * @brief Calculate balances for actors using cache
     *
     * This method calculates balances for specified actors by:
     * 1. First checking if there's a valid cache available
     * 2. If cache exists, using it as the starting point
     * 3. If no cache exists:
     *    - In light mode: request from network and return empty balances
     *    - In full mode: recalculate cache up to a safe section (with lag)
     * 4. Processing all transactions from the cached section to the current section
     *      * The method respects the cache lag settings, ensuring consistency between
     * cache updates and balance calculations.
     *
     * @param actor_ids Vector of actor ids to calculate balances for
     * @param current_section Current section of the chain
     * @param first_saved_section First saved section of the chain
     * @param read_section_callback Function to read a section
     * @return std::map<ActorId, BigNumberFloat> Map of actor balances
     */
    Balances calculate_balances(const std::vector<ActorId>& actor_ids,
                                const SectionId&            current_section,
                                const SectionId&            first_saved_section,
                                std::optional<SectionId>    to_section = std::nullopt);

    // The balances of every account that has any, known to this node or not: two nodes with different lists of
    // accounts answer the same
    Balances calculate_every_balance(const SectionId&         current_section,
                                     const SectionId&         first_saved_section,
                                     std::optional<SectionId> to_section);

    // Derived live view. It avoids reading the mutable section tail for each
    // transaction from an active actor.
    void apply_live_transaction(const Transaction& transaction);
    void apply_live_transactions(const std::vector<Transaction>& transactions);
    void apply_transaction_delta(const Transaction& transaction, Balances& balances);
    void invalidate_live_balances();

    /**
     * @brief Calculate the genesis section id for caching
     *
     * @param section_id Current section id
     * @return BigNumber Genesis section id (multiple of CONSTRUCT_GENESIS_EVERY_BLOCKS)
     */
    BigNumber calculate_genesis_section(const SectionId& section_id) const;

    /**
     * @brief Check and update cache to latest safe section
     *
     *      * This method determines if the cache should be updated based on the current section
     * and the cache lag settings. The cache is only updated when:
     * 1. The current section is at least CACHE_LAG_SECTIONS ahead of the last cached section
     * 2. The safe section (current - lag) maps to a genesis section that's ahead of our cached section
     * 3. The distance between the current cached section and the new safe section is sufficient
     *      * This prevents frequent cache updates and ensures we only cache "mature" sections
     * that are unlikely to change.
     *
     * @param current_section Current section of the chain
     * @return true If cache was updated
     * @return false If no update was needed or update failed
     */
    CacheResult check_and_update_cache(const SectionId& current_section);

    void check_and_update_cache_thread(const SectionId& current_section);

    std::optional<StateTransitionViolation> validate_state_to(const SectionId& current_section);

    /**
     * @brief Update cache to a specific genesis section
     *
     * @param genesis_section The genesis section to update to
     * @param current_section Current section of the chain
     * @param first_saved_section First saved section in the chain
     * @param read_section_callback Function to read sections
     * @return true If update was successful
     * @return false If update failed
     */
    std::pair<bool, SectionId> update_to_genesis_section(
        const SectionId&                                        genesis_section,
        const SectionId&                                        current_section,
        const SectionId&                                        first_saved_section,
        std::function<std::optional<Section>(const SectionId&)> read_section_callback);

    /**
     * @brief Initialize database connection
     *
     * @return true If initialization was successful
     * @return false If initialization failed
     */
    bool init_db();

    /**
     * @brief Reset the database connection
     */
    // The caller's line goes to the log: a validator that lost its cache froze on the sum that followed
    bool reset_db(std::source_location caller = std::source_location::current());

    // The state at the section that this chain begins with, for a node without the sections before it. There are
    // no contracts and no imported tokens in it
    bool adopt_base(const Balances& balances, const SectionId& section_id);
    bool restore_base();

    // NOTE: per-actor transaction index (write_index/read_index/has_section/...) used
    // to live here on top of its own Index.db. It was slow on first pass and is being
    // rebuilt as ChainIndex (Phase 14) with proper batching/prepared statements and
    // compound indexes. Nothing here now — callers should use ChainIndex.

    void                                       index_contract_transaction(const Transaction& transaction);
    /// Indexes the contract transactions in one database transaction. The order is the
    /// execution order. Do not call this inside another database transaction.
    void index_contract_transactions(const std::vector<const Transaction*>& ordered);
    ExtraChain::Contracts::ContractCatalogPage list_contracts(
        const ExtraChain::Contracts::ContractCatalogFilter& filter = {});

    // Token migration plans the cache pass has indexed, and the section it has covered.
    // Empty when the index has not covered the history yet.
    struct IndexedTokenMigration {
        SectionId   section;
        std::string transaction_hash;
        std::string plan;
    };
    std::optional<std::pair<std::vector<IndexedTokenMigration>, SectionId>> indexed_token_migrations();

    // A legacy token whose balances a contract imported keeps its token id. Its contract
    // effects are booked under that id, so balance reads and the state commitment see one
    // token before and after the import.
    struct TokenImport {
        TokenId       token_id;
        ActorId       contract_id;
        ActorId       owner_id;
        std::string   kind;
        std::string   language;
        std::string   transaction_hash;
        SectionId     section;
        std::uint32_t decimals = 0;
    };
    std::optional<TokenImport> token_import(const TokenId& token_id);
    std::optional<TokenImport> contract_import(const ActorId& contract_id);
    std::vector<TokenImport>   token_imports();

    // Non-native tokens of the legacy history: the largest number of decimal places their
    // amounts use and, when one exists, the InitContract transaction that created them.
    struct LegacyTokenRecord {
        TokenId                    token_id;
        std::uint32_t              decimals = 0;
        std::optional<ActorId>     owner_id;
        std::optional<std::string> meta;
        BigNumberFloat             count;
        std::optional<SectionId>   section;
        std::optional<std::string> transaction_hash;
    };
    // Records the cache pass has indexed, and the section it has covered.
    std::optional<std::pair<std::vector<LegacyTokenRecord>, SectionId>> indexed_legacy_tokens();
    // Returns the token whose record changed.
    static std::optional<TokenId> index_legacy_transaction(const Transaction&                    transaction,
                                                           std::map<TokenId, LegacyTokenRecord>& records);
    static std::uint32_t          decimal_places(const BigNumberFloat& amount);

private:
    ExtraChain::Core::ExtraChainNode* node;                            // Node reference
    Dag*                              dag;                             // Dag reference
    SectionId                         cached_section_ = SectionId(-1); // Current cached section id (genesis point)
    std::unique_ptr<DbConnector>      cache_db_;                       // Database connection
    // The balances a cache pass ended with and its section: the next pass starts from them instead of reading
    // every account back. Anything else that writes the stored balances drops them
    std::optional<std::pair<SectionId, Balances>> pass_balances_;
    // The stored balances as a read of their rows gives them: each state commitment read and parsed the whole
    // table on the thread of every message. Dropped with pass_balances_, a pass takes its own changes into it
    std::optional<std::pair<SectionId, Balances>> table_balances_;

    bool                              load_table_balances();
    std::optional<Balances>           every_cached_balance();
    Balances                          calculate(const std::vector<ActorId>* actors,
                                                const SectionId&            current_section,
                                                const SectionId&            first_saved_section,
                                                std::optional<SectionId>    to_section);
    bool                              db_initialized_           = false; // Whether DB is initialized
    bool                              contract_catalog_scanned_ = false;
    mutable std::recursive_mutex      mutex_;
    std::mutex                        update_mutex_;
    std::mutex                        contract_catalog_mutex_;
    std::mutex                        live_balance_mutex_;
    Balances                          live_balances_;
    std::set<ActorId>                 live_balance_actors_;
    SectionId                         live_balance_section_ = SectionId(-1);

public:
    /**
     * @brief Process transaction for balances
     *      * Updates balances for actors based on the given transaction.
     * Handles different transaction types:
     * - Reward: Increases sender's balance
     * - InitContract: Increases sender's balance
     * - Conversion: Transfers from one token to another
     * - Regular: Transfers from sender to receiver
     *      * @param transaction Transaction to process
     * @param balances Map of actor-token balances to update
     */
    void process_transaction(const Transaction& transaction, Balances& balances);
    void apply_transaction(const Transaction& transaction, Balances& balances, bool reverse);

private:
    bool write_cached_balance(const ActorId& actor_id, const TokenId& token_id, const BigNumberFloat& balance);
    bool write_cache_section(const SectionId& section_id);
    bool ensure_balance_cache_schema();
    bool clear_balance_snapshot();
    bool ensure_contract_catalog_schema();
    bool rebuild_contract_catalog();
    // The catalog is indexed by every cache pass, so once it has covered the history it only
    // has to follow the cache; an empty catalog no longer means an unscanned one.
    bool contract_catalog_follows_cache();
    bool mark_contract_catalog_follows_cache();
    // TokenManager used to find migration plans by reading the whole history after every
    // start; the cache pass indexes them instead.
    bool ensure_token_migration_schema();
    void index_token_migration(const Transaction& transaction);
    bool rebuild_token_migrations();
    bool token_migrations_follow_cache();
    bool mark_token_migrations_follow_cache();
    bool ensure_token_index_schema();
    void ensure_contract_catalog();
    void load_token_imports();
    void record_token_import(const TokenImport& record);
    // The token and decimal places a contract books its effects under, for an import.
    std::optional<std::pair<TokenId, std::uint32_t>> booked_token(const ActorId& contract_id) const;
    void                                             project_token_import(const Transaction& transaction);
    bool                                             load_legacy_tokens();
    bool                                             rebuild_legacy_tokens();
    bool write_legacy_tokens(const std::map<TokenId, LegacyTokenRecord>& records,
                             const std::set<TokenId>&                    changed);
    bool legacy_tokens_follow_cache();
    bool mark_legacy_tokens_follow_cache();

    std::map<TokenId, TokenImport>                       token_imports_;
    std::map<ActorId, std::pair<TokenId, std::uint32_t>> projected_imports_;
    mutable std::shared_mutex                            token_import_mutex_;
    bool                                                 token_imports_loaded_ = false;
    std::map<TokenId, LegacyTokenRecord>                 legacy_tokens_;
    bool                                                 legacy_tokens_loaded_ = false;
    friend Dag;
};
