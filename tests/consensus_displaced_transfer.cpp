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
        static auto pool(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            return service.intent_pool_.ready(service.committed_nonces_, service.intent_height(), 64, 1 << 20);
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

// One account on two devices: both sign a transfer with the same nonce and only one can be final. The transfer
// that lost was rejected as a competitor, and the app of that device showed an error for a transfer the user had
// to repeat by hand. Now the device signs it again with the next free nonce and its first hash answers for it.
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-displaced-transfer-" + Utils::generate_random_hex(12));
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
        participants.push_back(OpenConsensus::random_participant(network.id(), "displaced-" + std::to_string(index)));
    // The first block continues the section root of the boundary.
    const auto start = OpenConsensus::make_start(network.id(), participants, ShadowSectionInterval, std::string(64, 'a'));
    const auto view  = ValidatorSetView::create(start_validator_sets(start).value().first).value();
    const auto consensus = directory / "displaced-consensus";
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
    };

    certify(1);
    Actor<KeyPrivate> receiver;
    receiver.create(ActorType::User);
    const auto transfer = [&](std::string amount, std::uint64_t expires = 0) {
        return TransactionIntentV2 { .network_id           = network.id(),
                                     .sender               = sender.id(),
                                     .receiver             = receiver.id(),
                                     .amount               = std::move(amount),
                                     .operation            = IntentOperation::Transfer,
                                     .expires_after_height = expires };
    };
    // A request of the other device: the same key, signed there
    const auto other = [&](std::string amount, std::uint64_t nonce) {
        auto intent          = transfer(std::move(amount), 10'000);
        intent.account_nonce = nonce;
        return IntentEnvelope { make_intent(std::move(intent), "", sender).value(), "" };
    };
    const auto finalize = [&](const IntentEnvelope& envelope, std::uint64_t height) {
        return service.finalize_intents({ { envelope,
                                            IntentReceipt { .intent_hash      = hash_intent(envelope.intent),
                                                            .status           = IntentStatus::Finalized,
                                                            .consensus_height = height } } });
    };
    const auto signer = [&](const ActorId& id) -> std::optional<Actor<KeyPrivate>> {
        return id == sender.id() ? std::optional(sender) : std::nullopt;
    };
    const auto status = [&](const std::string& hash) {
        const auto receipt = service.intent_receipt(hash);
        TEST_REQUIRE(receipt.has_value() && receipt.value().has_value());
        return receipt.value().value();
    };

    // The pool takes a transfer only within the balance
    TEST_REQUIRE(node->dag()->cache().write_cached_balances(
        Balances { { { sender.id(), ActorId { } }, BigNumberFloat(100) } }, SectionId(20)));
    node->dag()->set_current_section(SectionId(20));
    const auto local = service.submit_local_intent(transfer("1"), "", sender);
    if (!local.has_value())
        std::printf("the first transfer was refused with error %d\n", static_cast<int>(local.error()));
    std::fflush(stdout);
    TEST_REQUIRE(local.has_value());
    // The other device took nonce 1 first
    TEST_REQUIRE(finalize(other("2", 1), 2).has_value());
    TEST_REQUIRE(status(local.value()).status == IntentStatus::Accepted);
    TEST_REQUIRE(status(local.value()).intent_hash == local.value());
    service.replace_displaced_intents(signer);
    const auto replaced = status(local.value());
    TEST_REQUIRE(replaced.status == IntentStatus::Accepted);
    TEST_REQUIRE(replaced.intent_hash != local.value());
    auto pending = ConsensusStateTestFixture::pool(service);
    TEST_REQUIRE_EQ(pending.size(), std::size_t(1));
    TEST_REQUIRE_EQ(pending.front().intent.account_nonce, std::uint64_t(2));
    TEST_REQUIRE(pending.front().intent.amount == "1" && pending.front().intent.receiver == receiver.id());
    TEST_REQUIRE_EQ(hash_intent(pending.front().intent), replaced.intent_hash);
    // Once is enough: the next tick finds nothing to sign
    service.replace_displaced_intents(signer);
    TEST_REQUIRE_EQ(ConsensusStateTestFixture::pool(service).size(), std::size_t(1));
    TEST_REQUIRE(finalize(pending.front(), 3).has_value());
    TEST_REQUIRE(status(local.value()).status == IntentStatus::Finalized);
    std::printf("a displaced transfer is final as %s\n", replaced.intent_hash.c_str());

    // A request of the other device that this one relayed is not signed here again
    const auto relayed = other("3", 3);
    TEST_REQUIRE(service.submit_intent(relayed).has_value());
    TEST_REQUIRE(finalize(other("4", 3), 4).has_value());
    service.replace_displaced_intents(signer);
    TEST_REQUIRE(status(hash_intent(relayed.intent)).status == IntentStatus::Rejected);
    TEST_REQUIRE(ConsensusStateTestFixture::pool(service).empty());

    // Without the key of the profile the transfer waits; past its last height it expires
    const auto late = service.submit_local_intent(transfer("5", 2), "", sender);
    TEST_REQUIRE(late.has_value());
    TEST_REQUIRE(finalize(other("6", 4), 5).has_value());
    service.replace_displaced_intents([](const ActorId&) -> std::optional<Actor<KeyPrivate>> { return std::nullopt; });
    TEST_REQUIRE(status(late.value()).status == IntentStatus::Accepted);
    certify(2);
    service.replace_displaced_intents(signer);
    TEST_REQUIRE(status(late.value()).status == IntentStatus::Expired);
    TEST_REQUIRE(ConsensusStateTestFixture::pool(service).empty());

    // A light client learns from a node which request took the nonce: the node keeps the final request of every
    // nonce a while, and the client signs again only a transfer whose nonce a proven request took
    {
        IntentStore node_store(directory / "node-intents.sqlite");
        TEST_REQUIRE(node_store.open().has_value());
        const auto          taken = other("7", 1);
        const IntentReceipt final_receipt { .intent_hash      = hash_intent(taken.intent),
                                            .status           = IntentStatus::Finalized,
                                            .consensus_height = 5 };
        TEST_REQUIRE(node_store
                         .commit_finalized({ { taken, final_receipt } },
                                           AppliedCheckpoint { .height = 5, .header_hash = "five" })
                         .has_value());
        const auto holder = node_store.nonce_holder(sender.id(), 1);
        TEST_REQUIRE(holder.has_value() && holder.value().has_value()
                     && hash_intent(holder.value().value()) == hash_intent(taken.intent));
        TEST_REQUIRE(!node_store.nonce_holder(sender.id(), 2).value().has_value());
        // A light request lives 10 000 heights: older nonces are not kept
        IntentStore pruned(directory / "pruned-intents.sqlite");
        TEST_REQUIRE(pruned.open().has_value());
        TEST_REQUIRE(pruned
                         .commit_finalized({ { taken, final_receipt } },
                                           AppliedCheckpoint { .height = 12'006, .header_hash = "late" })
                         .has_value());
        TEST_REQUIRE(!pruned.nonce_holder(sender.id(), 1).value().has_value());

        IntentStore client(directory / "light-intents.sqlite");
        TEST_REQUIRE(client.open().has_value());
        auto first          = transfer("8", 10'000);
        first.account_nonce = 1;
        const IntentEnvelope mine { make_intent(std::move(first), "", sender).value(), "" };
        TEST_REQUIRE(client.put(mine, IntentStore::LocalIntent {}).has_value());
        const auto foreign = other("9", 2);
        TEST_REQUIRE(client.put(foreign).has_value());
        const TransactionInclusionProofV1 proof { .transaction_hash = hash_intent(taken.intent) };
        // A holder without its proof changes nothing
        TEST_REQUIRE(client.apply_verified_light_state({ { sender.id(), 1 } }, {}, { taken.intent }).has_value());
        TEST_REQUIRE(client.displaced().value().empty());
        TEST_REQUIRE(client.apply_verified_light_state({ { sender.id(), 1 } }, { proof }, { taken.intent }).has_value());
        const auto lost = client.displaced();
        TEST_REQUIRE(lost.has_value() && lost.value().size() == 1
                     && hash_intent(lost.value().front().envelope.intent) == hash_intent(mine.intent));
        // A request that this client did not sign is refused
        const auto                        second = other("10", 2);
        const TransactionInclusionProofV1 second_proof { .transaction_hash = rejected_intent_leaf(
                                                             hash_intent(second.intent)) };
        TEST_REQUIRE(client
                         .apply_verified_light_state(
                             { { sender.id(), 2 } }, { proof, second_proof }, { taken.intent, second.intent })
                         .has_value());
        const auto refused = client.receipt(hash_intent(foreign.intent));
        TEST_REQUIRE(refused.has_value() && refused.value().has_value()
                     && refused.value().value().status == IntentStatus::Rejected);
        TEST_REQUIRE_EQ(client.displaced().value().size(), std::size_t(1));

        // Light nonces belong to one start document: a network restarted from another one starts lower
        IntentStore restarted(directory / "restarted-intents.sqlite");
        TEST_REQUIRE(restarted.open().has_value());
        TEST_REQUIRE(
            restarted.apply_verified_light_state({ { sender.id(), 7 } }, {}, {}, "old chain").has_value());
        const auto lower = restarted.apply_verified_light_state({ { sender.id(), 3 } }, {}, {}, "old chain");
        TEST_REQUIRE(!lower.has_value() && lower.error() == ConsensusError::InvalidNonce);
        TEST_REQUIRE(
            restarted.apply_verified_light_state({ { sender.id(), 3 } }, {}, {}, "new chain").has_value());
        TEST_REQUIRE(restarted.load_committed_nonces().value().at(sender.id()) == 3);
        const auto again = restarted.apply_verified_light_state({ { sender.id(), 2 } }, {}, {}, "new chain");
        TEST_REQUIRE(!again.has_value() && again.error() == ConsensusError::InvalidNonce);

        // A full node that ran light for a while: the nonces of the snapshot go back to its applied height
        IntentStore switched(directory / "switched-intents.sqlite");
        TEST_REQUIRE(switched.open().has_value());
        TEST_REQUIRE_EQ(switched.drop_light_nonces().value(), std::size_t(0));
        TEST_REQUIRE(switched
                         .commit_finalized({ { taken, final_receipt } },
                                           AppliedCheckpoint { .height = 5, .header_hash = "five" })
                         .has_value());
        TEST_REQUIRE(switched.apply_verified_light_state({ { sender.id(), 4 } }, {}, {}, "chain").has_value());
        TEST_REQUIRE(switched.load_committed_nonces().value().at(sender.id()) == 4);
        TEST_REQUIRE_EQ(switched.drop_light_nonces().value(), std::size_t(1));
        TEST_REQUIRE(switched.load_committed_nonces().value().at(sender.id()) == 1);
        TEST_REQUIRE_EQ(switched.load_applied_checkpoint().value().value().height, std::uint64_t(5));
        TEST_REQUIRE_EQ(switched.drop_light_nonces().value(), std::size_t(0));
        // A light client that turns full starts its nonces again, as a new node
        TEST_REQUIRE_EQ(restarted.drop_light_nonces().value(), std::size_t(1));
        TEST_REQUIRE(restarted.load_committed_nonces().value().empty());
    }

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
}
