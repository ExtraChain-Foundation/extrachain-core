#include "chain/dag.h"
#include "consensus/consensus_protocol.h"
#include "contracts/contract_codec.h"
#include "contracts/contract_transaction.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "managers/account_controller.h"
#include "managers/token_manager.h"
#include "test_support.h"
#include "utils/db_connector.h"

#include <msgpack.hpp>

class TokenManagerTestAccess {
public:
    static std::optional<TokenData> legacy_token(const TokenManager& manager, const TokenId& token_id) {
        return manager.legacy_token(token_id);
    }
};

namespace {
    const TokenId Rocc(ChainConst::ROCC_TOKEN_ID);

    Transaction rocc_transaction(TransactionType  type,
                                 const ActorId&   sender,
                                 const ActorId&   receiver,
                                 std::string_view amount,
                                 int              section) {
        Transaction transaction;
        transaction.set_type(type);
        transaction.set_sender(sender);
        transaction.set_receiver(receiver);
        transaction.set_token(Rocc);
        transaction.set_amount(BigNumberFloat::create(std::string(amount)).value());
        transaction.set_section(SectionId(section));
        transaction.update_hash();
        return transaction;
    }

    Transaction contract_transaction(TransactionType                                    type,
                                     const ActorId&                                     owner,
                                     const ActorId&                                     contract,
                                     std::string                                        method,
                                     std::uint64_t                                      revision,
                                     std::vector<ExtraChain::Contracts::ContractEffect> effects,
                                     std::optional<LegacyTokenMigrationData>            migration,
                                     int                                                section) {
        ContractTransactionData metadata {
            .kind             = "fungible-token",
            .language         = "assemblyscript",
            .method           = std::move(method),
            .module_hash      = std::string(64, 'a'),
            .state_hash       = std::string(64, 'b'),
            .effects_hash     = ExtraChain::Contracts::Codec::effect_hash(effects),
            .effects_base64   = Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(effects)),
            .version          = 1,
            .revision         = revision,
            .legacy_migration = std::move(migration),
        };
        Transaction transaction;
        transaction.set_type(type);
        transaction.set_sender(owner);
        transaction.set_receiver(contract);
        transaction.set_token(TokenId());
        transaction.set_amount(BigNumberFloat(0));
        transaction.set_section(SectionId(section));
        transaction.set_meta(Json::serialize(metadata));
        transaction.update_hash();
        return transaction;
    }

    ExtraChain::Contracts::ContractEffect transfer_effect(const ActorId&   contract,
                                                          const ActorId&   sender,
                                                          const ActorId&   receiver,
                                                          std::string_view units) {
        msgpack::sbuffer buffer;
        msgpack::pack(buffer,
                      std::vector<std::tuple<std::string, std::string>> {
                          { sender.to_string(), std::string(units) },
                          { receiver.to_string(), std::string(units) },
                      });
        return ExtraChain::Contracts::ContractEffect {
            .kind      = ExtraChain::Contracts::ContractEffectKind::TokenDelta,
            .target    = contract.to_string(),
            .operation = "transfer",
            .arguments = std::vector<std::uint8_t>(buffer.data(), buffer.data() + buffer.size()),
        };
    }

    BigNumberFloat balance(Dag& dag, const ActorId& actor, const TokenId& token) {
        const auto balances = dag.calculate_actors_balance({ actor });
        const auto found    = balances.find({ actor, token });
        return found == balances.end() ? BigNumberFloat(0) : found->second;
    }
} // namespace

// A legacy token keeps its id when a contract imports its balances. The contract counts base
// units; the balances of the token stay in whole tokens, before and after the import, and the
// checks that decide whether the token is a contract token come from the DAG.
int main() {
    const auto original = std::filesystem::current_path();
    const auto home     = std::filesystem::temp_directory_path()
                      / ("extrachain-legacy-token-import-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    const auto start = [] {
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->process();
        node->dag()->set_mode(DagMode::Full);
        return node;
    };
    auto node = start();
    node->account_controller()->create_profile("legacy-token-import", ActorType::User, owner);
    auto* dag = node->dag();

    std::vector<ActorId> holders;
    for (int index = 0; index < 3; ++index) {
        Actor<KeyPrivate> holder;
        holder.create(ActorType::User);
        holders.push_back(holder.id());
    }
    const auto store = [&](int section, std::set<Transaction> transactions) {
        TEST_REQUIRE(
            DagAdmissionTestFixture::store_raw_section(*dag,
                                                       Section { .id           = SectionId(section),
                                                                 .transactions = std::move(transactions) }));
    };
    const auto store_tip = [&](int section) {
        store(section, {});
        DagAdmissionTestFixture::start_chain_at_genesis(*dag);
        dag->set_current_section(SectionId(section));
        dag->update_range(true);
    };
    // Rewards credit the sender. Four decimal places at most.
    store(2, { rocc_transaction(TransactionType::Reward, holders[0], holders[0], "15.4695", 2) });
    store(3, { rocc_transaction(TransactionType::Reward, holders[1], holders[1], "17.17", 3) });
    store(4, { rocc_transaction(TransactionType::Regular, holders[1], holders[2], "1.5", 4) });
    store_tip(60);
    TEST_REQUIRE(dag->cache().check_and_update_cache(SectionId(60)).result);
    TEST_REQUIRE_EQ(dag->cache().section(), SectionId(40));

    const auto legacy = [&] {
        return TokenManagerTestAccess::legacy_token(*node->token_manager(), Rocc);
    };
    TEST_REQUIRE(legacy().has_value());
    TEST_REQUIRE_EQ(legacy()->decimals, std::uint32_t(4));
    TEST_REQUIRE_EQ(legacy()->owner_id, ActorId(ChainConst::ROCC_OWNER_ID));

    // The index answers after a restart without the sections it covers.
    node->cleanUp();
    node.reset();
    node = start();
    dag  = node->dag();
    TEST_REQUIRE(DagAdmissionTestFixture::erase_hot_section(*dag, SectionId(2)));
    TEST_REQUIRE(legacy().has_value());
    TEST_REQUIRE_EQ(legacy()->decimals, std::uint32_t(4));

    // An index from before the cache pass kept it is rebuilt once from the history.
    store(2, { rocc_transaction(TransactionType::Reward, holders[0], holders[0], "15.4695", 2) });
    {
        DbConnector cache(ChainConst::BALANCE_CACHE);
        TEST_REQUIRE(cache.open());
        TEST_REQUIRE(cache.query("DELETE FROM legacy_token_meta"));
        TEST_REQUIRE(cache.query("DELETE FROM legacy_tokens"));
    }
    node->cleanUp();
    node.reset();
    node = start();
    dag  = node->dag();
    TEST_REQUIRE(legacy().has_value());
    TEST_REQUIRE_EQ(legacy()->decimals, std::uint32_t(4));

    // A plan freezes amounts finer than the target contract holds.
    Actor<KeyPrivate> target;
    target.create(ActorType::Service);
    LegacyTokenMigrationPlan plan {
        .legacy_token_id    = Rocc,
        .target_contract_id = target.id(),
        .owner_id           = ActorId(ChainConst::ROCC_OWNER_ID),
        .module_hash        = std::string(64, 'a'),
        .expected_supply    = "326395",
        .cutoff_section     = SectionId(200),
        .expires_section    = SectionId(400),
        .decimals           = 4,
    };
    Transaction link;
    link.set_type(TransactionType::TokenMigration);
    link.set_sender(plan.owner_id);
    link.set_receiver(target.id());
    link.set_token(Rocc);
    link.set_section(SectionId(61));
    link.set_amount(BigNumberFloat(0));
    link.set_meta(Json::serialize(plan));
    link.update_hash();
    store(61, { link });
    store_tip(80);
    auto* tokens = node->token_manager();
    TEST_REQUIRE(tokens->legacy_transaction_allowed(
        rocc_transaction(TransactionType::Regular, holders[0], holders[1], "0.0001", 70)));
    TEST_REQUIRE(!tokens->legacy_transaction_allowed(
        rocc_transaction(TransactionType::Regular, holders[0], holders[1], "0.00001", 70)));
    TEST_REQUIRE(!tokens->legacy_transaction_allowed(
        rocc_transaction(TransactionType::Regular, holders[0], holders[1], "0.0001", 201)));

    // The import keeps the token id; contract base units are booked as whole tokens. The
    // token moves to the contract with the last import part only.
    LegacyTokenMigrationData manifest {
        .plan_transaction_hash = link.hash(),
        .legacy_token_id       = Rocc.to_string(),
        .target_contract_id    = target.id().to_string(),
        .supply                = "326395",
        .decimals              = 4,
        .part                  = 1,
        .parts                 = 2,
    };
    auto first_manifest = manifest;
    first_manifest.part = 0;
    const auto deploy =
        contract_transaction(TransactionType::ContractDeploy, owner.id(), target.id(), "init", 1, {}, {}, 81);
    const auto first_part    = contract_transaction(TransactionType::ContractCall,
                                                 owner.id(),
                                                 target.id(),
                                                 "import_legacy",
                                                 2,
                                                    {},
                                                 first_manifest,
                                                 229);
    const auto imported      = contract_transaction(TransactionType::ContractCall,
                                               owner.id(),
                                               target.id(),
                                               "import_legacy",
                                               3,
                                                    {},
                                               manifest,
                                               230);
    const auto transfer      = contract_transaction(TransactionType::ContractCall,
                                               owner.id(),
                                               target.id(),
                                               "transfer",
                                               4,
                                                    { transfer_effect(target.id(), holders[0], holders[1], "5005") },
                                                    {},
                                               231);
    const auto before_first  = balance(*dag, holders[0], Rocc);
    const auto before_second = balance(*dag, holders[1], Rocc);
    TEST_REQUIRE_EQ(before_first, BigNumberFloat::create("15.4695").value());
    TEST_REQUIRE_EQ(before_second, BigNumberFloat::create("15.67").value());
    store(81, { deploy });
    store(229, { first_part });
    static_cast<void>(dag->cache().list_contracts());
    TEST_REQUIRE(!dag->cache().token_import(Rocc).has_value());
    store(230, { imported });
    store(231, { transfer });
    store_tip(240);
    TEST_REQUIRE_EQ(balance(*dag, holders[0], Rocc), BigNumberFloat::create("14.969").value());
    TEST_REQUIRE_EQ(balance(*dag, holders[1], Rocc), BigNumberFloat::create("16.1705").value());
    TEST_REQUIRE_EQ(balance(*dag, holders[0], target.id()), BigNumberFloat(0));

    // Contract-token checks read the DAG index: the import counts from the next section.
    static_cast<void>(dag->cache().list_contracts());
    const auto recorded = dag->cache().token_import(Rocc);
    TEST_REQUIRE(recorded.has_value());
    TEST_REQUIRE_EQ(recorded->contract_id, target.id());
    TEST_REQUIRE_EQ(recorded->section, SectionId(230));
    TEST_REQUIRE_EQ(recorded->decimals, std::uint32_t(4));
    TEST_REQUIRE(!tokens->is_contract_token(Rocc, SectionId(230)));
    TEST_REQUIRE(tokens->is_contract_token(Rocc, SectionId(231)));
    TEST_REQUIRE_EQ(tokens->token_contract(Rocc), std::optional<ActorId>(target.id()));
    TEST_REQUIRE(dag->cache().contract_import(target.id()).has_value());

    // After a restart the imports come from the cache database. The cache is past the
    // import, so the cache pass does not read it again, but it books the same balances.
    store_tip(280);
    TEST_REQUIRE(dag->cache().check_and_update_cache(SectionId(280)).result);
    TEST_REQUIRE(dag->cache().section() > SectionId(230));
    node->cleanUp();
    node.reset();
    node   = start();
    dag    = node->dag();
    tokens = node->token_manager();
    // A transfer is booked correctly before another request reads the imports.
    store(281,
          { contract_transaction(TransactionType::ContractCall,
                                 owner.id(),
                                 target.id(),
                                 "transfer",
                                 5,
                                 { transfer_effect(target.id(), holders[0], holders[1], "5") },
                                 {},
                                 281) });
    store_tip(320);
    TEST_REQUIRE(dag->cache().check_and_update_cache(SectionId(320)).result);
    TEST_REQUIRE_EQ(dag->cache().read_cached_balance(holders[0], Rocc),
                    BigNumberFloat::create("14.9685").value());
    TEST_REQUIRE_EQ(dag->cache().read_cached_balance(holders[1], Rocc), BigNumberFloat::create("16.171").value());
    TEST_REQUIRE_EQ(dag->cache().read_cached_balance(holders[0], target.id()), BigNumberFloat(0));
    TEST_REQUIRE(tokens->is_contract_token(Rocc));
    TEST_REQUIRE_EQ(balance(*dag, holders[0], Rocc), BigNumberFloat::create("14.9685").value());
    TEST_REQUIRE_EQ(balance(*dag, holders[1], Rocc), BigNumberFloat::create("16.171").value());

    // A legacy import request may carry every balance of the ledger limit; other requests
    // keep the pool limit.
    ContractTransactionData request {
        .kind             = "fungible-token",
        .language         = "assemblyscript",
        .method           = "import_legacy",
        .arguments_base64 = std::string(3 * 1024 * 1024, 'A'),
        .module_hash      = std::string(64, 'a'),
        .legacy_migration = manifest,
    };
    const auto import_request = Json::serialize(request);
    TEST_REQUIRE(ExtraChain::Consensus::contract_intent_request_metadata(import_request).has_value());
    TEST_REQUIRE_EQ(ExtraChain::Consensus::
                        maximum_request_metadata_bytes(ExtraChain::Consensus::IntentOperation::ContractCall,
                                                       import_request,
                                                       ExtraChain::Consensus::IntentPoolLimits {}
                                                           .maximum_metadata_bytes),
                    ExtraChain::Consensus::MaximumLegacyImportRequestBytes);
    request.method = "transfer";
    request.legacy_migration.reset();
    const auto call_request = Json::serialize(request);
    TEST_REQUIRE(!ExtraChain::Consensus::contract_intent_request_metadata(call_request).has_value());
    TEST_REQUIRE_EQ(ExtraChain::Consensus::
                        maximum_request_metadata_bytes(ExtraChain::Consensus::IntentOperation::ContractCall,
                                                       call_request,
                                                       ExtraChain::Consensus::IntentPoolLimits {}
                                                           .maximum_metadata_bytes),
                    ExtraChain::Consensus::IntentPoolLimits {}.maximum_metadata_bytes);

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
    std::puts("PASS");
}
