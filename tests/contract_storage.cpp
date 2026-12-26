#include <cstdio>
#include <filesystem>
#include <memory>
#include <set>
#include <utility>

#include <fmt/format.h>

#include "chain/chain_index.h"
#include "chain/dag.h"
#include "chain/actor_index.h"
#include "contracts/dfs_contract_storage.h"
#include "contracts/contract_codec.h"
#include "contracts/contract_order.h"
#include "contracts/standard_token.h"
#include "contracts/contract_hash.h"
#include "consensus/consensus_protocol.h"
#include "dfs/dfs_service.h"
#include "dfs/dfs_utils.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "test_support.h"
#include "utils/exc_utils_base64.h"
#include "../sources/contracts/contract_replay.h"

namespace ExtraChain::Contracts {
    class ContractStorageTestFixture {
    public:
        static bool absent(const DfsContractStorage& storage, const std::string& contract) {
            return storage.absent_contracts_.contains(contract);
        }
        static void keep_absent(const DfsContractStorage& storage, const std::string& contract) {
            storage.absent_contracts_.insert(contract);
        }
        static std::size_t read_sections(const DfsContractStorage& storage) {
            return storage.section_contracts_.size();
        }
        static bool names(const DfsContractStorage& storage, std::uint64_t section, const std::string& contract) {
            std::scoped_lock lock(storage.mutex_);
            return storage.names_contract(SectionId(section), contract);
        }
    };
} // namespace ExtraChain::Contracts

using namespace ExtraChain::Contracts;

int main() {
    ContractTransactionData graph;
    graph.transitions = { { .contract_id = "grandchild", .caller_contract_id = "child" },
                          { .contract_id = "sibling", .caller_contract_id = "root" },
                          { .contract_id = "child", .caller_contract_id = "root" } };
    TEST_REQUIRE_EQ(replay_call_depth(graph, "root", "root").value(), 0U);
    TEST_REQUIRE_EQ(replay_call_depth(graph, "root", "sibling").value(), 1U);
    TEST_REQUIRE_EQ(replay_call_depth(graph, "root", "grandchild").value(), 2U);
    TEST_REQUIRE(!replay_call_depth(graph, "root", "absent").has_value());
    graph.transitions.back().caller_contract_id = "grandchild";
    TEST_REQUIRE(!replay_call_depth(graph, "root", "grandchild").has_value());
    graph.transitions.clear();
    for (std::uint32_t depth = 1; depth <= ContractMaximumCallDepth + 1; ++depth) {
        graph.transitions.push_back(
            { .contract_id = std::to_string(depth), .caller_contract_id = std::to_string(depth - 1) });
    }
    TEST_REQUIRE_EQ(replay_call_depth(graph, "0", std::to_string(ContractMaximumCallDepth)).value(),
                    ContractMaximumCallDepth);
    TEST_REQUIRE(!replay_call_depth(graph, "0", std::to_string(ContractMaximumCallDepth + 1)).has_value());

    // A legacy reward and the conversion of it share a moment; the next moment stands apart
    {
        const auto  miner = ActorId("d432934594314617d2d01f2ee5a577a5e0278346");
        Transaction reward, conversion, later;
        for (auto* transaction : { &reward, &conversion, &later }) {
            transaction->set_sender(miner);
            transaction->set_receiver(miner);
            transaction->set_section(SectionId(58));
            transaction->set_amount(BigNumberFloat("2"));
            transaction->set_timestamp(1747413421506);
        }
        reward.set_type(TransactionType::Reward);
        conversion.set_type(TransactionType::Conversion);
        conversion.set_token(TokenId("468faf2f1be6504a9a26f7f027f7e43380b0d77d"));
        later.set_type(TransactionType::Regular);
        later.set_timestamp(1747413421507);
        const std::set<Transaction> section { reward, conversion, later };
        const auto                  ordered = execution_order(section);
        TEST_REQUIRE_EQ(ordered.size(), std::size_t(3));
        TEST_REQUIRE_EQ(legacy_moment_end(ordered, 0), std::size_t(2));
        TEST_REQUIRE_EQ(legacy_moment_end(ordered, 2), std::size_t(3));
    }

    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-contract-storage-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    node->dag()->set_mode(DagMode::Light);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    node->account_controller()->create_profile("contract-storage", ActorType::User, owner);
    const auto actor_count  = node->account_controller()->current_profile().actors().size();
    const auto token_module = standard_token_module(FungibleTokenKind, ToolchainLanguage::Rust);
    TEST_REQUIRE(token_module.has_value());
    const auto token_arguments = Codec::encode_json(R"(["Example Token","EXT",0,1000,[]])");
    TEST_REQUIRE(token_arguments.has_value());
    const auto protected_kind =
        node->submit_contract_deploy("fungible-token", token_module.value(), token_arguments.value());
    TEST_REQUIRE(!protected_kind.has_value());
    TEST_REQUIRE_EQ(protected_kind.error().error, ContractError::InvalidArguments);
    const auto custom_token =
        node->submit_contract_deploy("custom-token", token_module.value(), token_arguments.value());
    TEST_REQUIRE(!custom_token.has_value());
    TEST_REQUIRE_EQ(custom_token.error().error, ContractError::InvalidResponse);
    TEST_REQUIRE_EQ(custom_token.error().detail, "Contract initialization emitted an invalid effect");
    TEST_REQUIRE_EQ(node->account_controller()->current_profile().actors().size(), actor_count);
    const auto contract = ActorId::create("1111111111111111111111111111111111111111");
    TEST_REQUIRE(contract.has_value());
    Transaction reward;
    reward.set_sender(owner.id());
    reward.set_receiver(owner.id());
    reward.set_token(owner.id());
    reward.set_type(TransactionType::Reward);
    reward.set_amount(BigNumberFloat("1"));
    reward.set_section(SectionId(1));
    reward.set_timestamp(1);
    TEST_REQUIRE(reward.sign(owner));
    TEST_REQUIRE(node->dag()->save_transaction(reward));
    node->dag()->set_current_section(SectionId(1));
    DfsContractStorage storage(node->dfs(), node->dag());
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto absent = storage.load(contract.value().to_string());
        TEST_REQUIRE(!absent.has_value());
        TEST_REQUIRE_EQ(absent.error().error, ContractError::NotFound);
    }
    const auto              revision = node->dag()->history_revision();
    ContractTransactionData deploy;
    deploy.kind        = "test";
    deploy.language    = "rust";
    deploy.module_hash = std::string(64, 'a');
    deploy.version     = 1;
    deploy.revision    = 1;
    deploy.checkpoint  = true;
    Transaction transaction;
    transaction.set_sender(owner.id());
    transaction.set_receiver(contract.value());
    transaction.set_type(TransactionType::ContractDeploy);
    transaction.set_section(SectionId(1));
    transaction.set_timestamp(2);
    transaction.set_meta(Json::serialize(deploy));
    TEST_REQUIRE(transaction.sign(owner));
    TEST_REQUIRE(node->dag()->save_transaction(transaction));
    TEST_REQUIRE(node->dag()->history_revision() != revision);
    TEST_REQUIRE_EQ(node->dag()->current_section(), SectionId(1));
    // A deployment in the same section invalidates the cached absence. Its
    // missing artifact is retryable; it must not be reported as a missing ID.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto unavailable = storage.load(contract.value().to_string());
        TEST_REQUIRE(!unavailable.has_value());
        TEST_REQUIRE_EQ(unavailable.error().error, ContractError::StorageError);
    }
    {
        using namespace ExtraChain::Consensus;
        node->dag()->set_mode(DagMode::Full);
        {
            // Each transfer of a token without a contract makes this search. With a ready index, the
            // search also reads all sections after the last indexed one, so its result must be kept.
            auto* index = node->dag()->chain_index();
            TEST_REQUIRE(index != nullptr);
            index->rebuild_from_disk({});
            TEST_REQUIRE(index->derived_index_ready());
            DfsContractStorage indexed(node->dfs(), node->dag());
            const std::string  first(40, '2');
            const std::string  second(40, '3');
            TEST_REQUIRE(!indexed.load(first).has_value());
            TEST_REQUIRE(ContractStorageTestFixture::absent(indexed, first));
            // A section after the last indexed one is read one time for all searches. It names the
            // contracts of its records, and no other ones.
            const auto existing_id = contract.value().to_string();
            TEST_REQUIRE(ContractStorageTestFixture::names(indexed, 1, existing_id));
            TEST_REQUIRE(!ContractStorageTestFixture::names(indexed, 1, std::string(40, '4')));
            TEST_REQUIRE_EQ(ContractStorageTestFixture::read_sections(indexed), std::size_t(1));
            TEST_REQUIRE(!ContractStorageTestFixture::names(indexed, 1, std::string(40, '5')));
            TEST_REQUIRE_EQ(ContractStorageTestFixture::read_sections(indexed), std::size_t(1));
            // This contract exists in the history, so only a kept entry can hide it.
            const auto existing = contract.value().to_string();
            TEST_REQUIRE_EQ(indexed.load(existing).error().error, ContractError::StorageError);
            ContractStorageTestFixture::keep_absent(indexed, existing);
            TEST_REQUIRE_EQ(indexed.load(existing).error().error, ContractError::NotFound);
            // The index can change without a change of the history, so its state is a part of the key.
            TEST_REQUIRE(index->invalidate_derived_index());
            TEST_REQUIRE(!indexed.load(second).has_value());
            TEST_REQUIRE(!ContractStorageTestFixture::absent(indexed, first));
            TEST_REQUIRE(ContractStorageTestFixture::absent(indexed, second));
            index->rebuild_from_disk({});
            TEST_REQUIRE(index->derived_index_ready());
        }
        Actor<KeyPrivate> deployed_actor;
        deployed_actor.create(ActorType::Service);
        node->account_controller()->create_service({}, deployed_actor);
        ContractManager temporary;
        const auto      change = temporary.prepare_deploy(deployed_actor.id().to_string(),
                                                     owner.id().to_string(),
                                                     std::string(FungibleTokenKind),
                                                     token_module.value(),
                                                     token_arguments.value(),
                                                     2);
        TEST_REQUIRE(change.has_value());
        const auto&             version = change.value().record.versions.back();
        const auto&             state   = version.revisions.back();
        ContractTransactionData metadata {
            .kind                = std::string(FungibleTokenKind),
            .language            = "rust",
            .method              = "init",
            .arguments_base64    = Utils::to_base64(token_arguments.value()),
            .module_hash         = version.module_hash,
            .state_hash          = state.state_hash,
            .effects_hash        = Codec::effect_hash(change.value().output.effects),
            .effects_base64      = Utils::to_base64(Codec::encode_effects(change.value().output.effects)),
            .checkpoint          = true,
            .checkpoint_revision = 1,
        };
        Transaction candidate;
        candidate.set_type(TransactionType::ContractDeploy);
        candidate.set_sender(owner.id());
        candidate.set_receiver(deployed_actor.id());
        candidate.set_amount(BigNumberFloat(0));
        candidate.set_section(SectionId(2));
        const auto batch_for = [&](const ContractTransactionData& data) {
            candidate.set_meta(Json::serialize(data));
            TEST_REQUIRE(candidate.sign(owner));
            WireFormat::Scope canonical(WireFormat::Mode::Canonical);
            SectionBatchData  batch;
            const auto bytes = Json::serialize(Section { .id = SectionId(2), .transactions = { candidate } });
            batch.sections.emplace_back(2, bytes);
            batch.manifest.first_section         = 2;
            batch.manifest.last_section          = 2;
            batch.manifest.transaction_hashes    = { candidate.hash() };
            batch.manifest.transaction_root      = calculate_transaction_root(batch.manifest.transaction_hashes);
            batch.manifest.data_root             = calculate_data_root(batch.sections);
            batch.manifest.previous_section_root = std::string(64, 'a');
            batch.manifest.payload_bytes         = bytes.size();
            return batch;
        };
        const auto validate = [&](SectionBatchData batch) {
            Proposal proposal;
            proposal.header.dag_section      = 2;
            proposal.header.section_root     = node->dag()->shadow_batch_section_root(batch).value();
            proposal.header.transaction_root = batch.manifest.transaction_root;
            proposal.header.batch_root       = hash_batch_manifest(batch.manifest);
            proposal.batch                   = batch.manifest;
            batch.header_hash                = hash_header(proposal.header);
            return node->dag()->validate_shadow_batch(proposal, batch, 16 * 1024 * 1024);
        };
        const auto pending        = batch_for(metadata);
        const auto missing_module = validate(pending);
        TEST_REQUIRE(!missing_module.has_value() && missing_module.error() == ConsensusError::DataUnavailable);
        TEST_REQUIRE(node->dag()->unprovable_batch_transactions(pending, {}).empty());
        TEST_REQUIRE(
            node->dfs()
                ->store_data_as_file(deployed_actor.id(),
                                     owner.id(),
                                     token_module.value(),
                                     Dfs::Basic::TEMPLATE_CONTRACTS,
                                     "contract-module-v000001-" + version.module_hash.substr(0, 12) + ".wasm")
                .has_value());
        const auto missing_checkpoint = validate(pending);
        TEST_REQUIRE(!missing_checkpoint.has_value()
                     && missing_checkpoint.error() == ConsensusError::DataUnavailable);
        TEST_REQUIRE(node->dfs()
                         ->store_data_as_file(deployed_actor.id(),
                                              owner.id(),
                                              state.state,
                                              Dfs::Basic::TEMPLATE_CONTRACTS,
                                              "contract-checkpoint-v000001-r000000000001-"
                                                  + state.state_hash.substr(0, 12) + ".msgpack")
                         .has_value());
        TEST_REQUIRE(validate(pending).has_value());
        metadata.effects_hash = std::string(64, '0');
        const auto invalid    = batch_for(metadata);
        const auto rejected   = validate(invalid);
        TEST_REQUIRE(!rejected.has_value() && rejected.error() == ConsensusError::InvalidRoot);
        TEST_REQUIRE_EQ(node->dag()->unprovable_batch_transactions(invalid, {}).size(), 1U);
    }
    {
        using namespace ExtraChain::Consensus;
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        Actor<KeyPrivate> deployed_actor;
        deployed_actor.create(ActorType::Service);
        node->account_controller()->create_service({}, deployed_actor);
        ContractManager temporary;
        const auto      change = temporary.prepare_deploy(deployed_actor.id().to_string(),
                                                     owner.id().to_string(),
                                                     std::string(FungibleTokenKind),
                                                     token_module.value(),
                                                     token_arguments.value(),
                                                     2);
        TEST_REQUIRE(change.has_value());
        const auto&             version = change.value().record.versions.back();
        ContractTransactionData input {
            .kind             = std::string(FungibleTokenKind),
            .language         = "rust",
            .method           = "init",
            .arguments_base64 = Utils::to_base64(token_arguments.value()),
            .module_hash      = version.module_hash,
            .instructions     = 1'000'000,
        };
        const auto request_metadata = Json::serialize(input);
        const auto intent           = make_intent(
            TransactionIntentV2 {
                          .network_id           = owner.id(),
                          .sender               = owner.id(),
                          .receiver             = deployed_actor.id(),
                          .amount               = "0",
                          .operation            = IntentOperation::ContractDeploy,
                          .account_nonce        = 1,
                          .valid_after_height   = 1,
                          .expires_after_height = 20,
            },
            request_metadata,
            owner);
        TEST_REQUIRE(intent.has_value());
        const IntentEnvelope request { .intent = intent.value(), .metadata = request_metadata };
        auto                 pending = materialize_intent(request, 2, 1, {});
        TEST_REQUIRE(pending.has_value());
        TEST_REQUIRE_EQ(node->complete_contract_intent(pending.value()),
                        TransactionProveError::ContractDependencyMissing);
        Actor<KeyPrivate> other;
        other.create(ActorType::User);
        const auto transfer = [&](const Actor<KeyPrivate>& sender, std::uint64_t nonce) {
            const auto signed_request = make_intent(
                TransactionIntentV2 {
                    .network_id           = owner.id(),
                    .sender               = sender.id(),
                    .receiver             = deployed_actor.id(),
                    .amount               = "1",
                    .operation            = IntentOperation::Transfer,
                    .account_nonce        = nonce,
                    .valid_after_height   = 1,
                    .expires_after_height = 20,
                },
                {},
                sender);
            TEST_REQUIRE(signed_request.has_value());
            return IntentEnvelope { .intent = signed_request.value() };
        };
        std::vector<std::string> rejected;
        std::vector<std::string> deferred;
        const auto               batch =
            node->dag()->build_shadow_intent_batch(SectionId(2),
                                                   SectionId(2),
                                                   1,
                                                   { request, transfer(owner, 2), transfer(other, 1) },
                                                   16 * 1024 * 1024,
                                                   {},
                                                   Json::serialize(Section { .id = SectionId(1) }),
                                                   std::string(64, 'a'),
                                                   std::vector<Transaction> {},
                                                   &rejected,
                                                   &deferred);
        TEST_REQUIRE(batch.has_value() && rejected.empty());
        TEST_REQUIRE_EQ(deferred, std::vector<std::string> { hash_intent(request.intent) });
        TEST_REQUIRE_EQ(batch.value().manifest.transaction_hashes.size(), 1U);
        const auto section = Json::deserialize<Section>(batch.value().sections.front().second);
        TEST_REQUIRE(section.has_value() && section.value().transactions.size() == 1);
        TEST_REQUIRE_EQ(section.value().transactions.begin()->sender(), other.id());
        TEST_REQUIRE_EQ(section.value().transactions.begin()->section(), SectionId(2));
        TEST_REQUIRE(storage.stage(change.value().record, false).has_value());
        TEST_REQUIRE_EQ(node->complete_contract_intent(pending.value()), TransactionProveError::NoError);
        TEST_REQUIRE(pending.value().verify(owner.to_public()));
        TEST_REQUIRE_EQ(pending.value().request_hash(), hash_intent(intent.value()));
        const auto output = Json::deserialize<ContractTransactionData>(pending.value().meta().value());
        TEST_REQUIRE(output.has_value() && output.value().checkpoint_state_base64.has_value());
        TEST_REQUIRE_EQ(Utils::from_base64<std::vector<std::uint8_t>>(
                            output.value().checkpoint_state_base64.value())
                            .value(),
                        change.value().output.state);
        const auto checkpoint_name =
            "contract-checkpoint-v000001-r000000000001-" + output.value().state_hash.substr(0, 12) + ".msgpack";
        TEST_REQUIRE(!node->dfs()
                          ->read_file_status(deployed_actor.id(), checkpoint_name, Dfs::Basic::TEMPLATE_CONTRACTS)
                          .has_value());
        auto forged              = pending.value();
        auto forged_output       = output.value();
        forged_output.state_hash = std::string(64, '0');
        forged.set_meta(Json::serialize(forged_output));
        forged.update_hash();
        TEST_REQUIRE(forged.verify(owner.to_public()));
        TEST_REQUIRE_EQ(node->validate_contract_transaction(forged, false),
                        TransactionProveError::InvalidContractPayload);

        const auto module_name = "contract-module-v000001-" + version.module_hash.substr(0, 12) + ".wasm";
        const auto row =
            node->dfs()->read_file_status(deployed_actor.id(), module_name, Dfs::Basic::TEMPLATE_CONTRACTS);
        TEST_REQUIRE(row.has_value());
        const auto module_path = Dfs::Path::file_path(deployed_actor.id(), row.value().file_id);
        TEST_REQUIRE(module_path.has_value());
        std::filesystem::rename(module_path.value().native(), "delayed-module.wasm");
        const auto update_module_state = [&](Dfs::FileState state) {
            Dfs::Tables::DirsFile::ActorSpace::update_file_state(node->dfs()->get_db_instance(),
                                                                 deployed_actor.id(),
                                                                 row.value().file_id,
                                                                 state);
        };
        update_module_state(Dfs::FileState::Known);
        const auto queued = node->dfs()->load_manager_downloads_size();
        TEST_REQUIRE_EQ(node->validate_contract_transaction(pending.value(), false),
                        TransactionProveError::ContractDependencyMissing);
        TEST_REQUIRE_EQ(node->dfs()->load_manager_downloads_size(), queued + 1);
        std::filesystem::rename("delayed-module.wasm", module_path.value().native());
        update_module_state(Dfs::FileState::Ready);

        TEST_REQUIRE_EQ(node->validate_contract_transaction(pending.value()), TransactionProveError::NoError);
        TEST_REQUIRE(node->dag()->save_transaction(pending.value()));
        node->dag()->set_current_section(SectionId(2));
        node->finalize_contract_change(pending.value().hash(), true);
        const auto committed = node->contract_manager()->inspect(deployed_actor.id().to_string());
        TEST_REQUIRE(committed.has_value());
        TEST_REQUIRE_EQ(committed.value().versions.back().revisions.back().block, 2U);
        TEST_REQUIRE(committed.value().versions.back().revisions.back().checkpoint_storage_id.empty());
        TEST_REQUIRE(!node->dfs()
                          ->read_file_status(deployed_actor.id(), checkpoint_name, Dfs::Basic::TEMPLATE_CONTRACTS)
                          .has_value());
        std::filesystem::remove(std::filesystem::path("contract-heads")
                                / (deployed_actor.id().to_string() + ".msgpack"));
        DfsContractStorage recovered(node->dfs(), node->dag());
        const auto         replayed = recovered.load(deployed_actor.id().to_string());
        TEST_REQUIRE(replayed.has_value());
        TEST_REQUIRE_EQ(replayed.value().versions.back().revisions.back().state, change.value().output.state);
        TEST_REQUIRE_EQ(replayed.value().versions.back().revisions.back().transaction_hash,
                        pending.value().hash());
        TEST_REQUIRE(node->actor_index()->store_new_actor(other.to_public()).has_value());
        std::uint64_t             owner_nonce = 1;
        std::uint64_t             other_nonce = 0;
        std::vector<std::uint8_t> checkpoint_state;
        constexpr auto            boundary_revision = ContractCheckpointInterval + 1;
        for (std::uint64_t next_revision = 2; next_revision <= boundary_revision; ++next_revision) {
            const bool  from_owner = next_revision % 2 == 0;
            const auto& caller     = from_owner ? owner : other;
            const auto  recipient  = (from_owner ? other.id() : owner.id()).to_string();
            const auto  arguments  = Codec::encode_json("[\"" + recipient + "\",1]");
            TEST_REQUIRE(arguments.has_value());
            const auto prior = node->contract_manager()->inspect(deployed_actor.id().to_string());
            TEST_REQUIRE(prior.has_value());
            const auto&                   prior_version  = prior.value().versions.back();
            const auto&                   prior_revision = prior_version.revisions.back();
            TEST_REQUIRE_EQ(prior_revision.revision + 1, next_revision);
            const ContractTransactionData call_input {
                .kind             = std::string(FungibleTokenKind),
                .language         = "rust",
                .method           = "transfer",
                .arguments_base64 = Utils::to_base64(arguments.value()),
                .module_hash      = prior_version.module_hash,
                .instructions     = 500'000,
            };
            const auto metadata    = Json::serialize(call_input);
            const auto signed_call = make_intent(
                TransactionIntentV2 {
                    .network_id           = owner.id(),
                    .sender               = caller.id(),
                    .receiver             = deployed_actor.id(),
                    .amount               = "0",
                    .operation            = IntentOperation::ContractCall,
                    .account_nonce        = from_owner ? ++owner_nonce : ++other_nonce,
                    .valid_after_height   = 1,
                    .expires_after_height = 1000,
                },
                metadata,
                caller);
            TEST_REQUIRE(signed_call.has_value());
            auto call = materialize_intent(IntentEnvelope { .intent = signed_call.value(), .metadata = metadata },
                                           next_revision + 1,
                                           1,
                                           {});
            TEST_REQUIRE(call.has_value());
            TEST_REQUIRE_EQ(node->complete_contract_intent(call.value()), TransactionProveError::NoError);
            // A batch install does not use the changes that the legacy admission stages.
            TEST_REQUIRE_EQ(node->validate_contract_transaction(call.value(), next_revision != 9),
                            TransactionProveError::NoError);
            const auto result = Json::deserialize<ContractTransactionData>(call.value().meta().value());
            TEST_REQUIRE(result.has_value());
            TEST_REQUIRE_EQ(result.value().checkpoint, next_revision == boundary_revision);
            if (next_revision == 9) {
                SectionBatchData batch;
                const auto       bytes = Json::serialize(
                    Section { .id = SectionId(next_revision + 1), .transactions = { call.value() } });
                batch.sections.emplace_back(next_revision + 1, bytes);
                batch.manifest.first_section      = next_revision + 1;
                batch.manifest.last_section       = next_revision + 1;
                batch.manifest.transaction_hashes = { call.value().request_hash() };
                batch.manifest.transaction_root   = calculate_transaction_root(batch.manifest.transaction_hashes);
                batch.manifest.data_root          = calculate_data_root(batch.sections);
                batch.manifest.previous_section_root = std::string(64, 'a');
                batch.manifest.payload_bytes         = bytes.size();
                Proposal proposal;
                proposal.header.dag_section      = next_revision + 1;
                proposal.header.section_root     = node->dag()->shadow_batch_section_root(batch).value();
                proposal.header.transaction_root = batch.manifest.transaction_root;
                proposal.header.batch_root       = hash_batch_manifest(batch.manifest);
                proposal.batch                   = batch.manifest;
                batch.header_hash                = hash_header(proposal.header);
                WireFormat::Scope legacy(WireFormat::Mode::Legacy);
                TEST_REQUIRE(node->dag()->install_shadow_batch(proposal, batch, 16 * 1024 * 1024).has_value());
            } else {
                TEST_REQUIRE(node->dag()->save_transaction(call.value()));
                node->dag()->set_current_section(SectionId(next_revision + 1));
                node->finalize_contract_change(call.value().hash(), true);
            }
            const auto applied = node->contract_manager()->inspect(deployed_actor.id().to_string());
            TEST_REQUIRE(applied.has_value());
            TEST_REQUIRE_EQ(applied.value().versions.back().revisions.back().block, next_revision + 1);
            if (next_revision == boundary_revision) {
                TEST_REQUIRE_EQ(caller.id(), other.id());
                TEST_REQUIRE(result.value().checkpoint_state_base64.has_value());
                checkpoint_state =
                    Utils::from_base64<std::vector<std::uint8_t>>(result.value().checkpoint_state_base64.value())
                        .value();
                const auto name = fmt::format("contract-checkpoint-v000001-r{:012}-{}.msgpack",
                                              boundary_revision,
                                              result.value().state_hash.substr(0, 12));
                TEST_REQUIRE(!node->dfs()
                                  ->read_file_status(deployed_actor.id(), name, Dfs::Basic::TEMPLATE_CONTRACTS)
                                  .has_value());
            }
        }
        std::filesystem::remove(std::filesystem::path("contract-heads")
                                / (deployed_actor.id().to_string() + ".msgpack"));
        DfsContractStorage boundary_recovery(node->dfs(), node->dag());
        const auto         boundary = boundary_recovery.load(deployed_actor.id().to_string());
        TEST_REQUIRE(boundary.has_value());
        const auto& checkpoint = boundary.value().versions.back().revisions.back();
        TEST_REQUIRE_EQ(checkpoint.revision, boundary_revision);
        TEST_REQUIRE_EQ(checkpoint.checkpoint_revision, boundary_revision);
        TEST_REQUIRE_EQ(checkpoint.checkpoint_author_id, other.id().to_string());
        TEST_REQUIRE(checkpoint.checkpoint_storage_id.empty());
        TEST_REQUIRE_EQ(checkpoint.state, checkpoint_state);

        // Many callers sign calls without a state. The leader orders them, each call continues
        // the previous one, and a batch can continue a certified batch that is not applied.
        const auto    contract_id   = deployed_actor.id().to_string();
        const auto    base          = node->contract_manager()->inspect(contract_id)->versions.back();
        std::uint64_t first_section = boundary_revision + 2;
        const auto    contract_call = [&](const Actor<KeyPrivate>& caller,
                                       const char*              method,
                                       const ActorId&           target,
                                       std::uint64_t            amount,
                                       std::uint64_t            nonce,
                                       std::int32_t             instructions = 500'000) {
            const auto arguments =
                Codec::encode_json("[\"" + target.to_string() + "\"," + std::to_string(amount) + "]");
            TEST_REQUIRE(arguments.has_value());
            const auto metadata    = Json::serialize(ContractTransactionData {
                      .kind             = std::string(FungibleTokenKind),
                      .language         = "rust",
                      .method           = method,
                      .arguments_base64 = Utils::to_base64(arguments.value()),
                      .module_hash      = base.module_hash,
                      .instructions     = instructions,
            });
            const auto signed_call = make_intent(
                TransactionIntentV2 {
                       .network_id           = owner.id(),
                       .sender               = caller.id(),
                       .receiver             = deployed_actor.id(),
                       .amount               = "0",
                       .operation            = IntentOperation::ContractCall,
                       .account_nonce        = nonce,
                       .valid_after_height   = 1,
                       .expires_after_height = 1000,
                },
                metadata,
                caller);
            TEST_REQUIRE(signed_call.has_value());
            return IntentEnvelope { .intent = signed_call.value(), .metadata = metadata };
        };
        const auto propose = [&](SectionBatchData batch, const std::string& parent = {}) {
            Proposal proposal;
            proposal.header.dag_section             = batch.manifest.last_section;
            proposal.header.section_root            = node->dag()->shadow_batch_section_root(batch).value();
            proposal.header.transaction_root        = batch.manifest.transaction_root;
            proposal.header.batch_root              = hash_batch_manifest(batch.manifest);
            proposal.header.parent_certificate_hash = parent;
            proposal.batch                          = batch.manifest;
            proposal.parent_certificate.header_hash = parent;
            batch.header_hash                       = hash_header(proposal.header);
            return std::pair { proposal, batch };
        };
        const auto batch_of = [&](std::uint64_t section, const std::set<Transaction>& transactions) {
            SectionBatchData batch;
            const auto bytes = Json::serialize(Section { .id = SectionId(section), .transactions = transactions });
            batch.sections.emplace_back(section, bytes);
            batch.manifest.first_section = section;
            batch.manifest.last_section  = section;
            for (const auto& item : transactions)
                batch.manifest.transaction_hashes.push_back(consensus_transaction_hash(item));
            batch.manifest.transaction_root      = calculate_transaction_root(batch.manifest.transaction_hashes);
            batch.manifest.data_root             = calculate_data_root(batch.sections);
            batch.manifest.previous_section_root = std::string(64, 'a');
            batch.manifest.payload_bytes         = bytes.size();
            return batch;
        };
        const auto build = [&](std::uint64_t                      section,
                               const std::vector<IntentEnvelope>& requests,
                               std::vector<std::string>&          refused,
                               const std::vector<Transaction>&    ancestors = {},
                               const std::string&                 parent    = {}) {
            std::vector<std::string> waiting;
            auto                     built =
                node->dag()->build_shadow_intent_batch(SectionId(section),
                                                       SectionId(section),
                                                       1,
                                                       requests,
                                                       16 * 1024 * 1024,
                                                       {},
                                                       Json::serialize(Section { .id = SectionId(section - 1) }),
                                                       std::string(64, 'a'),
                                                       std::vector<Transaction> {},
                                                       &refused,
                                                       &waiting,
                                                       ancestors,
                                                       parent);
            TEST_REQUIRE(built.has_value() && waiting.empty());
            return built.value();
        };
        const auto transactions_of = [](const SectionBatchData& batch) {
            return Json::deserialize<Section>(batch.sections.front().second).value().transactions;
        };
        const auto accepts = [&](const std::pair<Proposal, SectionBatchData>& candidate,
                                 std::set<Transaction>                        ancestors = {}) {
            return node->dag()
                ->validate_shadow_batch(candidate.first, candidate.second, 16 * 1024 * 1024, std::move(ancestors))
                .has_value();
        };
        const auto installs = [&](const std::pair<Proposal, SectionBatchData>& candidate, const char* proof) {
            return node->dag()
                ->install_shadow_batch(candidate.first, candidate.second, 16 * 1024 * 1024, proof)
                .has_value();
        };
        const auto head = [&] {
            return node->contract_manager()->inspect(contract_id)->versions.back().revisions.back();
        };

        // The owner has 1,000 tokens and the other caller has none. The second call needs the
        // result of the first; the third cannot run and leaves no trace.
        const auto               funding  = contract_call(owner, "transfer", other.id(), 10, owner_nonce + 1);
        const auto               spending = contract_call(other, "transfer", owner.id(), 4, other_nonce + 1);
        const auto               failing  = contract_call(other, "transfer", owner.id(), 400, other_nonce + 2);
        const auto               approval = contract_call(owner, "approve", other.id(), 7, owner_nonce + 2);
        std::vector<std::string> refused;
        const auto first_batch = build(first_section, { funding, spending, failing, approval }, refused);
        TEST_REQUIRE(refused.empty());
        const auto first_transactions = transactions_of(first_batch);
        TEST_REQUIRE_EQ(first_transactions.size(), 4U);
        const auto all = execution_order(first_transactions);
        TEST_REQUIRE_EQ(all.size(), 4U);
        const auto& rejection = *all[2];
        TEST_REQUIRE_EQ(rejection.type(), TransactionType::ContractRejected);
        TEST_REQUIRE_EQ(rejection.request_hash(), hash_intent(failing.intent));
        TEST_REQUIRE(rejection.verify(other.to_public()));
        const auto order = contract_execution_order(first_transactions);
        TEST_REQUIRE_EQ(order.size(), 3U);
        auto state = base.revisions.back();
        for (std::size_t index = 0; index < order.size(); ++index) {
            TEST_REQUIRE_EQ(order[index].metadata.sequence, index == 2 ? 3U : index);
            TEST_REQUIRE_EQ(order[index].metadata.revision, state.revision + 1);
            TEST_REQUIRE_EQ(order[index].metadata.previous_state_hash, state.state_hash);
            state.revision   = order[index].metadata.revision;
            state.state_hash = order[index].metadata.state_hash;
        }
        TEST_REQUIRE_EQ(order[1].transaction->sender(), other.id());

        // A batch with another numbering, order, set or result is refused.
        const auto changed = [&](std::size_t index, auto change) {
            auto transactions = first_transactions;
            auto transaction  = *order[index].transaction;
            transactions.erase(transaction);
            auto metadata = order[index].metadata;
            change(metadata);
            transaction.set_meta(Json::serialize(metadata));
            transaction.update_hash();
            transactions.insert(transaction);
            return propose(batch_of(first_section, transactions));
        };
        TEST_REQUIRE(!accepts(changed(2, [](auto& metadata) {
            metadata.sequence = 5;
        })));
        TEST_REQUIRE(!accepts(changed(1, [](auto& metadata) {
            metadata.sequence = 0;
        })));
        TEST_REQUIRE(!accepts(changed(1, [](auto& metadata) {
            metadata.state_hash = std::string(64, '0');
        })));
        TEST_REQUIRE(!accepts(changed(0, [](auto& metadata) {
            metadata.instructions = 0;
        })));
        for (std::size_t skipped = 0; skipped + 1 < all.size(); ++skipped) {
            auto transactions = first_transactions;
            transactions.erase(*all[skipped]);
            TEST_REQUIRE(!accepts(propose(batch_of(first_section, transactions))));
        }
        // A leader cannot refuse a request that succeeds, move a rejection or add data to it.
        const auto rejected_as = [&](const Transaction& source, const std::string& request, auto change) {
            auto transactions = first_transactions;
            transactions.erase(source);
            auto metadata     = Json::deserialize<ContractTransactionData>(request).value();
            metadata.sequence = Json::deserialize<ContractTransactionData>(source.meta().value()).value().sequence;
            change(metadata);
            auto transaction = source;
            transaction.set_type(TransactionType::ContractRejected);
            transaction.set_meta(Json::serialize(metadata));
            transaction.update_hash();
            TEST_REQUIRE(
                transaction.verify(source.sender() == owner.id() ? owner.to_public() : other.to_public()));
            transactions.insert(transaction);
            return propose(batch_of(first_section, transactions));
        };
        const auto last_request = contract_intent_request_metadata(order.back().transaction->meta().value());
        TEST_REQUIRE(last_request.has_value());
        TEST_REQUIRE(!accepts(rejected_as(*order.back().transaction, last_request.value(), [](auto&) {
        })));
        const auto failed_request = contract_intent_request_metadata(rejection.meta().value());
        TEST_REQUIRE(failed_request.has_value());
        TEST_REQUIRE(accepts(rejected_as(rejection, failed_request.value(), [](auto&) {
        })));
        TEST_REQUIRE(!accepts(rejected_as(rejection, failed_request.value(), [](auto& metadata) {
            metadata.sequence = 9;
        })));
        TEST_REQUIRE(!accepts(rejected_as(rejection, failed_request.value(), [](auto& metadata) {
            metadata.effects_base64 = "AA";
        })));
        // No later call shows the wrong position of the last rejection.
        const auto short_batch  = transactions_of(build(first_section, { funding, spending, failing }, refused));
        const auto short_order  = execution_order(short_batch);
        auto       last_refusal = *short_order.back();
        TEST_REQUIRE_EQ(last_refusal.type(), TransactionType::ContractRejected);
        TEST_REQUIRE(accepts(propose(batch_of(first_section, short_batch))));
        auto moved = short_batch;
        moved.erase(last_refusal);
        auto last_metadata = Json::deserialize<ContractTransactionData>(last_refusal.meta().value());
        TEST_REQUIRE(last_metadata.has_value());
        last_metadata->sequence = 7;
        last_refusal.set_meta(Json::serialize(last_metadata.value()));
        last_refusal.update_hash();
        moved.insert(last_refusal);
        TEST_REQUIRE(!accepts(propose(batch_of(first_section, moved))));
        // Only the first wrong call is the cause: the later calls continue a state that it names.
        auto blamed         = first_transactions;
        auto wrong          = *order[0].transaction;
        auto wrong_metadata = order[0].metadata;
        blamed.erase(wrong);
        wrong_metadata.state_hash = std::string(64, '0');
        wrong.set_meta(Json::serialize(wrong_metadata));
        wrong.update_hash();
        blamed.insert(wrong);
        const auto unprovable = node->dag()->unprovable_batch_transactions(batch_of(first_section, blamed), {});
        TEST_REQUIRE_EQ(unprovable.size(), 1U);
        TEST_REQUIRE_EQ(unprovable.front().request_hash(), wrong.request_hash());
        for (const std::int32_t limit : { -1, 0, 5'000'001 }) {
            const auto unlimited    = contract_call(other, "approve", owner.id(), 1, other_nonce + 1, limit);
            auto       pending_call = materialize_intent(unlimited, first_section, 1, {});
            TEST_REQUIRE(pending_call.has_value());
            TEST_REQUIRE_EQ(node->complete_contract_intent(pending_call.value()),
                            TransactionProveError::InvalidContractPayload);
        }
        auto alone = materialize_intent(failing, first_section, 1, {});
        TEST_REQUIRE(alone.has_value());
        TEST_REQUIRE_EQ(node->complete_contract_intent(alone.value()),
                        TransactionProveError::InvalidContractPayload);
        const auto first = propose(first_batch, "first-parent");
        TEST_REQUIRE(accepts(first));
        TEST_REQUIRE_EQ(head().revision, base.revisions.back().revision);

        // The next batch continues the certified batch, from the kept records or from a replay.
        std::vector<Transaction> ancestors(first_transactions.begin(), first_transactions.end());
        const auto second_spending = contract_call(other, "transfer", owner.id(), 5, other_nonce + 3);
        const auto second_batch =
            build(first_section + 1, { second_spending }, refused, ancestors, first.second.header_hash);
        TEST_REQUIRE(refused.empty());
        TEST_REQUIRE_EQ(transactions_of(second_batch).size(), 1U);
        TEST_REQUIRE_EQ(transactions_of(second_batch).begin()->type(), TransactionType::ContractCall);
        const auto rerun = build(first_section + 1, { second_spending }, refused, ancestors, "unknown-parent");
        TEST_REQUIRE_EQ(rerun.sections.front().second, second_batch.sections.front().second);
        // A validator did not build the batch, so its identity is not known here.
        auto received = second_batch;
        ++received.manifest.parent_time;
        const auto second = propose(received, first.second.header_hash);
        TEST_REQUIRE(!accepts(second));
        TEST_REQUIRE(node->dag()->unprovable_batch_transactions(second_batch, first_transactions).empty());
        TEST_REQUIRE_EQ(node->dag()->unprovable_batch_transactions(second_batch, {}).size(), 1U);
        TEST_REQUIRE(accepts(second, first_transactions));
        // The leader uses the result of its build for the same batch on the same parent only.
        TEST_REQUIRE(!accepts(propose(second_batch, "another-parent")));
        TEST_REQUIRE(accepts(propose(second_batch, first.second.header_hash)));

        // The install writes the last state only, and a second install changes nothing.
        TEST_REQUIRE(installs(first, "first-proof") && installs(first, "first-proof"));
        TEST_REQUIRE_EQ(head().revision, state.revision);
        TEST_REQUIRE_EQ(head().state_hash, state.state_hash);
        TEST_REQUIRE_EQ(head().transaction_hash, order.back().transaction->hash());

        // A node can stop after it stored the sections and before it wrote the states. The
        // next install of the same batch replays the stored calls in their order.
        const auto head_path = std::filesystem::path("contract-heads") / (contract_id + ".msgpack");
        std::filesystem::copy_file(head_path, "stale-head.msgpack");
        TEST_REQUIRE(installs(second, "second-proof"));
        const auto applied = head();
        TEST_REQUIRE_EQ(applied.revision, state.revision + 1);
        std::filesystem::copy_file("stale-head.msgpack",
                                   head_path,
                                   std::filesystem::copy_options::overwrite_existing);
        ContractManager restarted(std::make_unique<DfsContractStorage>(node->dfs(), node->dag()));
        TEST_REQUIRE_EQ(restarted.inspect(contract_id)->versions.back().revisions.back().revision, state.revision);
        TEST_REQUIRE(restarted.refresh(contract_id).has_value());
        const auto recovered_head = restarted.inspect(contract_id)->versions.back().revisions.back();
        TEST_REQUIRE_EQ(recovered_head.revision, applied.revision);
        TEST_REQUIRE_EQ(recovered_head.state, applied.state);
        std::filesystem::remove(head_path);
        DfsContractStorage from_history(node->dfs(), node->dag());
        const auto         rebuilt = from_history.load(contract_id);
        TEST_REQUIRE_MESSAGE(rebuilt.has_value(), rebuilt.has_value() ? "" : rebuilt.error().detail);
        TEST_REQUIRE_EQ(rebuilt->versions.back().revisions.back().state, applied.state);

        // Ten calls with the largest limit use the budget of a batch. The leader stops there. A
        // validator refuses one more call, also when its position and its result are correct.
        std::vector<IntentEnvelope> large;
        for (std::uint64_t index = 0; index < 11; ++index)
            large.push_back(
                contract_call(owner, "approve", other.id(), index + 20, owner_nonce + 3 + index, 5'000'000));
        const auto budget_section = first_section + 2;
        const auto full_batch     = build(budget_section, large, refused);
        auto       full           = transactions_of(full_batch);
        TEST_REQUIRE(refused.empty());
        TEST_REQUIRE_EQ(full.size(), 10U);
        ContractOverlay   after;
        ContractExecution replay { .overlay = &after };
        for (const auto* transaction : execution_order(full))
            TEST_REQUIRE_EQ(node->validate_contract_transaction(*transaction, false, &replay),
                            TransactionProveError::NoError);
        ContractBatchUsage open { .transactions = 10 };
        ContractExecution  next { .overlay = &after, .usage = &open };
        auto               extra = materialize_intent(large.back(), budget_section, 1, {});
        TEST_REQUIRE(extra.has_value());
        TEST_REQUIRE_EQ(node->complete_contract_intent(extra.value(), &next), TransactionProveError::NoError);
        TEST_REQUIRE_EQ(extra->type(), TransactionType::ContractCall);
        TEST_REQUIRE(accepts(propose(batch_of(budget_section, full))));
        full.insert(extra.value());
        TEST_REQUIRE(!accepts(propose(batch_of(budget_section, full))));
        std::printf("ordered contract calls: pass\n");
        std::fflush(stdout);
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
}
