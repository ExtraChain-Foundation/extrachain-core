#include "consensus/safety_store.h"
#include "consensus_cluster.h"
#include "utils/db_connector.h"
#include "utils/exc_utils_base64.h"
#include "utils/serialization.h"

#include <fmt/format.h>

#include <random>

using namespace ConsensusCluster;

namespace {
    constexpr std::uint64_t Heights = 40;
    constexpr std::uint64_t Offers  = 4;

    ConsensusHeader block_header(std::uint64_t height, std::uint64_t offer) {
        ConsensusHeader header;
        header.epoch       = 1;
        header.height      = height;
        header.view        = height;
        header.dag_section = height * 20;
        header.batch_root  = fmt::format("root-{}-{}", height, offer);
        return header;
    }

    const QuorumCertificate& certificate(std::uint64_t height) {
        static const auto certificates = [] {
            std::array<QuorumCertificate, Heights + 1> result;
            for (std::uint64_t height = 1; height <= Heights; ++height) {
                auto header = block_header(height, 0);
                if (height > 1) {
                    header.parent_certificate_hash = hash_certificate(result[height - 1]);
                }
                std::mt19937_64 random(height);
                std::string     signature(256, '\0');
                for (auto& byte : signature) {
                    byte = static_cast<char>(random() & 0xFF);
                }
                result[height] = QuorumCertificate {
                    .epoch       = 1,
                    .height      = height,
                    .view        = height,
                    .phase       = Phase::Prepare,
                    .header_hash = hash_header(header),
                    .signatures  = { std::move(signature) },
                };
            }
            return result;
        }();
        return certificates[height];
    }

    // A client stores each block offered for a height; the first offer of each height is final here
    Proposal block(std::uint64_t height, std::uint64_t offer) {
        Proposal proposal;
        proposal.header              = block_header(height, offer);
        proposal.batch.first_section = height * 20 - 19;
        proposal.batch.last_section  = height * 20;
        proposal.batch.transaction_hashes = { fmt::format("tx-{}-{}", height, offer) };
        proposal.proposer_id         = fmt::format("proposer-{}", offer);
        proposal.signature           = std::string(256, static_cast<char>('a' + offer));
        if (height > 1) {
            proposal.parent_certificate = certificate(height - 1);
            proposal.header.parent_certificate_hash = hash_certificate(proposal.parent_certificate);
        }
        return proposal;
    }

    std::size_t rows(const std::filesystem::path& path, std::string_view table, std::string_view where = "") {
        DbConnector database(path);
        TEST_REQUIRE(database.open(false));
        const auto counted = database.select(fmt::format("SELECT COUNT(*) AS rows FROM {} {}", table, where));
        TEST_REQUIRE_EQ(counted.size(), std::size_t(1));
        return std::stoull(counted.front().at("rows"));
    }

    // Every offer of each height with its batch, a finality proof for each height but the last two, and the
    // older half of the batches archived into manifests, as a live store has them
    void fill(const std::filesystem::path& path, bool final) {
        SafetyStore store(path);
        TEST_REQUIRE(store.open().has_value());
        TEST_REQUIRE(store.persist_state(SafetyState { .epoch = 1 }).has_value());
        for (std::uint64_t height = 1; height <= Heights; ++height) {
            for (std::uint64_t offer = 0; offer < Offers; ++offer) {
                const auto proposal = block(height, offer);
                const auto batch    = SectionBatchData {
                       .header_hash = hash_header(proposal.header),
                       .manifest    = proposal.batch,
                       .sections    = { { height * 20, std::string(2048, 'x') } },
                };
                TEST_REQUIRE(store.persist_proposal_batch(proposal, batch).has_value());
            }
        }
        if (final) {
            for (std::uint64_t height = 3; height <= Heights; ++height) {
                const auto proof = FinalityProof {
                    .finalized_proposal   = block(height - 2, 0),
                    .descendants          = { block(height - 1, 0), block(height, 0) },
                    .decision_certificate = certificate(height),
                };
                TEST_REQUIRE(
                    store
                        .persist_certificate_state(certificate(height),
                                                   block(height, 0),
                                                   SafetyState { .epoch = 1, .finalized_height = height - 2 },
                                                   { proof })
                        .has_value());
            }
        }
        TEST_REQUIRE(store.archive_batches_below(Heights / 2).has_value());
    }
} // namespace

// A client kept every block offered in an epoch and the batches that a full DAG rebuilds: 61 MB an hour, for good
int main() {
    TestSupport::Runner tests;

    tests.run("A closed epoch keeps its final chain and gives the rest of the file back", [] {
        Directory  stores("epoch-compaction");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals"), std::size_t(Heights * Offers));
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE typeof(payload) = 'text'"),
                        std::size_t(Heights * Offers));
        TEST_REQUIRE_EQ(rows(path, "consensus_certificates", "WHERE typeof(payload) = 'text'"), Heights - 2);
        TEST_REQUIRE(rows(path, "consensus_batch_manifests") > 0);
        const auto before = std::filesystem::file_size(path);

        {
            SafetyStore past(path);
            TEST_REQUIRE(past.open_past().has_value());
            const auto compacted = past.compact_closed_epoch();
            TEST_REQUIRE(compacted.has_value() && compacted.value());
        }
        {
            SafetyStore past(path);
            TEST_REQUIRE(past.open_past().has_value());
            const auto again = past.compact_closed_epoch();
            TEST_REQUIRE(again.has_value() && !again.value());

            // Each final height is still proven, with its descendants and the certificate that decided it
            const auto proofs = past.load_finality_proofs_after(0, 1000);
            TEST_REQUIRE(proofs.has_value());
            TEST_REQUIRE_EQ(proofs.value().size(), std::size_t(Heights - 2));
            for (std::size_t index = 0; index < proofs.value().size(); ++index) {
                const auto& proof = proofs.value()[index];
                TEST_REQUIRE_EQ(MessagePack::serialize(proof.finalized_proposal),
                                MessagePack::serialize(block(index + 1, 0)));
                TEST_REQUIRE_EQ(proof.descendants.size(), std::size_t(2));
                TEST_REQUIRE_EQ(MessagePack::serialize(proof.descendants[0]),
                                MessagePack::serialize(block(index + 2, 0)));
                TEST_REQUIRE_EQ(MessagePack::serialize(proof.descendants[1]),
                                MessagePack::serialize(block(index + 3, 0)));
                TEST_REQUIRE_EQ(MessagePack::serialize(proof.decision_certificate),
                                MessagePack::serialize(certificate(index + 3)));
            }
            const auto by_section = past.load_finality_proof_for_section(200);
            TEST_REQUIRE(by_section.has_value() && by_section.value().has_value());
            TEST_REQUIRE_EQ(MessagePack::serialize(by_section.value().value()),
                            MessagePack::serialize(proofs.value()[9]));
            const auto by_transaction = past.load_finality_proof_for_transaction("tx-10-0");
            TEST_REQUIRE(by_transaction.has_value() && by_transaction.value().has_value());
            TEST_REQUIRE_EQ(MessagePack::serialize(by_transaction.value().value()),
                            MessagePack::serialize(proofs.value()[9]));
            const auto unfinalized = past.load_finality_proof_for_transaction("tx-10-1");
            TEST_REQUIRE(unfinalized.has_value() && !unfinalized.value().has_value());
            const auto proposal = past.load_proposal(hash_header(block(Heights, 0).header));
            TEST_REQUIRE(proposal.has_value() && proposal.value().has_value());
            TEST_REQUIRE_EQ(MessagePack::serialize(proposal.value().value()),
                            MessagePack::serialize(block(Heights, 0)));
            const auto proposals = past.load_proposals(Heights);
            TEST_REQUIRE(proposals.has_value());
            TEST_REQUIRE_EQ(proposals.value().size(), std::size_t(1));
            TEST_REQUIRE_EQ(MessagePack::serialize(proposals.value().front()),
                            MessagePack::serialize(block(Heights, 0)));
            const auto certificates = past.load_certificates(Heights);
            TEST_REQUIRE(certificates.has_value());
            TEST_REQUIRE_EQ(certificates.value().size(), std::size_t(1));
            TEST_REQUIRE_EQ(MessagePack::serialize(certificates.value().front()),
                            MessagePack::serialize(certificate(Heights)));
            const auto state = past.load_state();
            TEST_REQUIRE(state.has_value() && state.value().has_value());
        }

        TEST_REQUIRE_EQ(rows(path, "consensus_proposals"), std::size_t(Heights));
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE typeof(payload) = 'blob'"), Heights);
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE substr(payload, 1, 1) = x'40'"), Heights - 3);
        TEST_REQUIRE_EQ(rows(path, "consensus_certificates"), Heights - 2);
        TEST_REQUIRE_EQ(rows(path, "consensus_certificates", "WHERE typeof(payload) = 'blob'"), Heights - 2);
        TEST_REQUIRE_EQ(rows(path, "consensus_batches"), std::size_t(0));
        TEST_REQUIRE_EQ(rows(path, "consensus_batch_manifests"), std::size_t(0));
        TEST_REQUIRE_EQ(rows(path, "consensus_finality_proofs"), std::size_t(Heights - 2));
        const auto after = std::filesystem::file_size(path);
        TEST_REQUIRE_MESSAGE(after * 3 < before, fmt::format("{} bytes, before {}", after, before));
    });

    tests.run("Failed epoch compaction keeps original rows and can be retried", [] {
        Directory  stores("epoch-compaction-retry");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);

        DbConnector database(path);
        TEST_REQUIRE(database.open(false));
        const auto hash  = hash_certificate(certificate(Heights));
        const auto saved = database.select("SELECT * FROM consensus_certificates WHERE hash = ?",
                                           "consensus_certificates",
                                           { { "hash", hash } });
        TEST_REQUIRE_EQ(saved.size(), std::size_t(1));
        const auto original_batches   = rows(path, "consensus_batches");
        const auto original_manifests = rows(path, "consensus_batch_manifests");

        SafetyStore past(path);
        TEST_REQUIRE(past.open_past().has_value());
        const auto verify_rollback = [&] {
            const auto result = past.compact_closed_epoch();
            TEST_REQUIRE(!result.has_value());
            TEST_REQUIRE(result.error() == ConsensusError::StorageFailure);
            TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE typeof(payload) = 'text'"),
                            std::size_t(Heights * Offers));
            TEST_REQUIRE_EQ(rows(path, "consensus_certificates", "WHERE typeof(payload) = 'blob'"),
                            std::size_t(0));
            TEST_REQUIRE_EQ(rows(path, "consensus_batches"), original_batches);
            TEST_REQUIRE_EQ(rows(path, "consensus_batch_manifests"), original_manifests);
            TEST_REQUIRE_EQ(rows(path, "safety_state", "WHERE slot = 'compacted'"), std::size_t(0));
        };

        TEST_REQUIRE(
            database.update("consensus_certificates", { { "payload", "invalid!" } }, { { "hash", hash } }));
        verify_rollback();
        TEST_REQUIRE(database.delete_row("consensus_certificates", { { "hash", hash } }));
        verify_rollback();

        TEST_REQUIRE(database.insert("consensus_certificates", saved.front()));
        const auto retried = past.compact_closed_epoch();
        TEST_REQUIRE(retried.has_value() && retried.value());
    });

    tests.run("An archive with the previous marker upgrades its payloads", [] {
        Directory  stores("epoch-compaction-upgrade");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);
        {
            DbConnector database(path);
            TEST_REQUIRE(database.open(false));
            TEST_REQUIRE(database.query("DELETE FROM consensus_batches"));
            TEST_REQUIRE(database.query("DELETE FROM consensus_batch_manifests"));
            for (std::uint64_t height = 1; height <= Heights; ++height) {
                for (std::uint64_t offer = 1; offer < Offers; ++offer) {
                    const auto hash = hash_header(block(height, offer).header);
                    TEST_REQUIRE(database.delete_row("consensus_proposals", { { "hash", hash } }));
                }
            }
            TEST_REQUIRE(database.insert("safety_state", { { "slot", "compacted" }, { "payload", "1" } }));
        }
        SafetyStore past(path);
        TEST_REQUIRE(past.open_past().has_value());
        const auto upgraded = past.compact_closed_epoch();
        TEST_REQUIRE(upgraded.has_value() && upgraded.value());
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE typeof(payload) = 'blob'"), Heights);
        TEST_REQUIRE_EQ(rows(path, "consensus_certificates", "WHERE typeof(payload) = 'blob'"), Heights - 2);
    });

    tests.run("A binary archive migrates and can resume before the completion marker", [] {
        Directory  stores("epoch-compaction-resume");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);

        DbConnector database(path);
        TEST_REQUIRE(database.open(false));
        TEST_REQUIRE(database.query("BEGIN IMMEDIATE"));
        for (const std::string table : { "consensus_proposals", "consensus_certificates" }) {
            for (const auto& row : database.select(fmt::format("SELECT hash, payload FROM {}", table))) {
                const auto bytes = Utils::from_base64(row.at("payload"));
                TEST_REQUIRE(bytes.has_value());
                TEST_REQUIRE(database.query(fmt::format("UPDATE {} SET payload = CAST(:payload AS BLOB) "
                                                        "WHERE hash = :hash",
                                                        table),
                                            table,
                                            { { "payload", '!' + bytes.value() }, { "hash", row.at("hash") } }));
            }
        }
        TEST_REQUIRE(database.insert("safety_state", { { "slot", "compacted" }, { "payload", "2" } }));
        TEST_REQUIRE(database.query("COMMIT"));

        SafetyStore past(path);
        TEST_REQUIRE(past.open_past().has_value());
        const auto migrated = past.compact_closed_epoch();
        TEST_REQUIRE(migrated.has_value() && migrated.value());
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE substr(payload, 1, 1) = x'40'"), Heights - 3);

        TEST_REQUIRE(database.update("safety_state", { { "payload", "2" } }, { { "slot", "compacted" } }));
        const auto resumed = past.compact_closed_epoch();
        TEST_REQUIRE(resumed.has_value() && resumed.value());
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE substr(payload, 1, 1) = x'40'"), Heights - 3);
        const auto proposal = past.load_proposal(hash_header(block(4, 0).header));
        TEST_REQUIRE(proposal.has_value() && proposal.value().has_value());
        TEST_REQUIRE_EQ(MessagePack::serialize(proposal.value().value()), MessagePack::serialize(block(4, 0)));
    });

    tests.run("The archive keeps a parent inline if its stored encoding differs", [] {
        Directory  stores("epoch-compaction-different-parent");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);

        const auto parent = certificate(3);
        {
            DbConnector database(path);
            TEST_REQUIRE(database.open(false));
            auto       bytes  = MessagePack::serialize(parent);
            const auto fields = static_cast<unsigned char>(bytes.front()) & 0x0F;
            // Substitute an array16 header for the original fixarray header.
            bytes.replace(0, 1, { static_cast<char>(0xDC), '\0', static_cast<char>(fields) });
            TEST_REQUIRE(database.update("consensus_certificates",
                                         { { "payload", Utils::to_base64(bytes) } },
                                         { { "hash", hash_certificate(parent) } }));
        }
        SafetyStore past(path);
        TEST_REQUIRE(past.open_past().has_value());
        const auto compacted = past.compact_closed_epoch();
        TEST_REQUIRE(compacted.has_value() && compacted.value());
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals", "WHERE substr(payload, 1, 1) = x'40'"), Heights - 4);
        const auto proposal = past.load_proposal(hash_header(block(4, 0).header));
        TEST_REQUIRE(proposal.has_value() && proposal.value().has_value());
        TEST_REQUIRE_EQ(MessagePack::serialize(proposal.value().value()), MessagePack::serialize(block(4, 0)));
    });

    tests.run("A linked proposal rejects the wrong parent and a missing parent", [] {
        Directory  stores("epoch-compaction-linked-parent");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);

        SafetyStore past(path);
        TEST_REQUIRE(past.open_past().has_value());
        const auto compacted = past.compact_closed_epoch();
        TEST_REQUIRE(compacted.has_value() && compacted.value());
        DbConnector database(path);
        TEST_REQUIRE(database.open(false));
        const auto hash         = hash_header(block(4, 0).header);
        const auto parent       = hash_certificate(certificate(3));
        const auto cached       = past.load_finality_proof_for_section(80);
        TEST_REQUIRE(cached.has_value() && cached.value().has_value());
        const auto replace_link = [&](const std::string& reference) {
            TEST_REQUIRE(
                database
                    .query(fmt::format("UPDATE consensus_proposals SET payload = "
                                       "CAST(x'40' || :payload || substr(payload, {}) AS BLOB) WHERE hash = :hash",
                                       parent.size() + 2),
                           "consensus_proposals",
                           { { "payload", reference }, { "hash", hash } }));
        };
        replace_link(hash_certificate(certificate(4)));
        const auto wrong = past.load_proposal(hash);
        TEST_REQUIRE(!wrong.has_value());
        TEST_REQUIRE(wrong.error() == ConsensusError::StorageFailure);
        const auto wrong_proof = past.load_finality_proof_for_section(80);
        TEST_REQUIRE(!wrong_proof.has_value());
        TEST_REQUIRE(wrong_proof.error() == ConsensusError::StorageFailure);

        replace_link(parent);
        const auto repaired = past.load_proposal(hash);
        TEST_REQUIRE(repaired.has_value() && repaired.value().has_value());
        TEST_REQUIRE_EQ(MessagePack::serialize(repaired.value().value()), MessagePack::serialize(block(4, 0)));
        const auto restored_proof = past.load_finality_proof_for_section(80);
        TEST_REQUIRE(restored_proof.has_value() && restored_proof.value().has_value());
        TEST_REQUIRE_EQ(MessagePack::serialize(restored_proof.value().value()),
                        MessagePack::serialize(cached.value().value()));
        TEST_REQUIRE(database.delete_row("consensus_certificates", { { "hash", parent } }));
        const auto missing = past.load_proposal(hash);
        TEST_REQUIRE(!missing.has_value());
        TEST_REQUIRE(missing.error() == ConsensusError::StorageFailure);
    });

    tests.run("A section lookup uses the highest proof height when two ranges overlap", [] {
        Directory  stores("epoch-compaction-section-order");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);

        SafetyStore past(path);
        TEST_REQUIRE(past.open_past().has_value());
        const auto compacted = past.compact_closed_epoch();
        TEST_REQUIRE(compacted.has_value() && compacted.value());
        {
            DbConnector database(path);
            TEST_REQUIRE(database.open(false));
            TEST_REQUIRE(database.update("consensus_finality_proofs",
                                         { { "first_section", "180" } },
                                         { { "height", "11" } }));
        }
        const auto overlapping = past.load_finality_proof_for_section(200);
        TEST_REQUIRE(overlapping.has_value() && overlapping.value().has_value());
        TEST_REQUIRE_EQ(overlapping.value().value().finalized_proposal.header.height, std::uint64_t(11));

        const auto missing = past.load_finality_proof_for_section(Heights * 20 + 1);
        TEST_REQUIRE(missing.has_value() && !missing.value().has_value());
    });

    tests.run("Cached section lookups read changes and work after the archive reopens", [] {
        Directory  stores("epoch-compaction-cached-lookups");
        const auto path = stores.file("safety-epoch-1");
        fill(path, true);

        const auto block_hash   = hash_header(block(10, 0).header);
        const auto check_result = [&](SafetyStore& store) {
            const auto proposal = store.load_proposal(block_hash);
            TEST_REQUIRE(proposal.has_value() && proposal.value().has_value());
            TEST_REQUIRE_EQ(MessagePack::serialize(proposal.value().value()),
                            MessagePack::serialize(block(10, 0)));
            const auto missing_proposal = store.load_proposal("missing");
            TEST_REQUIRE(missing_proposal.has_value() && !missing_proposal.value().has_value());

            const auto proof = store.load_finality_proof_for_section(2019);
            TEST_REQUIRE(proof.has_value() && proof.value().has_value());
            TEST_REQUIRE_EQ(proof.value().value().finalized_proposal.header.height, std::uint64_t(10));
            const auto missing_section = store.load_finality_proof_for_section(200);
            TEST_REQUIRE(missing_section.has_value() && !missing_section.value().has_value());

            const auto transaction = store.load_finality_proof_for_transaction("tx-11-0");
            TEST_REQUIRE(transaction.has_value() && transaction.value().has_value());
            TEST_REQUIRE_EQ(transaction.value().value().finalized_proposal.header.height, std::uint64_t(11));
            const auto missing_transaction = store.load_finality_proof_for_transaction("tx-10-0");
            TEST_REQUIRE(missing_transaction.has_value() && !missing_transaction.value().has_value());
        };

        {
            SafetyStore past(path);
            TEST_REQUIRE(past.open_past().has_value());
            const auto live = past.load_proposal(block_hash);
            TEST_REQUIRE(live.has_value() && live.value().has_value());
            const auto compacted = past.compact_closed_epoch();
            TEST_REQUIRE(compacted.has_value() && compacted.value());

            const auto proposal = past.load_proposal(block_hash);
            TEST_REQUIRE(proposal.has_value() && proposal.value().has_value());
            const auto section = past.load_finality_proof_for_section(200);
            TEST_REQUIRE(section.has_value() && section.value().has_value());
            auto changed = block(10, 0);
            changed.signature += "-changed";
            TEST_REQUIRE(past.persist_proposal(changed).has_value());
            const auto same_connection = past.load_finality_proof_for_section(200);
            TEST_REQUIRE(same_connection.has_value() && same_connection.value().has_value());
            TEST_REQUIRE_EQ(same_connection.value().value().finalized_proposal.signature, changed.signature);
            TEST_REQUIRE(past.persist_proposal(block(10, 0)).has_value());
            const auto transaction = past.load_finality_proof_for_transaction("tx-10-0");
            TEST_REQUIRE(transaction.has_value() && transaction.value().has_value());

            {
                DbConnector writer(path);
                TEST_REQUIRE(writer.open(false));
                TEST_REQUIRE(writer.update("consensus_finality_proofs",
                                           { { "first_section", "2000" }, { "last_section", "2019" } },
                                           { { "height", "10" } }));
                TEST_REQUIRE(
                    writer.delete_row("consensus_finalized_transactions", { { "transaction_hash", "tx-10-0" } }));
            }
            check_result(past);
        }

        SafetyStore reopened(path);
        TEST_REQUIRE(reopened.open_past().has_value());
        check_result(reopened);
        const auto out_of_range =
            reopened.load_finality_proof_for_section(std::numeric_limits<std::uint64_t>::max());
        TEST_REQUIRE(out_of_range.has_value() && !out_of_range.value().has_value());
    });

    tests.run("An epoch without a final block is left as it is", [] {
        Directory  stores("epoch-compaction-empty");
        const auto path = stores.file("safety-epoch-1");
        fill(path, false);
        SafetyStore past(path);
        TEST_REQUIRE(past.open_past().has_value());
        const auto compacted = past.compact_closed_epoch();
        TEST_REQUIRE(compacted.has_value() && !compacted.value());
        TEST_REQUIRE_EQ(rows(path, "consensus_proposals"), std::size_t(Heights * Offers));
    });

    return tests.result();
}
