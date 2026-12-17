#include "consensus/safety_store.h"
#include "consensus_cluster.h"
#include "utils/db_connector.h"

#include <fmt/format.h>

using namespace ConsensusCluster;

namespace {
    constexpr std::uint64_t Heights = 40;
    constexpr std::uint64_t Offers  = 4;

    // A client stores each block offered for a height; the first offer of each height is final here
    Proposal block(std::uint64_t height, std::uint64_t offer) {
        Proposal proposal;
        proposal.header.epoch        = 1;
        proposal.header.height       = height;
        proposal.header.view         = height;
        proposal.header.dag_section  = height * 20;
        proposal.header.batch_root   = fmt::format("root-{}-{}", height, offer);
        proposal.batch.first_section = height * 20 - 19;
        proposal.batch.last_section  = height * 20;
        proposal.proposer_id         = fmt::format("proposer-{}", offer);
        proposal.signature           = std::string(256, static_cast<char>('a' + offer));
        return proposal;
    }

    QuorumCertificate certificate(std::uint64_t height) {
        return QuorumCertificate {
            .epoch       = 1,
            .height      = height,
            .view        = height,
            .phase       = Phase::Prepare,
            .header_hash = hash_header(block(height, 0).header),
            .signatures  = { std::string(128, 's') },
        };
    }

    std::size_t rows(const std::filesystem::path& path, const std::string& table) {
        DbConnector database(path);
        TEST_REQUIRE(database.open(false));
        const auto counted = database.select(fmt::format("SELECT COUNT(*) AS rows FROM {}", table));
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
        TEST_REQUIRE(rows(path, "consensus_batch_manifests") > 0);
        const auto before = std::filesystem::file_size(path);

        {
            SafetyStore past(path);
            TEST_REQUIRE(past.open_past().has_value());
            const auto compacted = past.compact_closed_epoch();
            TEST_REQUIRE(compacted.has_value() && compacted.value());
            const auto again = past.compact_closed_epoch();
            TEST_REQUIRE(again.has_value() && !again.value());

            // Each final height is still proven, with its descendants and the certificate that decided it
            const auto proofs = past.load_finality_proofs_after(0, 1000);
            TEST_REQUIRE(proofs.has_value());
            TEST_REQUIRE_EQ(proofs.value().size(), std::size_t(Heights - 2));
            for (std::size_t index = 0; index < proofs.value().size(); ++index) {
                const auto& proof = proofs.value()[index];
                TEST_REQUIRE_EQ(proof.finalized_proposal.header.height, std::uint64_t(index + 1));
                TEST_REQUIRE_EQ(proof.descendants.size(), std::size_t(2));
                TEST_REQUIRE_EQ(proof.decision_certificate.height, std::uint64_t(index + 3));
            }
            const auto by_section = past.load_finality_proof_for_section(200);
            TEST_REQUIRE(by_section.has_value() && by_section.value().has_value());
            TEST_REQUIRE_EQ(by_section.value().value().finalized_proposal.header.height, std::uint64_t(10));
            const auto state = past.load_state();
            TEST_REQUIRE(state.has_value() && state.value().has_value());
        }

        TEST_REQUIRE_EQ(rows(path, "consensus_proposals"), std::size_t(Heights));
        TEST_REQUIRE_EQ(rows(path, "consensus_batches"), std::size_t(0));
        TEST_REQUIRE_EQ(rows(path, "consensus_batch_manifests"), std::size_t(0));
        TEST_REQUIRE_EQ(rows(path, "consensus_finality_proofs"), std::size_t(Heights - 2));
        const auto after = std::filesystem::file_size(path);
        TEST_REQUIRE_MESSAGE(after * 3 < before, fmt::format("{} bytes, before {}", after, before));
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
