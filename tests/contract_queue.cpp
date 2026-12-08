#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/consensus_protocol.h"
#include "contracts/contract_codec.h"
#include "contracts/contract_hash.h"
#include "contracts/contract_order.h"
#include "contracts/dfs_contract_storage.h"
#include "contracts/standard_token.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "managers/account_controller.h"
#include "test_support.h"
#include "utils/exc_utils_base64.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace ExtraChain::Consensus;
using namespace ExtraChain::Contracts;

namespace {
    constexpr std::uint64_t MaximumBatchBytes = 16 * 1024 * 1024;
    constexpr std::uint64_t Share             = 100;
    // The pool gives the leader at most 256 requests for each section.
    constexpr std::size_t MaximumRequests = ShadowSectionInterval * 256;

    double milliseconds(std::chrono::steady_clock::time_point start) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
} // namespace

// Usage: extrachain-contract-queue [holders]. Many holders send one token at the same time. The
// batches continue certified batches that are not applied, as they do before finality. At the
// end the contract, the balance view and a replay from the history have the same balances.
int main(int argc, char** argv) {
    const std::size_t holder_count = argc > 1 ? std::strtoul(argv[1], nullptr, 10) : 260;
    TEST_REQUIRE(holder_count >= 10);
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-contract-queue-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    auto* dag = node->dag();
    dag->set_mode(DagMode::Full);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    node->account_controller()->create_profile("contract-queue", ActorType::User, owner);
    Actor<KeyPrivate> token;
    token.create(ActorType::Service);
    node->account_controller()->create_service({}, token);
    std::vector<Actor<KeyPrivate>> holders(holder_count);
    for (auto& holder : holders) {
        holder.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->store_new_actor(holder.to_public()).has_value());
    }
    // The legacy history up to the boundary: the first batch has the sections 21 to 40.
    for (std::uint64_t section = 0; section <= ShadowSectionInterval; ++section) {
        Transaction reward;
        reward.set_sender(owner.id());
        reward.set_receiver(owner.id());
        reward.set_token(owner.id());
        reward.set_type(TransactionType::Reward);
        reward.set_amount(BigNumberFloat("1"));
        reward.set_section(SectionId(section));
        reward.set_timestamp(section + 1);
        TEST_REQUIRE(reward.sign(owner));
        TEST_REQUIRE(dag->save_transaction(reward));
    }
    dag->set_current_section(SectionId(ShadowSectionInterval));
    dag->flush_admission();

    const auto module = standard_token_module(FungibleTokenKind, ToolchainLanguage::Rust).value();
    const auto hash   = content_hash(module);
    const auto supply = holder_count * Share * 10;
    const auto init   = Codec::encode_json("[\"Queue Token\",\"QUE\",0," + std::to_string(supply) + ",[]]");
    TEST_REQUIRE(init.has_value());
    TEST_REQUIRE(node->dfs()
                     ->store_data_as_file(token.id(),
                                          owner.id(),
                                          module,
                                          Dfs::Basic::TEMPLATE_CONTRACTS,
                                          "contract-module-v000001-" + hash.substr(0, 12) + ".wasm")
                     .has_value());

    std::map<ActorId, std::uint64_t> nonces;
    const auto request = [&](const Actor<KeyPrivate>&  sender,
                             IntentOperation           operation,
                             std::string               method,
                             std::vector<std::uint8_t> arguments,
                             std::int32_t              instructions) {
        const auto metadata = Json::serialize(ContractTransactionData {
            .kind             = std::string(FungibleTokenKind),
            .language         = "rust",
            .method           = std::move(method),
            .arguments_base64 = Utils::to_base64(arguments),
            .module_hash      = hash,
            .instructions     = instructions,
        });
        const auto intent   = make_intent(TransactionIntentV2 { .network_id    = owner.id(),
                                                                .sender        = sender.id(),
                                                                .receiver      = token.id(),
                                                                .amount        = "0",
                                                                .operation     = operation,
                                                                .account_nonce = ++nonces[sender.id()],
                                                                .expires_after_height = 1'000'000 },
                                        metadata,
                                        sender);
        TEST_REQUIRE(intent.has_value());
        return IntentEnvelope { .intent = intent.value(), .metadata = metadata };
    };
    const auto transfer = [&](const Actor<KeyPrivate>& sender, const ActorId& receiver, std::uint64_t amount) {
        const auto arguments =
            Codec::encode_json("[\"" + receiver.to_string() + "\"," + std::to_string(amount) + "]");
        TEST_REQUIRE(arguments.has_value());
        return request(sender, IntentOperation::ContractCall, "transfer", arguments.value(), 250'000);
    };

    struct Pending {
        Proposal                 proposal;
        SectionBatchData         batch;
        std::vector<Transaction> transactions;
    };
    std::vector<Pending> unapplied;
    std::uint64_t        next_section  = ShadowSectionInterval + 1;
    std::string          previous_root = std::string(64, 'a');
    std::string          previous_bytes =
        Json::serialize(dag->read_section(SectionId(ShadowSectionInterval)).value());
    double               build_time = 0, check_time = 0, install_time = 0;
    std::size_t          calls = 0, batches = 0, largest = 0, payload = 0;

    const auto install = [&](const Pending& pending) {
        const auto start = std::chrono::steady_clock::now();
        TEST_REQUIRE(
            dag->install_shadow_batch(pending.proposal, pending.batch, MaximumBatchBytes, "proof").has_value());
        install_time = std::max(install_time, milliseconds(start));
    };
    // Builds one batch on the unapplied batches. Returns the requests that did not fit.
    const auto propose = [&](std::vector<IntentEnvelope> requests) {
        std::vector<Transaction> ancestors;
        for (const auto& pending : unapplied)
            ancestors.insert(ancestors.end(), pending.transactions.begin(), pending.transactions.end());
        const auto parent = unapplied.empty() ? std::string() : unapplied.back().batch.header_hash;
        std::vector<std::string>          refused, waiting;
        const std::vector<IntentEnvelope> selected(
            requests.begin(),
            requests.begin() + static_cast<std::ptrdiff_t>(std::min(requests.size(), MaximumRequests)));
        auto start = std::chrono::steady_clock::now();
        auto batch = dag->build_shadow_intent_batch(SectionId(next_section),
                                                    SectionId(next_section + ShadowSectionInterval - 1),
                                                    next_section,
                                                    selected,
                                                    MaximumBatchBytes,
                                                    {},
                                                    previous_bytes,
                                                    previous_root,
                                                    std::vector<Transaction> {},
                                                    &refused,
                                                    &waiting,
                                                    ancestors,
                                                    parent);
        TEST_REQUIRE(batch.has_value() && refused.empty() && waiting.empty());
        build_time = std::max(build_time, milliseconds(start));

        Pending next { .batch = std::move(batch.value()) };
        next.proposal.header.dag_section             = next.batch.manifest.last_section;
        next.proposal.header.section_root            = dag->shadow_batch_section_root(next.batch).value();
        next.proposal.header.transaction_root        = next.batch.manifest.transaction_root;
        next.proposal.header.batch_root              = hash_batch_manifest(next.batch.manifest);
        next.proposal.header.parent_certificate_hash = parent;
        next.proposal.batch                          = next.batch.manifest;
        next.proposal.parent_certificate.header_hash = parent;
        next.batch.header_hash                       = hash_header(next.proposal.header);
        std::set<std::string> included;
        for (const auto& [_, bytes] : next.batch.sections) {
            const auto section = Json::deserialize<Section>(bytes);
            TEST_REQUIRE(section.has_value());
            for (const auto& transaction : section.value().transactions) {
                included.insert(transaction.request_hash());
                next.transactions.push_back(transaction);
            }
        }
        // Another batch identity: the node checks the calls as a validator, not as the leader.
        next.batch.manifest.parent_time += 1;
        next.proposal.batch             = next.batch.manifest;
        next.proposal.header.batch_root = hash_batch_manifest(next.batch.manifest);
        next.batch.header_hash          = hash_header(next.proposal.header);
        start                           = std::chrono::steady_clock::now();
        TEST_REQUIRE(dag->validate_shadow_batch(next.proposal,
                                                next.batch,
                                                MaximumBatchBytes,
                                                { ancestors.begin(), ancestors.end() })
                         .has_value());
        check_time = std::max(check_time, milliseconds(start));
        TEST_REQUIRE(!included.empty());
        calls += included.size();
        largest = std::max(largest, included.size());
        payload = std::max<std::size_t>(payload, next.batch.manifest.payload_bytes);
        ++batches;
        next_section += ShadowSectionInterval;
        previous_root  = next.proposal.header.section_root;
        previous_bytes = next.batch.sections.back().second;
        unapplied.push_back(std::move(next));
        if (unapplied.size() > 2) {
            install(unapplied.front());
            unapplied.erase(unapplied.begin());
        }
        std::erase_if(requests, [&](const auto& item) {
            return included.contains(hash_intent(item.intent));
        });
        return requests;
    };
    const auto propose_all = [&](std::vector<IntentEnvelope> requests) {
        while (!requests.empty())
            requests = propose(std::move(requests));
    };

    // The deployment and the first transfers of the owner are in one batch.
    std::vector<IntentEnvelope> funding { request(owner,
                                                  IntentOperation::ContractDeploy,
                                                  "init",
                                                  init.value(),
                                                  2'000'000) };
    for (const auto& holder : holders)
        funding.push_back(transfer(owner, holder.id(), Share));
    propose_all(std::move(funding));

    // Each holder sends to one receiver at the same time. Then the receiver sends at once what
    // it got, and each holder forwards a part to the next holder.
    const auto&                 collector = holders.front();
    std::vector<IntentEnvelope> crowd;
    for (std::size_t index = 1; index < holders.size(); ++index)
        crowd.push_back(transfer(holders[index], collector.id(), 10));
    build_time = check_time = install_time = 0;
    calls = batches = largest = payload = 0;
    propose_all(std::move(crowd));
    std::printf("CONTRACT_QUEUE {\"holders\":%zu,\"calls\":%zu,\"batches\":%zu,\"largest_batch\":%zu,"
                "\"payload_bytes\":%zu,\"build_ms\":%.1f,\"validate_ms\":%.1f,\"install_ms\":%.1f}\n",
                holder_count,
                calls,
                batches,
                largest,
                payload,
                build_time,
                check_time,
                install_time);
    std::fflush(stdout);
    std::vector<IntentEnvelope> chain { transfer(collector, holders[1].id(), Share + 10 * (holder_count - 1)) };
    for (std::size_t index = 1; index + 1 < holders.size(); ++index)
        chain.push_back(transfer(holders[index], holders[index + 1].id(), 5));
    propose_all(std::move(chain));
    // The holder has 90 tokens. The second transfer fails, and the third does not wait.
    const auto& spender = holders[2];
    propose_all({ transfer(spender, owner.id(), 60),
                  transfer(spender, owner.id(), 60),
                  transfer(spender, owner.id(), 20) });
    std::size_t rejected = 0;
    for (const auto& transaction : unapplied.back().transactions)
        rejected += transaction.type() == TransactionType::ContractRejected ? 1 : 0;
    TEST_REQUIRE_EQ(unapplied.back().transactions.size(), 3U);
    TEST_REQUIRE_EQ(rejected, 1U);
    for (const auto& pending : unapplied)
        install(pending);
    dag->flush_admission();

    std::map<ActorId, std::uint64_t> expected;
    expected[owner.id()] = supply - holder_count * Share;
    for (std::size_t index = 0; index < holders.size(); ++index)
        expected[holders[index].id()] = index == 0 ? 0 : Share - 10;
    expected[holders[1].id()] += Share + 10 * (holder_count - 1) - 5;
    expected[holders.back().id()] += 5;
    expected[spender.id()] -= 80;
    expected[owner.id()] += 80;

    std::vector<ActorId> actors;
    for (const auto& [actor, _] : expected)
        actors.push_back(actor);
    const auto    balances = dag->calculate_actors_balance(actors, std::nullopt);
    std::uint64_t total    = 0;
    for (const auto& [actor, amount] : expected) {
        const auto answer = node->contract_manager()->query(token.id().to_string(),
                                                            actor.to_string(),
                                                            "balance_of",
                                                            Codec::encode_string_argument(actor.to_string()),
                                                            next_section);
        TEST_REQUIRE_MESSAGE(answer.has_value(), answer.has_value() ? "" : answer.error().detail);
        const auto text = Codec::encode_json("\"" + std::to_string(amount) + "\"");
        TEST_REQUIRE(text.has_value() && answer->data == text.value());
        const auto viewed = balances.find({ actor, TokenId(token.id().to_string()) });
        TEST_REQUIRE_EQ(viewed == balances.end() ? BigNumberFloat(0) : viewed->second,
                        BigNumberFloat(std::to_string(amount)));
        total += amount;
    }
    TEST_REQUIRE_EQ(total, supply);
    TEST_REQUIRE(!dag->cache().validate_state_to(dag->current_section()).has_value());

    const auto head = node->contract_manager()->inspect(token.id().to_string())->versions.back().revisions.back();
    TEST_REQUIRE_EQ(head.revision, 2 * holder_count + (holder_count - 1) + 2);
    std::filesystem::remove(std::filesystem::path("contract-heads") / (token.id().to_string() + ".msgpack"));
    DfsContractStorage storage(node->dfs(), dag);
    const auto         rebuilt = storage.load(token.id().to_string());
    TEST_REQUIRE_MESSAGE(rebuilt.has_value(), rebuilt.has_value() ? "" : rebuilt.error().detail);
    TEST_REQUIRE_EQ(rebuilt->versions.back().revisions.back().state_hash, head.state_hash);

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("CONTRACT QUEUE: pass\n");
    return 0;
}
