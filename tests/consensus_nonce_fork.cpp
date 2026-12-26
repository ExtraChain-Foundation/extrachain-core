#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <filesystem>
#include <memory>
#include <vector>

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService& service, std::unique_ptr<ShadowConsensus> shadow) {
            service.consensus_    = std::move(shadow);
            service.intent_store_ = std::make_unique<IntentStore>(service.directory_ / "intent-pool.sqlite");
            TEST_REQUIRE(service.intent_store_->open().has_value());
            service.committed_nonces_ = service.intent_store_->load_committed_nonces().value();
        }
        static void apply(ConsensusService& service, std::uint64_t height) {
            service.applied_checkpoint_ = AppliedCheckpoint { .height = height, .header_hash = "applied" };
        }
        static auto next_nonce(ConsensusService& service, const ActorId& sender) {
            std::lock_guard lock(service.mutex_);
            return service.next_local_nonce(sender);
        }
        static bool requested_ancestor(ConsensusService& service, const std::string& header_hash) {
            std::lock_guard lock(service.mutex_);
            return service.ancestor_requests_.contains(header_hash);
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

// On the stand a node proved storage at height 1278 round 1 with nonce 5319, valid up to that height.
// A round-2 batch without the proof was certified at the same height too, the node expired the
// proof by that certificate and gave nonce 5319 to a transfer. The round-1 batch was finalized, so
// the transfer was rejected as a competitor of the proof and the wave never converged.
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-nonce-fork-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->dag()->set_mode(DagMode::Full);
    Actor<KeyPrivate> network;
    network.create(ActorType::Service);
    Actor<KeyPrivate> sender;
    sender.create(ActorType::User);
    TEST_REQUIRE(node->actor_index()->store_new_actor(sender.to_public()).has_value());
    std::vector<OpenConsensus::Participant> participants;
    for (std::size_t index = 0; index < 7; ++index)
        participants.push_back(OpenConsensus::random_participant(network.id(), "nonce-" + std::to_string(index)));
    // The first block continues the section root of the boundary.
    const auto start = OpenConsensus::make_start(network.id(), participants, ShadowSectionInterval, std::string(64, 'a'));
    const auto view  = ValidatorSetView::create(start_validator_sets(start).value().first).value();
    const auto consensus = directory / "nonce-consensus";
    OpenConsensus::install(consensus, start);
    auto shadow = ShadowConsensus::load(consensus, network.id());
    TEST_REQUIRE(shadow.has_value());
    auto&             engine = shadow.value()->engine();
    QuorumCertificate parent = engine.genesis_certificate();
    ConsensusService  service(*node, consensus);
    ConsensusStateTestFixture::attach(service, std::move(shadow.value()));

    // Certifies an empty batch at the next height: the branch the node sees has no request in it.
    std::string prior_section_root = std::string(64, 'a');
    std::string prior_state;
    const auto  certify = [&](std::uint64_t height, bool stage = true) {
        SectionBatchData batch;
        batch.manifest.first_section         = (height - 1) * ShadowSectionInterval + 1;
        batch.manifest.last_section          = height * ShadowSectionInterval;
        batch.manifest.previous_section_root = prior_section_root;
        batch.manifest.parent_time           = height - 1;
        for (auto section = batch.manifest.first_section; section <= batch.manifest.last_section; ++section) {
            auto bytes = Json::serialize(Section { .id = SectionId(section) });
            batch.manifest.payload_bytes += bytes.size();
            batch.sections.emplace_back(section, std::move(bytes));
        }
        batch.manifest.transaction_root = calculate_transaction_root(batch.manifest.transaction_hashes);
        batch.manifest.data_root        = calculate_data_root(batch.sections);
        const auto        root          = node->dag()->shadow_batch_section_root(batch).value();
        StateCommitmentV2 state { .network_id                = network.id(),
                                   .epoch                     = 1,
                                   .height                    = height,
                                   .previous_state_commitment = prior_state,
                                   .section_root              = root,
                                   .account_state_root        = std::string(64, 'b'),
                                   .contract_state_root       = std::string(64, 'c'),
                                   .token_registry_root       = std::string(64, 'd'),
                                   .mining_state_root         = std::string(64, 'e'),
                                   .validator_set_hash        = view.hash() };
        Proposal          proposal { .header             = { .network_id              = network.id(),
                                                             .epoch                   = 1,
                                                             .height                  = height,
                                                             .view                    = height,
                                                             .dag_section             = batch.manifest.last_section,
                                                             .parent_certificate_hash = hash_certificate(parent),
                                                             .section_root            = root,
                                                             .transaction_root        = batch.manifest.transaction_root,
                                                             .batch_root              = hash_batch_manifest(batch.manifest),
                                                             .validator_set_hash      = view.hash(),
                                                             .state_commitment        = hash_state_commitment(state),
                                                             .logical_time            = height },
                                     .state              = state,
                                     .batch              = batch.manifest,
                                     .parent_certificate = parent };
        proposal          = OpenConsensus::signed_proposal(view, participants, proposal);
        batch.header_hash  = hash_header(proposal.header);
        TEST_REQUIRE(engine.observe_proposal(proposal).has_value());
        if (stage)
            TEST_REQUIRE(engine.stage_batch(batch).has_value());
        const auto certificate = OpenConsensus::certify(view,
                                                        participants,
                                                        Vote { .network_id  = network.id(),
                                                               .epoch       = 1,
                                                               .height      = height,
                                                               .view        = height,
                                                               .header_hash = batch.header_hash },
                                                        5);
        TEST_REQUIRE(engine.accept_certificate(certificate).has_value());
        parent             = certificate;
        prior_state        = proposal.header.state_commitment;
        prior_section_root = root;
        return batch;
    };

    // Cold start can restore the certificate before its batch. Local submission
    // must wait for that ancestor and must not consume a nonce.
    const auto first_batch = certify(1, false);
    const auto cold_nonce = ConsensusStateTestFixture::next_nonce(service, sender.id());
    TEST_REQUIRE(!cold_nonce.has_value() && cold_nonce.error() == ConsensusError::DataUnavailable);
    TEST_REQUIRE(service.ready_intents(10, 1024 * 1024).empty());
    TEST_REQUIRE(ConsensusStateTestFixture::requested_ancestor(service, first_batch.header_hash));
    TEST_REQUIRE(engine.stage_batch(first_batch).has_value());
    TEST_REQUIRE_EQ(ConsensusStateTestFixture::next_nonce(service, sender.id()).value(), std::uint64_t(1));

    const auto proof = service.submit_local_intent(TransactionIntentV2 { .network_id = network.id(),
                                                                         .sender     = sender.id(),
                                                                         .receiver   = sender.id(),
                                                                         .amount     = "0",
                                                                         .operation  = IntentOperation::Cancel,
                                                                         .expires_after_height = 2 },
                                                   "",
                                                   sender);
    TEST_REQUIRE(proof.has_value());
    TEST_REQUIRE_EQ(ConsensusStateTestFixture::next_nonce(service, sender.id()).value(), std::uint64_t(2));
    certify(2);
    // Another batch at height 2 may still carry the request, so its nonce stays taken.
    const auto after_certificate = ConsensusStateTestFixture::next_nonce(service, sender.id()).value();
    std::printf("next nonce after a certificate past the request's last height: %llu\n",
                static_cast<unsigned long long>(after_certificate));
    std::fflush(stdout);
    // Once height 2 is applied without it, the request can no longer be included and its nonce is free.
    ConsensusStateTestFixture::apply(service, 2);
    const auto after_apply = ConsensusStateTestFixture::next_nonce(service, sender.id()).value();
    // A certificate can arrive before its batch; a local request must not wait for that batch.
    certify(3, false);
    const auto without_batch = ConsensusStateTestFixture::next_nonce(service, sender.id());
    std::printf("next nonce before the certified batch arrives: %s\n",
                without_batch.has_value() ? std::to_string(without_batch.value()).c_str() : "unavailable");
    std::fflush(stdout);

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    TEST_REQUIRE_EQ(after_certificate, std::uint64_t(2));
    TEST_REQUIRE_EQ(after_apply, std::uint64_t(1));
    TEST_REQUIRE(without_batch.has_value() && without_batch.value() == std::uint64_t(1));
}
