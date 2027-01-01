/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/intent_store.h"

#include <algorithm>
#include <charconv>
#include <limits>

#include "utils/db_connector.h"
#include "utils/exc_utils_base64.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view CreateIntentTable =
            "CREATE TABLE IF NOT EXISTS consensus_intents (hash TEXT PRIMARY KEY, sender TEXT NOT NULL, "
            "nonce INTEGER NOT NULL, expires_height INTEGER NOT NULL, payload TEXT NOT NULL)";
        constexpr std::string_view CreateSenderNonceIndex =
            "CREATE UNIQUE INDEX IF NOT EXISTS consensus_intents_sender_nonce "
            "ON consensus_intents(sender, nonce)";
        constexpr std::string_view CreateExpiryIndex =
            "CREATE INDEX IF NOT EXISTS consensus_intents_expiry ON consensus_intents(expires_height)";
        constexpr std::string_view CreateReceiptTable =
            "CREATE TABLE IF NOT EXISTS consensus_intent_receipts (hash TEXT PRIMARY KEY, payload TEXT NOT NULL)";
        constexpr std::string_view CreateNonceTable =
            "CREATE TABLE IF NOT EXISTS consensus_intent_nonces (sender TEXT PRIMARY KEY, nonce INTEGER NOT NULL)";
        // The requests this device signed. A displaced transfer waits for its replacement, which it names after
        constexpr std::string_view CreateLocalIntentTable =
            "CREATE TABLE IF NOT EXISTS consensus_local_intents (hash TEXT PRIMARY KEY, generation INTEGER NOT NULL, "
            "displaced INTEGER NOT NULL, replacement TEXT NOT NULL)";
        // Which request took a nonce: a light client whose request lost it signs it again only with the proof.
        // A light request lives 10 000 heights
        constexpr std::uint64_t    FinalNonceHeights = 12'000;
        constexpr std::string_view CreateFinalNonceTable =
            "CREATE TABLE IF NOT EXISTS consensus_final_nonces (sender TEXT NOT NULL, nonce INTEGER NOT NULL, "
            "height INTEGER NOT NULL, intent TEXT NOT NULL, PRIMARY KEY (sender, nonce))";
        constexpr std::string_view CreateFinalNonceHeightIndex =
            "CREATE INDEX IF NOT EXISTS consensus_final_nonces_height ON consensus_final_nonces(height)";
        constexpr std::string_view CreateAppliedCheckpointTable =
            "CREATE TABLE IF NOT EXISTS consensus_applied_checkpoint (slot TEXT PRIMARY KEY, "
            "height INTEGER NOT NULL, header_hash TEXT NOT NULL)";

        template <typename T>
        std::string encode(const T& value) {
            return Utils::to_base64(MessagePack::serialize(value));
        }

        std::expected<std::string, ConsensusError> encode_request(const IntentEnvelope& envelope) {
            auto request = envelope;
            if (is_contract_operation(request.intent.operation)) {
                const auto metadata = contract_intent_request_metadata(request.metadata);
                if (!metadata.has_value())
                    return std::unexpected(metadata.error());
                request.metadata = metadata.value();
            }
            return encode(request);
        }

        // A request with a final receipt needs no mark, unless an earlier request names it as its replacement
        bool forget_local(DbConnector& database, const std::string& hash) {
            return database.query("DELETE FROM consensus_local_intents WHERE hash = :hash AND replacement = ''",
                                  "consensus_local_intents",
                                  { { "hash", hash } });
        }

        template <typename T>
        std::expected<T, ConsensusError> decode(std::string_view encoded) {
            const auto bytes = Utils::from_base64(std::string(encoded));
            if (!bytes.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto value = MessagePack::deserialize<T>(bytes.value());
            return value.has_value() ? std::expected<T, ConsensusError>(std::move(value.value()))
                                     : std::unexpected(ConsensusError::StorageFailure);
        }
    } // namespace

    IntentStore::IntentStore(std::filesystem::path database_path)
        : database_path_(std::move(database_path)) {
    }

    IntentStore::~IntentStore() = default;

    std::expected<void, ConsensusError> IntentStore::open() {
        std::lock_guard lock(mutex_);
        if (database_ && database_->is_open()) {
            return {};
        }
        std::error_code error;
        if (!database_path_.parent_path().empty()) {
            std::filesystem::create_directories(database_path_.parent_path(), error);
        }
        if (error) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        database_ = std::make_unique<DbConnector>(database_path_);
        if (!database_->open()) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto journal_mode = database_->select("PRAGMA journal_mode=WAL");
        if (journal_mode.size() != 1 || !journal_mode.front().contains("journal_mode")
            || journal_mode.front().at("journal_mode") != "wal" || !database_->query("PRAGMA synchronous=FULL")
            || !database_->query(std::string(CreateIntentTable))
            || !database_->query(std::string(CreateSenderNonceIndex))
            || !database_->query(std::string(CreateExpiryIndex))
            || !database_->query(std::string(CreateReceiptTable))
            || !database_->query("CREATE TABLE IF NOT EXISTS consensus_light_receipt_proofs (hash TEXT PRIMARY "
                                 "KEY, payload TEXT NOT NULL)")
            || !database_->query(std::string(CreateNonceTable))
            || !database_->query(std::string(CreateLocalIntentTable))
            || !database_->query(std::string(CreateFinalNonceTable))
            || !database_->query(std::string(CreateFinalNonceHeightIndex))
            || !database_->query(std::string(CreateAppliedCheckpointTable))) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto integrity = database_->select("PRAGMA quick_check");
        if (integrity.size() != 1 || !integrity.front().contains("quick_check")
            || integrity.front().at("quick_check") != "ok") {
            database_.reset();
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> IntentStore::put(const IntentEnvelope&      envelope,
                                                         std::optional<LocalIntent> local) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto     hash            = hash_intent(envelope.intent);
        constexpr auto maximum_integer = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (envelope.intent.account_nonce > maximum_integer
            || envelope.intent.expires_after_height > maximum_integer) {
            return std::unexpected(ConsensusError::InvalidIntent);
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto fail = [&](ConsensusError error) -> std::expected<void, ConsensusError> {
            database_->query("ROLLBACK");
            return std::unexpected(error);
        };
        const auto request = encode_request(envelope);
        if (!request.has_value())
            return fail(request.error());
        const auto& encoded    = request.value();
        const auto hash_match = database_->select("SELECT hash, payload FROM consensus_intents WHERE hash = ?",
                                                  "consensus_intents",
                                                  { { "hash", hash } });
        const auto receipts   = database_->select("SELECT payload FROM consensus_intent_receipts WHERE hash = ?",
                                                "consensus_intent_receipts",
                                                  { { "hash", hash } });
        if (!hash_match.empty()) {
            if (hash_match.size() != 1 || !hash_match.front().contains("payload")
                || hash_match.front().at("payload") != encoded) {
                return fail(ConsensusError::DuplicateIntent);
            }
            const IntentReceipt accepted { .intent_hash = hash, .status = IntentStatus::Accepted };
            if ((!receipts.empty()
                 && (receipts.size() != 1 || !receipts.front().contains("payload")
                     || receipts.front().at("payload") != encode(accepted)))
                || (receipts.empty()
                    && !database_->replace("consensus_intent_receipts",
                                           { { "hash", hash }, { "payload", encode(accepted) } }))) {
                return fail(ConsensusError::StorageFailure);
            }
            if (!database_->query("COMMIT")) {
                return fail(ConsensusError::StorageFailure);
            }
            return {};
        }
        if (!receipts.empty()) {
            if (receipts.size() != 1 || !receipts.front().contains("payload")) {
                return fail(ConsensusError::StorageFailure);
            }
            const auto stored_receipt = decode<IntentReceipt>(receipts.front().at("payload"));
            if (!stored_receipt.has_value() || stored_receipt.value().intent_hash != hash
                || stored_receipt.value().status == IntentStatus::Accepted) {
                return fail(ConsensusError::StorageFailure);
            }
            return fail(ConsensusError::DuplicateIntent);
        }
        const auto sender_matches = database_->select("SELECT hash, nonce FROM consensus_intents WHERE sender = ?",
                                                      "consensus_intents",
                                                      { { "sender", envelope.intent.sender.to_string() } });
        const auto nonce          = std::to_string(envelope.intent.account_nonce);
        if (std::ranges::any_of(sender_matches, [&nonce](const DbRow& row) {
                return row.contains("nonce") && row.at("nonce") == nonce;
            })) {
            return fail(ConsensusError::DuplicateIntent);
        }
        const IntentReceipt accepted { .intent_hash = hash, .status = IntentStatus::Accepted };
        if (!database_->insert("consensus_intents",
                               { { "hash", hash },
                                 { "sender", envelope.intent.sender.to_string() },
                                 { "nonce", std::to_string(envelope.intent.account_nonce) },
                                 { "expires_height", std::to_string(envelope.intent.expires_after_height) },
                                 { "payload", encoded } })
            || !database_->replace("consensus_intent_receipts",
                                   { { "hash", hash }, { "payload", encode(accepted) } })) {
            return fail(ConsensusError::StorageFailure);
        }
        if (local.has_value()) {
            std::uint64_t generation = 0;
            // The displaced request leaves with its replacement in one transaction: a crash between them would
            // sign the transfer once more after the restart
            if (!local.value().replaces.empty()) {
                const auto previous = database_->select(
                    "SELECT generation, displaced, replacement FROM consensus_local_intents WHERE hash = ?",
                    "consensus_local_intents",
                    { { "hash", local.value().replaces } });
                if (previous.size() != 1 || !previous.front().contains("generation")
                    || !previous.front().contains("displaced") || !previous.front().contains("replacement")
                    || previous.front().at("displaced") != "1" || !previous.front().at("replacement").empty())
                    return fail(ConsensusError::InvalidIntent);
                const auto& text   = previous.front().at("generation");
                const auto  parsed = std::from_chars(text.data(), text.data() + text.size(), generation);
                if (parsed.ec != std::errc {} || parsed.ptr != text.data() + text.size()
                    || generation >= MaximumIntentReplacements)
                    return fail(ConsensusError::InvalidIntent);
                ++generation;
                if (!database_->update("consensus_local_intents",
                                       { { "replacement", hash } },
                                       { { "hash", local.value().replaces } })
                    || !database_->delete_row("consensus_intents", { { "hash", local.value().replaces } }))
                    return fail(ConsensusError::StorageFailure);
            }
            if (!database_->replace("consensus_local_intents",
                                    { { "hash", hash },
                                      { "generation", std::to_string(generation) },
                                      { "displaced", "0" },
                                      { "replacement", "" } }))
                return fail(ConsensusError::StorageFailure);
        }
        if (!database_->query("COMMIT")) {
            return fail(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> IntentStore::erase(const std::vector<std::string>& intent_hashes) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        for (const auto& hash : intent_hashes) {
            if (!database_->delete_row("consensus_intents", { { "hash", hash } })) {
                database_->query("ROLLBACK");
                return std::unexpected(ConsensusError::StorageFailure);
            }
        }
        if (!database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> IntentStore::expire(const std::vector<std::string>& intent_hashes) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (intent_hashes.empty()) {
            return {};
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        for (const auto& hash : intent_hashes) {
            const IntentReceipt receipt {
                .intent_hash = hash,
                .status      = IntentStatus::Expired,
                .error       = ConsensusError::IntentExpired,
            };
            if (!database_->replace("consensus_intent_receipts",
                                    { { "hash", hash }, { "payload", encode(receipt) } })
                || !database_->delete_row("consensus_intents", { { "hash", hash } })
                || !forget_local(*database_, hash)) {
                database_->query("ROLLBACK");
                return std::unexpected(ConsensusError::StorageFailure);
            }
        }
        if (!database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> IntentStore::reject(const std::vector<std::string>& intent_hashes,
                                                            ConsensusError                  error) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (intent_hashes.empty()) {
            return {};
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        for (const auto& hash : intent_hashes) {
            const IntentReceipt receipt {
                .intent_hash = hash,
                .status      = IntentStatus::Rejected,
                .error       = error,
            };
            const auto pending = database_->select("SELECT payload FROM consensus_intents WHERE hash = ?",
                                                   "consensus_intents",
                                                   { { "hash", hash } });
            const auto stored_receipts =
                database_->select("SELECT payload FROM consensus_intent_receipts WHERE hash = ?",
                                  "consensus_intent_receipts",
                                  { { "hash", hash } });
            if (pending.empty()) {
                if (stored_receipts.size() == 1 && stored_receipts.front().contains("payload")
                    && stored_receipts.front().at("payload") == encode(receipt)) {
                    continue;
                }
                database_->query("ROLLBACK");
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const IntentReceipt accepted { .intent_hash = hash, .status = IntentStatus::Accepted };
            if (pending.size() != 1 || stored_receipts.size() != 1 || !stored_receipts.front().contains("payload")
                || stored_receipts.front().at("payload") != encode(accepted)) {
                database_->query("ROLLBACK");
                return std::unexpected(ConsensusError::StorageFailure);
            }
            if (!database_->replace("consensus_intent_receipts",
                                    { { "hash", hash }, { "payload", encode(receipt) } })
                || !database_->delete_row("consensus_intents", { { "hash", hash } })
                || !forget_local(*database_, hash)) {
                database_->query("ROLLBACK");
                return std::unexpected(ConsensusError::StorageFailure);
            }
        }
        if (!database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<std::vector<IntentEnvelope>, ConsensusError> IntentStore::load_pending() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        std::vector<IntentEnvelope> result;
        const auto                  rows =
            database_->select("SELECT payload FROM consensus_intents ORDER BY sender ASC, nonce ASC");
        result.reserve(rows.size());
        for (const auto& row : rows) {
            if (!row.contains("payload")) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            auto envelope = decode<IntentEnvelope>(row.at("payload"));
            if (!envelope.has_value()) {
                return std::unexpected(envelope.error());
            }
            result.push_back(std::move(envelope.value()));
        }
        return result;
    }

    std::expected<void, ConsensusError> IntentStore::reset_finalized_state() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        if (!database_->query("DELETE FROM consensus_intent_nonces")
            || !database_->query("DELETE FROM consensus_applied_checkpoint") || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<std::size_t, ConsensusError> IntentStore::drop_light_nonces() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (database_->select("SELECT height FROM consensus_applied_checkpoint WHERE slot = 'light'").empty()) {
            return std::size_t { 0 };
        }
        const auto current =
            database_->select("SELECT height FROM consensus_applied_checkpoint WHERE slot = 'current'");
        if (current.size() > 1 || (current.size() == 1 && !current.front().contains("height"))) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto fail = [&]() -> std::expected<std::size_t, ConsensusError> {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        };
        std::size_t dropped = 0;
        const auto  rows    = database_->select("SELECT sender, nonce FROM consensus_intent_nonces");
        if (current.empty()) {
            // Without a full height the replay starts from the activation, as on a new node
            if (!database_->query("DELETE FROM consensus_intent_nonces")) {
                return fail();
            }
            dropped = rows.size();
        }
        for (const auto& row : current.empty() ? std::vector<DbRow> {} : rows) {
            if (!row.contains("sender") || !row.contains("nonce")) {
                return fail();
            }
            const auto final = database_->select("SELECT max(nonce) AS nonce FROM consensus_final_nonces "
                                                 "WHERE sender = :sender AND height <= :height",
                                                 "consensus_final_nonces",
                                                 { { "sender", row.at("sender") },
                                                   { "height", current.front().at("height") } });
            // A sender without a final request in the kept heights keeps the nonce of the snapshot
            if (final.size() != 1 || !final.front().contains("nonce") || final.front().at("nonce").empty()
                || final.front().at("nonce") == row.at("nonce")) {
                continue;
            }
            if (!database_->replace("consensus_intent_nonces",
                                    { { "sender", row.at("sender") }, { "nonce", final.front().at("nonce") } })) {
                return fail();
            }
            ++dropped;
        }
        if (!database_->query("DELETE FROM consensus_applied_checkpoint WHERE slot = 'light'")
            || !database_->query("COMMIT")) {
            return fail();
        }
        return dropped;
    }

    std::expected<void, ConsensusError> IntentStore::adopt_state(const std::map<ActorId, std::uint64_t>& nonces,
                                                                 const AppliedCheckpoint& checkpoint) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION"))
            return std::unexpected(ConsensusError::StorageFailure);
        const auto rollback = [&] {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        };
        for (const auto* table :
             { "consensus_intent_nonces", "consensus_final_nonces", "consensus_applied_checkpoint" })
            if (!database_->query(std::string("DELETE FROM ") + table))
                return rollback();
        for (const auto& [sender, nonce] : nonces)
            if (nonce > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                || !database_->replace("consensus_intent_nonces",
                                       { { "sender", sender.to_string() }, { "nonce", std::to_string(nonce) } }))
                return rollback();
        if (!database_->replace("consensus_applied_checkpoint",
                                { { "slot", "current" },
                                  { "height", std::to_string(checkpoint.height) },
                                  { "header_hash", checkpoint.header_hash } })
            || !database_->query("COMMIT"))
            return rollback();
        return {};
    }

    std::expected<void, ConsensusError> IntentStore::initialize_continuation_nonces(
        const std::map<ActorId, std::uint64_t>& nonces) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION"))
            return std::unexpected(ConsensusError::StorageFailure);
        const auto rollback = [&] {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        };
        for (const auto& [sender, nonce] : nonces) {
            if (sender.is_zero() || nonce == 0 || nonce > std::numeric_limits<std::int64_t>::max()
                || !database_->query("INSERT INTO consensus_intent_nonces(sender, nonce) "
                                     "SELECT :sender, :nonce WHERE NOT EXISTS "
                                     "(SELECT 1 FROM consensus_applied_checkpoint)",
                                     "consensus_intent_nonces",
                                     { { "sender", sender.to_string() }, { "nonce", std::to_string(nonce) } }))
                return rollback();
        }
        if (!database_->query("COMMIT"))
            return rollback();
        return {};
    }

    std::expected<std::map<ActorId, std::uint64_t>, ConsensusError> IntentStore::load_committed_nonces() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        std::map<ActorId, std::uint64_t> result;
        for (const auto& row : database_->select("SELECT sender, nonce FROM consensus_intent_nonces")) {
            if (!row.contains("sender") || !row.contains("nonce")) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto    sender     = ActorId::create(row.at("sender"));
            std::uint64_t nonce      = 0;
            const auto&   nonce_text = row.at("nonce");
            const auto parsed = std::from_chars(nonce_text.data(), nonce_text.data() + nonce_text.size(), nonce);
            if (!sender.has_value() || parsed.ec != std::errc {}
                || parsed.ptr != nonce_text.data() + nonce_text.size()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            result.emplace(sender.value(), nonce);
        }
        return result;
    }

    std::expected<std::optional<AppliedCheckpoint>, ConsensusError> IntentStore::load_applied_checkpoint() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto rows = database_->select(
            "SELECT height, header_hash FROM consensus_applied_checkpoint WHERE slot = 'current'");
        if (rows.empty()) {
            return std::optional<AppliedCheckpoint> {};
        }
        if (rows.size() != 1 || !rows.front().contains("height") || !rows.front().contains("header_hash")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        std::uint64_t height      = 0;
        const auto&   height_text = rows.front().at("height");
        const auto parsed = std::from_chars(height_text.data(), height_text.data() + height_text.size(), height);
        if (parsed.ec != std::errc {} || parsed.ptr != height_text.data() + height_text.size()
            || rows.front().at("header_hash").empty()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return std::optional<AppliedCheckpoint>(AppliedCheckpoint {
            .height      = height,
            .header_hash = rows.front().at("header_hash"),
        });
    }

    std::expected<void, ConsensusError> IntentStore::commit_finalized(
        const std::vector<std::pair<IntentEnvelope, IntentReceipt>>& finalized,
        std::optional<AppliedCheckpoint>                             checkpoint,
        bool                                                         synced) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (finalized.empty() && !checkpoint.has_value()) {
            return {};
        }
        std::optional<AppliedCheckpoint> stored_checkpoint;
        const auto                       checkpoint_rows = database_->select(
            "SELECT height, header_hash FROM consensus_applied_checkpoint WHERE slot = 'current'");
        if (checkpoint_rows.size() > 1) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        if (!checkpoint_rows.empty()) {
            if (!checkpoint_rows.front().contains("height") || !checkpoint_rows.front().contains("header_hash")) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            std::uint64_t height      = 0;
            const auto&   height_text = checkpoint_rows.front().at("height");
            const auto    parsed =
                std::from_chars(height_text.data(), height_text.data() + height_text.size(), height);
            if (parsed.ec != std::errc {} || parsed.ptr != height_text.data() + height_text.size()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            stored_checkpoint = AppliedCheckpoint {
                .height      = height,
                .header_hash = checkpoint_rows.front().at("header_hash"),
            };
        }
        constexpr auto maximum_integer = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (stored_checkpoint.has_value()
            && (stored_checkpoint.value().header_hash.empty()
                || stored_checkpoint.value().height > maximum_integer)) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        if (checkpoint.has_value() && checkpoint.value().header_hash.empty()) {
            return std::unexpected(ConsensusError::InvalidRoot);
        }
        if (checkpoint.has_value() && checkpoint.value().height > maximum_integer) {
            return std::unexpected(ConsensusError::InvalidHeight);
        }
        if (checkpoint.has_value() && stored_checkpoint.has_value()
            && checkpoint.value() != stored_checkpoint.value()
            && (stored_checkpoint.value().height == std::numeric_limits<std::uint64_t>::max()
                || checkpoint.value().height != stored_checkpoint.value().height + 1)) {
            return std::unexpected(ConsensusError::InvalidHeight);
        }
        std::map<ActorId, std::uint64_t> committed_nonces;
        for (const auto& row : database_->select("SELECT sender, nonce FROM consensus_intent_nonces")) {
            if (!row.contains("sender") || !row.contains("nonce")) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto    sender     = ActorId::create(row.at("sender"));
            std::uint64_t nonce      = 0;
            const auto&   nonce_text = row.at("nonce");
            const auto parsed = std::from_chars(nonce_text.data(), nonce_text.data() + nonce_text.size(), nonce);
            if (!sender.has_value() || parsed.ec != std::errc {}
                || parsed.ptr != nonce_text.data() + nonce_text.size()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            committed_nonces.emplace(sender.value(), nonce);
        }
        // The requests of this node wait for the disk as before
        const auto full =
            std::unique_ptr<DbConnector, void (*)(DbConnector*)>(synced ? nullptr : database_.get(),
                                                                 [](DbConnector* database) {
                                                                     static_cast<void>(database->query(
                                                                         "PRAGMA synchronous=FULL"));
                                                                 });
        if (!synced) {
            static_cast<void>(database_->query("PRAGMA synchronous=NORMAL"));
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        for (const auto& [envelope, receipt] : finalized) {
            const auto request = encode_request(envelope);
            if (!request.has_value()) {
                database_->query("ROLLBACK");
                return std::unexpected(request.error());
            }
            const auto hash = hash_intent(envelope.intent);
            // The hash names the request without its signature, so the copy here may carry another signature
            const auto pending = database_->select("SELECT hash FROM consensus_intents WHERE hash = ?",
                                                   "consensus_intents",
                                                   { { "hash", hash } });
            if (envelope.intent.account_nonce <= committed_nonces[envelope.intent.sender]) {
                const auto stored_receipt =
                    database_->select("SELECT payload FROM consensus_intent_receipts WHERE hash = ?",
                                      "consensus_intent_receipts",
                                      { { "hash", hash } });
                if (!pending.empty() || stored_receipt.size() != 1 || !stored_receipt.front().contains("payload")
                    || stored_receipt.front().at("payload") != encode(receipt)) {
                    database_->query("ROLLBACK");
                    return std::unexpected(ConsensusError::StorageFailure);
                }
                continue;
            }
            if ((receipt.status != IntentStatus::Finalized && receipt.status != IntentStatus::Rejected)
                || receipt.intent_hash != hash
                || envelope.intent.account_nonce != committed_nonces[envelope.intent.sender] + 1
                || pending.size() > 1
                || !database_->replace("consensus_intent_receipts",
                                       { { "hash", hash }, { "payload", encode(receipt) } })
                || !database_->replace("consensus_intent_nonces",
                                       { { "sender", envelope.intent.sender.to_string() },
                                         { "nonce", std::to_string(envelope.intent.account_nonce) } })
                || !database_->delete_row("consensus_intents", { { "hash", hash } })
                || !forget_local(*database_, hash)
                || !database_->replace("consensus_final_nonces",
                                       { { "sender", envelope.intent.sender.to_string() },
                                         { "nonce", std::to_string(envelope.intent.account_nonce) },
                                         { "height", std::to_string(receipt.consensus_height) },
                                         { "intent", encode(envelope.intent) } })) {
                database_->query("ROLLBACK");
                return std::unexpected(ConsensusError::StorageFailure);
            }
            // A locally queued cancellation or replacement can lose to a different certified request.
            const auto competitors =
                database_->select("SELECT hash, nonce, payload FROM consensus_intents WHERE sender = ?",
                                  "consensus_intents",
                                  { { "sender", envelope.intent.sender.to_string() } });
            for (const auto& candidate : competitors) {
                if (!candidate.contains("hash") || !candidate.contains("nonce") || !candidate.contains("payload")) {
                    database_->query("ROLLBACK");
                    return std::unexpected(ConsensusError::StorageFailure);
                }
                if (candidate.at("nonce") != std::to_string(envelope.intent.account_nonce))
                    continue;
                // Another device of the account took the nonce: a transfer of this one is signed again
                const auto lost  = decode<IntentEnvelope>(candidate.at("payload"));
                const auto local = database_->select("SELECT hash FROM consensus_local_intents WHERE hash = ?",
                                                     "consensus_local_intents",
                                                     { { "hash", candidate.at("hash") } });
                if (lost.has_value() && lost.value().intent.operation == IntentOperation::Transfer
                    && local.size() == 1) {
                    if (!database_->update("consensus_local_intents",
                                           { { "displaced", "1" } },
                                           { { "hash", candidate.at("hash") } })) {
                        database_->query("ROLLBACK");
                        return std::unexpected(ConsensusError::StorageFailure);
                    }
                    continue;
                }
                const IntentReceipt rejected { .intent_hash = candidate.at("hash"),
                                               .status      = IntentStatus::Rejected,
                                               .error       = ConsensusError::InvalidNonce };
                if (!database_->replace("consensus_intent_receipts",
                                        { { "hash", rejected.intent_hash }, { "payload", encode(rejected) } })
                    || !database_->delete_row("consensus_intents", { { "hash", rejected.intent_hash } })
                    || !forget_local(*database_, rejected.intent_hash)) {
                    database_->query("ROLLBACK");
                    return std::unexpected(ConsensusError::StorageFailure);
                }
            }
            committed_nonces[envelope.intent.sender] = envelope.intent.account_nonce;
        }
        if (checkpoint.has_value() && checkpoint.value().height > FinalNonceHeights
            && !database_->query("DELETE FROM consensus_final_nonces WHERE height < :height",
                                 "consensus_final_nonces",
                                 { { "height", std::to_string(checkpoint.value().height - FinalNonceHeights) } })) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        if (checkpoint.has_value()
            && !database_->replace("consensus_applied_checkpoint",
                                   { { "slot", "current" },
                                     { "height", std::to_string(checkpoint.value().height) },
                                     { "header_hash", checkpoint.value().header_hash } })) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        if (!database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<std::uint64_t, ConsensusError> IntentStore::forget_receipts_before(std::uint64_t height) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        // A row is written again when its request becomes final, so the final rows stand in the order of the
        // heights. A refused or expired request has no height: it goes with the final ones after it
        std::string last;
        for (std::string after = "0"; last.empty();) {
            const auto rows = database_->select(
                "SELECT rowid AS place, payload FROM consensus_intent_receipts "
                "WHERE rowid > "
                + after + " ORDER BY rowid LIMIT 1000");
            bool newer = rows.size() < 1000;
            for (const auto& row : rows) {
                const auto receipt = decode<IntentReceipt>(row.at("payload"));
                if (!receipt.has_value() || receipt.value().consensus_height >= height) {
                    newer = true;
                    break;
                }
                if (receipt.value().consensus_height != 0)
                    last = row.at("place");
            }
            if (newer)
                break;
            after = rows.back().at("place");
        }
        if (last.empty())
            return 0;
        // A request that still waits needs its answer
        if (!database_->query("DELETE FROM consensus_intent_receipts WHERE rowid <= " + last
                              + " AND hash NOT IN (SELECT hash FROM consensus_intents)"))
            return std::unexpected(ConsensusError::StorageFailure);
        const auto gone = database_->select("SELECT changes() AS gone");
        return gone.size() == 1 ? std::stoull(gone.front().at("gone")) : 0;
    }

    std::expected<std::optional<IntentReceipt>, ConsensusError> IntentStore::receipt(
        std::string_view intent_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto rows = database_->select("SELECT payload FROM consensus_intent_receipts WHERE hash = ?",
                                            "consensus_intent_receipts",
                                            { { "hash", std::string(intent_hash) } });
        if (rows.empty()) {
            return std::optional<IntentReceipt> {};
        }
        if (rows.size() != 1 || !rows.front().contains("payload")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        auto value = decode<IntentReceipt>(rows.front().at("payload"));
        return value.has_value()
                   ? std::expected<std::optional<IntentReceipt>, ConsensusError>(std::move(value.value()))
                   : std::unexpected(value.error());
    }

    std::expected<std::string, ConsensusError> IntentStore::resolve(std::string_view intent_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        std::string hash(intent_hash);
        for (std::uint64_t step = 0; step <= MaximumIntentReplacements; ++step) {
            const auto rows = database_->select("SELECT replacement FROM consensus_local_intents WHERE hash = ?",
                                                "consensus_local_intents",
                                                { { "hash", hash } });
            if (rows.empty() || !rows.front().contains("replacement") || rows.front().at("replacement").empty())
                return hash;
            hash = rows.front().at("replacement");
        }
        return std::unexpected(ConsensusError::StorageFailure);
    }

    std::expected<std::vector<IntentStore::DisplacedIntent>, ConsensusError> IntentStore::displaced() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        std::vector<DisplacedIntent> result;
        const auto                   rows = database_->select(
            "SELECT consensus_intents.payload AS payload, consensus_local_intents.generation AS generation "
                              "FROM consensus_intents JOIN consensus_local_intents ON consensus_local_intents.hash = "
                              "consensus_intents.hash WHERE consensus_local_intents.displaced = 1 AND "
                              "consensus_local_intents.replacement = '' ORDER BY consensus_intents.sender, "
                              "consensus_intents.nonce");
        for (const auto& row : rows) {
            if (!row.contains("payload") || !row.contains("generation"))
                return std::unexpected(ConsensusError::StorageFailure);
            auto          envelope   = decode<IntentEnvelope>(row.at("payload"));
            std::uint64_t generation = 0;
            const auto&   text       = row.at("generation");
            const auto    parsed     = std::from_chars(text.data(), text.data() + text.size(), generation);
            if (!envelope.has_value() || parsed.ec != std::errc {} || parsed.ptr != text.data() + text.size())
                return std::unexpected(ConsensusError::StorageFailure);
            result.push_back({ .envelope = std::move(envelope.value()), .generation = generation });
        }
        return result;
    }

    std::expected<std::optional<TransactionIntentV2>, ConsensusError> IntentStore::nonce_holder(
        const ActorId& sender,
        std::uint64_t  nonce) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        const auto rows =
            database_->select("SELECT intent FROM consensus_final_nonces WHERE sender = :sender AND nonce = :nonce",
                              "consensus_final_nonces",
                              { { "sender", sender.to_string() }, { "nonce", std::to_string(nonce) } });
        if (rows.empty())
            return std::optional<TransactionIntentV2> {};
        if (rows.size() != 1 || !rows.front().contains("intent"))
            return std::unexpected(ConsensusError::StorageFailure);
        auto intent = decode<TransactionIntentV2>(rows.front().at("intent"));
        if (!intent.has_value())
            return std::unexpected(intent.error());
        return std::optional<TransactionIntentV2>(std::move(intent.value()));
    }

    std::expected<void, ConsensusError> IntentStore::apply_verified_light_state(
        const std::map<ActorId, std::uint64_t>&         nonces,
        const std::vector<TransactionInclusionProofV1>& receipts,
        const std::vector<TransactionIntentV2>&         holders,
        std::string_view                                chain) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        constexpr auto maximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        // A test network restarted from a new start document left the nonces of the old chain above every verified
        // one, and the light client refused each snapshot of the new chain for a day
        bool other_chain = false;
        if (!chain.empty()) {
            const auto stored =
                database_->select("SELECT header_hash FROM consensus_applied_checkpoint WHERE slot = 'light'");
            other_chain = stored.size() != 1 || !stored.front().contains("header_hash")
                          || stored.front().at("header_hash") != chain;
        }
        std::vector<DbRow> old;
        if (!other_chain) {
            old = database_->select("SELECT sender, nonce FROM consensus_intent_nonces");
        }
        for (const auto& row : old) {
            if (!row.contains("sender") || !row.contains("nonce"))
                return std::unexpected(ConsensusError::StorageFailure);
            const auto    actor  = ActorId::create(row.at("sender"));
            std::uint64_t nonce  = 0;
            const auto&   text   = row.at("nonce");
            const auto    parsed = std::from_chars(text.data(), text.data() + text.size(), nonce);
            if (!actor.has_value() || parsed.ec != std::errc {} || parsed.ptr != text.data() + text.size())
                return std::unexpected(ConsensusError::StorageFailure);
            const auto found = nonces.find(actor.value());
            if (nonce > 0 && (found == nonces.end() || found->second < nonce))
                return std::unexpected(ConsensusError::InvalidNonce);
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION"))
            return std::unexpected(ConsensusError::StorageFailure);
        const auto fail = [&](ConsensusError error) -> std::expected<void, ConsensusError> {
            database_->query("ROLLBACK");
            return std::unexpected(error);
        };
        if (other_chain
            && (!database_->query("DELETE FROM consensus_intent_nonces")
                || !database_->replace("consensus_applied_checkpoint",
                                       { { "slot", "light" },
                                         { "height", "0" },
                                         { "header_hash", std::string(chain) } }))) {
            return fail(ConsensusError::StorageFailure);
        }
        for (const auto& [actor, nonce] : nonces) {
            if (actor.is_zero() || nonce == 0 || nonce > maximum)
                return fail(ConsensusError::InvalidNonce);
            if (!database_->replace("consensus_intent_nonces",
                                    { { "sender", actor.to_string() }, { "nonce", std::to_string(nonce) } }))
                return fail(ConsensusError::StorageFailure);
        }
        // A refused transfer is proven by its own leaf; the requests of this client name it
        std::map<std::string, std::string> refused_leaves;
        if (!receipts.empty()) {
            for (const auto& row : database_->select("SELECT hash FROM consensus_intents")) {
                if (row.contains("hash"))
                    refused_leaves.emplace(rejected_intent_leaf(row.at("hash")), row.at("hash"));
            }
        }
        for (const auto& proof : receipts) {
            const auto  leaf    = refused_leaves.find(proof.transaction_hash);
            const bool  refused = leaf != refused_leaves.end();
            const auto& hash    = refused ? leaf->second : proof.transaction_hash;
            const auto  pending = database_->select("SELECT payload FROM consensus_intents WHERE hash = ?",
                                                   "consensus_intents",
                                                    { { "hash", hash } });
            if (pending.empty())
                continue;
            if (pending.size() != 1 || !pending.front().contains("payload"))
                return fail(ConsensusError::StorageFailure);
            const auto envelope = decode<IntentEnvelope>(pending.front().at("payload"));
            if (!envelope.has_value())
                return fail(ConsensusError::StorageFailure);
            const auto nonce = nonces.find(envelope.value().intent.sender);
            if (hash_intent(envelope.value().intent) != hash || nonce == nonces.end()
                || nonce->second < envelope.value().intent.account_nonce)
                return fail(ConsensusError::InvalidProof);
            // Inclusion proves finality. DAG coordinates stay unknown without a section-body proof.
            const auto          operation = envelope.value().intent.operation;
            const IntentReceipt receipt {
                .intent_hash      = hash,
                .status           = refused ? IntentStatus::Rejected : IntentStatus::Finalized,
                .consensus_height = proof.height,
                .error            = !refused                                 ? ConsensusError::NotReady
                                    : operation == IntentOperation::Transfer ? ConsensusError::InsufficientFunds
                                    : is_contract_operation(operation)       ? ConsensusError::InvalidIntent
                                                                             : ConsensusError::InvalidProof,
            };
            if (!database_->replace("consensus_intent_receipts",
                                    { { "hash", hash }, { "payload", encode(receipt) } })
                || !database_->replace("consensus_light_receipt_proofs",
                                       { { "hash", hash }, { "payload", encode(proof) } })
                || !database_->delete_row("consensus_intents", { { "hash", hash } })
                || !forget_local(*database_, hash))
                return fail(ConsensusError::StorageFailure);
        }
        // A request of this client lost its nonce only if a proven final request took it
        std::set<std::string> proven;
        for (const auto& proof : receipts)
            proven.insert(proof.transaction_hash);
        for (const auto& holder : holders) {
            const auto hash  = hash_intent(holder);
            const auto nonce = nonces.find(holder.sender);
            if ((!proven.contains(hash) && !proven.contains(rejected_intent_leaf(hash))) || nonce == nonces.end()
                || nonce->second < holder.account_nonce)
                continue;
            const auto pending =
                database_->select("SELECT hash, payload FROM consensus_intents WHERE sender = :sender AND nonce = "
                                  ":nonce",
                                  "consensus_intents",
                                  { { "sender", holder.sender.to_string() },
                                    { "nonce", std::to_string(holder.account_nonce) } });
            for (const auto& row : pending) {
                if (!row.contains("hash") || !row.contains("payload"))
                    return fail(ConsensusError::StorageFailure);
                if (row.at("hash") == hash)
                    continue;
                const auto lost  = decode<IntentEnvelope>(row.at("payload"));
                const auto local = database_->select("SELECT hash FROM consensus_local_intents WHERE hash = ?",
                                                     "consensus_local_intents",
                                                     { { "hash", row.at("hash") } });
                if (lost.has_value() && lost.value().intent.operation == IntentOperation::Transfer
                    && local.size() == 1) {
                    if (!database_->update("consensus_local_intents",
                                           { { "displaced", "1" } },
                                           { { "hash", row.at("hash") } }))
                        return fail(ConsensusError::StorageFailure);
                    continue;
                }
                const IntentReceipt rejected { .intent_hash = row.at("hash"),
                                               .status      = IntentStatus::Rejected,
                                               .error       = ConsensusError::InvalidNonce };
                if (!database_->replace("consensus_intent_receipts",
                                        { { "hash", row.at("hash") }, { "payload", encode(rejected) } })
                    || !database_->delete_row("consensus_intents", { { "hash", row.at("hash") } })
                    || !forget_local(*database_, row.at("hash")))
                    return fail(ConsensusError::StorageFailure);
            }
        }
        if (!database_->query("COMMIT"))
            return fail(ConsensusError::StorageFailure);
        return {};
    }

    std::expected<std::optional<TransactionInclusionProofV1>, ConsensusError> IntentStore::receipt_proof(
        std::string_view intent_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open())
            return std::unexpected(ConsensusError::StorageUnavailable);
        const auto rows = database_->select("SELECT payload FROM consensus_light_receipt_proofs WHERE hash = ?",
                                            "consensus_light_receipt_proofs",
                                            { { "hash", std::string(intent_hash) } });
        if (rows.empty())
            return std::optional<TransactionInclusionProofV1> {};
        if (rows.size() != 1 || !rows.front().contains("payload"))
            return std::unexpected(ConsensusError::StorageFailure);
        const auto proof = decode<TransactionInclusionProofV1>(rows.front().at("payload"));
        if (!proof.has_value())
            return std::unexpected(proof.error());
        return std::optional<TransactionInclusionProofV1> { proof.value() };
    }

} // namespace ExtraChain::Consensus
