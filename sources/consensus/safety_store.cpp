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

#include "utils/compression.h"
#include "utils/db_connector.h"
#include "utils/exc_utils_base64.h"
#include "utils/serialization.h"

#include <sqlite3.h>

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

        constexpr std::string_view BinaryCompactionVersion = "3";
        // Neither prefix belongs to the Base64 alphabet.
        constexpr char        RawPayload          = '!';
        constexpr char        ZstdPayload         = '.';
        constexpr char        LinkedProposal      = '@';
        constexpr std::size_t CertificateHashSize = BLAKE3_OUT_LEN * 2;
        constexpr std::size_t CertificateLinkSize = 1 + CertificateHashSize;

        template <typename T>
        std::expected<T, ConsensusError> decode(const std::string& encoded) {
            const auto bytes = Utils::from_base64(encoded);
            if (!bytes.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            auto value = MessagePack::deserialize<T>(bytes.value());
            if (!value.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return std::move(value.value());
        }

        template <typename T>
        std::expected<T, ConsensusError> decode_archive_message(std::string_view bytes) {
            try {
                // The converted value owns its strings. The MessagePack object can borrow the input.
                const auto reference_input = [](msgpack::type::object_type, std::size_t, void*) {
                    return true;
                };
                msgpack::zone zone;
                std::size_t   offset  = 0;
                const auto    message = msgpack::unpack(zone,
                                                        bytes.data(),
                                                        bytes.size(),
                                                        offset,
                                                        reference_input,
                                                        nullptr,
                                                        MessagePack::unpack_limits(bytes.size()));
                if (offset == bytes.size()) {
                    return message.template as<T>();
                }
            } catch (const std::exception&) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return std::unexpected(ConsensusError::StorageFailure);
        }

        std::expected<std::string, Compression::Error> decompress_archive_frame(std::string_view frame) {
            thread_local const Compression::Context decoder;
            return decoder.decompress_frame(frame);
        }

        template <typename T>
        std::expected<T, ConsensusError> decode_binary_payload(std::string_view payload) {
            if (payload.starts_with(RawPayload)) {
                return decode_archive_message<T>(payload.substr(1));
            }
            if (payload.starts_with(ZstdPayload)) {
                const auto bytes = decompress_archive_frame(payload.substr(1));
                if (bytes.has_value()) {
                    return decode_archive_message<T>(bytes.value());
                }
            }
            return std::unexpected(ConsensusError::StorageFailure);
        }

        template <typename T>
        std::expected<T, ConsensusError> decode_stored_payload(const std::string& payload) {
            if (payload.starts_with(RawPayload) || payload.starts_with(ZstdPayload)) {
                return decode_binary_payload<T>(payload);
            }
            return decode<T>(payload);
        }

        std::expected<std::string, ConsensusError> archive_bytes(const std::string& payload, int type) {
            if (type == SQLITE_TEXT) {
                auto bytes = Utils::from_base64(payload);
                if (bytes.has_value()) {
                    return std::move(bytes.value());
                }
            } else if (type == SQLITE_BLOB) {
                if (payload.starts_with(RawPayload)) {
                    return payload.substr(1);
                }
                if (payload.starts_with(ZstdPayload)) {
                    auto bytes = Compression::decompress(std::string_view(payload).substr(1));
                    if (bytes.has_value()) {
                        return std::move(bytes.value());
                    }
                }
            }
            return std::unexpected(ConsensusError::StorageFailure);
        }

        // Join the parent row as part of the proposal query so range reads need one SQL statement.
        std::string proposal_payload_query(std::string_view where) {
            return fmt::format(
                "SELECT p.payload, c.payload AS parent_payload FROM consensus_proposals p "
                "LEFT JOIN consensus_certificates c ON c.hash = CASE WHEN "
                "typeof(p.payload) = 'blob' AND substr(p.payload, 1, 1) = x'{:02x}' "
                "THEN CAST(substr(p.payload, 2, {}) AS TEXT) END WHERE {}",
                static_cast<unsigned char>(LinkedProposal),
                CertificateHashSize,
                where);
        }

        std::expected<Proposal, ConsensusError> decode_linked_proposal(std::string_view payload,
                                                                       std::string_view parent_payload) {
            if (payload.size() <= CertificateLinkSize) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto parent_hash = payload.substr(1, CertificateHashSize);
            auto       proposal    = decode_binary_payload<Proposal>(payload.substr(CertificateLinkSize));
            if (!proposal.has_value() || proposal.value().header.parent_certificate_hash != parent_hash) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            auto parent = decode_binary_payload<QuorumCertificate>(parent_payload);
            if (!parent.has_value() || hash_certificate(parent.value()) != parent_hash) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            proposal.value().parent_certificate = std::move(parent.value());
            return proposal;
        }

        std::string_view column_payload(sqlite3_stmt* row, int column) {
            const auto* data = static_cast<const char*>(sqlite3_column_blob(row, column));
            return data == nullptr ? std::string_view { }
                                   : std::string_view(data, sqlite3_column_bytes(row, column));
        }

        std::expected<Proposal, ConsensusError> decode_proposal_row(sqlite3_stmt* row) {
            const auto payload = column_payload(row, 0);
            if (payload.starts_with(LinkedProposal)) {
                return decode_linked_proposal(payload, column_payload(row, 1));
            }
            if (payload.starts_with(RawPayload) || payload.starts_with(ZstdPayload)) {
                return decode_binary_payload<Proposal>(payload);
            }
            return decode<Proposal>(std::string(payload));
        }

        std::string binary_payload(std::string_view bytes, const Compression::Context& compression) {
            // Compress only sizes well within the shared decoder's allocation limit.
            if (bytes.size() <= MaximumShadowBatchBytes) {
                auto compressed = compression.compress_frame(bytes);
                if (compressed.has_value() && compressed.value().size() < bytes.size()) {
                    compressed.value().insert(compressed.value().begin(), ZstdPayload);
                    return std::move(compressed.value());
                }
            }
            return std::string(1, RawPayload).append(bytes);
        }

        auto prepare_statement(sqlite3* database, const std::string& sql) {
            sqlite3_stmt* statement = nullptr;
            if (sqlite3_prepare_v2(database, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
                sqlite3_finalize(statement);
                statement = nullptr;
            }
            return std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>(statement, sqlite3_finalize);
        }

        using OptionalPayload = std::expected<std::optional<std::string>, ConsensusError>;

        OptionalPayload read_certificate_payload(sqlite3_stmt* statement, std::string_view hash) {
            if (sqlite3_bind_text64(statement, 1, hash.data(), hash.size(), SQLITE_TRANSIENT, SQLITE_UTF8)
                != SQLITE_OK) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto status  = sqlite3_step(statement);
            auto       payload = status == SQLITE_ROW ? DbIterator::read_value(statement, 0) : std::nullopt;
            if (sqlite3_reset(statement) != SQLITE_OK || (status != SQLITE_ROW && status != SQLITE_DONE)
                || (status == SQLITE_ROW && !payload.has_value())) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return payload;
        }

        OptionalPayload rewrite_proposal(sqlite3_stmt*               parent_lookup,
                                         const std::string&          payload,
                                         int                         type,
                                         std::string_view            hash,
                                         sqlite3_int64               height,
                                         const Compression::Context& compression) {
            const auto matches = [&](const Proposal& proposal) {
                return std::cmp_equal(proposal.header.height, height) && hash_header(proposal.header) == hash;
            };
            if (type == SQLITE_BLOB && payload.starts_with(LinkedProposal)) {
                const auto parent =
                    read_certificate_payload(parent_lookup,
                                             std::string_view(payload).substr(1, CertificateHashSize));
                if (!parent.has_value() || !parent.value().has_value()) {
                    return std::unexpected(ConsensusError::StorageFailure);
                }
                const auto proposal = decode_linked_proposal(payload, parent.value().value());
                if (proposal.has_value() && matches(proposal.value())) {
                    return std::nullopt;
                }
                return std::unexpected(ConsensusError::StorageFailure);
            }

            auto bytes = archive_bytes(payload, type);
            if (!bytes.has_value()) {
                return std::unexpected(bytes.error());
            }
            auto proposal = decode_archive_message<Proposal>(bytes.value());
            if (!proposal.has_value() || !matches(proposal.value())) {
                return std::unexpected(ConsensusError::StorageFailure);
            }

            auto inline_payload =
                type == SQLITE_TEXT ? std::optional(binary_payload(bytes.value(), compression)) : std::nullopt;
            // The certificate pass verifies each row against its key. The exact byte comparison below
            // also proves that the embedded certificate matches the header's certificate hash.
            const auto& parent_hash = proposal.value().header.parent_certificate_hash;
            if (parent_hash.size() != CertificateHashSize) {
                return inline_payload;
            }
            const auto parent      = read_certificate_payload(parent_lookup, parent_hash);
            if (!parent.has_value()) {
                return std::unexpected(parent.error());
            }
            if (!parent.value().has_value()) {
                return inline_payload;
            }
            const auto stored_bytes = archive_bytes(parent.value().value(), SQLITE_BLOB);
            if (!stored_bytes.has_value()) {
                return std::unexpected(stored_bytes.error());
            }
            // Only replace an exact copy. Repacking an older MessagePack representation could change its bytes.
            if (stored_bytes.value().size() <= CertificateLinkSize
                || stored_bytes.value() != MessagePack::serialize(proposal.value().parent_certificate)
                || MessagePack::serialize(proposal.value()) != bytes.value()) {
                return inline_payload;
            }

            proposal.value().parent_certificate = { };
            auto       stripped    = binary_payload(MessagePack::serialize(proposal.value()), compression);
            const auto inline_size = inline_payload.has_value() ? inline_payload.value().size() : payload.size();
            if (stripped.size() + CertificateLinkSize >= inline_size) {
                return inline_payload;
            }
            return std::string(1, LinkedProposal) + parent_hash + stripped;
        }

        OptionalPayload rewrite_certificate(const std::string&          payload,
                                            int                         type,
                                            std::string_view            hash,
                                            sqlite3_int64               height,
                                            const Compression::Context& compression) {
            auto bytes = archive_bytes(payload, type);
            if (!bytes.has_value()) {
                return std::unexpected(bytes.error());
            }
            const auto certificate = decode_archive_message<QuorumCertificate>(bytes.value());
            if (!certificate.has_value() || !std::cmp_equal(certificate.value().height, height)
                || hash_certificate(certificate.value()) != hash) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            if (type == SQLITE_BLOB) {
                return std::nullopt;
            }
            return binary_payload(bytes.value(), compression);
        }

        template <typename Rewrite>
        bool archive_payloads(sqlite3*                         database,
                              std::string_view                 table,
                              std::unordered_set<std::string>& required,
                              bool                             remove_unreferenced,
                              Rewrite                          rewrite) {
            const auto select = prepare_statement(database,
                                                  fmt::format("SELECT rowid, hash, height, payload FROM {} WHERE "
                                                              "rowid >= ? ORDER BY rowid LIMIT 1",
                                                              table));
            const auto update =
                prepare_statement(database, fmt::format("UPDATE {} SET payload = ? WHERE rowid = ?", table));
            const auto remove = prepare_statement(database, fmt::format("DELETE FROM {} WHERE rowid = ?", table));
            if (!select || !update || !remove) {
                return false;
            }

            // Reset the reader before each write. SQLite does not isolate a running SELECT from this connection.
            auto next_rowid = std::numeric_limits<sqlite3_int64>::min();
            while (true) {
                if (sqlite3_bind_int64(select.get(), 1, next_rowid) != SQLITE_OK) {
                    return false;
                }
                const auto result = sqlite3_step(select.get());
                if (result == SQLITE_DONE) {
                    return required.empty();
                }
                if (result != SQLITE_ROW || sqlite3_column_type(select.get(), 1) != SQLITE_TEXT
                    || sqlite3_column_type(select.get(), 2) != SQLITE_INTEGER) {
                    return false;
                }

                const auto rowid  = sqlite3_column_int64(select.get(), 0);
                const auto hash   = DbIterator::read_value(select.get(), 1).value();
                const auto height = sqlite3_column_int64(select.get(), 2);
                const bool keep   = required.erase(hash) != 0 || !remove_unreferenced;
                auto*      write  = keep ? update.get() : remove.get();
                if (keep) {
                    const auto type        = sqlite3_column_type(select.get(), 3);
                    const auto payload     = DbIterator::read_value(select.get(), 3).value_or("");
                    const auto replacement = rewrite(payload, type, hash, height);
                    if (!replacement.has_value()) {
                        return false;
                    }
                    if (!replacement.value().has_value()) {
                        write = nullptr;
                    } else {
                        const auto& binary = replacement.value().value();
                        if (sqlite3_bind_blob64(write, 1, binary.data(), binary.size(), SQLITE_TRANSIENT)
                            != SQLITE_OK) {
                            return false;
                        }
                    }
                }
                if (sqlite3_reset(select.get()) != SQLITE_OK
                    || (write != nullptr
                        && (sqlite3_bind_int64(write, keep ? 2 : 1, rowid) != SQLITE_OK
                            || sqlite3_step(write) != SQLITE_DONE || sqlite3_changes(database) != 1
                            || sqlite3_reset(write) != SQLITE_OK))) {
                    return false;
                }
                if (rowid == std::numeric_limits<sqlite3_int64>::max()) {
                    return required.empty();
                }
                next_rowid = rowid + 1;
            }
        }

        std::expected<bool, ConsensusError> binary_compaction_finished(DbConnector& database) {
            const auto marker =
                database.select_while(fmt::format("SELECT payload FROM safety_state WHERE slot = '{}'",
                                                  CompactedSlot),
                                      "");
            if (!marker) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const bool finished = marker->next() && marker->getString(0) == BinaryCompactionVersion;
            if (marker->failed()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return finished;
        }

        std::expected<bool, ConsensusError> archive_epoch_data(DbConnector& database) {
            const auto finished = binary_compaction_finished(database);
            if (!finished.has_value()) {
                return std::unexpected(finished.error());
            }
            if (finished.value()) {
                return false;
            }
            std::unordered_set<std::string> chain;
            std::unordered_set<std::string> certificates;
            {
                const auto proofs = database.select_while(
                    "SELECT finalized_hash, descendant_hashes, decision_certificate_hash FROM "
                    "consensus_finality_proofs",
                    "");
                if (!proofs) {
                    return std::unexpected(ConsensusError::StorageFailure);
                }
                while (proofs->next()) {
                    const auto finalized = proofs->getString(0);
                    const auto hashes    = decode<std::vector<std::string>>(proofs->getString(1));
                    const auto decision  = proofs->getString(2);
                    if (finalized.empty() || !hashes.has_value() || decision.empty()) {
                        return std::unexpected(ConsensusError::StorageFailure);
                    }
                    chain.insert(finalized);
                    chain.insert(hashes.value().begin(), hashes.value().end());
                    certificates.insert(decision);
                }
                if (proofs->failed()) {
                    return std::unexpected(ConsensusError::StorageFailure);
                }
            }
            if (chain.empty()) {
                return false;
            }

            const auto parent_lookup =
                prepare_statement(database.getDb(), "SELECT payload FROM consensus_certificates WHERE hash = ?");
            const Compression::Context compression;
            const auto                 encode_certificate =
                [&](const std::string& payload, int type, std::string_view hash, sqlite3_int64 height) {
                    return rewrite_certificate(payload, type, hash, height, compression);
                };
            const auto encode_proposal =
                [&](const std::string& payload, int type, std::string_view hash, sqlite3_int64 height) {
                    return rewrite_proposal(parent_lookup.get(), payload, type, hash, height, compression);
                };
            // A full DAG rebuilds each final batch from the manifest in its proposal.
            if (!parent_lookup || !database.query("DELETE FROM consensus_batches")
                || !database.query("DELETE FROM consensus_batch_manifests")
                || !archive_payloads(database.getDb(),
                                     "consensus_certificates",
                                     certificates,
                                     false,
                                     encode_certificate)
                || !archive_payloads(database.getDb(), "consensus_proposals", chain, true, encode_proposal)) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return true;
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

        bool bind_hash(sqlite3_stmt* statement, std::string_view hash) {
            return sqlite3_bind_text64(statement, 1, hash.data(), hash.size(), SQLITE_TRANSIENT, SQLITE_UTF8)
                   == SQLITE_OK;
        }

        auto prepare_proposal_lookup(DbConnector& database) {
            return prepare_statement(database.getDb(), proposal_payload_query("p.hash = ?"));
        }

        std::expected<std::optional<Proposal>, ConsensusError> find_proposal(sqlite3_stmt*    statement,
                                                                             std::string_view hash) {
            if (!statement || !bind_hash(statement, hash)) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto status = sqlite3_step(statement);
            if (status != SQLITE_ROW) {
                if (sqlite3_reset(statement) != SQLITE_OK || status != SQLITE_DONE) {
                    return std::unexpected(ConsensusError::StorageFailure);
                }
                return std::nullopt;
            }
            auto value = decode_proposal_row(statement);
            if (sqlite3_reset(statement) != SQLITE_OK || !value.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return std::move(value.value());
        }

        std::expected<Proposal, ConsensusError> load_hashed_proposal(sqlite3_stmt* lookup, std::string_view hash) {
            auto proposal = find_proposal(lookup, hash);
            if (!proposal.has_value() || !proposal.value().has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return std::move(proposal.value().value());
        }

        constexpr std::string_view SelectProofFields =
            "SELECT p.finalized_hash, p.descendant_hashes, c.payload, p.height, p.decision_certificate_hash "
            "FROM consensus_finality_proofs p "
            "LEFT JOIN consensus_certificates c ON c.hash = p.decision_certificate_hash ";

        struct PreviousDescendants {
            const std::vector<Proposal>* proposals = nullptr;
            std::vector<std::string>     hashes;

            const Proposal* find(std::string_view hash) const {
                const auto match = std::ranges::find(hashes, hash);
                return match == hashes.end() ? nullptr : &(*proposals)[match - hashes.begin()];
            }
        };

        std::expected<FinalityProof, ConsensusError> load_finality_proof(sqlite3_stmt*        proposal_lookup,
                                                                         sqlite3_stmt*        row,
                                                                         PreviousDescendants* previous = nullptr) {
            const auto load_proposal = [&](std::string_view hash) -> std::expected<Proposal, ConsensusError> {
                if (previous != nullptr) {
                    const auto* proposal = previous->find(hash);
                    if (proposal != nullptr) {
                        return *proposal;
                    }
                }
                return load_hashed_proposal(proposal_lookup, hash);
            };
            const auto finalized_hash = column_payload(row, 0);
            const auto descendants    = column_payload(row, 1);
            const auto certificate    = column_payload(row, 2);
            if (finalized_hash.empty() || descendants.empty() || certificate.empty()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            auto descendant_hashes = decode<std::vector<std::string>>(std::string(descendants));
            auto decision          = certificate.starts_with(RawPayload) || certificate.starts_with(ZstdPayload)
                                         ? decode_binary_payload<QuorumCertificate>(certificate)
                                         : decode<QuorumCertificate>(std::string(certificate));
            auto finalized         = load_proposal(finalized_hash);
            if (!descendant_hashes.has_value() || !finalized.has_value() || !decision.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            FinalityProof proof {
                .finalized_proposal   = std::move(finalized.value()),
                .decision_certificate = std::move(decision.value()),
            };
            proof.descendants.reserve(descendant_hashes.value().size());
            for (const auto& hash : descendant_hashes.value()) {
                auto descendant = load_proposal(hash);
                if (!descendant.has_value()) {
                    return std::unexpected(ConsensusError::StorageFailure);
                }
                proof.descendants.push_back(std::move(descendant.value()));
            }
            if (previous != nullptr) {
                previous->hashes = std::move(descendant_hashes.value());
            }
            return proof;
        }

        std::expected<std::optional<FinalityProof>, ConsensusError> load_single_finality_proof(
            DbConnector&  database,
            sqlite3_stmt* statement) {
            if (!statement) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto status = sqlite3_step(statement);
            if (status == SQLITE_DONE) {
                return std::nullopt;
            }
            if (status != SQLITE_ROW) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto lookup = prepare_proposal_lookup(database);
            auto       proof  = load_finality_proof(lookup.get(), statement);
            if (!proof.has_value()) {
                return std::unexpected(proof.error());
            }
            return std::move(proof.value());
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
            const auto lookup  = prepare_proposal_lookup(database);
            for (const auto& row : rows) {
                const auto hash = row.find("finalized_hash");
                if (hash == row.end()) {
                    indexed = false;
                    break;
                }
                const auto finalized = load_hashed_proposal(lookup.get(), hash->second);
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

    class SafetyStore::Connection final : public DbConnector {
    public:
        explicit Connection(const std::filesystem::path& path, bool archived = false)
            : DbConnector(path)
            , archived_(archived) {
        }

        std::expected<std::optional<FinalityProof>, ConsensusError> load_section_proof(sqlite3_stmt* row) {
            if (!row) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            const auto status = sqlite3_step(row);
            if (status == SQLITE_DONE) {
                return std::nullopt;
            }
            if (status != SQLITE_ROW) {
                return std::unexpected(ConsensusError::StorageFailure);
            }

            // Stepping the proof query establishes the pager snapshot before we check its generation.
            auto* const  db           = getDb();
            unsigned int data_version = 0;
            const bool   can_cache =
                archived_ && sqlite3_column_type(row, 2) == SQLITE_BLOB && sqlite3_get_autocommit(db) != 0
                && sqlite3_txn_state(db, "main") == SQLITE_TXN_READ
                && sqlite3_file_control(db, "main", SQLITE_FCNTL_DATA_VERSION, &data_version) == SQLITE_OK;
            const auto changes     = can_cache ? sqlite3_total_changes64(db) : 0;
            const auto height      = sqlite3_column_int64(row, 3);
            const auto finalized   = column_payload(row, 0);
            const auto descendants = column_payload(row, 1);
            const auto decision    = column_payload(row, 4);
            if (can_cache && cached_.has_value()) {
                const auto& cached = cached_.value();
                if (cached.data_version == data_version && cached.changes == changes && cached.height == height
                    && cached.finalized_hash == finalized && cached.descendant_hashes == descendants
                    && cached.decision_hash == decision) {
                    return cached.proof;
                }
            }

            cached_.reset();
            const auto lookup = prepare_proposal_lookup(*this);
            auto       proof  = load_finality_proof(lookup.get(), row);
            if (!proof.has_value()) {
                return std::unexpected(proof.error());
            }
            if (can_cache && fits_cache(proof.value(), { finalized, descendants, decision })) {
                cached_.emplace(CachedProof {
                    .data_version      = data_version,
                    .changes           = changes,
                    .height            = height,
                    .finalized_hash    = std::string(finalized),
                    .descendant_hashes = std::string(descendants),
                    .decision_hash     = std::string(decision),
                    .proof             = proof.value(),
                });
            }
            return std::move(proof.value());
        }

    private:
        static bool fits_cache(const FinalityProof& proof, std::initializer_list<std::string_view> key_fields) {
            // Limit both the proof's packed size and the owned row identity without making another buffer.
            struct Budget {
                std::size_t remaining = 256 * 1024;

                void write(const char*, std::size_t size) {
                    remaining -= std::min(remaining, size);
                }
            };
            Budget budget;
            for (const auto field : key_fields) {
                budget.write(field.data(), field.size());
            }
            msgpack::pack(budget, proof);
            return budget.remaining != 0;
        }

        struct CachedProof {
            unsigned int  data_version;
            sqlite3_int64 changes;
            sqlite3_int64 height;
            std::string   finalized_hash;
            std::string   descendant_hashes;
            std::string   decision_hash;
            FinalityProof proof;
        };

        bool                       archived_;
        std::optional<CachedProof> cached_;
    };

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
        database_ = std::make_unique<Connection>(database_path_);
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
        database_ = std::make_unique<Connection>(database_path_, true);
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
        const auto rows = prepare_statement(database_->getDb(),
                                            proposal_payload_query(fmt::format("p.height >= {}", minimum_height)));
        if (!rows) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        std::vector<Proposal> result;
        int                   status = SQLITE_OK;
        while ((status = sqlite3_step(rows.get())) == SQLITE_ROW) {
            auto value = decode_proposal_row(rows.get());
            if (!value.has_value()) {
                return std::unexpected(value.error());
            }
            result.push_back(std::move(value.value()));
        }
        if (status != SQLITE_DONE) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return result;
    }

    std::expected<std::optional<Proposal>, ConsensusError> SafetyStore::load_proposal(
        std::string_view header_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto lookup = prepare_proposal_lookup(*database_);
        return find_proposal(lookup.get(), header_hash);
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
            const auto value = decode_stored_payload<QuorumCertificate>(payload->second);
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
        const auto rows   = prepare_statement(database_->getDb(),
                                              fmt::format("{}WHERE p.height > {} ORDER BY p.height ASC LIMIT {}",
                                                          SelectProofFields,
                                                          height,
                                                          limit));
        const auto lookup = prepare_proposal_lookup(*database_);
        if (!rows || !lookup) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        std::vector<FinalityProof> result;
        // The active page statement fixes the SQLite snapshot for every lookup in this loop.
        PreviousDescendants previous;
        int                 status = SQLITE_OK;
        while ((status = sqlite3_step(rows.get())) == SQLITE_ROW) {
            auto proof = load_finality_proof(lookup.get(), rows.get(), &previous);
            if (!proof.has_value()) {
                return std::unexpected(proof.error());
            }
            result.push_back(std::move(proof.value()));
            previous.proposals = &result.back().descendants;
        }
        if (status != SQLITE_DONE) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return result;
    }

    std::expected<std::optional<FinalityProof>, ConsensusError> SafetyStore::load_finality_proof_for_section(
        std::uint64_t section) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto row = prepare_statement(database_->getDb(),
                                           fmt::format("{}WHERE p.height = (SELECT MAX(height) "
                                                       "FROM consensus_finality_proofs WHERE first_section <= {} "
                                                       "AND last_section >= {})",
                                                       SelectProofFields,
                                                       section,
                                                       section));
        return database_->load_section_proof(row.get());
    }

    std::expected<std::optional<FinalityProof>, ConsensusError> SafetyStore::load_finality_proof_for_transaction(
        std::string_view transaction_hash) {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto row = prepare_statement(database_->getDb(),
                                           "SELECT p.finalized_hash, p.descendant_hashes, c.payload FROM "
                                           "consensus_finalized_transactions t "
                                           "LEFT JOIN consensus_finality_proofs p ON p.height = t.height "
                                           "LEFT JOIN consensus_certificates c ON c.hash = "
                                           "p.decision_certificate_hash WHERE t.transaction_hash = ?");
        if (!row || !bind_hash(row.get(), transaction_hash)) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return load_single_finality_proof(*database_, row.get());
    }

    std::expected<bool, ConsensusError> SafetyStore::compact_closed_epoch() {
        std::lock_guard lock(mutex_);
        if (!database_ || !database_->is_open()) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto finished = binary_compaction_finished(*database_);
        if (!finished.has_value()) {
            return std::unexpected(finished.error());
        }
        if (finished.value()) {
            return false;
        }
        if (!database_->query("BEGIN IMMEDIATE TRANSACTION")) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
        const auto archived = archive_epoch_data(*database_);
        if (!archived.has_value() || !archived.value()) {
            if (!database_->query("ROLLBACK")) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return archived;
        }
        if (!database_->query("COMMIT")) {
            database_->query("ROLLBACK");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        // The file gives the space back only when it is rewritten
        if (!database_->query("VACUUM")
            || !database_->replace("safety_state",
                                   { { "slot", std::string(CompactedSlot) },
                                     { "payload", std::string(BinaryCompactionVersion) } })) {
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
