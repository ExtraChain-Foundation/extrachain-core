/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/safety_store.h"

#include <algorithm>
#include <unordered_set>

#include <fmt/format.h>

#include "utils/db_connector.h"
#include "utils/exc_utils_base64.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view CreateStateTable =
            "CREATE TABLE IF NOT EXISTS safety_state (slot TEXT PRIMARY KEY, payload TEXT NOT NULL)";
        constexpr std::string_view CreateVoteTable =
            "CREATE TABLE IF NOT EXISTS safety_votes (vote_key TEXT PRIMARY KEY, payload TEXT NOT NULL)";
        constexpr std::string_view CreateTimeoutVoteTable =
            "CREATE TABLE IF NOT EXISTS safety_timeout_votes (vote_key TEXT PRIMARY KEY, payload TEXT NOT NULL)";
        constexpr std::string_view CreateProposalTable =
            "CREATE TABLE IF NOT EXISTS consensus_proposals (hash TEXT PRIMARY KEY, height INTEGER NOT NULL, "
            "payload TEXT NOT NULL)";
        constexpr std::string_view CreateBatchTable =
            "CREATE TABLE IF NOT EXISTS consensus_batches (hash TEXT PRIMARY KEY, height INTEGER NOT NULL, "
            "payload TEXT NOT NULL)";
        constexpr std::string_view CreateBatchManifestTable =
            "CREATE TABLE IF NOT EXISTS consensus_batch_manifests (hash TEXT PRIMARY KEY, height INTEGER NOT NULL, "
            "payload TEXT NOT NULL)";
        constexpr std::size_t      ArchivedBatchesPerCall        = 64;
        constexpr std::size_t      ArchivedBatchesPerTransaction = 4;
        constexpr std::string_view CreateCertificateTable =
            "CREATE TABLE IF NOT EXISTS consensus_certificates (hash TEXT PRIMARY KEY, height INTEGER NOT NULL, "
            "payload TEXT NOT NULL)";
        constexpr std::string_view CreateFinalityProofTable =
            "CREATE TABLE IF NOT EXISTS consensus_finality_proofs (height INTEGER PRIMARY KEY, "
            "first_section INTEGER NOT NULL, last_section INTEGER NOT NULL, "
            "finalized_hash TEXT NOT NULL, descendant_hashes TEXT NOT NULL, "
            "decision_certificate_hash TEXT NOT NULL)";
        constexpr std::string_view CreateProposalHeightIndex =
            "CREATE INDEX IF NOT EXISTS consensus_proposals_height ON consensus_proposals(height)";
        constexpr std::string_view CreateBatchHeightIndex =
            "CREATE INDEX IF NOT EXISTS consensus_batches_height ON consensus_batches(height)";
        constexpr std::string_view CreateCertificateHeightIndex =
            "CREATE INDEX IF NOT EXISTS consensus_certificates_height ON consensus_certificates(height)";
        constexpr std::string_view CreateFinalitySectionIndex =
            "CREATE INDEX IF NOT EXISTS consensus_finality_proofs_sections "
            "ON consensus_finality_proofs(first_section, last_section)";
        constexpr std::string_view CreateFinalizedTransactionTable =
            "CREATE TABLE IF NOT EXISTS consensus_finalized_transactions (transaction_hash TEXT PRIMARY KEY, "
            "height INTEGER NOT NULL)";
        constexpr std::string_view FinalizedTransactionIndexSlot = "finalized_transactions";
        constexpr std::string_view CompactedSlot                 = "compacted";

        template <typename T>
        std::expected<T, ConsensusError> decode(const std::string& encoded) {
            const auto bytes = Utils::from_base64(encoded);
            if (!bytes.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto value = MessagePack::deserialize<T>(bytes.value());
            if (!value.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return value.value();
        }

        // Batches are up to 16 MB: encode from the packing buffer instead of a string copy of it.
        template <typename T>
        std::string encode(const T& value) {
            msgpack::sbuffer buffer;
            msgpack::pack(buffer, value);
            return Utils::to_base64(std::string_view(buffer.data(), buffer.size()));
        }

        // A row built from an initializer list copies every value once more; the payload is moved.
        DbRow stored_row(const std::string& hash, std::uint64_t height, std::string payload) {
            DbRow row { { "hash", hash }, { "height", std::to_string(height) } };
            row.emplace("payload", std::move(payload));
            return row;
        }

        template <typename T>
        std::expected<T, ConsensusError> load_hashed_payload(DbConnector&     database,
                                                             std::string_view table,
                                                             std::string_view hash) {
            const auto rows = database.select(fmt::format("SELECT payload FROM {} WHERE hash = ?", table),
                                              std::string(table),
                                              { { "hash", std::string(hash) } });
            if (rows.size() != 1) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto payload = rows.front().find("payload");
            if (payload == rows.front().end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return decode<T>(payload->second);
        }

        std::expected<FinalityProof, ConsensusError> load_finality_proof(
            DbConnector&                                        database,
            const std::unordered_map<std::string, std::string>& row) {
            const auto finalized_hash   = row.find("finalized_hash");
            const auto descendants      = row.find("descendant_hashes");
            const auto certificate_hash = row.find("decision_certificate_hash");
            if (finalized_hash == row.end() || descendants == row.end() || certificate_hash == row.end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto descendant_hashes = decode<std::vector<std::string>>(descendants->second);
            auto       finalized =
                load_hashed_payload<Proposal>(database, "consensus_proposals", finalized_hash->second);
            auto certificate = load_hashed_payload<QuorumCertificate>(database,
                                                                      "consensus_certificates",
                                                                      certificate_hash->second);
            if (!descendant_hashes.has_value() || !finalized.has_value() || !certificate.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            FinalityProof proof {
                .finalized_proposal   = std::move(finalized.value()),
                .decision_certificate = std::move(certificate.value()),
            };
            for (const auto& hash : descendant_hashes.value()) {
                auto descendant = load_hashed_payload<Proposal>(database, "consensus_proposals", hash);
                if (!descendant.has_value()) {
                    return std::unexpected(ConsensusError::StorageFailure);
                }
                proof.descendants.push_back(std::move(descendant.value()));
            }
            return proof;
        }

        // Keeps the stored copy: the first one is the one that this node checked and voted for.
        bool store_missing_proposal(DbConnector& database, const Proposal& proposal) {
            const auto hash = hash_header(proposal.header);
            const auto rows = database.select("SELECT hash FROM consensus_proposals WHERE hash = ?",
                                              "consensus_proposals",
                                              { { "hash", hash } });
            return !rows.empty()
                   || database.replace("consensus_proposals",
                                       stored_row(hash, proposal.header.height, encode(proposal)));
        }

        bool store_finality_proof(DbConnector& database, const FinalityProof& proof) {
            std::vector<std::string> descendants;
            for (const auto& proposal : proof.descendants) {
                if (!store_missing_proposal(database, proposal)) {
                    return false;
                }
                descendants.push_back(hash_header(proposal.header));
            }
            const auto& batch = proof.finalized_proposal.batch;
            return store_missing_proposal(database, proof.finalized_proposal)
                   && database.replace("consensus_finality_proofs",
                                       { { "height", std::to_string(proof.finalized_proposal.header.height) },
                                         { "first_section", std::to_string(batch.first_section) },
                                         { "last_section", std::to_string(batch.last_section) },
                                         { "finalized_hash", hash_header(proof.finalized_proposal.header) },
                                         { "descendant_hashes", encode(descendants) },
                                         { "decision_certificate_hash",
                                           hash_certificate(proof.decision_certificate) } });
        }

        bool index_finalized_transactions(DbConnector& database, const Proposal& finalized) {
            const auto height = std::to_string(finalized.header.height);
            return std::ranges::all_of(finalized.batch.transaction_hashes, [&](const std::string& hash) {
                return database.replace("consensus_finalized_transactions",
                                        { { "transaction_hash", hash }, { "height", height } });
            });
        }

        // Stores written before the transaction index existed are indexed once from their finality proofs.
        bool backfill_finalized_transactions(DbConnector& database) {
            const auto marker = database.select(
                fmt::format("SELECT slot FROM safety_state WHERE slot = '{}'", FinalizedTransactionIndexSlot));
            if (!marker.empty())
                return true;
            if (!database.query("BEGIN IMMEDIATE TRANSACTION"))
                return false;
            bool       indexed = true;
            const auto rows    = database.select("SELECT finalized_hash FROM consensus_finality_proofs");
            for (const auto& row : rows) {
                const auto hash = row.find("finalized_hash");
                if (hash == row.end()) {
                    indexed = false;
                    break;
                }
                const auto finalized = load_hashed_payload<Proposal>(database, "consensus_proposals", hash->second);
                if (!finalized.has_value() || !index_finalized_transactions(database, finalized.value())) {
                    indexed = false;
                    break;
                }
            }
            if (!indexed
                || !database.replace("safety_state",
                                     { { "slot", std::string(FinalizedTransactionIndexSlot) }, { "payload", "1" } })
                || !database.query("COMMIT")) {
                database.query("ROLLBACK");
                return false;
            }
            return true;
        }
    } // namespace

    SafetyStore::SafetyStore(std::filesystem::path database_path)
        : database_path_(std::move(database_path)) {
    }

    SafetyStore::~SafetyStore() = default;

    void SafetyStore::keep_no_votes() {
        std::lock_guard lock(mutex_);
        if (database_ && database_->is_open()) {
            static_cast<void>(database_->query("PRAGMA synchronous=NORMAL"));
        }
    }

    std::expected<void, ConsensusError> SafetyStore::open() {
        std::lock_guard lock(mutex_);
        if (database_ && database_->is_open()) {
            return {};
        }
        std::error_code directory_error;
        if (!database_path_.parent_path().empty()) {
            std::filesystem::create_directories(database_path_.parent_path(), directory_error);
        }
        if (directory_error) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        database_ = std::make_unique<DbConnector>(database_path_);
        if (!database_->open()) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto journal_mode = database_->select("PRAGMA journal_mode=WAL");
        if (journal_mode.size() != 1) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto journal = journal_mode.front().find("journal_mode");
        if (journal == journal_mode.front().end() || journal->second != "wal"
            || !database_->query("PRAGMA synchronous=FULL") || !database_->query(std::string(CreateStateTable))
            || !database_->query(std::string(CreateVoteTable))
            || !database_->query(std::string(CreateTimeoutVoteTable))
            || !database_->query(std::string(CreateProposalTable))
            || !database_->query(std::string(CreateBatchTable))
            || !database_->query(std::string(CreateBatchManifestTable))
            || !database_->query(std::string(CreateCertificateTable))
            || !database_->query(std::string(CreateFinalityProofTable))
            || !database_->query(std::string(CreateProposalHeightIndex))
            || !database_->query(std::string(CreateBatchHeightIndex))
            || !database_->query(std::string(CreateCertificateHeightIndex))
            || !database_->query(std::string(CreateFinalitySectionIndex))
            || !database_->query(std::string(CreateFinalizedTransactionTable))) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto integrity = database_->select("PRAGMA quick_check");
        if (integrity.size() != 1) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto status = integrity.front().find("quick_check");
        if (status == integrity.front().end() || status->second != "ok"
            || !backfill_finalized_transactions(*database_)) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> SafetyStore::open_past() {
        std::lock_guard lock(mutex_);
        if (database_ && database_->is_open()) {
            return {};
        }
        database_ = std::make_unique<DbConnector>(database_path_);
        if (!database_->open(false)) {
            database_.reset();
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        return {};
    }

    std::expected<std::optional<SafetyState>, ConsensusError> SafetyStore::load_state() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto rows = database_->select("SELECT payload FROM safety_state WHERE slot = 'active'");
        if (rows.empty()) {
            const auto votes         = database_->select("SELECT vote_key FROM safety_votes LIMIT 1");
            const auto proposals     = database_->select("SELECT hash FROM consensus_proposals LIMIT 1");
            const auto certificates  = database_->select("SELECT hash FROM consensus_certificates LIMIT 1");
            const auto batches       = database_->select("SELECT hash FROM consensus_batches LIMIT 1");
            const auto timeout_votes   = database_->select("SELECT vote_key FROM safety_timeout_votes LIMIT 1");
            const auto finality_proofs = database_->select("SELECT height FROM consensus_finality_proofs LIMIT 1");
            if (!votes.empty() || !timeout_votes.empty() || !proposals.empty() || !batches.empty()
                || !certificates.empty() || !finality_proofs.empty()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return std::optional<SafetyState> {};
        }
        const auto payload = rows.front().find("payload");
        if (payload == rows.front().end()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto state = decode<SafetyState>(payload->second);
        if (!state.has_value()) {
            return std::unexpected(state.error());
        }
        return std::optional<SafetyState>(state.value());
    }

    std::expected<bool, ConsensusError> SafetyStore::persist_vote(const Vote& vote, const SafetyState& state) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }

        const auto key  = vote_key(vote);
        const auto rows = database_->select("SELECT payload FROM safety_votes WHERE vote_key = ?",
                                            "safety_votes",
                                            { { "vote_key", key } });
        if (!rows.empty()) {
            const auto payload = rows.front().find("payload");
            if (payload == rows.front().end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto stored = decode<Vote>(payload->second);
            if (!stored.has_value()) {
                return std::unexpected(stored.error());
            }
            if (stored.value().header_hash != vote.header_hash || stored.value().signature != vote.signature) {
                return std::unexpected(ConsensusError::ConflictingVote);
            }
            return false;
        }

        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const bool inserted =
            database_->insert("safety_votes", { { "vote_key", key }, { "payload", encode(vote) } });
        const auto stored =
            inserted ? persist_state_unlocked(state)
                     : std::expected<void, ConsensusError>(std::unexpected(ConsensusError::StorageFailure));
        if (!stored.has_value() || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return true;
    }

    std::expected<void, ConsensusError> SafetyStore::persist_state(const SafetyState& state) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto stored = persist_state_unlocked(state);
        if (!stored.has_value() || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<bool, ConsensusError> SafetyStore::persist_timeout_vote(const TimeoutVote& vote,
                                                                          const SafetyState& state) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }

        const auto key  = timeout_vote_key(vote);
        const auto rows = database_->select("SELECT payload FROM safety_timeout_votes WHERE vote_key = ?",
                                            "safety_timeout_votes",
                                            { { "vote_key", key } });
        if (!rows.empty()) {
            const auto payload = rows.front().find("payload");
            if (payload == rows.front().end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto stored = decode<TimeoutVote>(payload->second);
            if (!stored.has_value()) {
                return std::unexpected(stored.error());
            }
            if (stored.value().signature == vote.signature) {
                return false;
            }
            if (stored.value().highest_certificate.view >= vote.highest_certificate.view) {
                return std::unexpected(ConsensusError::ConflictingVote);
            }
        }

        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const bool inserted =
            database_->replace("safety_timeout_votes", { { "vote_key", key }, { "payload", encode(vote) } });
        const auto stored =
            inserted ? persist_state_unlocked(state)
                     : std::expected<void, ConsensusError>(std::unexpected(ConsensusError::StorageFailure));
        if (!stored.has_value() || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return true;
    }

    std::expected<void, ConsensusError> SafetyStore::persist_proposal(const Proposal& proposal) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()
            || !database_->replace("consensus_proposals",
                                   { { "hash", hash_header(proposal.header) },
                                     { "height", std::to_string(proposal.header.height) },
                                     { "payload", encode(proposal) } })) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> SafetyStore::persist_batch(const SectionBatchData& batch,
                                                                   std::uint64_t           height) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()
            || !database_->replace("consensus_batches", stored_row(batch.header_hash, height, encode(batch)))) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<void, ConsensusError> SafetyStore::persist_proposal_batch(const Proposal&         proposal,
                                                                            const SectionBatchData& batch) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open() || batch.header_hash != hash_header(proposal.header)
            || !database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }

        const bool proposal_stored = database_->replace("consensus_proposals",
                                                        { { "hash", batch.header_hash },
                                                          { "height", std::to_string(proposal.header.height) },
                                                          { "payload", encode(proposal) } });
        const bool batch_stored    = proposal_stored
                                  && database_->replace("consensus_batches",
                                                        stored_row(batch.header_hash,
                                                                   proposal.header.height,
                                                                   encode(batch)));
        if (!batch_stored || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<bool, ConsensusError> SafetyStore::persist_proposal_batch_vote(const Proposal&         proposal,
                                                                                 const SectionBatchData& batch,
                                                                                 const Vote&             vote,
                                                                                 const SafetyState&      state) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open() || batch.header_hash != hash_header(proposal.header)
            || vote.header_hash != batch.header_hash) {
            return std::unexpected(ConsensusError::StorageFailure);
        }

        const auto key  = vote_key(vote);
        const auto rows = database_->select("SELECT payload FROM safety_votes WHERE vote_key = ?",
                                            "safety_votes",
                                            { { "vote_key", key } });
        if (!rows.empty()) {
            const auto payload = rows.front().find("payload");
            if (payload == rows.front().end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto stored = decode<Vote>(payload->second);
            if (!stored.has_value()) {
                return std::unexpected(stored.error());
            }
            if (stored.value().header_hash != vote.header_hash || stored.value().signature != vote.signature) {
                return std::unexpected(ConsensusError::ConflictingVote);
            }
            return false;
        }

        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const bool proposal_stored = database_->replace("consensus_proposals",
                                                        { { "hash", batch.header_hash },
                                                          { "height", std::to_string(proposal.header.height) },
                                                          { "payload", encode(proposal) } });
        const bool batch_stored    = proposal_stored
                                  && database_->replace("consensus_batches",
                                                        stored_row(batch.header_hash,
                                                                   proposal.header.height,
                                                                   encode(batch)));
        const bool vote_stored =
            batch_stored
            && database_->insert("safety_votes", { { "vote_key", key }, { "payload", encode(vote) } });
        const auto state_stored =
            vote_stored ? persist_state_unlocked(state)
                        : std::expected<void, ConsensusError>(std::unexpected(ConsensusError::StorageFailure));
        if (!state_stored.has_value() || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return true;
    }

    std::expected<void, ConsensusError> SafetyStore::persist_certificate_state(
        const QuorumCertificate&          certificate,
        const Proposal&                   proposal,
        const SafetyState&                state,
        const std::vector<FinalityProof>& proofs) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open() || certificate.header_hash != hash_header(proposal.header)) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto proposal_payload = encode(proposal);
        const auto proposal_height  = std::to_string(proposal.header.height);
        const auto stored_proposals =
            database_->select("SELECT height, payload FROM consensus_proposals WHERE hash = ?",
                              "consensus_proposals",
                              { { "hash", certificate.header_hash } });
        if (stored_proposals.size() > 1
            || (!stored_proposals.empty()
                && (!stored_proposals.front().contains("height")
                    || stored_proposals.front().at("height") != proposal_height
                    || !stored_proposals.front().contains("payload")
                    || stored_proposals.front().at("payload") != proposal_payload))
            || !database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const bool proposal_stored = !stored_proposals.empty()
                                     || database_->replace("consensus_proposals",
                                                           { { "hash", certificate.header_hash },
                                                             { "height", proposal_height },
                                                             { "payload", proposal_payload } });
        const bool certificate_stored = proposal_stored
                                        && database_->replace("consensus_certificates",
                                                              { { "hash", hash_certificate(certificate) },
                                                                { "height", std::to_string(certificate.height) },
                                                                { "payload", encode(certificate) } });
        const bool proofs_stored =
            certificate_stored && std::ranges::all_of(proofs, [&](const auto& proof) {
                return store_finality_proof(*database_, proof)
                       && index_finalized_transactions(*database_, proof.finalized_proposal);
            });
        const auto state_stored =
            proofs_stored ? persist_state_unlocked(state)
                          : std::expected<void, ConsensusError>(std::unexpected(ConsensusError::StorageFailure));
        if (!state_stored.has_value() || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

    std::expected<std::vector<Proposal>, ConsensusError> SafetyStore::load_proposals(
        std::uint64_t minimum_height) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        std::vector<Proposal> result;
        for (const auto& row : database_->select(
                 fmt::format("SELECT payload FROM consensus_proposals WHERE height >= {}", minimum_height))) {
            const auto payload = row.find("payload");
            if (payload == row.end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto value = decode<Proposal>(payload->second);
            if (!value.has_value()) {
                return std::unexpected(value.error());
            }
            result.push_back(value.value());
        }
        return result;
    }

    std::expected<std::optional<Proposal>, ConsensusError> SafetyStore::load_proposal(
        std::string_view header_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto rows = database_->select("SELECT payload FROM consensus_proposals WHERE hash = ?",
                                            "consensus_proposals",
                                            { { "hash", std::string(header_hash) } });
        if (rows.empty()) {
            return std::optional<Proposal> {};
        }
        const auto payload = rows.front().find("payload");
        if (payload == rows.front().end()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        auto value = decode<Proposal>(payload->second);
        if (!value.has_value()) {
            return std::unexpected(value.error());
        }
        return std::optional<Proposal>(std::move(value.value()));
    }

    std::expected<bool, ConsensusError> SafetyStore::has_batch(std::string_view header_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        return !database_
                    ->select("SELECT hash FROM consensus_batches WHERE hash = ?",
                             "consensus_batches",
                             { { "hash", std::string(header_hash) } })
                    .empty();
    }

    std::expected<std::optional<SectionBatchData>, ConsensusError> SafetyStore::load_batch(
        std::string_view header_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto rows = database_->select("SELECT payload FROM consensus_batches WHERE hash = ?",
                                            "consensus_batches",
                                            { { "hash", std::string(header_hash) } });
        if (rows.empty()) {
            return std::optional<SectionBatchData> {};
        }
        const auto payload = rows.front().find("payload");
        if (payload == rows.front().end()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto value = decode<SectionBatchData>(payload->second);
        if (!value.has_value()) {
            return std::unexpected(value.error());
        }
        return std::optional<SectionBatchData>(value.value());
    }

    std::expected<void, ConsensusError> SafetyStore::archive_batches_below(std::uint64_t height) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        for (std::size_t archived = 0; archived < ArchivedBatchesPerCall;) {
            // Small transactions: a node upgraded with a long history drains it over several
            // checkpoints instead of holding this store while it decodes gigabytes at once.
            const auto rows = database_->select(
                fmt::format("SELECT hash, height, payload FROM consensus_batches WHERE height < {} "
                            "ORDER BY height LIMIT {}",
                            height,
                            ArchivedBatchesPerTransaction));
            if (rows.empty()) {
                return {};
            }
            if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            for (const auto& row : rows) {
                const auto hash          = row.find("hash");
                const auto stored_height = row.find("height");
                const auto payload       = row.find("payload");
                std::expected<SectionBatchData, ConsensusError> batch =
                    std::unexpected(ConsensusError::StorageFailure);
                if (payload != row.end())
                    batch = decode<SectionBatchData>(payload->second);
                if (hash == row.end() || stored_height == row.end() || !batch.has_value()
                    || !database_->replace("consensus_batch_manifests",
                                           { { "hash", hash->second },
                                             { "height", stored_height->second },
                                             { "payload", encode(batch.value().manifest) } })
                    || !database_->delete_row("consensus_batches", { { "hash", hash->second } })) {
                    database_->query("ROLLBACK");
                    return std::unexpected(ConsensusError::StorageFailure);
                }
            }
            if (!database_->query("COMMIT")) {
                database_->query("ROLLBACK");
                return std::unexpected(ConsensusError::StorageFailure);
            }
            archived += rows.size();
        }
        return {};
    }

    std::expected<std::optional<SectionBatchManifest>, ConsensusError> SafetyStore::load_batch_manifest(
        std::string_view header_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto rows = database_->select("SELECT payload FROM consensus_batch_manifests WHERE hash = ?",
                                            "consensus_batch_manifests",
                                            { { "hash", std::string(header_hash) } });
        if (rows.empty()) {
            return std::optional<SectionBatchManifest> {};
        }
        const auto payload = rows.front().find("payload");
        if (payload == rows.front().end()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto value = decode<SectionBatchManifest>(payload->second);
        if (!value.has_value()) {
            return std::unexpected(value.error());
        }
        return std::optional<SectionBatchManifest>(value.value());
    }

    std::expected<std::vector<QuorumCertificate>, ConsensusError> SafetyStore::load_certificates(
        std::uint64_t minimum_height) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        std::vector<QuorumCertificate> result;
        for (const auto& row : database_->select(
                 fmt::format("SELECT payload FROM consensus_certificates WHERE height >= {}", minimum_height))) {
            const auto payload = row.find("payload");
            if (payload == row.end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto value = decode<QuorumCertificate>(payload->second);
            if (!value.has_value()) {
                return std::unexpected(value.error());
            }
            result.push_back(value.value());
        }
        return result;
    }

    std::expected<std::vector<FinalityProof>, ConsensusError> SafetyStore::load_finality_proofs_after(
        std::uint64_t height,
        std::size_t   limit) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        std::vector<FinalityProof> result;
        const auto                 rows = database_->select(
            fmt::format("SELECT finalized_hash, descendant_hashes, decision_certificate_hash "
                                        "FROM consensus_finality_proofs WHERE height > {} ORDER BY height ASC LIMIT {}",
                        height,
                        limit));
        result.reserve(rows.size());
        for (const auto& row : rows) {
            auto proof = load_finality_proof(*database_, row);
            if (!proof.has_value()) {
                return std::unexpected(proof.error());
            }
            result.push_back(std::move(proof.value()));
        }
        return result;
    }

    std::expected<std::optional<FinalityProof>, ConsensusError> SafetyStore::load_finality_proof_for_section(
        std::uint64_t section) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto rows = database_->select(
            fmt::format("SELECT finalized_hash, descendant_hashes, decision_certificate_hash "
                        "FROM consensus_finality_proofs WHERE first_section <= {} AND last_section >= {} "
                        "ORDER BY height DESC LIMIT 1",
                        section,
                        section));
        if (rows.empty()) {
            return std::optional<FinalityProof> {};
        }
        auto proof = load_finality_proof(*database_, rows.front());
        if (!proof.has_value()) {
            return std::unexpected(proof.error());
        }
        return std::optional<FinalityProof>(std::move(proof.value()));
    }

    std::expected<std::optional<FinalityProof>, ConsensusError> SafetyStore::load_finality_proof_for_transaction(
        std::string_view transaction_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto heights =
            database_->select("SELECT height FROM consensus_finalized_transactions WHERE transaction_hash = ?",
                              "consensus_finalized_transactions",
                              { { "transaction_hash", std::string(transaction_hash) } });
        if (heights.empty()) {
            return std::optional<FinalityProof> {};
        }
        const auto height = heights.front().find("height");
        if (height == heights.front().end()) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto rows =
            database_->select(fmt::format("SELECT finalized_hash, descendant_hashes, decision_certificate_hash "
                                          "FROM consensus_finality_proofs WHERE height = {}",
                                          height->second));
        if (rows.size() != 1) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        auto proof = load_finality_proof(*database_, rows.front());
        if (!proof.has_value()) {
            return std::unexpected(proof.error());
        }
        return std::optional<FinalityProof>(std::move(proof.value()));
    }

    std::expected<bool, ConsensusError> SafetyStore::compact_closed_epoch() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (!database_->select(fmt::format("SELECT slot FROM safety_state WHERE slot = '{}'", CompactedSlot))
                 .empty()) {
            return false;
        }
        std::unordered_set<std::string> chain;
        for (const auto& row :
             database_->select("SELECT finalized_hash, descendant_hashes FROM consensus_finality_proofs")) {
            const auto finalized   = row.find("finalized_hash");
            const auto descendants = row.find("descendant_hashes");
            if (finalized == row.end() || descendants == row.end()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto hashes = decode<std::vector<std::string>>(descendants->second);
            if (!hashes.has_value()) {
                return std::unexpected(hashes.error());
            }
            chain.insert(finalized->second);
            chain.insert(hashes.value().begin(), hashes.value().end());
        }
        // An epoch without a final block has no chain to keep
        if (chain.empty()) {
            return false;
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        // The proposal of a final block carries its manifest, and a full DAG rebuilds the batch from it
        bool removed = database_->query("DELETE FROM consensus_batches")
                       && database_->query("DELETE FROM consensus_batch_manifests");
        for (const auto& row : database_->select("SELECT hash FROM consensus_proposals")) {
            const auto hash = row.find("hash");
            if (!removed || hash == row.end()) {
                removed = false;
                break;
            }
            if (!chain.contains(hash->second)) {
                removed = database_->delete_row("consensus_proposals", { { "hash", hash->second } });
            }
        }
        if (!removed || !database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        // The file gives the space back only when it is rewritten
        if (!database_->query("VACUUM")
            || !database_->replace("safety_state",
                                   { { "slot", std::string(CompactedSlot) }, { "payload", "1" } })) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        static_cast<void>(database_->select("PRAGMA wal_checkpoint(TRUNCATE)"));
        return true;
    }

    std::string SafetyStore::vote_key(const Vote& vote) {
        return fmt::format("{}:{}:{}", vote.epoch, vote.view, vote.validator_id);
    }

    std::string SafetyStore::timeout_vote_key(const TimeoutVote& vote) {
        return fmt::format("{}:{}:{}", vote.epoch, vote.view, vote.validator_id);
    }

    std::expected<void, ConsensusError> SafetyStore::persist_state_unlocked(const SafetyState& state) {
        if (!database_->replace("safety_state", { { "slot", "active" }, { "payload", encode(state) } })) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return {};
    }

} // namespace ExtraChain::Consensus
