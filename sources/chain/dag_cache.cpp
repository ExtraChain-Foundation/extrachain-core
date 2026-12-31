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

#include "chain/dag_cache.h"
#include "chain/dag.h"
#include "contracts/contract_codec.h"
#include "contracts/contract_order.h"
#include "contracts/contract_transaction.h"
#include "contracts/standard_token.h"
#include "core/extrachain_node.h"
#include "managers/token_manager.h"
#include "network/network_service.h"
#include "utils/db_connector.h"
#include "utils/hash.h"
#include "utils/msgpack_limits.h"
#include "consensus/base_state.h"
#include "consensus/mining_transaction.h"
#include "consensus/stake_state.h"

#include <algorithm>

#include <msgpack.hpp>

const TokenId& frozen_mint_token() {
    static const TokenId token(
        Utils::calculate_hash("EXC_FROZEN_MINT_V1:" + ChainConst::ROCC_TOKEN_ID).substr(0, ActorId::SIZE));
    return token;
}

namespace {
    using ContractDelta = std::pair<ActorId, BigNumberFloat>;

    bool invalid_spending_balance(const Transaction& transaction, const Balances& balances) {
        if (transaction.type() == TransactionType::Reward || is_system_record(transaction.type())
            || is_contract_transaction(transaction.type())) {
            return false;
        }
        auto token = transaction.token();
        if (transaction.type() == TransactionType::Conversion) {
            if (!transaction.meta().has_value()) {
                return true;
            }
            const auto source = TokenId::create(transaction.meta().value());
            if (!source.has_value() || source.value() == token) {
                return true;
            }
            token = source.value();
        } else if (transaction.section() <= SectionId(1)) {
            return false;
        }
        const auto balance = balances.find({ transaction.sender(), token });
        return balance != balances.end() && balance->second < 0;
    }

    // "1234" base units with 3 decimal places is "1.234".
    std::string whole_units(std::string units, std::uint32_t decimals) {
        if (decimals == 0 || units.empty() || !std::ranges::all_of(units, [](char digit) {
                return digit >= '0' && digit <= '9';
            })) {
            return units;
        }
        if (units.size() <= decimals) {
            units.insert(0, decimals + 1 - units.size(), '0');
        }
        units.insert(units.size() - decimals, 1, '.');
        return units;
    }

    std::vector<ContractDelta> fungible_contract_deltas(const Transaction& transaction, std::uint32_t decimals) {
        if (!is_contract_transaction(transaction.type()) || !transaction.meta().has_value()) {
            return {};
        }
        auto metadata = Json::deserialize<ContractTransactionData>(*transaction.meta());
        if (!metadata.has_value() || metadata->kind != "fungible-token") {
            return {};
        }
        auto encoded = Utils::from_base64<std::vector<std::uint8_t>>(metadata->effects_base64);
        if (!encoded.has_value()) {
            return {};
        }
        auto effects = ExtraChain::Contracts::Codec::decode_effects(encoded.value());
        if (!effects.has_value()
            || ExtraChain::Contracts::Codec::effect_hash(effects.value()) != metadata->effects_hash) {
            return {};
        }

        auto amount = [decimals](const std::string& value, bool positive) {
            const auto result = BigNumberFloat::create(whole_units(value, decimals));
            if (!result.has_value() || result.value() < 0) {
                throw std::invalid_argument("Invalid contract balance delta");
            }
            return positive ? result.value() : -result.value();
        };
        auto actor = [](std::string value) -> std::optional<ActorId> {
            auto result = ActorId::create(std::move(value));
            if (!result.has_value()) {
                return std::nullopt;
            }
            return *result;
        };

        try {
            std::vector<ContractDelta> result;
            for (const auto& effect : effects.value()) {
                if (effect.kind != ExtraChain::Contracts::ContractEffectKind::TokenDelta
                    || effect.target != transaction.receiver().to_string()) {
                    continue;
                }
                auto handle = msgpack::unpack(reinterpret_cast<const char*>(effect.arguments.data()),
                                              effect.arguments.size(),
                                              nullptr,
                                              nullptr,
                                              MessagePack::unpack_limits(effect.arguments.size()));
                auto object = handle.get();
                if (effect.operation == "mint" || effect.operation == "burn") {
                    std::vector<std::tuple<std::string, std::string>> entries;
                    object.convert(entries);
                    if (entries.size() != 1) {
                        return {};
                    }
                    auto owner = actor(std::get<0>(entries.front()));
                    if (!owner.has_value()) {
                        return {};
                    }
                    result.emplace_back(owner.value(),
                                        amount(std::get<1>(entries.front()), effect.operation == "mint"));
                } else if (effect.operation == "transfer") {
                    std::vector<std::tuple<std::string, std::string>> entries;
                    object.convert(entries);
                    if (entries.size() != 2 || std::get<1>(entries[0]) != std::get<1>(entries[1])) {
                        return {};
                    }
                    auto sender   = actor(std::get<0>(entries[0]));
                    auto receiver = actor(std::get<0>(entries[1]));
                    if (!sender.has_value() || !receiver.has_value()) {
                        return {};
                    }
                    result.emplace_back(sender.value(), amount(std::get<1>(entries[0]), false));
                    result.emplace_back(receiver.value(), amount(std::get<1>(entries[1]), true));
                }
            }
            return result;
        } catch (const std::exception&) {
            return {};
        }
    }

    void apply_contract_deltas(const Transaction& transaction,
                               const TokenId&     token_id,
                               std::uint32_t      decimals,
                               Balances&          balances,
                               bool               reverse) {
        for (auto& [actor_id, delta] : fungible_contract_deltas(transaction, decimals)) {
            balances[{ actor_id, token_id }] += reverse ? -delta : delta;
        }
    }

    std::optional<DagCache::TokenImport> legacy_import(const Transaction& transaction) {
        // The metadata of an import part holds its balances; skip the parse for other calls.
        if (transaction.type() != TransactionType::ContractCall || !transaction.meta().has_value()
            || transaction.meta()->find("\"legacy_migration\"") == std::string::npos) {
            return std::nullopt;
        }
        const auto metadata = Json::deserialize<ContractTransactionData>(*transaction.meta());
        if (!metadata.has_value() || metadata->schema != 4 || metadata->method != "import_legacy"
            || metadata->kind != ExtraChain::Contracts::FungibleTokenKind
            || !metadata->legacy_migration.has_value() || !completes_legacy_import(*metadata->legacy_migration)
            || metadata->legacy_migration->target_contract_id != transaction.receiver().to_string()) {
            return std::nullopt;
        }
        const auto token_id = TokenId::create(metadata->legacy_migration->legacy_token_id);
        if (!token_id.has_value() || token_id->is_zero() || metadata->legacy_migration->decimals > 18) {
            return std::nullopt;
        }
        return DagCache::TokenImport {
            .token_id         = token_id.value(),
            .contract_id      = transaction.receiver(),
            .owner_id         = transaction.sender(),
            .kind             = metadata->kind,
            .language         = metadata->language,
            .transaction_hash = transaction.hash(),
            .section          = transaction.section(),
            .decimals         = metadata->legacy_migration->decimals,
        };
    }

    std::optional<std::string> row_value(const DbRow& row, std::string_view key) {
        const auto value = row.find(std::string(key));
        if (value == row.end() || value->second.empty()) {
            return std::nullopt;
        }
        return value->second;
    }
} // namespace

DagCache::DagCache(ExtraChain::Core::ExtraChainNode* node, Dag* dag)
    : node(node)
    , dag(dag) {
}

DagCache::~DagCache() {
    std::lock_guard lock(mutex_);
    // Ensure DB is closed
    if (cache_db_ && cache_db_->is_open()) {
        cache_db_->close();
    }
}

BigNumber DagCache::section() const {
    std::lock_guard lock(mutex_);
    return cached_section_;
}

std::pair<SectionId, Balances> DagCache::read_cached_balances() {
    std::lock_guard lock(mutex_);
    Balances        balances;

    if (!init_db()) {
        eLog("[DagCache] Failed to initialize db for read_cached_balances");
        return { BigNumber(-1), balances }; // TODO: expected
    }

    const auto rows          = cache_db_->select("SELECT * FROM balance_cache");
    auto       cache_section = cached_section_;

    for (const auto& row : rows) {
        try {
            auto actor_id = ActorId::create(row.at("actor_id"));
            auto token_id = TokenId::create(row.at("token_id"));
            auto balance  = BigNumberFloat::create(row.at("balance"));

            if (!actor_id.has_value() || !token_id.has_value() || !balance.has_value()) {
                continue;
            }

            balances[{ actor_id.value(), token_id.value() }] = balance.value();
        } catch (const std::out_of_range& e) {
            eLog("[DagCache] Missing required field in database row: {}", e.what());
            continue;
        }
    }

    return { cache_section, balances };
}

std::optional<std::pair<SectionId, Balances>> DagCache::read_cached_balances(
    const std::vector<std::pair<ActorId, TokenId>>& actor_token_pairs) {
    std::lock_guard lock(mutex_);
    Balances        balances;

    if (!init_db()) {
        eLog("[DagCache] Failed to initialize db for read_cached_balance");
        return std::nullopt;
    }

    if (actor_token_pairs.empty()) {
        return std::pair { cached_section_, balances };
    }

    const size_t PAIRS_PER_QUERY = 100;
    auto         cache_section   = cached_section_;

    for (size_t i = 0; i < actor_token_pairs.size(); i += PAIRS_PER_QUERY) {
        size_t                                   end_idx = std::min(i + PAIRS_PER_QUERY, actor_token_pairs.size());
        std::vector<std::pair<ActorId, TokenId>> pairs_chunk(actor_token_pairs.begin() + i,
                                                             actor_token_pairs.begin() + end_idx);

        std::string              query = "SELECT * FROM balance_cache WHERE ";
        std::vector<std::string> conditions;

        for (const auto& pair : pairs_chunk) {
            conditions.push_back(fmt::format("(actor_id = \"{}\" AND token_id = \"{}\")",
                                             pair.first.to_string(),
                                             pair.second.to_string()));
        }

        query += boost::algorithm::join(conditions, " OR ");

        const auto rows = cache_db_->select(query, "balance_cache");

        for (const auto& row : rows) {
            auto actor_id = ActorId::create(row.at("actor_id"));
            auto token_id = TokenId::create(row.at("token_id"));
            auto balance  = BigNumberFloat::create(row.at("balance"));
            if (!actor_id.has_value() || !token_id.has_value() || !balance.has_value()) {
                continue;
            }
            balances[{ actor_id.value(), token_id.value() }] = balance.value();
        }
    }

    return std::pair { cache_section, balances };
}

bool DagCache::load_table_balances() {
    if (table_balances_.has_value() && table_balances_->first == cached_section_) {
        return true;
    }
    Balances table;
    for (const auto& row : cache_db_->select("SELECT * FROM balance_cache", "balance_cache")) {
        auto actor_id = ActorId::create(row.at("actor_id"));
        auto token_id = TokenId::create(row.at("token_id"));
        auto balance  = BigNumberFloat::create(row.at("balance"));
        if (!actor_id.has_value() || !token_id.has_value() || !balance.has_value()) {
            continue;
        }
        table[{ actor_id.value(), token_id.value() }] = balance.value();
    }
    // A failed read gives no rows as well: an empty table is read again next time
    if (table.empty()) {
        return false;
    }
    table_balances_.emplace(cached_section_, std::move(table));
    return true;
}

std::optional<Balances> DagCache::every_cached_balance() {
    std::lock_guard lock(mutex_);
    if (!init_db()) {
        eLog("[DagCache] Failed to initialize db for every_cached_balance");
        return std::nullopt;
    }
    return load_table_balances() ? table_balances_->second : Balances {};
}

std::optional<Balances> DagCache::get_cached_balances_for_actors(const std::vector<ActorId>& actor_ids) {
    std::lock_guard lock(mutex_);
    if (!init_db()) {
        eLog("[DagCache] Failed to initialize db for get_cached_balances_for_actors");
        return std::nullopt;
    }

    if (actor_ids.empty()) {
        return Balances {};
    }

    Balances balances;

    // All the accounts of a state commitment in one pass: 415 queries of a hundred took ~120 ms at every height
    constexpr std::size_t WholeTableActors = 1000;
    if (actor_ids.size() > WholeTableActors) {
        std::vector<ActorId> reordered;
        const bool           in_order = std::is_sorted(actor_ids.begin(), actor_ids.end());
        if (!in_order) {
            reordered = actor_ids;
            std::sort(reordered.begin(), reordered.end());
        }
        const auto& requested = in_order ? actor_ids : reordered;
        if (!load_table_balances()) {
            return balances;
        }
        for (const auto& [key, balance] : table_balances_->second) {
            if (std::binary_search(requested.begin(), requested.end(), key.first)) {
                balances.emplace(key, balance);
            }
        }
        return balances;
    }

    const size_t ACTORS_PER_QUERY = 100;

    for (size_t i = 0; i < actor_ids.size(); i += ACTORS_PER_QUERY) {
        size_t               end_idx = std::min(i + ACTORS_PER_QUERY, actor_ids.size());
        std::vector<ActorId> actor_chunk(actor_ids.begin() + i, actor_ids.begin() + end_idx);

        std::string              query = "SELECT * FROM balance_cache WHERE actor_id IN (";
        std::vector<std::string> actor_ids_str;
        for (const auto& actor_id : actor_chunk) {
            actor_ids_str.push_back("'" + actor_id.to_string() + "'");
        }
        query += boost::algorithm::join(actor_ids_str, ", ");
        query += ")";

        const auto rows = cache_db_->select(query, "balance_cache");

        for (const auto& row : rows) {
            auto actor_id = ActorId::create(row.at("actor_id"));
            auto token_id = TokenId::create(row.at("token_id"));
            auto balance  = BigNumberFloat::create(row.at("balance"));
            if (!actor_id.has_value() || !token_id.has_value() || !balance.has_value()) {
                continue;
            }
            balances[{ actor_id.value(), token_id.value() }] = balance.value();
        }
    }

    return balances;
}

bool DagCache::write_cached_balances(const Balances& balances, const SectionId& section_id) {
    std::lock_guard lock(mutex_);
    if (!init_db()) {
        eLog("[DagCache] Failed to initialize db for write_cached_balances");
        return false;
    }

    // A light client gets a new list for each of its transfers, and few rows of it differ. A table with rows that
    // cannot be read is written anew
    Balances held;
    if (load_table_balances() && cache_db_->count("balance_cache") == table_balances_->second.size()) {
        held = std::move(table_balances_->second);
    }
    pass_balances_.reset();
    table_balances_.reset();
    if (!cache_db_->query("BEGIN IMMEDIATE TRANSACTION")
        || (held.empty() && !cache_db_->query("DELETE FROM balance_cache"))) {
        static_cast<void>(cache_db_->query("ROLLBACK"));
        return false;
    }

    Balances changed;
    for (const auto& [key, balance] : balances) {
        const auto row = held.find(key);
        if (row == held.end() || row->second != balance) {
            changed.emplace(key, balance);
        }
    }
    for (const auto& [key, balance] : held) {
        if (!balances.contains(key)) {
            changed.emplace(key, BigNumberFloat(0));
        }
    }
    for (const auto& [key, balance] : changed) {
        if (!write_cached_balance(key.first, key.second, balance)) {
            static_cast<void>(cache_db_->query("ROLLBACK"));
            return false;
        }
    }

    if (!write_cache_section(section_id) || !cache_db_->query("COMMIT")) {
        static_cast<void>(cache_db_->query("ROLLBACK"));
        return false;
    }

    cached_section_ = section_id;
    eLog("[DagCache] Wrote {} balances to cache, {} of them changed", balances.size(), changed.size());
    return true;
}

BigNumberFloat DagCache::read_cached_balance(const ActorId& actor_id, const TokenId& token_id) {
    std::lock_guard lock(mutex_);
    if (!init_db()) {
        return BigNumberFloat(0);
    }

    DbRow binds = { { "actor_id", actor_id.to_string() }, { "token_id", token_id.to_string() } };

    auto rows = cache_db_->select(
        "SELECT balance FROM balance_cache WHERE actor_id = @actor_id AND token_id = "
        "@token_id",
        "balance_cache",
        binds);

    if (!rows.empty() && rows[0].contains("balance")) {
        auto balance = BigNumberFloat::create(rows[0]["balance"]);
        if (balance.has_value()) {
            return balance.value();
        }
    }

    return BigNumberFloat(0);
}

bool DagCache::write_cached_balance(const ActorId&        actor_id,
                                    const TokenId&        token_id,
                                    const BigNumberFloat& balance) {
    if (balance == 0) {
        return cache_db_ != nullptr
               && cache_db_->delete_row("balance_cache",
                                        { { "actor_id", actor_id.to_string() },
                                          { "token_id", token_id.to_string() } });
    }
    DbRow data = { { "actor_id", actor_id.to_string() },
                   { "token_id", token_id.to_string() },
                   { "balance", balance.to_string() } };
    return cache_db_ != nullptr && cache_db_->replace("balance_cache", data);
}

bool DagCache::write_cache_section(const SectionId& section_id) {
    return cache_db_ != nullptr
           && cache_db_->replace("balance_cache_meta", { { "id", "1" }, { "section", section_id.to_string() } });
}

bool DagCache::clear_balance_snapshot() {
    pass_balances_.reset();
    table_balances_.reset();
    if (cache_db_ == nullptr || !cache_db_->query("BEGIN IMMEDIATE TRANSACTION")
        || !cache_db_->query("DELETE FROM balance_cache") || !cache_db_->query("DELETE FROM balance_cache_meta")
        || !write_cache_section(SectionId(-1)) || !cache_db_->query("COMMIT")) {
        if (cache_db_ != nullptr) {
            static_cast<void>(cache_db_->query("ROLLBACK"));
        }
        return false;
    }
    cached_section_ = SectionId(-1);
    return true;
}

BigNumber DagCache::calculate_genesis_section(const SectionId& section_id) const {
    // Calculate the genesis section (multiple of Config::DataStorage::CONSTRUCT_GENESIS_EVERY_BLOCKS)
    return (section_id / Config::DataStorage::CONSTRUCT_GENESIS_EVERY_BLOCKS)
           * Config::DataStorage::CONSTRUCT_GENESIS_EVERY_BLOCKS;
}

Balances DagCache::calculate_balances(const std::vector<ActorId>& actor_ids,
                                      const SectionId&            current_section,
                                      const SectionId&            first_saved_section,
                                      std::optional<SectionId>    to_section) {
    if (actor_ids.empty()) {
        return {};
    }
    return calculate(&actor_ids, current_section, first_saved_section, to_section);
}

Balances DagCache::calculate_every_balance(const SectionId&         current_section,
                                           const SectionId&         first_saved_section,
                                           std::optional<SectionId> to_section) {
    return calculate(nullptr, current_section, first_saved_section, to_section);
}

Balances DagCache::calculate(const std::vector<ActorId>* actors,
                             const SectionId&            current_section,
                             const SectionId&            first_saved_section,
                             std::optional<SectionId>    to_section) {
    Balances balances;

    if (current_section == BigNumber(-1)) {
        return balances;
    }
    const bool                  everyone = actors == nullptr;
    const std::vector<ActorId>  nobody;
    const std::vector<ActorId>& actor_ids = everyone ? nobody : *actors;

    // A scan of a long list per transaction and per balance took most of the time of the sum
    std::vector<ActorId> reordered;
    const bool           in_order = std::is_sorted(actor_ids.begin(), actor_ids.end())
                          && std::adjacent_find(actor_ids.begin(), actor_ids.end()) == actor_ids.end();
    if (!in_order) {
        reordered = actor_ids;
        std::sort(reordered.begin(), reordered.end());
        reordered.erase(std::unique(reordered.begin(), reordered.end()), reordered.end());
    }
    const auto& requested    = in_order ? actor_ids : reordered;
    const auto  is_requested = [&requested, everyone](const ActorId& actor) {
        return everyone || std::binary_search(requested.begin(), requested.end(), actor);
    };

    const auto target_section = to_section.value_or(current_section);
    // Not for a state commitment: checking its 41 thousand accounts against the kept set, and filling the set
    // again after each new section, took 34-48 ms on half of them. The stored rows and the sections give it in ~5
    constexpr std::size_t LiveActors = 1000;
    const bool            live_request = !everyone && dag != nullptr && dag->status() == DagStatus::Ready
                              && target_section >= current_section && requested.size() <= LiveActors;
    if (live_request) {
        std::lock_guard lock(live_balance_mutex_);
        const bool      complete = live_balance_section_ == current_section
                              && std::ranges::all_of(requested, [this](const ActorId& actor) {
                                     return live_balance_actors_.contains(actor);
                                 });
        if (complete) {
            balances = live_balances_;
            std::erase_if(balances, [&is_requested](const auto& entry) {
                return !is_requested(entry.first.first);
            });
            return balances;
        }
    }

    BigNumber                balance_start_section;
    std::optional<BigNumber> rewind_from; // cache sits past the target: undo (target, cache]

    {
        std::lock_guard lock(mutex_);
        // Check if we have a valid cache that we can use
        // The cache holds balances as of cached_section_, so it can only seed a query
        // that asks for that point or later. If it has already moved past
        // target_section its balances include transactions the caller explicitly
        // excluded, and the loop below only adds — it cannot take them back out.
        // Two nodes whose caches sit at different sections would then answer the same
        // historical query differently, which breaks anything comparing balances
        // across nodes.
        if (cached_section_ != BigNumber(-1) && cached_section_ <= target_section) {
            // We have some cache, which may be at an earlier point than the genesis_section
            balance_start_section = cached_section_ + 1;

            auto cached_balances_opt =
                everyone ? every_cached_balance() : get_cached_balances_for_actors(requested);
            if (cached_balances_opt.has_value()) {
                balances = cached_balances_opt.value();
            }
        } else if (cached_section_ != BigNumber(-1)
                   && cached_section_ - target_section < target_section - first_saved_section) {
            // The cache has moved past the target. Replaying from first_saved_section
            // instead walks the whole chain — minutes on a long DAG, and
            // validate_shadow_batch asks for this under the consensus mutex, which
            // froze a validator for the rest of a run. Every delta is additive, so
            // seeding from the cache and undoing the sections past the target gives
            // the same answer the forward replay would, at the cost of the distance.
            auto cached_balances_opt =
                everyone ? every_cached_balance() : get_cached_balances_for_actors(requested);
            if (cached_balances_opt.has_value()) {
                balances    = cached_balances_opt.value();
                rewind_from = cached_section_;
            } else {
                balance_start_section = first_saved_section;
            }
        } else {
            balance_start_section = first_saved_section;
        }
    }

    const auto affects_actors = [&is_requested](const Transaction& tx) {
        // Contract effects can change accounts outside the transaction endpoints.
        if (is_contract_transaction(tx.type()) || is_system_record(tx.type())) {
            return true;
        }
        return is_requested(tx.sender()) || is_requested(tx.receiver());
    };

    // Process transactions after the balance_start_section up to current_section
    auto to = to_section.has_value() ? to_section.value() : current_section;
    if (rewind_from.has_value()) {
        for (BigNumber i = rewind_from.value(); i > to; i = i - BigNumber(1)) {
            auto section = dag->read_section(i);
            if (!section.has_value() || section->transactions.empty() || section->id < 0) {
                continue;
            }
            for (auto tx = section->transactions.rbegin(); tx != section->transactions.rend(); ++tx) {
                if (affects_actors(*tx)) {
                    apply_transaction(*tx, balances, true);
                }
            }
        }
        balance_start_section = to + 1; // nothing left to replay forward
    }
    for (BigNumber i = balance_start_section; i <= to; i++) {
        auto section = dag->read_section(i);
        if (!section.has_value()) {
            continue;
        }
        if (section->transactions.empty() || section->id < 0) {
            continue;
        }

        // Process each transaction in the section
        for (const auto* ordered : ExtraChain::Contracts::execution_order(section->transactions)) {
            const auto& tx = *ordered;
            if (affects_actors(tx)) {
                process_transaction(tx, balances);
            }
        }
    }

    std::erase_if(balances, [&is_requested](const auto& balance_entry) {
        return !is_requested(balance_entry.first.first);
    });

    if (live_request && dag->current_section() == current_section) {
        std::lock_guard lock(live_balance_mutex_);
        if (live_balance_section_ != current_section) {
            live_balances_.clear();
            live_balance_actors_.clear();
            live_balance_section_ = current_section;
        }
        std::erase_if(live_balances_, [&is_requested](const auto& entry) {
            return is_requested(entry.first.first);
        });
        live_balance_actors_.insert(requested.begin(), requested.end());
        live_balances_.insert(balances.begin(), balances.end());
    }

    return balances;
}

void DagCache::apply_live_transaction(const Transaction& transaction) {
    std::lock_guard lock(live_balance_mutex_);
    if (live_balance_actors_.empty())
        return;
    if (live_balance_section_ > transaction.section()
        || live_balance_section_ + BigNumber(1) < transaction.section()) {
        live_balances_.clear();
        live_balance_actors_.clear();
        live_balance_section_ = SectionId(-1);
        return;
    }
    process_transaction(transaction, live_balances_);
    live_balance_section_ = transaction.section();
}

void DagCache::apply_live_transactions(const std::vector<Transaction>& transactions) {
    if (transactions.empty())
        return;

    std::lock_guard lock(live_balance_mutex_);
    if (live_balance_actors_.empty())
        return;

    for (const auto& transaction : transactions) {
        if (live_balance_section_ > transaction.section()
            || live_balance_section_ + BigNumber(1) < transaction.section()) {
            live_balances_.clear();
            live_balance_actors_.clear();
            live_balance_section_ = SectionId(-1);
            return;
        }
        process_transaction(transaction, live_balances_);
        live_balance_section_ = transaction.section();
    }
}

void DagCache::apply_transaction_delta(const Transaction& transaction, Balances& balances) {
    process_transaction(transaction, balances);
}

void DagCache::invalidate_live_balances() {
    std::lock_guard lock(live_balance_mutex_);
    live_balances_.clear();
    live_balance_actors_.clear();
    live_balance_section_ = SectionId(-1);
}

CacheResult DagCache::check_and_update_cache(const SectionId& current_section) {
    std::lock_guard  update_lock(update_mutex_);
    std::unique_lock cache_lock(mutex_);

    // Calculate safe section ID based on lag
    // We only want to cache sections that are at least CACHE_LAG_SECTIONS behind the current section
    // BigNumber cache_boundary = (current_section / 20) * 20;
    // BigNumber threshold      = cache_boundary + CACHE_LAG_SECTIONS;

    // if (current_section < threshold) {
    if (current_section < BigNumber(CACHE_LAG_SECTIONS)) {
        // eLog("[DagCache] Not enough sections for caching: current={}, required lag={}",
        //      current_section,
        //      CACHE_LAG_SECTIONS);
        return CacheResult { .result = false, .from = BigNumber(-1), .to = BigNumber(-1) };
    }

    // First, calculate the section with lag
    BigNumber safe_section_with_lag = current_section - CACHE_LAG_SECTIONS;

    // Then, find the nearest genesis section (multiple of CONSTRUCT_GENESIS_EVERY_BLOCKS)
    BigNumber safe_genesis_section = calculate_genesis_section(safe_section_with_lag);

    if (safe_genesis_section > dag->current_section()) {
        return CacheResult { .result = false, .from = BigNumber(-1), .to = BigNumber(-1) };
    }

    // eLog("[DagCache] Checking cache update: current={}, with_lag={}, cached={}, safe_genesis={}",
    //      current_section,
    //      safe_section_with_lag,
    //      cached_section_,
    //      safe_genesis_section);

    // Don't update if already at or ahead of safe section
    if (cached_section_ != BigNumber(-1) && safe_genesis_section <= cached_section_) {
        // eLog("[DagCache] No cache update needed: safe_genesis_section <= cached_section_");
        return CacheResult { .result = false, .from = BigNumber(-1), .to = BigNumber(-1) };
    }

    // Don't update if would be moving backwards
    if (cached_section_ > safe_genesis_section) {
        eLog("[DagCache] Invalid cache update: cached_section_ > safe_genesis_section");
        return CacheResult { .result = false, .from = BigNumber(-1), .to = BigNumber(-1) };
    }

    // Don't update if the distance between the current cache section and the new safe section
    // is less than CACHE_LAG_SECTIONS (to prevent frequent updates)
    if (cached_section_ != BigNumber(-1)
        && (safe_genesis_section - cached_section_) < BigNumber(CACHE_LAG_SECTIONS)) {
        // eLog("[DagCache] Skipping cache update: not enough new sections since last update");
        return CacheResult { .result = false, .from = BigNumber(-1), .to = BigNumber(-1) };
    }

    // eLog("[DagCache] Cache update needed: current section = {}, cached section = {}, safe genesis = {}",
    //      current_section,
    //      cached_section_,
    //      safe_genesis_section);

    // Use read_section callback from DAG
    auto read_section_callback = [this](const BigNumber& section_id) -> std::optional<Section> {
        return dag->read_section(section_id);
    };

    // Update cache to safe section (genesis + lag)
    auto [result, start_section] = this->update_to_genesis_section(safe_genesis_section,
                                                                   current_section,
                                                                   dag->first_saved_section(),
                                                                   read_section_callback);

    if (result) {
        cache_lock.unlock();
        dag->update_range();
        return CacheResult { .result = true, .from = start_section, .to = safe_genesis_section };
    }

    return CacheResult { .result = false, .from = BigNumber(-1), .to = BigNumber(-1) };
}

void DagCache::check_and_update_cache_thread(const SectionId& current_section) {
    if (dag == nullptr) {
        return;
    }
    if (dag->status() != DagStatus::Ready) {
        auto res = this->check_and_update_cache(dag->current_section());

        if (res.result) {
            dag->update_range();
            // return;
            node->dag()->generate_hash_from_section(res.from);

            auto control_hash = node->dag()->read_control(res.to);
            if (!control_hash.has_value()) {
                eTemp("[DagCache] Problem with control hash from {}", res.to);
                dag->start_control(Force::Active, Force::None);
                node->dag()->generate_hash_from_section(res.from);

                auto control_hash = node->dag()->read_control(res.to);
                if (!control_hash.has_value()) {
                    eCritical("[DagCache] Problem with control hash from {}", res.to);
                }
            }
        }
        // });
    } else {
        auto res = this->check_and_update_cache(dag->current_section());

        if (res.result) {
            dag->update_range();

            if (dag->mode() == DagMode::Light) {
                auto last_hash    = node->dag()->generate_hash_from_section(res.from);
                auto control_hash = node->dag()->read_control(res.to);
                if (!control_hash.has_value()) {
                    eCritical("[DagCache] Problem with control hash from {}", res.to);
                    return;
                }
                if (!last_hash.has_value()) {
                    eCritical("[DagCache] No last hash");
                    return;
                }

                if (last_hash.value() != control_hash.value().control) {
                    // generate_hash_from_section returns the last control it produced in
                    // this pass, and that is not the control at res.to whenever the pass
                    // stops short: a cache rebuilt from genesis (legacy sync resets it)
                    // gets here before the chain is closed up to the tip, so the pass
                    // ends at the genesis control. Announcing that value under `to` made
                    // every peer see a mismatch at a boundary they all agree on and start
                    // a repair from section 0. Peers compare the claim against their
                    // stored control at `to`, so that is what must go out.
                    eWarning(
                        "[DagCache] Control pass from {} ended at {} but the control at {} is {}; announcing the "
                        "stored one",
                        res.from,
                        last_hash.value().substr(0, 8),
                        res.to,
                        control_hash.value().control.substr(0, 8));
                }
                auto hash_interval =
                    HashInterval { .from = res.from, .to = res.to, .hash = control_hash.value().control };
                eLog("[Dag] Cache from {} to {}", res.from.to_int(), res.to.to_int());
                // eLog("[Dag] Send {}", hash_interval);
                node->network()->send_message(hash_interval, MessageType::DagIntervalHash, SendMode::Neighbours);
                return;
            }

            auto last_hash    = node->dag()->generate_hash_from_section(res.from);
            auto control_hash = node->dag()->read_control(res.to);
            if (!control_hash.has_value()) {
                eCritical("[DagCache] Problem with control hash from {}", res.to);
                return;
            }
            if (!last_hash.has_value()) {
                eCritical("[DagCache] No last hash");
                return;
            }

            if (last_hash.value() != control_hash.value().control) {
                // generate_hash_from_section returns the last control it produced in
                // this pass, and that is not the control at res.to whenever the pass
                // stops short: a cache rebuilt from genesis (legacy sync resets it)
                // gets here before the chain is closed up to the tip, so the pass
                // ends at the genesis control. Announcing that value under `to` made
                // every peer see a mismatch at a boundary they all agree on and start
                // a repair from section 0. Peers compare the claim against their
                // stored control at `to`, so that is what must go out.
                eWarning(
                    "[DagCache] Control pass from {} ended at {} but the control at {} is {}; announcing the "
                    "stored one",
                    res.from,
                    last_hash.value().substr(0, 8),
                    res.to,
                    control_hash.value().control.substr(0, 8));
            }
            auto hash_interval =
                HashInterval { .from = res.from, .to = res.to, .hash = control_hash.value().control };
            eLog("[Dag] Cache from {} to {}", res.from.to_int(), res.to.to_int());
            // eLog("[Dag] Send {}", hash_interval);
            node->network()->send_message(hash_interval, MessageType::DagIntervalHash, SendMode::Neighbours);
            // });
        }
    }

    // Cache data and controls use the same closed boundary. A node can stop after
    // committing the cache and before writing its derived control. A later cache
    // pass then reports "no update" and used to leave that control absent forever.
    // Repair only the cached boundary. Do not call start_control() here: its broad
    // search is not safe to run beside active admission and it repeats valid work.
    if (dag->mode() == DagMode::Full) {
        const auto cache_tip = section();
        if (cache_tip >= SectionId(0) && !dag->read_control(cache_tip).has_value()) {
            const auto start = cache_tip == SectionId(0) ? SectionId(0) : cache_tip - CONTROL_INTERVAL_DIFF;
            const auto hash  = dag->generate_hash_from_section(start, Force::Active, Force::None);
            if (!hash.has_value() || !dag->read_control(cache_tip).has_value()) {
                eWarning("[DagCache] Control repair deferred at cached section {}", cache_tip);
            }
        }
    }
}

std::pair<bool, SectionId> DagCache::update_to_genesis_section(
    const SectionId&                                        genesis_section,
    const SectionId&                                        current_section,
    const SectionId&                                        first_saved_section,
    std::function<std::optional<Section>(const SectionId&)> read_section_callback) {
    std::lock_guard cache_lock(mutex_);

    // If trying to update to same section, nothing to do
    if (cached_section_ == genesis_section) {
        return { true, BigNumber(-1) };
    }

    // Initialize DB
    if (!init_db()) {
        eLog("[DagCache] Failed to initialize DB for update_to_genesis_section");
        return { false, BigNumber(-1) };
    }

    bool show = dag->status_ == DagStatus::Sync ? genesis_section % 500 == 0 : true;
    if (show) {
        eLog("[DagCache] Updating cache to genesis section: {}", genesis_section);
    }

    SectionId start_section;
    if (cached_section_ != BigNumber(-1)) {
        start_section = cached_section_ + 1;
        // if (cached_section_ == 0 && current_section < 20) {
        //     start_section = 0; // ?
        // }
    } else {
        start_section = first_saved_section;
    }

    std::map<SectionId, Section> sections;
    SectionId                    read_through = start_section - 1;

    if (!load_legacy_tokens() || !cache_db_->query("BEGIN IMMEDIATE TRANSACTION")) {
        return { false, start_section };
    }
    // Changed on a copy: a rolled back pass must not leave its records in memory.
    auto legacy_tokens = cached_section_ == BigNumber(-1) ? decltype(legacy_tokens_) {} : legacy_tokens_;
    std::set<TokenId> changed_legacy_tokens;
    if (cached_section_ == BigNumber(-1) && !cache_db_->query("DELETE FROM legacy_tokens")) {
        static_cast<void>(cache_db_->query("ROLLBACK"));
        return { false, start_section };
    }

    // The stored balances are only a valid starting point when the replay actually
    // continues from where they left off. With no cache section we replay the whole
    // chain from first_saved_section, so seeding from the table would count every
    // one of those transactions twice — the table can still hold rows from an
    // earlier run whose section marker did not survive.
    Balances balances;
    auto     carried = std::exchange(pass_balances_, std::nullopt);
    if (cached_section_ != BigNumber(-1)) {
        balances = carried.has_value() && carried->first == cached_section_ ? std::move(carried->second)
                                                                             : read_cached_balances().second;
    } else if (!cache_db_->query("DELETE FROM balance_cache")) {
        static_cast<void>(cache_db_->query("ROLLBACK"));
        return { false, start_section };
    }
    // Only what the pass changes is written back. Rewriting every balance of the network was the most of each
    // Shadow height on a phone, and grows with the number of accounts, not with the transactions of the height
    const auto stored_balances = balances;

    // Process all transactions from start_section to genesis_section
    for (BigNumber i = start_section; i <= genesis_section; i++) {
        if (i > read_through) {
            sections.clear();
            read_through = std::min(genesis_section, i + Pack::SECTIONS_PER_FRAME - 1);
            sections     = dag->read_section_batch(i, read_through);
        }
        auto stored  = sections.find(i);
        auto section = stored != sections.end() ? std::optional<Section>(std::move(stored->second))
                                                : read_section_callback(i);
        if (!section.has_value() && dag->is_unreadable(i)) {
            static_cast<void>(cache_db_->query("ROLLBACK"));
            eCritical("[DagCache] Section {} is in a pack that cannot be read: the balances stay at section {}",
                      i,
                      cached_section_);
            return { false, start_section };
        }
        if (!section.has_value()) {
            continue;
        }
        if (section->transactions.empty()) {
            continue;
        }

        // A spend is checked once every transaction of its moment is applied
        const auto ordered = ExtraChain::Contracts::execution_order(section->transactions);
        for (std::size_t begin = 0; begin < ordered.size();) {
            const auto end = ExtraChain::Contracts::legacy_moment_end(ordered, begin);
            for (auto index = begin; index < end; ++index) {
                process_transaction(*ordered[index], balances);
            }
            for (auto index = begin; index < end; ++index) {
                const auto& tx = *ordered[index];
                if (invalid_spending_balance(tx, balances)) {
                    static_cast<void>(cache_db_->query("ROLLBACK"));
                    eCritical("[DagCache] State transition {} creates a negative balance at section {}",
                              tx.hash(),
                              tx.section());
                    dag->report_state_inconsistency(tx.section(),
                                                    "negative-balance-transition",
                                                    "balance-cache-replay");
                    return { false, start_section };
                }
            }
            for (auto index = begin; index < end; ++index) {
                const auto& tx = *ordered[index];
                // Sections installed by sync never pass save_transaction; the cache pass reads
                // every one of them, so the contract catalog follows it here.
                index_contract_transaction(tx);
                index_token_migration(tx);
                if (const auto changed = index_legacy_transaction(tx, legacy_tokens)) {
                    changed_legacy_tokens.insert(changed.value());
                }
            }
            begin = end;
        }
    }

    for (const auto& [key, balance] : balances) {
        if (const auto stored = stored_balances.find(key);
            stored != stored_balances.end() && stored->second == balance) {
            continue;
        }
        if (!write_cached_balance(key.first, key.second, balance)) {
            static_cast<void>(cache_db_->query("ROLLBACK"));
            return { false, start_section };
        }
    }

    // A pass from the first saved section has indexed the whole history.
    if (!write_legacy_tokens(legacy_tokens, changed_legacy_tokens) || !write_cache_section(genesis_section)
        || (cached_section_ == BigNumber(-1)
            && (!mark_contract_catalog_follows_cache() || !mark_token_migrations_follow_cache()
                || !mark_legacy_tokens_follow_cache()))
        || !cache_db_->query("COMMIT")) {
        static_cast<void>(cache_db_->query("ROLLBACK"));
        return { false, start_section };
    }
    // The copy of the rows takes the rows just written, each as a read of its text gives it
    if (cached_section_ != BigNumber(-1) && table_balances_.has_value()
        && table_balances_->first == cached_section_) {
        for (const auto& [key, balance] : balances) {
            if (const auto stored = stored_balances.find(key);
                stored != stored_balances.end() && stored->second == balance) {
                continue;
            }
            const auto actor_id = ActorId::create(key.first.to_string());
            const auto token_id = TokenId::create(key.second.to_string());
            if (!actor_id.has_value() || !token_id.has_value() || actor_id.value() != key.first
                || token_id.value() != key.second) {
                table_balances_.reset();
                break;
            }
            if (balance == 0) {
                table_balances_->second.erase(key);
                continue;
            }
            const auto read = BigNumberFloat::create(balance.to_string());
            if (!read.has_value()) {
                table_balances_.reset();
                break;
            }
            table_balances_->second.insert_or_assign(key, read.value());
        }
        if (table_balances_.has_value()) {
            table_balances_->first = genesis_section;
        }
    } else {
        table_balances_.reset();
    }
    cached_section_ = genesis_section;
    legacy_tokens_  = std::move(legacy_tokens);
    // As the table holds them: a zero balance has no row
    std::erase_if(balances, [](const auto& entry) {
        return entry.second == 0;
    });
    pass_balances_.emplace(genesis_section, std::move(balances));
    return { true, start_section };
}

std::optional<StateTransitionViolation> DagCache::validate_state_to(const SectionId& current_section) {
    std::lock_guard cache_lock(mutex_);
    auto            cache_res = read_cached_balances();
    // Same rule as the replay in update_to_genesis_section: the stored balances are
    // a valid base only when we continue from the section they were taken at. When
    // there is no cache section we walk the chain from the start, so seeding from
    // the table would double every transaction it already accounts for.
    auto balances = cache_res.first == SectionId(-1) ? Balances {} : std::move(cache_res.second);
    auto from     = cache_res.first == SectionId(-1) ? dag->first_saved_section() : cache_res.first + 1;
    if (from < SectionId(0) || current_section < from) {
        return std::nullopt;
    }

    std::map<SectionId, Section> sections;
    SectionId                    read_through = from - 1;
    for (auto section_id = from; section_id <= current_section; ++section_id) {
        if (section_id > read_through) {
            sections.clear();
            read_through = std::min(current_section, section_id + Pack::SECTIONS_PER_FRAME - 1);
            sections     = dag->read_section_batch(section_id, read_through);
        }
        const auto stored  = sections.find(section_id);
        auto       section = stored != sections.end() ? std::optional<Section>(std::move(stored->second))
                                                      : dag->read_section(section_id);
        if (!section.has_value()) {
            continue;
        }
        const auto ordered = ExtraChain::Contracts::execution_order(section->transactions);
        for (std::size_t begin = 0; begin < ordered.size();) {
            const auto end = ExtraChain::Contracts::legacy_moment_end(ordered, begin);
            for (auto index = begin; index < end; ++index) {
                process_transaction(*ordered[index], balances);
            }
            for (auto index = begin; index < end; ++index) {
                if (invalid_spending_balance(*ordered[index], balances)) {
                    return StateTransitionViolation {
                        .section          = ordered[index]->section(),
                        .transaction_hash = ordered[index]->hash(),
                    };
                }
            }
            begin = end;
        }
    }
    return std::nullopt;
}

void DagCache::process_transaction(const Transaction& tx, Balances& balances) {
    apply_transaction(tx, balances, false);
}

void DagCache::apply_transaction(const Transaction& tx, Balances& balances, bool reverse) {
    // Every balance effect below is additive, so undoing a transaction is the
    // same walk with the signs flipped. calculate_balances relies on that to
    // rewind a cache that sits past the section it was asked about.
    const auto credit = [&](const std::pair<ActorId, TokenId>& key, const BigNumberFloat& amount) {
        if (reverse) {
            balances[key] -= amount;
        } else {
            balances[key] += amount;
        }
    };
    const auto debit = [&](const std::pair<ActorId, TokenId>& key, const BigNumberFloat& amount) {
        if (reverse) {
            balances[key] += amount;
        } else {
            balances[key] -= amount;
        }
    };

    // Skip if transaction doesn't affect balances
    if (tx.type() == TransactionType::Unknown) {
        return;
    }
    if (tx.type() == TransactionType::IntentCancel || tx.type() == TransactionType::ContractRejected
        || tx.type() == TransactionType::TransferRejected || tx.type() == TransactionType::MiningRejected)
        return;
    if (tx.type() == TransactionType::MiningSettlement) {
        const auto deltas = ExtraChain::Consensus::mining_settlement_deltas(tx);
        if (deltas.has_value())
            for (const auto& [provider, amount] : *deltas.value())
                credit({ provider, TokenId { } }, amount);
        return;
    }
    if (tx.type() == TransactionType::StakeRelease) {
        const auto deltas = ExtraChain::Consensus::stake_release_deltas(tx);
        if (deltas.has_value())
            for (const auto& [account, amount] : deltas.value())
                credit({ account, TokenId { } }, amount);
        return;
    }
    if (is_contract_transaction(tx.type())) {
        project_token_import(tx);
        const auto booked =
            booked_token(tx.receiver()).value_or(std::pair<TokenId, std::uint32_t> { tx.receiver(), 0 });
        apply_contract_deltas(tx, booked.first, booked.second, balances, reverse);
        return;
    }

    // A trusted section-one balance is an initial allocation, not a transfer
    // from the network owner's spendable account.
    if (tx.type() == TransactionType::Balance) {
        if (!tx.receiver().is_zero())
            credit(std::make_pair(tx.receiver(), tx.token()), tx.amount());
        return;
    }

    // Minting transactions (creates from nothing, adds to receiver)
    if (tx.type() == TransactionType::Minting && !tx.receiver().is_zero() && !tx.token().is_zero()) {
        credit(std::make_pair(tx.receiver(), tx.token()), tx.amount());
        if (tx.token() == TokenId(ChainConst::ROCC_TOKEN_ID) && tx.timestamp() >= FrozenMintSince)
            credit(std::make_pair(tx.receiver(), frozen_mint_token()), tx.amount());
        return;
    }

    // Reward transactions
    if (tx.type() == TransactionType::Reward && !tx.sender().is_zero()) {
        credit(std::make_pair(tx.sender(), tx.token()), tx.amount());
    }
    // Contract initialization
    else if (tx.type() == TransactionType::InitContract && !tx.sender().is_zero() && !tx.token().is_zero()) {
        credit(std::make_pair(tx.sender(), tx.token()), tx.amount());
    }
    // Token conversion
    else if (tx.type() == TransactionType::Conversion && !tx.sender().is_zero()) {
        if (tx.meta().has_value()) {
            auto from_token = TokenId::create(tx.meta().value());
            if (from_token.has_value()) {
                // Deduct from source token, add to destination token
                debit(std::make_pair(tx.sender(), from_token.value()), tx.amount());
                credit(std::make_pair(tx.sender(), tx.token()), tx.amount());
            }
        }
    }
    // Regular transactions
    else {
        // If receiver is valid, add funds
        if (!tx.receiver().is_zero()) {
            credit(std::make_pair(tx.receiver(), tx.token()), tx.amount());
        }
        // If sender is valid, deduct funds
        if (!tx.sender().is_zero()) {
            debit(std::make_pair(tx.sender(), tx.token()), tx.amount());
        }
    }
}

bool DagCache::init_db() {
    std::lock_guard lock(mutex_);
    if (db_initialized_) {
        return true;
    }

    if (cache_db_ && cache_db_->is_open()) {
        db_initialized_ = ensure_balance_cache_schema() && ensure_contract_catalog_schema()
                          && ensure_token_migration_schema() && ensure_token_index_schema();
        if (db_initialized_) {
            load_token_imports();
            db_initialized_ = restore_base();
        }
        return db_initialized_;
    }

    std::error_code directory_error;
    std::filesystem::create_directories(ChainConst::DAG_FOLDER, directory_error);
    std::filesystem::create_directories(ChainConst::DAG_CACHE_FOLDER, directory_error);

    std::string db_path = ChainConst::BALANCE_CACHE;
    cache_db_           = std::make_unique<DbConnector>(db_path);
    pass_balances_.reset();
    table_balances_.reset();

    if (!cache_db_->open()) {
        eLog("[DagCache] Failed to open cache database");

        return false;
    }
    // Everything here is summed from the sections: a power loss may cost the last heights, and the next pass sums
    // them again. With a rollback journal each height waited for the disk several times
    static_cast<void>(cache_db_->select("PRAGMA journal_mode=WAL"));
    static_cast<void>(cache_db_->query("PRAGMA synchronous=NORMAL"));

    // Create table if it doesn't exist
    bool success = cache_db_->query(Config::DataStorage::DagCacheCreate) && ensure_balance_cache_schema()
                   && ensure_contract_catalog_schema() && ensure_token_migration_schema()
                   && ensure_token_index_schema();

    if (!success) {
        eLog("[DagCache] Failed to create cache table");
        return false;
    }

    // if (!is_exists && node_->dag()->current_section() > Config::DataStorage::CONSTRUCT_GENESIS_EVERY_BLOCKS) {
    //     BigNumber safe_genesis_section = calculate_genesis_section(node_->dag()->current_section());

    //     // Use read_section callback from DAG
    //     auto read_section_callback = [this](const BigNumber& section_id) -> std::optional<Section> {
    //         return node_->dag()->read_section(section_id);
    //     };

    //     // Update cache to safe section (genesis + lag)
    //     bool result = update_to_genesis_section(safe_genesis_section,
    //                                             node_->dag()->current_section(),
    //                                             node_->dag()->first_saved_section(),
    //                                             read_section_callback);
    // }

    eLog("[DagCache] Cache database initialized");
    db_initialized_ = true;
    // The stored balances can be past an import. The calls after it need its token at once.
    load_token_imports();

    return true;
}

bool DagCache::reset_db(std::source_location caller) {
    const std::string_view file = caller.file_name();
    eLog("[DagCache] Balance cache reset from {}:{}", file.substr(file.find_last_of('/') + 1), caller.line());
    invalidate_live_balances();
    std::unique_lock<std::recursive_mutex> lock(mutex_);
    pass_balances_.reset();
    table_balances_.reset();
    std::unique_lock<std::mutex>           catalog_lock(contract_catalog_mutex_);
    if (!init_db() || !cache_db_->query("BEGIN IMMEDIATE TRANSACTION")
        || !cache_db_->query("DELETE FROM balance_cache") || !cache_db_->query("DELETE FROM balance_cache_meta")
        || !cache_db_->query("DELETE FROM contract_catalog") || !cache_db_->query("DELETE FROM token_migrations")
        || !cache_db_->query("DELETE FROM token_imports") || !cache_db_->query("DELETE FROM legacy_tokens")
        || !write_cache_section(SectionId(-1)) || !cache_db_->query("COMMIT")) {
        if (cache_db_ != nullptr) {
            static_cast<void>(cache_db_->query("ROLLBACK"));
        }
        eCritical("[DagCache] Failed to reset derived cache state");
        return false;
    }
    contract_catalog_scanned_ = false;
    cached_section_           = SectionId(-1);
    {
        std::unique_lock import_lock(token_import_mutex_);
        token_imports_.clear();
        projected_imports_.clear();
    }
    legacy_tokens_.clear();
    return restore_base();
}

// The sections before the base are not here: without its balances the next pass would sum the rest from zero
bool DagCache::restore_base() {
    if (dag == nullptr || !dag->base().has_value() || cached_section_ >= SectionId(dag->base().value().section)) {
        return true;
    }
    const auto accounts = ExtraChain::Consensus::unpack_balances(dag->base().value().accounts,
                                                                   ExtraChain::Consensus::MaximumBaseStateAccounts);
    if (!accounts.has_value() || !adopt_base(accounts.value().first, SectionId(dag->base().value().section))) {
        eCritical("[DagCache] The balances at section {}, where this chain begins, cannot be restored",
                  dag->base().value().section);
        return false;
    }
    eInfo("[DagCache] Balances go on from section {}, where this chain begins", dag->base().value().section);
    return true;
}

bool DagCache::adopt_base(const Balances& balances, const SectionId& section_id) {
    std::lock_guard lock(mutex_);
    if (!write_cached_balances(balances, section_id)) {
        return false;
    }
    contract_catalog_scanned_ = true;
    return mark_contract_catalog_follows_cache() && mark_token_migrations_follow_cache()
           && mark_legacy_tokens_follow_cache();
}

bool DagCache::ensure_balance_cache_schema() {
    if (cache_db_ == nullptr) {
        return false;
    }

    const bool had_metadata = cache_db_->table_exists("balance_cache_meta");
    if (!cache_db_->query(Config::DataStorage::DagCacheMetadataCreate)) {
        return false;
    }
    // Each of these sends the next balance sum through the whole chain: the line says why
    if (!had_metadata) {
        eLog("[DagCache] Balance cache cleared: no metadata table");
        return clear_balance_snapshot();
    }

    const auto rows = cache_db_->select("SELECT section FROM balance_cache_meta WHERE id = 1");
    if (rows.size() != 1 || !rows.front().contains("section")) {
        eLog("[DagCache] Balance cache cleared: no section row");
        return clear_balance_snapshot();
    }
    const auto section = SectionId::create(rows.front().at("section"));
    if (!section.has_value() || section.value() < SectionId(-1)
        || (dag != nullptr && section.value() > dag->current_section())) {
        eLog("[DagCache] Balance cache cleared: its section {} is past the chain at {}",
             rows.front().at("section"),
             dag != nullptr ? dag->current_section() : SectionId(-1));
        return clear_balance_snapshot();
    }
    if (section.value() == SectionId(-1)) {
        return clear_balance_snapshot();
    }
    cached_section_ = section.value();
    pass_balances_.reset();
    table_balances_.reset();
    return true;
}

bool DagCache::ensure_contract_catalog_schema() {
    if (cache_db_ == nullptr) {
        return false;
    }
    if (cache_db_->table_exists("contract_catalog")) {
        const auto columns            = cache_db_->table_columns("contract_catalog");
        const auto has_current_schema = std::ranges::any_of(columns, [](const DBColumn& column) {
            return column.name == "language";
        });
        if (!has_current_schema && !cache_db_->drop_table("contract_catalog")) {
            return false;
        }
    }
    const bool dropped = !cache_db_->table_exists("contract_catalog");
    return cache_db_->query(Config::DataStorage::ContractCatalogCreate)
           && cache_db_->query("CREATE TABLE IF NOT EXISTS contract_catalog_meta "
                               "(id INTEGER PRIMARY KEY CHECK (id = 1), follows_cache INTEGER NOT NULL)")
           && (!dropped || cache_db_->query("DELETE FROM contract_catalog_meta"));
}

bool DagCache::contract_catalog_follows_cache() {
    return !cache_db_->select("SELECT follows_cache FROM contract_catalog_meta WHERE id = 1 AND follows_cache = 1")
                .empty();
}

bool DagCache::mark_contract_catalog_follows_cache() {
    return cache_db_->replace("contract_catalog_meta", { { "id", "1" }, { "follows_cache", "1" } });
}

bool DagCache::ensure_token_migration_schema() {
    if (cache_db_ == nullptr) {
        return false;
    }
    const bool created = !cache_db_->table_exists("token_migrations");
    return cache_db_->query("CREATE TABLE IF NOT EXISTS token_migrations (transaction_hash TEXT PRIMARY KEY, "
                            "section INTEGER NOT NULL, plan TEXT NOT NULL)")
           && cache_db_->query("CREATE TABLE IF NOT EXISTS token_migration_meta "
                               "(id INTEGER PRIMARY KEY CHECK (id = 1), follows_cache INTEGER NOT NULL)")
           && (!created || cache_db_->query("DELETE FROM token_migration_meta"));
}

bool DagCache::token_migrations_follow_cache() {
    return !cache_db_->select("SELECT follows_cache FROM token_migration_meta WHERE id = 1 AND follows_cache = 1")
                .empty();
}

bool DagCache::mark_token_migrations_follow_cache() {
    return cache_db_->replace("token_migration_meta", { { "id", "1" }, { "follows_cache", "1" } });
}

void DagCache::index_token_migration(const Transaction& transaction) {
    std::lock_guard lock(mutex_);
    if (transaction.type() != TransactionType::TokenMigration || !transaction.meta().has_value() || !init_db()) {
        return;
    }
    const auto section = transaction.section().to_int();
    if (!section.has_value()) {
        return;
    }
    cache_db_->replace("token_migrations",
                       { { "transaction_hash", transaction.hash() },
                         { "section", std::to_string(section.value()) },
                         { "plan", *transaction.meta() } });
}

bool DagCache::rebuild_token_migrations() {
    std::lock_guard lock(mutex_);
    if (!init_db() || dag == nullptr || !cache_db_->query("DELETE FROM token_migrations")) {
        return false;
    }
    const auto first = dag->first_saved_section();
    const auto last  = dag->current_section();
    if (first >= SectionId(0) && last >= first) {
        for (SectionId section_id = first; section_id <= last; ++section_id) {
            const auto section = dag->read_section(section_id);
            if (!section.has_value()) {
                continue;
            }
            for (const auto& transaction : section->transactions) {
                index_token_migration(transaction);
            }
        }
    }
    return mark_token_migrations_follow_cache();
}

std::optional<std::pair<std::vector<DagCache::IndexedTokenMigration>, SectionId>>
DagCache::indexed_token_migrations() {
    std::lock_guard lock(mutex_);
    if (!init_db()) {
        return std::nullopt;
    }
    // An index that predates cache-pass indexing is rebuilt once from the history.
    if (!token_migrations_follow_cache() && !rebuild_token_migrations()) {
        return std::nullopt;
    }
    // The cache pass indexes the sections it covers. A rebuild also reads past the cache,
    // so only rows up to the cached section are returned with it.
    const auto covered = cached_section_.to_int();
    if (!covered.has_value() || covered.value() < 0) {
        return std::pair { std::vector<IndexedTokenMigration> { }, SectionId(-1) };
    }
    std::vector<IndexedTokenMigration> rows;
    for (const auto& row :
         cache_db_->select("SELECT * FROM token_migrations WHERE section <= ? ORDER BY section, transaction_hash",
                           "token_migrations",
                           { { "section", std::to_string(covered.value()) } })) {
        const auto section = row.find("section");
        const auto hash    = row.find("transaction_hash");
        const auto plan    = row.find("plan");
        if (section == row.end() || hash == row.end() || plan == row.end()) {
            return std::nullopt;
        }
        long long section_value = 0;
        try {
            section_value = std::stoll(section->second);
        } catch (const std::exception&) {
            return std::nullopt;
        }
        rows.push_back(
            { .section = SectionId(section_value), .transaction_hash = hash->second, .plan = plan->second });
    }
    return std::pair { std::move(rows), cached_section_ };
}

void DagCache::index_contract_transactions(const std::vector<const Transaction*>& ordered) {
    std::lock_guard lock(mutex_);
    if (std::ranges::none_of(ordered,
                             [](const auto* transaction) {
                                 return is_contract_transaction(transaction->type());
                             })
        || !init_db()) {
        return;
    }
    const auto index = [&] {
        for (const auto* transaction : ordered)
            index_contract_transaction(*transaction);
    };
    // A write of its own waits for the disk, about 16 ms for each call on storage1.
    if (!cache_db_->query("BEGIN IMMEDIATE TRANSACTION")) {
        index();
        return;
    }
    index();
    if (!cache_db_->query("COMMIT")) {
        eWarning("[DagCache] The contract catalog of a batch was not written at once");
        static_cast<void>(cache_db_->query("ROLLBACK"));
        index();
    }
}

void DagCache::index_contract_transaction(const Transaction& transaction) {
    std::lock_guard lock(mutex_);
    if (!is_contract_transaction(transaction.type()) || !transaction.meta().has_value() || !init_db()) {
        return;
    }

    const auto metadata = Json::deserialize<ContractTransactionData>(*transaction.meta());
    const auto section  = transaction.section().to_int();
    if (!metadata.has_value() || !section.has_value() || metadata->schema != 4 || metadata->kind.empty()
        || metadata->version == 0 || metadata->revision == 0) {
        return;
    }

    const auto contract_id = transaction.receiver().to_string();
    auto       existing    = cache_db_->select("SELECT * FROM contract_catalog WHERE contract_id = ?",
                                      "contract_catalog",
                                               { { "contract_id", contract_id } });

    ExtraChain::Contracts::ContractSummary summary;
    if (transaction.type() == TransactionType::ContractDeploy) {
        if (!existing.empty()) {
            return;
        }
        summary.contract_id             = contract_id;
        summary.owner_id                = transaction.sender().to_string();
        summary.deploy_transaction_hash = transaction.hash();
        summary.deploy_section          = static_cast<std::uint64_t>(*section);
    } else {
        if (existing.empty()) {
            return;
        }
        const auto parsed = Utils::from_dbrow<ExtraChain::Contracts::ContractSummary>(existing.front());
        if (!parsed.has_value() || parsed->owner_id.empty() || metadata->revision <= parsed->revision) {
            return;
        }
        summary = *parsed;
        if (transaction.type() == TransactionType::ContractUpgrade
            && transaction.sender().to_string() != summary.owner_id) {
            return;
        }
    }

    summary.kind             = metadata->kind;
    summary.language         = metadata->language;
    summary.version          = metadata->version;
    summary.revision         = metadata->revision;
    summary.module_hash      = metadata->module_hash;
    summary.state_hash       = metadata->state_hash;
    summary.transaction_hash = transaction.hash();
    summary.section          = static_cast<std::uint64_t>(*section);
    if (metadata->checkpoint) {
        summary.checkpoint_revision         = metadata->revision;
        summary.checkpoint_section          = summary.section;
        summary.checkpoint_state_hash       = metadata->state_hash;
        summary.checkpoint_transaction_hash = transaction.hash();
    }
    summary.replay_depth = summary.revision - summary.checkpoint_revision;
    cache_db_->replace("contract_catalog", Utils::to_dbrow(summary));
    if (const auto imported = legacy_import(transaction);
        imported.has_value() && imported->owner_id.to_string() == summary.owner_id) {
        record_token_import(imported.value());
    }

    for (const auto& transition : metadata->transitions) {
        auto rows = cache_db_->select("SELECT * FROM contract_catalog WHERE contract_id = ?",
                                      "contract_catalog",
                                      { { "contract_id", transition.contract_id } });
        if (rows.empty()) {
            continue;
        }
        auto nested = Utils::from_dbrow<ExtraChain::Contracts::ContractSummary>(rows.front());
        if (!nested.has_value() || transition.revision <= nested->revision
            || transition.previous_state_hash != nested->state_hash) {
            continue;
        }
        nested->kind             = transition.kind;
        nested->language         = transition.language;
        nested->version          = transition.version;
        nested->revision         = transition.revision;
        nested->module_hash      = transition.module_hash;
        nested->state_hash       = transition.state_hash;
        nested->transaction_hash = transaction.hash();
        nested->section          = static_cast<std::uint64_t>(*section);
        if (transition.checkpoint) {
            nested->checkpoint_revision         = transition.revision;
            nested->checkpoint_section          = nested->section;
            nested->checkpoint_state_hash       = transition.state_hash;
            nested->checkpoint_transaction_hash = transaction.hash();
        }
        nested->replay_depth = nested->revision - nested->checkpoint_revision;
        cache_db_->replace("contract_catalog", Utils::to_dbrow(*nested));
    }
}

ExtraChain::Contracts::ContractCatalogPage DagCache::list_contracts(
    const ExtraChain::Contracts::ContractCatalogFilter& filter) {
    std::lock_guard                            cache_lock(mutex_);
    ExtraChain::Contracts::ContractCatalogPage page;
    if (!init_db()) {
        return page;
    }

    ensure_contract_catalog();

    if (dag != nullptr && dag->mode() == DagMode::Full) {
        const auto first = std::max(dag->first_saved_section(), cached_section_ + SectionId(1));
        const auto last  = dag->current_section();
        for (auto id = std::max(first, SectionId(0)); id <= last; id += SectionId(1)) {
            const auto section = dag->read_section(id);
            if (!section.has_value())
                continue;
            index_contract_transactions(ExtraChain::Contracts::execution_order(section.value().transactions));
        }
    }

    auto                                                rows = cache_db_->select_all("contract_catalog");
    std::vector<ExtraChain::Contracts::ContractSummary> matches;
    matches.reserve(rows.size());
    for (const auto& row : rows) {
        auto summary = Utils::from_dbrow<ExtraChain::Contracts::ContractSummary>(row);
        if (!summary.has_value()) {
            continue;
        }
        if (filter.owner_id.has_value() && summary->owner_id != *filter.owner_id) {
            continue;
        }
        if (filter.kind.has_value() && summary->kind != *filter.kind) {
            continue;
        }
        matches.push_back(std::move(*summary));
    }
    std::ranges::sort(matches, [](const auto& left, const auto& right) {
        return std::tie(right.section, right.transaction_hash) < std::tie(left.section, left.transaction_hash);
    });

    std::size_t offset = 0;
    if (filter.cursor.has_value()) {
        const auto iterator =
            std::ranges::find(matches, *filter.cursor, &ExtraChain::Contracts::ContractSummary::transaction_hash);
        if (iterator != matches.end()) {
            offset = static_cast<std::size_t>(std::distance(matches.begin(), iterator)) + 1;
        }
    }
    const auto limit = std::clamp<std::size_t>(filter.limit, 1, 100);
    const auto end   = std::min(matches.size(), offset + limit);
    page.items.insert(page.items.end(),
                      matches.begin() + static_cast<std::ptrdiff_t>(offset),
                      matches.begin() + static_cast<std::ptrdiff_t>(end));
    if (end < matches.size() && !page.items.empty()) {
        page.next_cursor = page.items.back().transaction_hash;
    }
    return page;
}

bool DagCache::rebuild_contract_catalog() {
    std::lock_guard lock(mutex_);
    if (!init_db() || dag == nullptr || !cache_db_->query("DELETE FROM contract_catalog")
        || !cache_db_->query("DELETE FROM token_imports")) {
        return false;
    }
    {
        std::unique_lock import_lock(token_import_mutex_);
        token_imports_.clear();
        projected_imports_.clear();
    }
    const auto first = dag->first_saved_section();
    const auto last  = dag->current_section();
    if (first < SectionId(0) || last < first) {
        return true;
    }
    for (SectionId section_id = first; section_id <= last; ++section_id) {
        const auto section = dag->read_section(section_id);
        if (!section.has_value()) {
            continue;
        }
        index_contract_transactions(ExtraChain::Contracts::execution_order(section->transactions));
    }
    return mark_contract_catalog_follows_cache();
}

void DagCache::ensure_contract_catalog() {
    std::lock_guard lock(mutex_);
    // Scanning the whole history used to happen on every start of a node whose catalog
    // was empty, which is every node of a network without contracts: on the Ubuntu stand
    // it read 640 MB of sections inside login and held a restarted validator silent for
    // two minutes, growing with the chain. Now it runs once, for a catalog that predates
    // indexing in the cache pass.
    std::unique_lock<std::mutex> catalog_lock(contract_catalog_mutex_);
    if (!contract_catalog_scanned_) {
        if (!contract_catalog_follows_cache()) {
            rebuild_contract_catalog();
        }
        contract_catalog_scanned_ = true;
    }
}

bool DagCache::ensure_token_index_schema() {
    if (cache_db_ == nullptr) {
        return false;
    }
    // A catalog indexed before imports were recorded is rebuilt once to find them.
    const bool imports_created = !cache_db_->table_exists("token_imports");
    const bool legacy_created  = !cache_db_->table_exists("legacy_tokens");
    return cache_db_->query(
               "CREATE TABLE IF NOT EXISTS token_imports (token_id TEXT PRIMARY KEY, "
               "contract_id TEXT NOT NULL, owner_id TEXT NOT NULL, kind TEXT NOT NULL, "
               "language TEXT NOT NULL, transaction_hash TEXT NOT NULL, section TEXT NOT NULL, "
               "decimals INTEGER NOT NULL)")
           && cache_db_->query(
               "CREATE TABLE IF NOT EXISTS legacy_tokens (token_id TEXT PRIMARY KEY, "
               "decimals INTEGER NOT NULL, owner_id TEXT, meta TEXT, count TEXT, section TEXT, "
               "transaction_hash TEXT)")
           && cache_db_->query(
               "CREATE TABLE IF NOT EXISTS legacy_token_meta "
               "(id INTEGER PRIMARY KEY CHECK (id = 1), follows_cache INTEGER NOT NULL)")
           && (!imports_created || cache_db_->query("DELETE FROM contract_catalog_meta"))
           && (!legacy_created || cache_db_->query("DELETE FROM legacy_token_meta"));
}

void DagCache::load_token_imports() {
    std::lock_guard lock(mutex_);
    if (token_imports_loaded_ || !init_db()) {
        return;
    }
    std::map<TokenId, TokenImport> records;
    for (const auto& row : cache_db_->select_all("token_imports")) {
        const auto token    = TokenId::create(row_value(row, "token_id").value_or(""));
        const auto contract = ActorId::create(row_value(row, "contract_id").value_or(""));
        const auto owner    = ActorId::create(row_value(row, "owner_id").value_or(""));
        const auto section  = SectionId::create(row_value(row, "section").value_or(""));
        if (!token.has_value() || !contract.has_value() || !owner.has_value() || !section.has_value()) {
            continue;
        }
        std::uint32_t decimals = 0;
        try {
            decimals = static_cast<std::uint32_t>(std::stoul(row_value(row, "decimals").value_or("0")));
        } catch (const std::exception&) {
            continue;
        }
        records.insert_or_assign(token.value(),
                                 TokenImport {
                                     .token_id         = token.value(),
                                     .contract_id      = contract.value(),
                                     .owner_id         = owner.value(),
                                     .kind             = row_value(row, "kind").value_or(""),
                                     .language         = row_value(row, "language").value_or(""),
                                     .transaction_hash = row_value(row, "transaction_hash").value_or(""),
                                     .section          = section.value(),
                                     .decimals         = decimals,
                                 });
    }
    std::unique_lock import_lock(token_import_mutex_);
    for (const auto& [token_id, record] : records) {
        projected_imports_.insert_or_assign(record.contract_id, std::pair { token_id, record.decimals });
    }
    token_imports_        = std::move(records);
    token_imports_loaded_ = true;
}

void DagCache::record_token_import(const TokenImport& record) {
    load_token_imports();
    cache_db_->replace("token_imports",
                       { { "token_id", record.token_id.to_string() },
                         { "contract_id", record.contract_id.to_string() },
                         { "owner_id", record.owner_id.to_string() },
                         { "kind", record.kind },
                         { "language", record.language },
                         { "transaction_hash", record.transaction_hash },
                         { "section", record.section.to_string() },
                         { "decimals", std::to_string(record.decimals) } });
    std::unique_lock import_lock(token_import_mutex_);
    token_imports_.insert_or_assign(record.token_id, record);
    projected_imports_.insert_or_assign(record.contract_id, std::pair { record.token_id, record.decimals });
}

std::optional<std::pair<TokenId, std::uint32_t>> DagCache::booked_token(const ActorId& contract_id) const {
    std::shared_lock import_lock(token_import_mutex_);
    const auto       found = projected_imports_.find(contract_id);
    return found == projected_imports_.end() ? std::nullopt
                                             : std::optional<std::pair<TokenId, std::uint32_t>>(found->second);
}

void DagCache::project_token_import(const Transaction& transaction) {
    // A replay can reach an import before any index pass has recorded it. The import has no
    // balance effect of its own, so recording it here only books the calls after it.
    const auto imported = legacy_import(transaction);
    if (!imported.has_value()) {
        return;
    }
    load_token_imports();
    std::unique_lock import_lock(token_import_mutex_);
    projected_imports_.insert_or_assign(imported->contract_id,
                                        std::pair { imported->token_id, imported->decimals });
}

std::optional<DagCache::TokenImport> DagCache::token_import(const TokenId& token_id) {
    ensure_contract_catalog();
    load_token_imports();
    std::shared_lock import_lock(token_import_mutex_);
    const auto       found = token_imports_.find(token_id);
    return found == token_imports_.end() ? std::nullopt : std::optional<TokenImport>(found->second);
}

std::optional<DagCache::TokenImport> DagCache::contract_import(const ActorId& contract_id) {
    ensure_contract_catalog();
    load_token_imports();
    std::shared_lock import_lock(token_import_mutex_);
    const auto       found = std::ranges::find_if(token_imports_, [&](const auto& entry) {
        return entry.second.contract_id == contract_id;
    });
    return found == token_imports_.end() ? std::nullopt : std::optional<TokenImport>(found->second);
}

std::vector<DagCache::TokenImport> DagCache::token_imports() {
    ensure_contract_catalog();
    load_token_imports();
    std::shared_lock         import_lock(token_import_mutex_);
    std::vector<TokenImport> result;
    result.reserve(token_imports_.size());
    for (const auto& [_, record] : token_imports_) {
        result.push_back(record);
    }
    return result;
}

std::uint32_t DagCache::decimal_places(const BigNumberFloat& amount) {
    auto       value = amount.to_string();
    const auto dot   = value.find('.');
    if (dot == std::string::npos) {
        return 0;
    }
    while (!value.empty() && value.back() == '0') {
        value.pop_back();
    }
    return static_cast<std::uint32_t>(std::min<std::size_t>(18, value.size() - dot - 1));
}

std::optional<TokenId> DagCache::index_legacy_transaction(const Transaction&                    transaction,
                                                          std::map<TokenId, LegacyTokenRecord>& records) {
    std::optional<TokenId> changed;
    if (!transaction.token().is_zero()) {
        const auto [record, created] =
            records.try_emplace(transaction.token(), LegacyTokenRecord { .token_id = transaction.token() });
        const auto decimals = decimal_places(transaction.amount());
        if (created || decimals > record->second.decimals) {
            record->second.decimals = std::max(record->second.decimals, decimals);
            changed                 = transaction.token();
        }
    }
    if (transaction.type() != TransactionType::InitContract || transaction.receiver().is_zero()
        || !transaction.meta().has_value()
        || !Json::deserialize<TokenDataShort>(*transaction.meta()).has_value()) {
        return changed;
    }
    auto& record =
        records.try_emplace(transaction.receiver(), LegacyTokenRecord { .token_id = transaction.receiver() })
            .first->second;
    record.owner_id         = transaction.sender();
    record.meta             = transaction.meta();
    record.count            = transaction.amount();
    record.section          = transaction.section();
    record.transaction_hash = transaction.hash();
    return transaction.receiver();
}

bool DagCache::load_legacy_tokens() {
    std::lock_guard lock(mutex_);
    if (legacy_tokens_loaded_) {
        return true;
    }
    if (!init_db()) {
        return false;
    }
    std::map<TokenId, LegacyTokenRecord> records;
    for (const auto& row : cache_db_->select_all("legacy_tokens")) {
        const auto token = TokenId::create(row_value(row, "token_id").value_or(""));
        if (!token.has_value()) {
            continue;
        }
        LegacyTokenRecord record { .token_id = token.value() };
        try {
            record.decimals = static_cast<std::uint32_t>(std::stoul(row_value(row, "decimals").value_or("0")));
        } catch (const std::exception&) {
            continue;
        }
        if (const auto owner = row_value(row, "owner_id"); owner.has_value()) {
            const auto owner_id = ActorId::create(owner.value());
            const auto count    = BigNumberFloat::create(row_value(row, "count").value_or("0"));
            const auto section  = SectionId::create(row_value(row, "section").value_or(""));
            if (!owner_id.has_value() || !count.has_value() || !section.has_value()) {
                continue;
            }
            record.owner_id         = owner_id.value();
            record.meta             = row_value(row, "meta");
            record.count            = count.value();
            record.section          = section.value();
            record.transaction_hash = row_value(row, "transaction_hash");
        }
        records.insert_or_assign(token.value(), std::move(record));
    }
    legacy_tokens_        = std::move(records);
    legacy_tokens_loaded_ = true;
    return true;
}

bool DagCache::write_legacy_tokens(const std::map<TokenId, LegacyTokenRecord>& records,
                                   const std::set<TokenId>&                    changed) {
    for (const auto& token_id : changed) {
        const auto record = records.find(token_id);
        if (record == records.end()) {
            continue;
        }
        const auto& value = record->second;
        DbRow       row { { "token_id", token_id.to_string() }, { "decimals", std::to_string(value.decimals) } };
        if (value.owner_id.has_value()) {
            row.insert_or_assign("owner_id", value.owner_id->to_string());
            row.insert_or_assign("meta", value.meta.value_or(""));
            row.insert_or_assign("count", value.count.to_string());
            row.insert_or_assign("section", value.section.value_or(SectionId(0)).to_string());
            row.insert_or_assign("transaction_hash", value.transaction_hash.value_or(""));
        }
        if (!cache_db_->replace("legacy_tokens", row)) {
            return false;
        }
    }
    return true;
}

bool DagCache::legacy_tokens_follow_cache() {
    return !cache_db_->select("SELECT follows_cache FROM legacy_token_meta WHERE id = 1 AND follows_cache = 1")
                .empty();
}

bool DagCache::mark_legacy_tokens_follow_cache() {
    return cache_db_->replace("legacy_token_meta", { { "id", "1" }, { "follows_cache", "1" } });
}

bool DagCache::rebuild_legacy_tokens() {
    std::lock_guard lock(mutex_);
    if (!init_db() || dag == nullptr) {
        return false;
    }
    std::map<TokenId, LegacyTokenRecord> records;
    std::set<TokenId>                    changed;
    const auto                           first = std::max(dag->first_saved_section(), SectionId(0));
    std::map<SectionId, Section>         sections;
    SectionId                            read_through = first - 1;
    for (auto section_id = first; section_id <= cached_section_; ++section_id) {
        if (section_id > read_through) {
            sections.clear();
            read_through = std::min(cached_section_, section_id + Pack::SECTIONS_PER_FRAME - 1);
            sections     = dag->read_section_batch(section_id, read_through);
        }
        const auto section = sections.find(section_id);
        if (section == sections.end()) {
            continue;
        }
        for (const auto& transaction : section->second.transactions) {
            if (const auto token = index_legacy_transaction(transaction, records)) {
                changed.insert(token.value());
            }
        }
    }
    if (!cache_db_->query("BEGIN IMMEDIATE TRANSACTION")) {
        return false;
    }
    if (!cache_db_->query("DELETE FROM legacy_tokens") || !write_legacy_tokens(records, changed)
        || !mark_legacy_tokens_follow_cache() || !cache_db_->query("COMMIT")) {
        static_cast<void>(cache_db_->query("ROLLBACK"));
        return false;
    }
    legacy_tokens_        = std::move(records);
    legacy_tokens_loaded_ = true;
    return true;
}

std::optional<std::pair<std::vector<DagCache::LegacyTokenRecord>, SectionId>> DagCache::indexed_legacy_tokens() {
    std::lock_guard lock(mutex_);
    if (!init_db()) {
        return std::nullopt;
    }
    // An index that predates the cache-pass indexing is rebuilt once from the history.
    if (!legacy_tokens_follow_cache() && !rebuild_legacy_tokens()) {
        return std::nullopt;
    }
    if (!load_legacy_tokens()) {
        return std::nullopt;
    }
    if (cached_section_ < SectionId(0)) {
        return std::pair { std::vector<LegacyTokenRecord> {}, SectionId(-1) };
    }
    std::vector<LegacyTokenRecord> result;
    result.reserve(legacy_tokens_.size());
    for (const auto& [_, record] : legacy_tokens_) {
        result.push_back(record);
    }
    return std::pair { std::move(result), cached_section_ };
}
