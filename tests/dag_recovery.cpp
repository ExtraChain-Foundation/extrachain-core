#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#include "chain/actor.h"
#include "chain/chain_index.h"
#include "chain/control_index.h"
#include "chain/dag.h"
#include "chain/dag_recovery.h"
#include "chain/hot_section_store.h"
#include "consensus/consensus_protocol.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/responder.h"
#include "test_support.h"
#include "utils/db_connector.h"
#include "utils/file_io.h"

namespace {
    class CapturingSender final : public ResponseSender {
    public:
        std::string send_response(const std::string &data_serialized,
                                  MessageType        type,
                                  SendMode,
                                  MessageStatus,
                                  const Responder &) override {
            payload      = data_serialized;
            message_type = type;
            ++responses;
            return {};
        }

        std::string payload;
        MessageType message_type = MessageType::Custom;
        std::size_t responses    = 0;
    };

    void verify_storage_startup(std::string_view scenario, const std::filesystem::path &home) {
        std::filesystem::current_path(home);
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->process();
        const auto projection = node->dag()->state_projection();
        DagRecoveryJournal journal(ChainConst::DAG_RECOVERY_DATABASE);
        const auto incidents = journal.pending();
        if (scenario == "clean") {
            TEST_REQUIRE_EQ(projection.status, StateProjectionStatus::Ready);
            TEST_REQUIRE(incidents.empty());

            using ExtraChain::Consensus::ConsensusError;
            const auto absent = node->dag()->verify_shadow_boundary(SectionId(20), "root");
            TEST_REQUIRE(!absent.has_value());
            TEST_REQUIRE_EQ(absent.error(), ConsensusError::BootstrapIncomplete);

            Actor<KeyPrivate> signer;
            signer.create(ActorType::User);
            Transaction tx;
            tx.set_sender(signer.id());
            tx.set_receiver(signer.id());
            tx.set_token(signer.id());
            tx.set_type(TransactionType::Genesis);
            tx.set_section(SectionId(0));
            TEST_REQUIRE(tx.sign(signer));
            const Section   genesis { .id = SectionId(0), .transactions = { tx }, .control = "stale-control" };
            HotSectionStore store(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "HotSections.db");
            TEST_REQUIRE(store.put(genesis.id, Json::serialize(genesis)));

            const auto  zero = Utils::calculate_hash(Utils::calculate_hash("0" + genesis.calculate_hash()));
            std::string hashes;
            for (auto id = SectionId(1); id <= SectionId(20); ++id) {
                hashes += Utils::calculate_hash(id.to_string());
            }
            const auto root = Utils::calculate_hash(zero + Utils::calculate_hash(hashes));
            TEST_REQUIRE(node->dag()->verify_shadow_boundary(SectionId(20), root).has_value());
            const auto partial = node->dag()->verify_shadow_boundary(SectionId(40), root);
            TEST_REQUIRE(!partial.has_value());
            TEST_REQUIRE_EQ(partial.error(), ConsensusError::BootstrapIncomplete);

            tx.set_timestamp(tx.timestamp() + 1);
            TEST_REQUIRE(
                store.put(genesis.id, Json::serialize(Section { .id = genesis.id, .transactions = { tx } })));
            const auto damaged = node->dag()->verify_shadow_boundary(SectionId(20), root);
            TEST_REQUIRE(!damaged.has_value());
            TEST_REQUIRE_EQ(damaged.error(), ConsensusError::InvalidRoot);
        } else {
            TEST_REQUIRE_EQ(projection.status, StateProjectionStatus::RepairPending);
            TEST_REQUIRE_EQ(projection.reason, std::string("local-section-integrity"));
            TEST_REQUIRE_EQ(incidents.size(), std::size_t(1));
            const SectionId damaged_section(scenario == "control" ? 1 : 21);
            TEST_REQUIRE_EQ(incidents.front().first_section, damaged_section);
            TEST_REQUIRE_EQ(incidents.front().last_section, damaged_section);
        }

        if (scenario == "unreadable-tail") {
            Transaction transaction;
            transaction.set_section(SectionId(21));
            TEST_REQUIRE(!node->dag()->save_transaction(transaction));
            TEST_REQUIRE(!node->dag()->read_section(SectionId(21)).has_value());
        }
        node->cleanUp();
    }

    void check_storage_restarts(const std::filesystem::path &executable, const std::filesystem::path &test_path) {
        const auto original_path = std::filesystem::current_path();
        const auto control_zero  = Utils::calculate_hash(Utils::calculate_hash("0"));
        std::string section_hashes;
        for (auto id = SectionId(1); id <= SectionId(20); ++id) {
            section_hashes += Utils::calculate_hash(id.to_string());
        }
        const auto control_twenty = Utils::calculate_hash(control_zero + Utils::calculate_hash(section_hashes));

        Actor<KeyPrivate> sender;
        sender.create(ActorType::User);
        Transaction transaction;
        transaction.set_sender(sender.id());
        transaction.set_receiver(sender.id());
        transaction.set_token(sender.id());
        transaction.set_type(TransactionType::Reward);
        transaction.set_section(SectionId(21));
        transaction.set_amount(BigNumberFloat("1.00"));
        TEST_REQUIRE(transaction.sign(sender));
        const auto corrupted = [&] {
            auto copy = transaction;
            copy.set_amount(BigNumberFloat("2.00"));
            return copy;
        }();

        for (const std::string scenario : { "clean", "control", "unreadable-tail", "altered-tail" }) {
            const auto home = test_path / scenario;
            std::filesystem::create_directories(home);
            std::filesystem::current_path(home);
            {
                HotSectionStore store(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "HotSections.db");
                ControlIndex    index(nullptr);
                const Section   genesis { .id = SectionId(0), .control = control_zero };
                const Section   boundary { .id = SectionId(20),
                                           .control = scenario == "control" ? std::string(64, 'b')
                                                                            : control_twenty };
                const Section   tip { .id = SectionId(21),
                                      .transactions = { scenario == "altered-tail" ? corrupted : transaction } };
                TEST_REQUIRE(store.commit_batch(
                    { { genesis.id, Json::serialize(genesis) },
                      { boundary.id, Json::serialize(boundary) },
                      { tip.id, scenario == "unreadable-tail" ? "malformed" : Json::serialize(tip) } },
                    std::pair { genesis.id, tip.id }));
                index.put(genesis.id, control_zero);
                index.put(boundary.id, control_twenty);
            }
            const auto command = '"' + executable.string() + "\" --verify-storage-startup " + scenario + " \""
                                 + home.string() + '"';
            TEST_REQUIRE_EQ(std::system(command.c_str()), 0);
        }
        std::filesystem::current_path(original_path);
    }
} // namespace

int main(int argc, char *argv[]) {
    if (argc == 4 && std::string_view(argv[1]) == "--verify-storage-startup") {
        verify_storage_startup(argv[2], argv[3]);
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--verify-cache-restart") {
        std::filesystem::current_path(argv[2]);
        auto recovered = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        recovered->process();
        TEST_REQUIRE_EQ(recovered->dag()->cache().section(), SectionId(-1));
        const auto [recovered_section, recovered_balances] = recovered->dag()->cache().read_cached_balances();
        TEST_REQUIRE_EQ(recovered_section, SectionId(-1));
        TEST_REQUIRE(recovered_balances.empty());
        const auto repaired_range_data = FileIo::read_all(ChainConst::DAG_RANGE_PATH);
        TEST_REQUIRE(repaired_range_data.has_value());
        const auto repaired_range = Json::deserialize<SectionRange>(repaired_range_data.value());
        TEST_REQUIRE(repaired_range.has_value());
        TEST_REQUIRE_EQ(repaired_range.value().last_cached, std::string("-1"));
        recovered->cleanUp();
        return 0;
    }

    const auto executable_path = std::filesystem::absolute(argv[0]);
    const auto original_path   = std::filesystem::current_path();
    const auto test_path =
        std::filesystem::temp_directory_path() / ("extrachain-dag-recovery-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(test_path);
    std::filesystem::current_path(test_path);
    check_storage_restarts(executable_path, test_path);

    Actor<KeyPrivate> actor;
    actor.create(ActorType::User);
    Actor<KeyPrivate> receiver;
    receiver.create(ActorType::User);
    Transaction transaction;
    transaction.set_sender(actor.id());
    transaction.set_receiver(actor.id());
    transaction.set_token(actor.id());
    transaction.set_type(TransactionType::Reward);
    transaction.set_amount(BigNumberFloat("0.01"));
    transaction.set_section(SectionId(42));
    TEST_REQUIRE(transaction.sign(actor));

    const auto recovery_path = test_path / "recovery" / "Recovery.db";
    {
        DagRecoveryJournal recovery(recovery_path);
        TEST_REQUIRE(recovery.available());
        const auto incident =
            recovery.record(SectionId(40), SectionId(50), "test-reason", "test-source", "observed-root");
        TEST_REQUIRE(incident.has_value());
        TEST_REQUIRE_EQ(recovery.pending_count(), std::uint64_t(1));
        TEST_REQUIRE(
            recovery.advance(incident.value(), DagRecoveryStage::Repairing, "expected-root", "proof-hash"));
        const auto repairing = recovery.pending_in_range(SectionId(45), SectionId(45));
        TEST_REQUIRE_EQ(repairing.size(), std::size_t(1));
        TEST_REQUIRE_EQ(repairing.front().stage, DagRecoveryStage::Repairing);
        TEST_REQUIRE_EQ(repairing.front().expected_root, std::string("expected-root"));
        TEST_REQUIRE(recovery.advance(incident.value(), DagRecoveryStage::Resolved));
        TEST_REQUIRE_EQ(recovery.pending_count(), std::uint64_t(0));

        const auto repeated =
            recovery.record(SectionId(40), SectionId(50), "test-reason", "test-source", "second-root");
        TEST_REQUIRE(repeated.has_value());
        TEST_REQUIRE(recovery.advance(repeated.value(), DagRecoveryStage::Failed));
        TEST_REQUIRE(recovery.record(SectionId(40), SectionId(50), "test-reason", "test-source").has_value());
        const auto failed = recovery.pending();
        TEST_REQUIRE_EQ(failed.size(), std::size_t(1));
        TEST_REQUIRE_EQ(failed.front().stage, DagRecoveryStage::Failed);
    }
    {
        DagRecoveryJournal recovered(recovery_path);
        const auto         failed = recovered.pending();
        TEST_REQUIRE_EQ(failed.size(), std::size_t(1));
        TEST_REQUIRE_EQ(failed.front().stage, DagRecoveryStage::Failed);
    }

    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->dag()->set_mode(DagMode::Full);
    node->account_controller()->create_profile("dag-recovery-profile", ActorType::User, actor);

    Actor<KeyPrivate> bank;
    bank.create(ActorType::User);
    TEST_REQUIRE(node->actor_index()->save_actor(bank.to_public()).has_value());
    node->actor_index()->set_network_id(actor.id());
    Transaction allocation;
    allocation.set_type(TransactionType::Balance);
    allocation.set_sender(actor.id());
    allocation.set_receiver(bank.id());
    allocation.set_token(actor.id());
    allocation.set_section(SectionId(1));
    allocation.set_timestamp(0);
    allocation.set_amount(BigNumberFloat(1000));
    TEST_REQUIRE(allocation.sign(actor));
    TEST_REQUIRE(node->dag()->save_transaction(allocation));

    const auto make_funding = [&actor, &bank](const SectionId &section, std::uint64_t timestamp) {
        Transaction reward;
        reward.set_sender(bank.id());
        reward.set_receiver(actor.id());
        reward.set_token(actor.id());
        reward.set_type(TransactionType::Regular);
        reward.set_amount(BigNumberFloat("0.01"));
        reward.set_section(section);
        reward.set_timestamp(timestamp);
        TEST_REQUIRE(reward.sign(bank));
        return reward;
    };

    TEST_REQUIRE(node->dag()->save_transaction(make_funding(SectionId(1), 1)));
    TEST_REQUIRE(node->dag()->save_transaction(make_funding(SectionId(45), 2)));
    TEST_REQUIRE(node->dag()->cache().write_cached_balances({}, SectionId(40)));
    TEST_REQUIRE(node->dag()->generate_hash_from_section(SectionId(0), Force::Active, Force::None).has_value());
    const auto initial_control_20 = node->dag()->read_control(SectionId(20));
    const auto initial_control_40 = node->dag()->read_control(SectionId(40));
    TEST_REQUIRE(initial_control_20.has_value());
    TEST_REQUIRE(initial_control_40.has_value());
    const auto control_20_before = initial_control_20.value().control;
    const auto control_40_before = initial_control_40.value().control;

    node->dag()->report_state_inconsistency(SectionId(5), "negative-balance-transition", "dag-recovery-test");
    TEST_REQUIRE_EQ(node->dag()->state_projection().status, StateProjectionStatus::RepairPending);
    TEST_REQUIRE_EQ(node->dag()->status(), DagStatus::Ready);
    TEST_REQUIRE(!node->dag()->prepare_transaction(transaction, actor).has_value());

    auto shadow_batch = node->dag()->build_shadow_batch(SectionId(1), SectionId(20), {});
    TEST_REQUIRE(shadow_batch.has_value());
    ExtraChain::Consensus::Proposal shadow_proposal {
        .header =
            ExtraChain::Consensus::ConsensusHeader {
                .dag_section      = 20,
                .section_root     = control_20_before,
                .transaction_root = shadow_batch.value().manifest.transaction_root,
                .batch_root       = ExtraChain::Consensus::hash_batch_manifest(shadow_batch.value().manifest),
            },
        .batch = shadow_batch.value().manifest,
    };
    shadow_batch.value().header_hash  = ExtraChain::Consensus::hash_header(shadow_proposal.header);
    const auto calculated_shadow_root = node->dag()->shadow_batch_section_root(shadow_batch.value());
    TEST_REQUIRE(calculated_shadow_root.has_value());
    TEST_REQUIRE_EQ(calculated_shadow_root.value(), control_20_before);
    const auto shadow_validation =
        node->dag()->validate_shadow_batch(shadow_proposal, shadow_batch.value(), 16ULL * 1024ULL * 1024ULL);
    TEST_REQUIRE_MESSAGE(shadow_validation.has_value(),
                         shadow_validation.has_value()
                             ? std::string {}
                             : std::to_string(std::to_underlying(shadow_validation.error())));
    WireFormat::Scope speculative_scope(WireFormat::Mode::Canonical);
    const auto        speculative_parent =
        Json::serialize(Section { .id = SectionId(60), .transactions = {}, .control = std::nullopt });
    const auto speculative_empty_batch =
        node->dag()->build_shadow_intent_batch(SectionId(61),
                                               SectionId(80),
                                               2,
                                               std::vector<ExtraChain::Consensus::IntentEnvelope> { },
                                               16ULL * 1024ULL * 1024ULL,
                                               { },
                                               speculative_parent,
                                               "speculative-parent-root");
    TEST_REQUIRE(speculative_empty_batch.has_value());
    TEST_REQUIRE(speculative_empty_batch.value().manifest.transaction_hashes.empty());
    TEST_REQUIRE_EQ(speculative_empty_batch.value().manifest.previous_section_root, "speculative-parent-root");
    TEST_REQUIRE(node->dag()->shadow_batch_section_root(speculative_empty_batch.value()).has_value());

    {
        using namespace ExtraChain::Consensus;
        std::vector<IntentEnvelope> requests;
        IntentPool                  pool;
        const std::string           metadata(8192, 'x');
        std::size_t                 envelope_bytes = 0;
        for (std::uint64_t nonce = 1; nonce <= 16; ++nonce) {
            const auto intent = make_intent(TransactionIntentV2 { .network_id    = actor.id(),
                                                                  .sender        = actor.id(),
                                                                  .receiver      = receiver.id(),
                                                                  .amount        = "0.0001",
                                                                  .operation     = IntentOperation::Transfer,
                                                                  .account_nonce = nonce,
                                                                  .expires_after_height = 1000 },
                                            metadata,
                                            actor);
            TEST_REQUIRE(intent.has_value());
            IntentEnvelope envelope { intent.value(), metadata };
            TEST_REQUIRE(pool.submit(envelope, Utils::to_base64(actor.key().public_key()), 0, 2).has_value());
            envelope_bytes += MessagePack::serialize(envelope).size();
            requests.push_back(std::move(envelope));
        }
        // Materialized sections outweigh the envelopes, so a limit that admits every envelope cuts the batch.
        const auto payload_limit = envelope_bytes;
        TEST_REQUIRE_EQ(pool.ready({ }, 2, 16, payload_limit).size(), requests.size());
        const auto bounded = node->dag()->build_shadow_intent_batch(SectionId(61),
                                                                    SectionId(80),
                                                                    2,
                                                                    requests,
                                                                    payload_limit,
                                                                    { },
                                                                    speculative_parent,
                                                                    "speculative-parent-root");
        TEST_REQUIRE(bounded.has_value());
        TEST_REQUIRE(bounded.value().manifest.payload_bytes <= payload_limit);
        TEST_REQUIRE(!bounded.value().manifest.transaction_hashes.empty());
        TEST_REQUIRE(bounded.value().manifest.transaction_hashes.size() < requests.size());
        TEST_REQUIRE_EQ(pool.ready({ }, 2, 16, payload_limit).size(), requests.size());
        std::size_t             actual_bytes = 0;
        std::set<std::uint64_t> selected_nonces;
        for (const auto &[section_id, bytes] : bounded.value().sections) {
            actual_bytes += bytes.size();
            const auto section = Json::deserialize<Section>(bytes);
            TEST_REQUIRE(section.has_value());
            for (const auto &transaction : section.value().transactions) {
                const auto envelope = intent_from_transaction(transaction);
                TEST_REQUIRE(envelope.has_value());
                selected_nonces.insert(envelope.value().intent.account_nonce);
            }
        }
        TEST_REQUIRE_EQ(actual_bytes, bounded.value().manifest.payload_bytes);
        TEST_REQUIRE_EQ(selected_nonces.size(), bounded.value().manifest.transaction_hashes.size());
        TEST_REQUIRE_EQ(*selected_nonces.begin(), std::uint64_t(1));
        TEST_REQUIRE_EQ(*selected_nonces.rbegin(), selected_nonces.size());
        const std::vector<IntentEnvelope> first_request { requests.front() };
        const auto                        one = node->dag()->build_shadow_intent_batch(SectionId(61),
                                                                                       SectionId(80),
                                                                                       2,
                                                                                       first_request,
                                                                                       payload_limit,
                                                                                       { },
                                                                                       speculative_parent,
                                                                                       "speculative-parent-root");
        TEST_REQUIRE(one.has_value());
        const auto exact = node->dag()->build_shadow_intent_batch(SectionId(61),
                                                                  SectionId(80),
                                                                  2,
                                                                  first_request,
                                                                  one.value().manifest.payload_bytes,
                                                                  { },
                                                                  speculative_parent,
                                                                  "speculative-parent-root");
        TEST_REQUIRE(exact.has_value());
        TEST_REQUIRE_EQ(exact.value().sections, one.value().sections);
        const auto too_small = node->dag()->build_shadow_intent_batch(SectionId(61),
                                                                      SectionId(80),
                                                                      2,
                                                                      first_request,
                                                                      one.value().manifest.payload_bytes - 1,
                                                                      { },
                                                                      speculative_parent,
                                                                      "speculative-parent-root");
        TEST_REQUIRE(!too_small.has_value());
        TEST_REQUIRE_EQ(too_small.error(), ConsensusError::DataTooLarge);
    }

    auto corrupted_shadow_batch = shadow_batch.value();
    corrupted_shadow_batch.sections.front().second.push_back('x');
    TEST_REQUIRE(!node->dag()
                      ->validate_shadow_batch(shadow_proposal, corrupted_shadow_batch, 16ULL * 1024ULL * 1024ULL)
                      .has_value());
    const auto historical_funding = make_funding(SectionId(5), 3);
    TEST_REQUIRE(node->dag()->save_transaction(historical_funding));
    const auto changed_control_20 = node->dag()->read_control(SectionId(20));
    const auto changed_control_40 = node->dag()->read_control(SectionId(40));
    TEST_REQUIRE(changed_control_20.has_value());
    TEST_REQUIRE(changed_control_40.has_value());
    const auto control_20_after = changed_control_20.value().control;
    const auto control_40_after = changed_control_40.value().control;
    TEST_REQUIRE(control_20_after != control_20_before);
    TEST_REQUIRE(control_40_after != control_40_before);

    TEST_REQUIRE(node->dag()->save_transaction(historical_funding));
    const auto unchanged_control_20 = node->dag()->read_control(SectionId(20));
    const auto unchanged_control_40 = node->dag()->read_control(SectionId(40));
    TEST_REQUIRE(unchanged_control_20.has_value());
    TEST_REQUIRE(unchanged_control_40.has_value());
    TEST_REQUIRE_EQ(unchanged_control_20.value().control, control_20_after);
    TEST_REQUIRE_EQ(unchanged_control_40.value().control, control_40_after);

    // A marker row in the balance cache tells whether an install rebuilt it
    const auto marked_actor = ActorId::create("5555555555555555555555555555555555555555").value();
    const auto marker       = std::pair { marked_actor, TokenId() };
    const auto mark_cache   = [&] {
        auto marked = node->dag()->cache().read_cached_balances().second;
        marked.insert_or_assign(marker, BigNumberFloat(7));
        TEST_REQUIRE(node->dag()->cache().write_cached_balances(marked, SectionId(40)));
    };
    const auto cache_marked = [&] {
        return node->dag()->cache().read_cached_balances().second.contains(marker);
    };
    // The batch takes a transaction out of section 5, which the cache covers: it is built again
    mark_cache();
    TEST_REQUIRE(node->dag()
                     ->install_shadow_batch(shadow_proposal, shadow_batch.value(), 16ULL * 1024ULL * 1024ULL)
                     .has_value());
    TEST_REQUIRE(!cache_marked());
    TEST_REQUIRE_EQ(node->dag()->state_projection().status, StateProjectionStatus::Ready);
    const auto installed_control_20   = node->dag()->read_control(SectionId(20));
    const auto invalidated_control_40 = node->dag()->read_control(SectionId(40));
    TEST_REQUIRE(installed_control_20.has_value());
    TEST_REQUIRE_EQ(installed_control_20.value().control, control_20_before);
    TEST_REQUIRE(!invalidated_control_40.has_value());
    // The batch has no transaction in section 5, so the index must lose the row of that section. The
    // section JSON has no number, and the index needs it for each section of the batch.
    const auto *index = node->dag()->chain_index();
    TEST_REQUIRE(index != nullptr);
    std::set<SectionId> indexed_sections;
    for (const auto &entry : index->find_sent_by(bank.id().to_string()))
        indexed_sections.insert(entry.section_id);
    TEST_REQUIRE(indexed_sections.contains(SectionId(1)));
    TEST_REQUIRE(!indexed_sections.contains(SectionId(5)));
    const auto rebuilt_shadow_batch =
        node->dag()->build_shadow_batch(SectionId(1), SectionId(20), shadow_batch.value().header_hash);
    TEST_REQUIRE(rebuilt_shadow_batch.has_value());
    TEST_REQUIRE_EQ(ExtraChain::Consensus::hash_batch_manifest(rebuilt_shadow_batch.value().manifest),
                    shadow_proposal.header.batch_root);
    TEST_REQUIRE_EQ(rebuilt_shadow_batch.value().sections, shadow_batch.value().sections);
    // The same sections over a control that is gone: they are written again, and the cache keeps its rows
    {
        const auto [kept_section, kept_balances] = node->dag()->cache().read_cached_balances();
        mark_cache();
        node->dag()->clear_controls(SectionId(20));
        TEST_REQUIRE(!node->dag()->read_control(SectionId(20)).has_value());
        TEST_REQUIRE(node->dag()
                         ->install_shadow_batch(shadow_proposal, shadow_batch.value(), 16ULL * 1024ULL * 1024ULL)
                         .has_value());
        TEST_REQUIRE(cache_marked());
        TEST_REQUIRE_EQ(node->dag()->read_control(SectionId(20)).value().control, control_20_before);
        if (kept_section == SectionId(-1)) {
            TEST_REQUIRE(node->dag()->cache().reset_db());
        } else {
            TEST_REQUIRE(node->dag()->cache().write_cached_balances(kept_balances, kept_section));
        }
    }
    auto staged_funding = make_funding(SectionId(21), 4);
    staged_funding.set_amount(BigNumberFloat("1"));
    TEST_REQUIRE(staged_funding.sign(bank));
    TEST_REQUIRE(node->dag()->save_transaction(staged_funding));

    const auto &accounts         = node->account_controller()->accounts();
    const auto  receiver_account = std::ranges::find_if(accounts, [&](const auto &account) {
        return account.id() != actor.id();
    });
    TEST_REQUIRE(receiver_account != accounts.end());
    const auto make_transfer =
        [&](const SectionId &section, const BigNumberFloat &amount, std::uint64_t timestamp) {
            Transaction transfer;
            transfer.set_sender(actor.id());
            transfer.set_receiver(receiver_account->id());
            transfer.set_token(actor.id());
            transfer.set_type(TransactionType::Regular);
            transfer.set_amount(amount);
            transfer.set_section(section);
            transfer.set_timestamp(timestamp);
            TEST_REQUIRE(transfer.sign(actor));
            return transfer;
        };
    const auto make_single_transaction_batch = [&](const Transaction &transfer, const std::string &previous_root) {
        using namespace ExtraChain::Consensus;
        SectionBatchData batch;
        const auto       section_value = transfer.section().to_int();
        TEST_REQUIRE(section_value.has_value());
        WireFormat::Scope canonical_scope(WireFormat::Mode::Canonical);
        const auto        section_bytes = Json::serialize(
            Section { .id = transfer.section(), .transactions = { transfer }, .control = std::nullopt });
        batch.sections.emplace_back(static_cast<std::uint64_t>(section_value.value()), section_bytes);
        batch.manifest.first_section         = static_cast<std::uint64_t>(section_value.value());
        batch.manifest.last_section          = static_cast<std::uint64_t>(section_value.value());
        batch.manifest.transaction_hashes    = { consensus_transaction_hash(transfer) };
        batch.manifest.transaction_root      = calculate_transaction_root(batch.manifest.transaction_hashes);
        batch.manifest.data_root             = calculate_data_root(batch.sections);
        batch.manifest.previous_section_root = previous_root;
        batch.manifest.payload_bytes         = section_bytes.size();
        return batch;
    };
    const auto make_batch_proposal = [&](ExtraChain::Consensus::SectionBatchData &batch) {
        using namespace ExtraChain::Consensus;
        Proposal proposal {
            .header =
                ConsensusHeader {
                    .dag_section      = batch.manifest.last_section,
                    .transaction_root = batch.manifest.transaction_root,
                    .batch_root       = hash_batch_manifest(batch.manifest),
                },
            .batch = batch.manifest,
        };
        const auto section_root = node->dag()->shadow_batch_section_root(batch);
        TEST_REQUIRE(section_root.has_value());
        proposal.header.section_root = section_root.value();
        batch.header_hash            = hash_header(proposal.header);
        return proposal;
    };

    const auto staged_transfer = make_transfer(SectionId(61), BigNumberFloat("0.6"), 61);
    auto       staged_batch    = make_single_transaction_batch(staged_transfer, "canonical-parent-root");
    auto       staged_proposal = make_batch_proposal(staged_batch);
    TEST_REQUIRE(
        node->dag()->validate_shadow_batch(staged_proposal, staged_batch, 16ULL * 1024ULL * 1024ULL).has_value());

    const auto check_transaction_proof = [&](const Transaction &item, bool expected_valid) {
        auto       batch    = make_single_transaction_batch(item, "canonical-parent-root");
        const auto proposal = make_batch_proposal(batch);
        TEST_REQUIRE_EQ(node->dag()->validate_shadow_batch(proposal, batch, 16ULL * 1024ULL * 1024ULL).has_value(),
                        expected_valid);
    };
    {
        auto burn = staged_transfer;
        burn.set_type(TransactionType::Burn);
        burn.set_receiver(ActorId { });
        burn.set_amount(BigNumberFloat("2"));
        TEST_REQUIRE(burn.sign(actor));
        check_transaction_proof(burn, false);
        burn.set_amount(BigNumberFloat("0.6"));
        TEST_REQUIRE(burn.sign(actor));
        check_transaction_proof(burn, true);
    }
    {
        auto       wire           = boost::json::parse(Json::serialize(staged_transfer)).as_object();
        const auto legacy_hash    = staged_transfer.calculate_hash_hex();
        const auto canonical_hash = staged_transfer.calculate_hash();
        TEST_REQUIRE(legacy_hash != canonical_hash);
        const auto signature = actor.key().sign(legacy_hash);
        TEST_REQUIRE(signature.has_value());
        wire["hash"]      = legacy_hash;
        wire["signature"] = boost::json::parse(Json::serialize(signature.value()));
        const auto legacy = Json::deserialize<Transaction>(boost::json::serialize(wire));
        TEST_REQUIRE(legacy.has_value());
        check_transaction_proof(legacy.value(), true);

        wire["hash"]          = canonical_hash;
        const auto mismatched = Json::deserialize<Transaction>(boost::json::serialize(wire));
        TEST_REQUIRE(mismatched.has_value());
        check_transaction_proof(mismatched.value(), false);

        const auto wrong_signature = receiver.key().sign(canonical_hash);
        TEST_REQUIRE(wrong_signature.has_value());
        wire["signature"]       = boost::json::parse(Json::serialize(wrong_signature.value()));
        const auto wrong_signer = Json::deserialize<Transaction>(boost::json::serialize(wire));
        TEST_REQUIRE(wrong_signer.has_value());
        check_transaction_proof(wrong_signer.value(), false);
        const auto canonical_signature = actor.key().sign(canonical_hash);
        TEST_REQUIRE(canonical_signature.has_value());
        wire["signature"]    = boost::json::parse(Json::serialize(canonical_signature.value()));
        const auto canonical = Json::deserialize<Transaction>(boost::json::serialize(wire));
        TEST_REQUIRE(canonical.has_value());
        check_transaction_proof(canonical.value(), true);
        check_transaction_proof(staged_transfer, true);
    }
    {
        using namespace ExtraChain::Consensus;
        const auto signed_intent = make_intent(
            TransactionIntentV2 {
                .network_id           = actor.id(),
                .sender               = actor.id(),
                .receiver             = receiver_account->id(),
                .token                = actor.id(),
                .amount               = "0.6",
                .operation            = IntentOperation::Transfer,
                .account_nonce        = 1,
                .valid_after_height   = 1,
                .expires_after_height = 100,
            },
            "proof-facts",
            actor);
        TEST_REQUIRE(signed_intent.has_value());
        IntentEnvelope envelope { .intent = signed_intent.value(), .metadata = "proof-facts" };
        const auto     materialized = materialize_intent(envelope, 61, 61, {});
        TEST_REQUIRE(materialized.has_value());
        check_transaction_proof(materialized.value(), true);
        envelope.metadata  = "changed";
        const auto changed = materialize_intent(envelope, 61, 61, {});
        TEST_REQUIRE(changed.has_value());
        check_transaction_proof(changed.value(), false);
        check_transaction_proof(materialized.value(), true);

        // The account holds 1.02: a leader writes a transfer of 5 as refused, it moves nothing and uses its nonce
        const auto beyond_intent = make_intent(
            TransactionIntentV2 {
                .network_id           = actor.id(),
                .sender               = actor.id(),
                .receiver             = receiver_account->id(),
                .token                = actor.id(),
                .amount               = "5",
                .operation            = IntentOperation::Transfer,
                .account_nonce        = 2,
                .valid_after_height   = 1,
                .expires_after_height = 100,
            },
            "proof-facts",
            actor);
        TEST_REQUIRE(beyond_intent.has_value());
        const IntentEnvelope beyond_envelope { .intent = beyond_intent.value(), .metadata = "proof-facts" };
        const auto           beyond_hash = hash_intent(beyond_envelope.intent);
        const auto           beyond      = materialize_intent(beyond_envelope, 61, 61, {});
        TEST_REQUIRE(beyond.has_value());
        check_transaction_proof(beyond.value(), false);
        auto refused = beyond.value();
        refused.set_type(TransactionType::TransferRejected);
        refused.update_hash();
        check_transaction_proof(refused, true);
        TEST_REQUIRE_EQ(consensus_transaction_hash(refused), rejected_intent_leaf(beyond_hash));
        TEST_REQUIRE_EQ(refused.request_hash(), beyond_hash);
        const auto before_refusal = node->dag()->calculate_actors_balance({ actor.id() });
        Balances   after_refusal  = before_refusal;
        node->dag()->cache().process_transaction(refused, after_refusal);
        TEST_REQUIRE(after_refusal == before_refusal);
        // A covered transfer cannot be written as refused: a leader would censor it
        auto covered = materialized.value();
        covered.set_type(TransactionType::TransferRejected);
        covered.update_hash();
        check_transaction_proof(covered, false);
        // The check of its own batch tells the leader which transfers go in as refused
        auto                     beyond_batch = make_single_transaction_batch(beyond.value(), "canonical-parent-root");
        std::vector<Transaction> refused_transfers;
        TEST_REQUIRE(node->dag()->unprovable_batch_transactions(beyond_batch, {}, &refused_transfers).empty());
        TEST_REQUIRE_EQ(refused_transfers.size(), std::size_t(1));
        TEST_REQUIRE(node->dag()->unprovable_batch_transactions(beyond_batch, {}).size() == 1);
        const std::set<std::string> refused_hashes { beyond_hash };
        const auto                  rebuilt = node->dag()->build_shadow_intent_batch(SectionId(61),
                                                                    SectionId(61),
                                                                    61,
                                                                    { beyond_envelope },
                                                                    16ULL * 1024ULL * 1024ULL,
                                                                    { },
                                                                    speculative_parent,
                                                                    "speculative-parent-root",
                                                                    { },
                                                                    nullptr,
                                                                    nullptr,
                                                                    { },
                                                                    { },
                                                                    &refused_hashes);
        TEST_REQUIRE(rebuilt.has_value());
        TEST_REQUIRE(rebuilt.value().manifest.transaction_hashes
                     == std::vector<std::string> { rejected_intent_leaf(beyond_hash) });
        const auto rebuilt_section = Json::deserialize<Section>(rebuilt.value().sections.front().second);
        TEST_REQUIRE(rebuilt_section.has_value() && rebuilt_section.value().transactions.size() == 1);
        TEST_REQUIRE_EQ(rebuilt_section.value().transactions.begin()->type(), TransactionType::TransferRejected);
    }

    auto altered_transfer = staged_transfer;
    altered_transfer.set_amount(BigNumberFloat("0.5"));
    auto       altered_batch    = make_single_transaction_batch(altered_transfer, "canonical-parent-root");
    const auto altered_proposal = make_batch_proposal(altered_batch);
    TEST_REQUIRE(!node->dag()
                      ->validate_shadow_batch(altered_proposal, altered_batch, 16ULL * 1024ULL * 1024ULL)
                      .has_value());
    auto noncanonical_batch = staged_batch;
    noncanonical_batch.sections.front().second.push_back(' ');
    ++noncanonical_batch.manifest.payload_bytes;
    noncanonical_batch.manifest.data_root =
        ExtraChain::Consensus::calculate_data_root(noncanonical_batch.sections);
    const auto noncanonical_proposal = make_batch_proposal(noncanonical_batch);
    TEST_REQUIRE(!node->dag()
                      ->validate_shadow_batch(noncanonical_proposal, noncanonical_batch, 16ULL * 1024ULL * 1024ULL)
                      .has_value());
    auto wrong_root_proposal                = staged_proposal;
    wrong_root_proposal.header.section_root = "wrong-section-root";
    auto wrong_root_batch                   = staged_batch;
    wrong_root_batch.header_hash            = ExtraChain::Consensus::hash_header(wrong_root_proposal.header);
    TEST_REQUIRE(!node->dag()
                      ->validate_shadow_batch(wrong_root_proposal, wrong_root_batch, 16ULL * 1024ULL * 1024ULL)
                      .has_value());
    TEST_REQUIRE(!node->dag()
                      ->validate_shadow_batch(staged_proposal,
                                              staged_batch,
                                              16ULL * 1024ULL * 1024ULL,
                                              std::set<Transaction> { staged_transfer })
                      .has_value());

    const auto child_transfer = make_transfer(SectionId(62), BigNumberFloat("0.6"), 62);
    auto       child_batch    = make_single_transaction_batch(child_transfer, staged_proposal.header.section_root);
    auto       child_proposal = make_batch_proposal(child_batch);
    TEST_REQUIRE(
        node->dag()->validate_shadow_batch(child_proposal, child_batch, 16ULL * 1024ULL * 1024ULL).has_value());
    TEST_REQUIRE(!node->dag()
                      ->validate_shadow_batch(child_proposal,
                                              child_batch,
                                              16ULL * 1024ULL * 1024ULL,
                                              std::set<Transaction> { staged_transfer })
                      .has_value());
    TEST_REQUIRE(node->dag()->unprovable_batch_transactions(child_batch, {}).empty());
    const auto unprovable =
        node->dag()->unprovable_batch_transactions(child_batch, std::set<Transaction> { staged_transfer });
    TEST_REQUIRE_EQ(unprovable.size(), std::size_t(1));
    TEST_REQUIRE_EQ(unprovable.front().hash(), child_transfer.hash());

    Balances first_snapshot {
        { { actor.id(), actor.id() }, BigNumberFloat("123") },
        { { receiver.id(), actor.id() }, BigNumberFloat("7") },
    };
    TEST_REQUIRE(node->dag()->cache().write_cached_balances(first_snapshot, SectionId(40)));
    Balances replacement_snapshot {
        { { actor.id(), actor.id() }, BigNumberFloat("321") },
    };
    TEST_REQUIRE(node->dag()->cache().write_cached_balances(replacement_snapshot, SectionId(41)));
    const auto [snapshot_section, snapshot_balances] = node->dag()->cache().read_cached_balances();
    TEST_REQUIRE_EQ(snapshot_section, SectionId(41));
    TEST_REQUIRE_EQ(snapshot_balances.size(), std::size_t(1));
    TEST_REQUIRE_EQ(snapshot_balances.at({ actor.id(), actor.id() }), BigNumberFloat("321"));
    TEST_REQUIRE_EQ(node->dag()->cache().section(), SectionId(41));
    const auto historical_balances = node->dag()->calculate_actors_balance({ actor.id() }, SectionId(20));
    TEST_REQUIRE_EQ(historical_balances.at({ actor.id(), actor.id() }), BigNumberFloat("0.01"));
    node->dag()->cache().reset_db();
    TEST_REQUIRE_EQ(node->dag()->cache().section(), SectionId(-1));

    // A consistent cache that sits past the queried section must answer without
    // replaying the chain from genesis, and the rewound answer has to match the
    // replay exactly — at a section the rewind crosses a transaction (44: the
    // reward at 45 is undone), at one it crosses nothing, and at one far enough
    // back that the forward replay is the shorter walk (20).
    const auto balance_key = std::pair { actor.id(), actor.id() };
    const auto replay_at   = [&](const SectionId &section) {
        return node->dag()->calculate_actors_balance({ actor.id() }, section).at(balance_key);
    };
    const auto cache_tip = SectionId(45);
    TEST_REQUIRE(node->dag()->current_section() >= cache_tip);
    const auto fresh_tip = node->dag()->calculate_actors_balance({ actor.id() }, cache_tip);
    const auto fresh_44  = replay_at(SectionId(44));
    const auto fresh_30  = replay_at(SectionId(30));
    const auto fresh_20  = replay_at(SectionId(20));
    TEST_REQUIRE(fresh_44 != fresh_tip.at(balance_key));
    TEST_REQUIRE(node->dag()->cache().write_cached_balances(fresh_tip, cache_tip));
    TEST_REQUIRE_EQ(node->dag()->cache().section(), cache_tip);
    TEST_REQUIRE_EQ(replay_at(SectionId(44)), fresh_44);
    TEST_REQUIRE_EQ(replay_at(SectionId(30)), fresh_30);
    TEST_REQUIRE_EQ(replay_at(SectionId(20)), fresh_20);
    TEST_REQUIRE_EQ(replay_at(cache_tip), fresh_tip.at(balance_key));
    node->dag()->cache().reset_db();
    TEST_REQUIRE_EQ(node->dag()->cache().section(), SectionId(-1));

    std::atomic<bool>        cache_stress_ok = true;
    std::vector<std::thread> cache_workers;
    for (std::uint64_t worker = 0; worker < 3; ++worker) {
        cache_workers.emplace_back([&, worker] {
            for (std::uint64_t iteration = 0; iteration < 50; ++iteration) {
                if (!node->dag()->cache().init_db()) {
                    cache_stress_ok.store(false);
                    return;
                }
                const BigNumberFloat balance(std::to_string(worker * 100 + iteration + 1));
                const Balances       snapshot {
                          { { actor.id(), actor.id() }, balance },
                };
                if (!node->dag()->cache().write_cached_balances(snapshot, SectionId(iteration))) {
                    cache_stress_ok.store(false);
                    return;
                }
                static_cast<void>(node->dag()->cache().read_cached_balance(actor.id(), actor.id()));
            }
        });
    }
    cache_workers.emplace_back([&] {
        for (std::uint64_t iteration = 0; iteration < 25; ++iteration) {
            node->dag()->cache().reset_db();
            if (!node->dag()->cache().init_db()) {
                cache_stress_ok.store(false);
                return;
            }
        }
    });
    for (auto &worker : cache_workers) {
        worker.join();
    }
    TEST_REQUIRE(cache_stress_ok.load());
    TEST_REQUIRE(node->dag()->cache().write_cached_balances(replacement_snapshot, SectionId(41)));
    TEST_REQUIRE_EQ(node->dag()->cache().read_cached_balance(actor.id(), actor.id()), BigNumberFloat("321"));

    node->dag()->set_status(DagStatus::Ready);
    const auto future_funding =
        make_funding(node->dag()->current_section() + SectionId(CACHE_LAG_SECTIONS + 1), 4);
    CapturingSender future_sender;
    Responder       future_responder(&future_sender);
    future_responder.add_identifier("future-transaction-peer");
    bool future_completed = false;
    bool future_forwarded = true;
    TEST_REQUIRE(node->dag()->submit_network_transaction(future_funding,
                                                         future_responder,
                                                         [&](std::expected<void, TransactionProveError> result,
                                                             bool should_forward) {
                                                             future_completed = result.has_value();
                                                             future_forwarded = should_forward;
                                                         }));
    node->dag()->flush_admission();
    TEST_REQUIRE(future_completed);
    TEST_REQUIRE(!future_forwarded);
    TEST_REQUIRE_EQ(future_sender.responses, std::size_t(0));
    TEST_REQUIRE_EQ(node->dag()->cached_txs_size(), std::size_t(1));

    CapturingSender duplicate_future_sender;
    Responder       duplicate_future_responder(&duplicate_future_sender);
    duplicate_future_responder.add_identifier("duplicate-future-transaction-peer");
    TEST_REQUIRE(node->dag()->submit_network_transaction(future_funding, duplicate_future_responder, { }));
    node->dag()->flush_admission();
    TEST_REQUIRE_EQ(node->dag()->cached_txs_size(), std::size_t(1));

    TEST_REQUIRE(node->dag()->save_transaction(future_funding));
    node->dag()->process_cached_transactions();
    TEST_REQUIRE_EQ(node->dag()->cached_txs_size(), std::size_t(0));
    TEST_REQUIRE_EQ(future_sender.responses, std::size_t(1));
    TEST_REQUIRE_EQ(duplicate_future_sender.responses, std::size_t(0));
    TEST_REQUIRE_EQ(future_sender.message_type, MessageType::DagTransactionResult);
    const auto future_result = MessagePack::deserialize<TransactionResult>(future_sender.payload);
    TEST_REQUIRE(future_result.has_value());
    TEST_REQUIRE_EQ(future_result->hash, future_funding.hash());
    TEST_REQUIRE_EQ(future_result->result, TransactionProveError::NoError);

    CapturingSender sender;
    Responder       responder(&sender);
    responder.add_identifier("missing-control-peer");
    node->dag()->network_request_control_section(DagControlRangeRequest { .from = SectionId(0),
                                                                          .to   = SectionId(20) },
                                                 responder);
    TEST_REQUIRE_EQ(sender.responses, std::size_t(1));
    TEST_REQUIRE_EQ(sender.message_type, MessageType::DagControlRangeResponse);

    node->dag()->cache().reset_db();
    const auto replay_section  = node->dag()->current_section() + SectionId(1);
    const auto available       = node->dag()->calculate_actors_balance({ actor.id() }, replay_section - 1);
    const auto full_spend      = make_transfer(replay_section, available.at({ actor.id(), actor.id() }), 1000);
    auto       replay_batch    = make_single_transaction_batch(full_spend, "canonical-parent-root");
    const auto replay_proposal = make_batch_proposal(replay_batch);
    TEST_REQUIRE(
        node->dag()->validate_shadow_batch(replay_proposal, replay_batch, 16ULL * 1024ULL * 1024ULL).has_value());
    TEST_REQUIRE(node->dag()->save_transaction(full_spend));
    node->dag()->cache().reset_db();
    TEST_REQUIRE(
        node->dag()->validate_shadow_batch(replay_proposal, replay_batch, 16ULL * 1024ULL * 1024ULL).has_value());

    TEST_REQUIRE(node->dag()->cache().write_cached_balances(replacement_snapshot, node->dag()->current_section()));
    node->dag()->update_range(true);
    node->cleanUp();
    node.reset();

    {
        DbConnector legacy_cache(ChainConst::BALANCE_CACHE);
        TEST_REQUIRE(legacy_cache.open());
        TEST_REQUIRE(legacy_cache.drop_table("balance_cache_meta"));
        TEST_REQUIRE(legacy_cache.close());
    }

    const auto restart_command =
        '"' + executable_path.string() + "\" --verify-cache-restart \"" + test_path.string() + '"';
    TEST_REQUIRE_EQ(std::system(restart_command.c_str()), 0);
    std::filesystem::current_path(original_path);
    std::filesystem::remove_all(test_path);
    return 0;
}
