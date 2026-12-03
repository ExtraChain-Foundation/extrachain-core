#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include "chain/transaction.h"
#include "consensus/consensus_protocol.h"
#include "consensus/intent_store.h"
#include "contracts/contract_transaction.h"
#include "utils/serialization.h"
#include "consensus/light_client.h"
#include "consensus/validator_set.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"

namespace {
    using namespace ExtraChain::Consensus;

    Actor<KeyPrivate> make_actor(ActorType type = ActorType::Service) {
        Actor<KeyPrivate> actor;
        actor.create(type);
        return actor;
    }

    std::vector<KeyPrivate> make_keys(std::size_t count) {
        std::vector<KeyPrivate> result(count);
        for (auto& key : result) {
            key.generate_random();
        }
        return result;
    }

    std::vector<std::string> public_keys(const std::vector<KeyPrivate>& keys) {
        std::vector<std::string> result;
        result.reserve(keys.size());
        for (const auto& key : keys) {
            result.push_back(Utils::to_base64(key.public_key()));
        }
        return result;
    }
} // namespace

int main() {
    using namespace ExtraChain::Consensus;

    int        passed = 0;
    int        failed = 0;
    const auto check  = [&](const char* name, bool result) {
        std::printf("  [%s] %s\n", result ? "PASS" : "FAIL", name);
        result ? ++passed : ++failed;
    };

    auto network      = make_actor();
    auto sender       = make_actor(ActorType::User);
    auto receiver     = make_actor(ActorType::User);
    auto other_sender = make_actor(ActorType::User);

    const auto        cache_key       = Utils::to_base64(sender.key().public_key());
    const std::string cache_payload   = "immutable signature validation";
    const auto        cache_signature = sign_payload(sender.key(), cache_payload).value();
    check("valid payload signature primes repeated verification",
          verify_payload(cache_key, cache_payload, cache_signature)
              && verify_payload(cache_key, cache_payload, cache_signature));
    auto changed_signature    = cache_signature;
    changed_signature.front() = changed_signature.front() == 'A' ? 'B' : 'A';
    check("repeated verification rejects a changed signature",
          !verify_payload(cache_key, cache_payload, changed_signature));
    check("repeated verification rejects a changed payload",
          !verify_payload(cache_key, cache_payload + "changed", cache_signature));
    check("repeated verification rejects a different key",
          !verify_payload(Utils::to_base64(other_sender.key().public_key()), cache_payload, cache_signature));
    check("repeated verification rejects an empty payload", !verify_payload(cache_key, {}, cache_signature));
    bool cache_pressure_valid = true;
    for (std::size_t index = 0; index < 1025; ++index) {
        const auto payload   = "distinct signed payload " + std::to_string(index);
        const auto signature = sign_payload(sender.key(), payload);
        if (!signature.has_value() || !verify_payload(cache_key, payload, signature.value())) {
            cache_pressure_valid = false;
            break;
        }
    }
    check("verification remains correct after cache pressure",
          cache_pressure_valid && verify_payload(cache_key, cache_payload, cache_signature)
              && !verify_payload(cache_key, cache_payload, changed_signature));
    const std::string large_payload(4097, 'x');
    const auto        large_signature = sign_payload(sender.key(), large_payload).value();
    check("large signed payloads remain valid without caching",
          verify_payload(cache_key, large_payload, large_signature)
              && !verify_payload(cache_key, large_payload + "x", large_signature));

    TransactionIntentV2 first {
        .network_id           = network.id(),
        .sender               = sender.id(),
        .receiver             = receiver.id(),
        .amount               = "1.25",
        .operation            = IntentOperation::Transfer,
        .account_nonce        = 1,
        .valid_after_height   = 10,
        .expires_after_height = 30,
    };
    const auto signed_first = make_intent(first, "memo-one", sender);
    check("intent is signed without a DAG section", signed_first.has_value());
    IntentEnvelope first_envelope { .intent = signed_first.value(), .metadata = "memo-one" };
    const auto     sender_public_key = Utils::to_base64(sender.key().public_key());
    check("signed intent verifies", verify_intent(first_envelope, sender_public_key));
    const auto materialized = materialize_intent(first_envelope, 220, 14, { "previous-hash" });
    check("consensus assigns a stable intent to a DAG section", materialized.has_value());
    check("materialized intent keeps the user authorization",
          materialized.has_value() && materialized.value().section() == SectionId(220)
              && materialized.value().verify(sender.to_public()));
    const auto restored_intent =
        materialized.has_value()
            ? intent_from_transaction(materialized.value())
            : std::expected<IntentEnvelope, ConsensusError>(std::unexpected(ConsensusError::InvalidIntent));
    check("materialized intent can be recovered from historical DAG data",
          restored_intent.has_value()
              && hash_intent(restored_intent.value().intent) == hash_intent(first_envelope.intent));
    const auto carried_bytes = Utils::from_base64(materialized.value().consensus_intent().value());
    const auto carried       = MessagePack::deserialize<IntentEnvelope>(carried_bytes.value_or(""));
    check("materialized intent keeps its metadata once, in meta",
          carried.has_value() && carried.value().metadata.empty()
              && restored_intent.value().metadata == first_envelope.metadata
              && verify_materialized_intent(materialized.value(), sender_public_key));
    auto historical = materialized.value();
    historical.set_consensus_intent(Utils::to_base64(MessagePack::serialize(first_envelope)),
                                    materialized.value().signature());
    historical.update_hash();
    const auto historical_intent = intent_from_transaction(historical);
    check("a transaction with the metadata in both places still reads",
          historical_intent.has_value() && historical_intent.value().metadata == first_envelope.metadata
              && verify_materialized_intent(historical, sender_public_key));
    auto forged_meta = materialized.value();
    forged_meta.set_meta("changed");
    forged_meta.update_hash();
    check("meta outside the signed metadata hash is rejected",
          !verify_materialized_intent(forged_meta, sender_public_key));
    // An intent signed under the previous protocol: valid only for history finalized under it
    auto earlier_intent             = signed_first.value();
    earlier_intent.protocol_version = ProtocolVersion - 1;
    earlier_intent.signature        = sign_payload(sender.key(), intent_signing_payload(earlier_intent)).value();
    const auto earlier = materialize_intent(IntentEnvelope { .intent = earlier_intent, .metadata = "memo-one" },
                                            220,
                                            14,
                                            { "previous-hash" });
    check("an earlier protocol intent verifies only as finalized history",
          earlier.has_value() && !verify_materialized_intent(earlier.value(), sender_public_key)
              && verify_materialized_intent(earlier.value(), sender_public_key, true));
    auto relabeled             = earlier_intent;
    relabeled.protocol_version = ProtocolVersion - 2;
    const auto relabeled_tx    = materialize_intent(IntentEnvelope { .intent = relabeled, .metadata = "memo-one" },
                                                 220,
                                                 14,
                                                 { "previous-hash" });
    check("an intent cannot claim another earlier protocol than it signed",
          relabeled_tx.has_value() && !verify_materialized_intent(relabeled_tx.value(), sender_public_key, true));
    auto changed_materialization = materialized.value();
    changed_materialization.set_amount(BigNumberFloat("2"));
    changed_materialization.update_hash();
    check("materialized intent rejects changed operation data",
          !changed_materialization.verify(sender.to_public()));

    auto changed_metadata     = first_envelope;
    changed_metadata.metadata = "changed";
    check("changed intent metadata is rejected", !verify_intent(changed_metadata, sender_public_key));
    auto malformed_amount   = first;
    malformed_amount.amount = "1e6";
    check("non-decimal intent amount is rejected", !make_intent(malformed_amount, "memo", sender).has_value());
    malformed_amount.amount = "0";
    check("zero transfer intent is rejected", !make_intent(malformed_amount, "memo", sender).has_value());

    IntentPool pool;
    const auto first_hash = pool.submit(first_envelope, sender_public_key, 0, 10);
    check("valid intent enters the bounded pool", first_hash.has_value());
    check("duplicate intent is rejected", !pool.submit(first_envelope, sender_public_key, 0, 10).has_value());

    auto second                  = first;
    second.account_nonce         = 2;
    const auto     signed_second = make_intent(second, "memo-two", sender);
    IntentEnvelope second_envelope { .intent = signed_second.value(), .metadata = "memo-two" };
    check("future sequential nonce enters the pool",
          pool.submit(second_envelope, sender_public_key, 0, 10).has_value());

    check("local protocol work chooses a nonce after queued transfers",
          pool.next_nonce(sender.id(), 0).value() == 3 && pool.next_nonce(other_sender.id(), 0).value() == 1);
    auto gap_pool = pool;
    gap_pool.erase({ first_hash.value() });
    check("local protocol work fills an unused nonce before a future request",
          gap_pool.next_nonce(sender.id(), 0).value() == 1);
    IntentPool bounded_window({ .maximum_sender_intents = 2, .maximum_nonce_gap = 2 });
    check("last available nonce enters the admission window",
          bounded_window.submit(second_envelope, sender_public_key, 0, 10).has_value());
    const auto exhausted = bounded_window.next_nonce(sender.id(), 0, 1);
    check("certified work cannot extend the unfinalized admission window",
          !exhausted.has_value() && exhausted.error() == ConsensusError::PoolFull);
    const auto reopened = bounded_window.next_nonce(sender.id(), 1, 1);
    check("finality opens one new nonce slot", reopened.has_value() && reopened.value() == 3);
    auto third              = first;
    third.account_nonce     = reopened.value();
    const auto signed_third = make_intent(third, "memo-three", sender).value();
    check("reopened nonce passes the same admission bound",
          bounded_window.submit({ signed_third, "memo-three" }, sender_public_key, 1, 10).has_value());
    check("local protocol nonce allocation checks overflow",
          !pool.next_nonce(sender.id(), UINT64_MAX).has_value());
    {
        auto cancel                  = first;
        cancel.operation             = IntentOperation::Cancel;
        cancel.receiver              = sender.id();
        cancel.amount                = "0";
        cancel.expires_after_height  = 50;
        const auto     signed_cancel = make_intent(cancel, "", sender).value();
        IntentEnvelope envelope { signed_cancel, "" };
        check("canonical cancellation verifies", verify_intent(envelope, sender_public_key));
        auto pending                        = second_envelope;
        pending.intent.expires_after_height = 50;
        pending.intent                      = make_intent(pending.intent, pending.metadata, sender).value();
        IntentPool expired_pool;
        check("short-lived operation and later transfer enter the pool",
              expired_pool.submit(first_envelope, sender_public_key, 0, 10).has_value()
                  && expired_pool.submit(pending, sender_public_key, 0, 10).has_value());
        check("expired certified operation remains reserved",
              expired_pool.expired_uncommitted(31, { { sender.id(), 1 } }).empty());
        const auto expired = expired_pool.expired_uncommitted(31, { });
        check("only the expired uncertified operation leaves the pool", expired.size() == 1);
        expired_pool.erase(expired);
        check("expiration blocks later transfer until the nonce is filled",
              expired_pool.ready({ }, 31, 10, 1024 * 1024).empty()
                  && expired_pool.has_pending_after(sender.id(), 1));
        check("signed cancellation releases the later transfer",
              expired_pool.submit(envelope, sender_public_key, 0, 31).has_value()
                  && expired_pool.ready({ }, 31, 10, 1024 * 1024).size() == 2);
        const auto tx = materialize_intent(envelope, 620, 31, { }).value();
        check("cancellation preserves signed zero-asset authorization",
              tx.type() == TransactionType::IntentCancel && tx.amount() == 0 && tx.verify(sender.to_public()));
        for (int mutation = 0; mutation < 4; ++mutation) {
            auto invalid = envelope;
            if (mutation == 0)
                invalid.intent.receiver = receiver.id();
            if (mutation == 1)
                invalid.intent.token = network.id();
            if (mutation == 2)
                invalid.intent.amount = "1";
            if (mutation == 3)
                invalid.metadata = "payload";
            check("noncanonical cancellation cannot be constructed",
                  !make_intent(invalid.intent, invalid.metadata, sender).has_value());
            invalid.intent.metadata_hash = intent_metadata_hash(invalid.metadata);
            invalid.intent.signature = sign_payload(sender.key(), intent_signing_payload(invalid.intent)).value();
            check("valid signature does not authorize malformed cancellation",
                  !verify_intent(invalid, sender_public_key));
        }
    }
    auto proof_pool = pool;
    for (std::uint64_t nonce = 3; nonce <= 9; ++nonce) {
        auto proof              = first;
        proof.account_nonce     = nonce;
        proof.operation         = IntentOperation::StorageProof;
        proof.amount            = "0";
        const auto signed_proof = make_intent(proof, "proof", sender);
        check("queued dataset proof is admitted",
              signed_proof.has_value()
                  && proof_pool.submit({ signed_proof.value(), "proof" }, sender_public_key, 0, 10).has_value());
    }
    check("transfers and seven dataset proofs share one bounded batch",
          proof_pool.ready({ }, 10, 64, 1024 * 1024).size() == 9);

    auto delayed                 = first;
    delayed.sender               = other_sender.id();
    delayed.valid_after_height   = 20;
    delayed.expires_after_height = 40;
    const auto signed_delayed    = make_intent(delayed, "delayed", other_sender);
    IntentPool delayed_pool;
    check("future-valid intent enters the pool",
          delayed_pool
              .submit(IntentEnvelope { .intent = signed_delayed.value(), .metadata = "delayed" },
                      Utils::to_base64(other_sender.key().public_key()),
                      0,
                      10)
              .has_value());
    check("future-valid intent waits for its height", delayed_pool.ready({}, 19, 1, 1'024).empty());
    check("future-valid intent becomes ready", delayed_pool.ready({}, 20, 1, 1'024).size() == 1);

    auto gap              = first;
    gap.account_nonce     = 65;
    const auto signed_gap = make_intent(gap, "gap", sender);
    check("nonce outside the bounded window is rejected",
          !pool.submit(IntentEnvelope { .intent = signed_gap.value(), .metadata = "gap" },
                       sender_public_key,
                       0,
                       10)
               .has_value());

    const auto selected = pool.ready({}, 10, 10, 1024 * 1024);
    check("one batch selects consecutive transfers for a sender",
          selected.size() == 2 && selected.front().intent.account_nonce == 1
              && selected.back().intent.account_nonce == 2);
    const auto next_selected = pool.ready({ { sender.id(), 1 } }, 10, 10, 1024 * 1024);
    check("the next batch selects the next committed sender nonce",
          next_selected.size() == 1 && next_selected.front().intent.account_nonce == 2);

    auto contract_sender             = make_actor(ActorType::User);
    auto competing_sender            = make_actor(ActorType::User);
    auto contract_call               = first;
    contract_call.sender             = contract_sender.id();
    contract_call.amount             = "0";
    contract_call.operation          = IntentOperation::ContractCall;
    contract_call.account_nonce      = 1;
    ContractTransactionData call_input {
        .kind             = "counter",
        .language         = "rust",
        .method           = "add",
        .arguments_base64 = "AQ",
        .module_hash      = std::string(64, 'a'),
        .instructions     = 250'000,
    };
    const auto call_a                = Json::serialize(call_input);
    auto       competing_input       = call_input;
    competing_input.arguments_base64 = "Ag";
    const auto call_b                = Json::serialize(competing_input);
    const auto signed_contract_call  = make_intent(contract_call, call_a, contract_sender);
    auto       competing_call        = contract_call;
    competing_call.sender            = competing_sender.id();
    const auto signed_competing_call = make_intent(competing_call, call_b, competing_sender);
    IntentPool contract_pool;
    check("competing contract intents enter the pool",
          signed_contract_call.has_value() && signed_competing_call.has_value()
              && contract_pool
                     .submit(IntentEnvelope { .intent = signed_contract_call.value(), .metadata = call_a },
                             Utils::to_base64(contract_sender.key().public_key()),
                             0,
                             10)
                     .has_value()
              && contract_pool
                     .submit(IntentEnvelope { .intent = signed_competing_call.value(), .metadata = call_b },
                             Utils::to_base64(competing_sender.key().public_key()),
                             0,
                             10)
                     .has_value());
    check("one batch selects the contract requests of several senders",
          contract_pool.ready({}, 10, 10, 1024 * 1024).size() == 2);
    IntentPool busy_pool;
    bool       busy_accepted = true;
    for (std::uint64_t nonce = 1; nonce <= MaximumSenderContractRequests + 4; ++nonce) {
        auto next          = contract_call;
        next.account_nonce = nonce;
        const auto request = make_intent(next, call_a, contract_sender);
        busy_accepted      = busy_accepted && request.has_value()
                        && busy_pool
                               .submit(IntentEnvelope { .intent = request.value(), .metadata = call_a },
                                       Utils::to_base64(contract_sender.key().public_key()),
                                       0,
                                       10)
                               .has_value();
    }
    check("one sender has a bounded share of the contract requests",
          busy_accepted && busy_pool.ready({}, 10, 100, 1024 * 1024).size() == MaximumSenderContractRequests);

    const auto first_contract = contract_pool.ready({}, 10, 10, 1024 * 1024);
    const auto deferred_hash  = hash_intent(first_contract.front().intent);
    const auto other_contract = contract_pool.ready({}, 10, 10, 1024 * 1024, { deferred_hash });
    check("a contract with missing data does not block another sender",
          other_contract.size() == 1 && hash_intent(other_contract.front().intent) != deferred_hash);
    auto computed_call                    = call_input;
    computed_call.state_hash              = std::string(64, 'c');
    computed_call.effects_hash            = std::string(64, 'd');
    computed_call.effects_base64          = "computed-effects";
    computed_call.checkpoint              = true;
    computed_call.checkpoint_revision     = 2;
    computed_call.checkpoint_state_base64 = "computed-state";
    computed_call.requested_inputs        = call_input.verified_inputs;
    IntentEnvelope completed_call { .intent   = signed_contract_call.value(),
                                    .metadata = Json::serialize(computed_call) };
    check("committee results keep the signed request identity",
          verify_intent(completed_call, Utils::to_base64(contract_sender.key().public_key()))
              && hash_intent(completed_call.intent) == hash_intent(signed_contract_call.value()));
    auto changed_call              = completed_call;
    computed_call.arguments_base64 = "Aw";
    changed_call.metadata          = Json::serialize(computed_call);
    check("a committee cannot change signed contract arguments",
          !verify_intent(changed_call, Utils::to_base64(contract_sender.key().public_key())));
    computed_call.arguments_base64    = call_input.arguments_base64;
    computed_call.previous_state_hash = std::string(64, 'e');
    computed_call.revision            = 7;
    computed_call.sequence            = 3;
    changed_call.metadata             = Json::serialize(computed_call);
    check("a committee orders the call on the latest contract state",
          verify_intent(changed_call, Utils::to_base64(contract_sender.key().public_key())));
    const auto refuses = [&](const char* name, auto change) {
        auto changed = computed_call;
        change(changed);
        changed_call.metadata = Json::serialize(changed);
        check(name, !verify_intent(changed_call, Utils::to_base64(contract_sender.key().public_key())));
    };
    refuses("a committee cannot change the signed contract module", [](auto& changed) {
        changed.module_hash = std::string(64, 'f');
    });
    refuses("a committee cannot change the signed contract version", [](auto& changed) {
        ++changed.version;
    });
    refuses("a committee cannot change the signed instruction limit", [](auto& changed) {
        ++changed.instructions;
    });
    const auto pending_call_tx =
        materialize_intent(IntentEnvelope { .intent = signed_contract_call.value(), .metadata = call_a },
                           220,
                           14,
                           {});
    const auto completed_call_tx = materialize_intent(completed_call, 220, 14, {});
    auto       rejected_call_tx  = pending_call_tx.value();
    rejected_call_tx.set_type(TransactionType::ContractRejected);
    auto rejected_transfer_tx = materialize_intent(first_envelope, 220, 14, {}).value();
    rejected_transfer_tx.set_type(TransactionType::ContractRejected);
    check("only a contract request can become a rejection",
          verify_materialized_intent(rejected_call_tx, Utils::to_base64(contract_sender.key().public_key()))
              && !verify_materialized_intent(rejected_transfer_tx, sender_public_key));
    check("the DAG transaction hash binds the computed result",
          pending_call_tx.has_value() && completed_call_tx.has_value()
              && pending_call_tx.value().hash() != completed_call_tx.value().hash()
              && pending_call_tx.value().request_hash() == completed_call_tx.value().request_hash());

    auto transfer_before_call              = first;
    transfer_before_call.sender            = contract_sender.id();
    transfer_before_call.account_nonce     = 1;
    const auto signed_transfer_before_call = make_intent(transfer_before_call, "transfer-first", contract_sender);
    auto       call_after_transfer         = contract_call;
    call_after_transfer.account_nonce      = 2;
    const auto signed_call_after_transfer  = make_intent(call_after_transfer, call_a, contract_sender);
    IntentPool sender_barrier_pool;
    check("sender transfer and later contract intent enter the pool",
          signed_transfer_before_call.has_value() && signed_call_after_transfer.has_value()
              && sender_barrier_pool
                     .submit(IntentEnvelope { .intent   = signed_transfer_before_call.value(),
                                              .metadata = "transfer-first" },
                             Utils::to_base64(contract_sender.key().public_key()),
                             0,
                             10)
                     .has_value()
              && sender_barrier_pool
                     .submit(IntentEnvelope { .intent = signed_call_after_transfer.value(), .metadata = call_a },
                             Utils::to_base64(contract_sender.key().public_key()),
                             0,
                             10)
                     .has_value());
    const auto barrier_selected = sender_barrier_pool.ready({}, 10, 10, 1024 * 1024);
    check("a contract request follows an earlier transfer of its sender",
          barrier_selected.size() == 2 && barrier_selected.front().intent.account_nonce == 1
              && barrier_selected.back().intent.account_nonce == 2);
    auto migration_after_transfer          = transfer_before_call;
    migration_after_transfer.amount        = "0";
    migration_after_transfer.operation     = IntentOperation::TokenMigration;
    migration_after_transfer.account_nonce = 2;
    const auto signed_migration            = make_intent(migration_after_transfer, "plan", contract_sender);
    IntentPool migration_pool;
    check("sender transfer and later token migration enter the pool",
          signed_migration.has_value()
              && migration_pool
                     .submit(IntentEnvelope { .intent   = signed_transfer_before_call.value(),
                                              .metadata = "transfer-first" },
                             Utils::to_base64(contract_sender.key().public_key()),
                             0,
                             10)
                     .has_value()
              && migration_pool
                     .submit(IntentEnvelope { .intent = signed_migration.value(), .metadata = "plan" },
                             Utils::to_base64(contract_sender.key().public_key()),
                             0,
                             10)
                     .has_value());
    const auto migration_barrier = migration_pool.ready({}, 10, 10, 1024 * 1024);
    check("a token migration is a sender batch barrier",
          migration_barrier.size() == 1 && migration_barrier.front().intent.account_nonce == 1);

    auto large              = first;
    large.sender            = other_sender.id();
    large.account_nonce     = 1;
    const auto signed_large = make_intent(large, std::string(4'096, 'x'), other_sender);
    IntentPool size_limited_pool;
    check("large intent enters the pool",
          size_limited_pool
              .submit(IntentEnvelope { .intent = signed_large.value(), .metadata = std::string(4'096, 'x') },
                      Utils::to_base64(other_sender.key().public_key()),
                      0,
                      10)
              .has_value());
    check("small intent enters a pool with a large intent",
          size_limited_pool.submit(first_envelope, sender_public_key, 0, 10).has_value());
    const auto size_limited = size_limited_pool.ready({}, 10, 2, 1'024);
    check("an oversized head does not block another sender",
          size_limited.size() == 1 && size_limited.front().intent.sender == sender.id());
    pool.erase({ first_hash.value() });
    check("finalized intent leaves the pool", pool.size() == 1);
    check("expired intent leaves the pool", pool.expire(31).size() == 1 && pool.size() == 0);

    const auto store_root =
        std::filesystem::temp_directory_path() / ("extrachain-intent-store-" + Utils::generate_random_hex(8));
    const auto store_path = store_root / "intents.sqlite";
    {
        IntentStore contract_store(store_root / "contracts.sqlite");
        check("contract request store opens", contract_store.open().has_value());
        const IntentEnvelope input { .intent = signed_contract_call.value(), .metadata = call_a };
        check("contract store accepts input and result as the same request",
              contract_store.put(input).has_value() && contract_store.put(completed_call).has_value());
        const auto pending = contract_store.load_pending();
        check("contract store recovers only signed inputs",
              pending.has_value() && pending.value().size() == 1 && pending.value().front().metadata == call_a);
        const IntentReceipt receipt { .intent_hash      = hash_intent(input.intent),
                                      .status           = IntentStatus::Finalized,
                                      .consensus_height = 14,
                                      .dag_section      = 220 };
        check("contract result finalizes its persisted input request",
              contract_store
                  .commit_finalized({ { completed_call, receipt } }, AppliedCheckpoint { 14, "contract-14" })
                  .has_value());
    }
    {
        IntentStore store(store_path);
        check("intent store opens with a durable WAL", store.open().has_value());
        check("intent store persists an accepted intent", store.put(first_envelope).has_value());
        check("intent store treats an identical write as idempotent", store.put(first_envelope).has_value());
        check("intent store persists the next sender nonce", store.put(second_envelope).has_value());
        const auto accepted = store.receipt(first_hash.value());
        check("intent and accepted receipt are one durable operation",
              accepted.has_value() && accepted.value().has_value()
                  && accepted.value().value().status == IntentStatus::Accepted);
        const auto pending = store.load_pending();
        check("intent store reloads the pending envelope",
              pending.has_value() && pending.value().size() == 2
                  && hash_intent(pending.value().front().intent) == first_hash.value());
    }
    {
        IntentStore restarted(store_path);
        check("intent store reopens after restart", restarted.open().has_value());
        const auto receipt = restarted.receipt(first_hash.value());
        check("intent receipt survives restart",
              receipt.has_value() && receipt.value().has_value()
                  && receipt.value().value().status == IntentStatus::Accepted);
        IntentReceipt finalized_receipt {
            .intent_hash      = first_hash.value(),
            .status           = IntentStatus::Finalized,
            .consensus_height = 14,
            .dag_section      = 280,
            .position         = 0,
        };
        auto invalid_second_receipt        = finalized_receipt;
        invalid_second_receipt.intent_hash = "wrong-hash";
        invalid_second_receipt.position    = 1;
        const AppliedCheckpoint rollback_checkpoint {
            .height      = 13,
            .header_hash = "rolled-back-header-13",
        };
        check("failed batch finalization rolls back every intent",
              !restarted
                   .commit_finalized({ { first_envelope, finalized_receipt },
                                       { second_envelope, invalid_second_receipt } },
                                     rollback_checkpoint)
                   .has_value());
        const auto after_rollback        = restarted.load_pending();
        const auto nonces_after_rollback = restarted.load_committed_nonces();
        check("failed finalization keeps pending data and nonce",
              after_rollback.has_value() && after_rollback.value().size() == 2 && nonces_after_rollback.has_value()
                  && nonces_after_rollback.value().empty());
        const auto checkpoint_after_rollback = restarted.load_applied_checkpoint();
        check("failed finalization rolls back its application checkpoint",
              checkpoint_after_rollback.has_value() && !checkpoint_after_rollback.value().has_value());
        const AppliedCheckpoint applied_checkpoint {
            .height      = 14,
            .header_hash = "finalized-header-14",
        };
        check("intent, nonce, and application checkpoint commit atomically",
              restarted.commit_finalized({ { first_envelope, finalized_receipt } }, applied_checkpoint)
                  .has_value());
        const auto stored_checkpoint = restarted.load_applied_checkpoint();
        check("application checkpoint survives its commit",
              stored_checkpoint.has_value() && stored_checkpoint.value() == applied_checkpoint);
        check("exact finalization and checkpoint replay is idempotent",
              restarted.commit_finalized({ { first_envelope, finalized_receipt } }, applied_checkpoint)
                  .has_value());
        const auto empty_checkpoint_hash =
            restarted.commit_finalized({}, AppliedCheckpoint { .height = 15, .header_hash = "" });
        check("empty application checkpoint hash is rejected",
              !empty_checkpoint_hash.has_value() && empty_checkpoint_hash.error() == ConsensusError::InvalidRoot);
        const auto excessive_checkpoint_height =
            restarted.commit_finalized({},
                                       AppliedCheckpoint {
                                           .height      = std::numeric_limits<std::uint64_t>::max(),
                                           .header_hash = "oversized-height",
                                       });
        check("application checkpoint outside SQLite integer range is rejected",
              !excessive_checkpoint_height.has_value()
                  && excessive_checkpoint_height.error() == ConsensusError::InvalidHeight);
        check("conflicting application checkpoint is rejected",
              !restarted
                   .commit_finalized({ { first_envelope, finalized_receipt } },
                                     AppliedCheckpoint {
                                         .height      = 14,
                                         .header_hash = "conflicting-header-14",
                                     })
                   .has_value());
        const AppliedCheckpoint empty_checkpoint {
            .height      = 15,
            .header_hash = "empty-header-15",
        };
        check("empty finalized batch advances the application checkpoint",
              restarted.commit_finalized({}, empty_checkpoint).has_value());
        const auto checkpoint_after_empty_batch = restarted.load_applied_checkpoint();
        check("empty finalized batch persists its application checkpoint",
              checkpoint_after_empty_batch.has_value()
                  && checkpoint_after_empty_batch.value() == empty_checkpoint);
        check("application checkpoint gap is rejected",
              !restarted
                   .commit_finalized({ { first_envelope, finalized_receipt } },
                                     AppliedCheckpoint {
                                         .height      = 17,
                                         .header_hash = "finalized-header-17",
                                     })
                   .has_value());
        check("expired pending intent closes atomically",
              restarted.expire({ hash_intent(second_envelope.intent) }).has_value());
        const auto pending = restarted.load_pending();
        check("finalized intent does not return after restart", pending.has_value() && pending.value().empty());
        const auto nonces = restarted.load_committed_nonces();
        check("committed nonce survives restart",
              nonces.has_value() && nonces.value().contains(sender.id()) && nonces.value().at(sender.id()) == 1);
        const auto finalized = restarted.receipt(first_hash.value());
        check("finalized receipt replaces the accepted receipt",
              finalized.has_value() && finalized.value().has_value()
                  && finalized.value().value().status == IntentStatus::Finalized);
        const IntentEnvelope rejected_envelope {
            .intent   = signed_delayed.value(),
            .metadata = "delayed",
        };
        const auto rejected_hash = hash_intent(rejected_envelope.intent);
        check("intent store persists an intent before rejection", restarted.put(rejected_envelope).has_value());
        check("mixed valid and terminal rejection rolls back atomically",
              !restarted.reject({ rejected_hash, first_hash.value() }, ConsensusError::InvalidIntent).has_value());
        const auto accepted_after_rollback = restarted.receipt(rejected_hash);
        check("failed rejection keeps the accepted receipt",
              accepted_after_rollback.has_value() && accepted_after_rollback.value().has_value()
                  && accepted_after_rollback.value().value().status == IntentStatus::Accepted);
        check("intent rejection closes pending storage atomically",
              restarted.reject({ rejected_hash }, ConsensusError::InvalidIntent).has_value());
        check("exact intent rejection replay is idempotent",
              restarted.reject({ rejected_hash }, ConsensusError::InvalidIntent).has_value());
        const auto terminal_replay = restarted.put(rejected_envelope);
        check("terminal intent cannot return to pending storage",
              !terminal_replay.has_value() && terminal_replay.error() == ConsensusError::DuplicateIntent);
        check("rejection cannot replace a finalized receipt",
              !restarted.reject({ first_hash.value() }, ConsensusError::InvalidIntent).has_value());
        const auto finalized_after_rejection = restarted.receipt(first_hash.value());
        check("finalized receipt survives a rejected overwrite attempt",
              finalized_after_rejection.has_value() && finalized_after_rejection.value().has_value()
                  && finalized_after_rejection.value().value().status == IntentStatus::Finalized);
    }
    {
        IntentStore restarted(store_path);
        check("intent store reopens after rejection", restarted.open().has_value());
        const auto applied_checkpoint = restarted.load_applied_checkpoint();
        check("application checkpoint survives restart",
              applied_checkpoint.has_value() && applied_checkpoint.value().has_value()
                  && applied_checkpoint.value().value().height == 15
                  && applied_checkpoint.value().value().header_hash == "empty-header-15");
        const auto rejected_hash = hash_intent(signed_delayed.value());
        const auto rejected      = restarted.receipt(rejected_hash);
        check("rejected receipt survives restart",
              rejected.has_value() && rejected.value().has_value()
                  && rejected.value().value().status == IntentStatus::Rejected
                  && rejected.value().value().error == ConsensusError::InvalidIntent);
        const auto pending = restarted.load_pending();
        check("rejected intent does not return after restart", pending.has_value() && pending.value().empty());
        const IntentEnvelope rejected_envelope {
            .intent   = signed_delayed.value(),
            .metadata = "delayed",
        };
        const auto terminal_replay = restarted.put(rejected_envelope);
        check("rejected intent cannot be resubmitted after restart",
              !terminal_replay.has_value() && terminal_replay.error() == ConsensusError::DuplicateIntent);
        // A client that starts its full DAG again replays the finalized state from the activation
        check("finalized state resets", restarted.reset_finalized_state().has_value());
        const auto nonces_after_reset     = restarted.load_committed_nonces();
        const auto checkpoint_after_reset = restarted.load_applied_checkpoint();
        const auto receipt_after_reset    = restarted.receipt(rejected_hash);
        check("a reset drops the committed nonces and the applied checkpoint but keeps receipts",
              nonces_after_reset.has_value() && nonces_after_reset.value().empty()
                  && checkpoint_after_reset.has_value() && !checkpoint_after_reset.value().has_value()
                  && receipt_after_reset.has_value() && receipt_after_reset.value().has_value());
    }
    {
        IntentStore historical(store_root / "historical.sqlite");
        check("historical receipt store opens", historical.open().has_value());
        check("a locally expired request is recorded",
              historical.put(first_envelope).has_value()
                  && historical.expire({ hash_intent(first_envelope.intent) }).has_value());
        auto alternative      = first;
        alternative.operation = IntentOperation::Cancel;
        alternative.receiver  = sender.id();
        alternative.amount    = "0";
        const IntentEnvelope cancel { make_intent(alternative, "", sender).value(), "" };
        check("a local cancellation can reserve the expired nonce", historical.put(cancel).has_value());
        const IntentReceipt receipt { .intent_hash      = hash_intent(first_envelope.intent),
                                      .status           = IntentStatus::Finalized,
                                      .consensus_height = 14,
                                      .dag_section      = 280 };
        check("canonical finality replaces local expiry and a competing cancellation",
              historical
                  .commit_finalized({ { first_envelope, receipt } }, AppliedCheckpoint { 14, "certified-14" })
                  .has_value());
        check("the canonical receipt is durable",
              MessagePack::serialize(historical.receipt(receipt.intent_hash).value().value())
                  == MessagePack::serialize(receipt));
        const auto cancelled = historical.receipt(hash_intent(cancel.intent)).value().value();
        check("the losing local cancellation is rejected",
              cancelled.status == IntentStatus::Rejected && cancelled.error == ConsensusError::InvalidNonce
                  && historical.load_pending().value().empty());
        auto unseen_receipt             = receipt;
        unseen_receipt.intent_hash      = hash_intent(second_envelope.intent);
        unseen_receipt.consensus_height = 15;
        unseen_receipt.dag_section      = 300;
        check("canonical finality accepts an intent absent from the local pool",
              historical
                  .commit_finalized({ { second_envelope, unseen_receipt } },
                                    AppliedCheckpoint { 15, "certified-15" })
                  .has_value());
        check("historical canonical replay is idempotent",
              historical
                  .commit_finalized({ { second_envelope, unseen_receipt } },
                                    AppliedCheckpoint { 15, "certified-15" })
                  .has_value());
        IntentPool losers;
        check("local competing pool entry is accepted",
              losers.submit(cancel, sender_public_key, 0, 10).has_value());
        losers.discard_committed({ { sender.id(), 1 } });
        check("canonical nonce advancement removes a losing local pool entry", losers.size() == 0);
    }
    std::filesystem::remove_all(store_root);

    const std::vector<std::string> leaves { "tx-a", "tx-b", "tx-c", "tx-d", "tx-e" };
    const auto                     root  = merkle_root(leaves);
    const auto                     proof = make_merkle_proof(leaves, 2);
    check("Merkle proof is built", proof.has_value());
    check("Merkle proof verifies", verify_merkle_proof(leaves[2], proof.value(), root));
    check("Merkle proof rejects changed data", !verify_merkle_proof("tx-x", proof.value(), root));
    auto changed_proof                = proof.value();
    changed_proof.siblings.front()[0] = changed_proof.siblings.front()[0] == '0' ? '1' : '0';
    check("Merkle proof rejects a changed branch", !verify_merkle_proof(leaves[2], changed_proof, root));

    auto       governance_keys   = make_keys(5);
    const auto governance_policy = make_multisig_policy(network.id(), 3, public_keys(governance_keys));
    check("governance policy accepts three of five", governance_policy.has_value());
    auto changed_policy      = governance_policy.value();
    changed_policy.threshold = 2;
    check("changed governance policy hash is rejected", !verify_multisig_policy(changed_policy));
    const auto authorization = authorize_action(governance_policy.value(),
                                                7,
                                                "validator-set-change",
                                                { governance_keys[0], governance_keys[1], governance_keys[2] });
    check("three governance keys authorize an action", authorization.has_value());
    check("governance authorization verifies",
          verify_authorization(governance_policy.value(), authorization.value(), 7));
    check("old governance sequence is rejected",
          !verify_authorization(governance_policy.value(), authorization.value(), 8));
    const auto unsigned_authorization =
        make_authorization(governance_policy.value(), 8, "offline-validator-set-change");
    const auto first_share =
        sign_authorization(governance_policy.value(), unsigned_authorization.value(), governance_keys[0]);
    const auto second_share =
        sign_authorization(governance_policy.value(), unsigned_authorization.value(), governance_keys[1]);
    const auto third_share =
        sign_authorization(governance_policy.value(), unsigned_authorization.value(), governance_keys[2]);
    check("operators create independent authorization shares",
          first_share.has_value() && second_share.has_value() && third_share.has_value());
    const auto assembled_authorization =
        assemble_authorization(governance_policy.value(),
                               unsigned_authorization.value(),
                               { third_share.value(), first_share.value(), second_share.value() });
    check("independent authorization shares assemble in canonical order",
          assembled_authorization.has_value()
              && verify_authorization(governance_policy.value(), assembled_authorization.value(), 8)
              && assembled_authorization.value().signatures[0].signer_index
                     < assembled_authorization.value().signatures[1].signer_index);
    check("an incomplete offline authorization is rejected",
          !assemble_authorization(governance_policy.value(),
                                  unsigned_authorization.value(),
                                  { first_share.value(), second_share.value() })
               .has_value());
    auto outsider_key = KeyPrivate {};
    outsider_key.generate_random();
    check("a key outside the policy cannot sign an authorization",
          !sign_authorization(governance_policy.value(), unsigned_authorization.value(), outsider_key)
               .has_value());
    check("two governance keys cannot authorize an action",
          !authorize_action(governance_policy.value(),
                            8,
                            "insufficient",
                            { governance_keys[0], governance_keys[1] })
               .has_value());

    ActivationManifestV1 activation {
        .network_id             = network.id(),
        .activation_height      = 2'000,
        .activation_dag_section = 4'000,
        .validator_set_hash     = "activation-set",
    };
    const auto activation_authorization =
        authorize_action(governance_policy.value(),
                         9,
                         activation_action_hash(activation),
                         { governance_keys[0], governance_keys[1], governance_keys[2] });
    activation.authorization = activation_authorization.value();
    check("future aligned Shadow activation verifies",
          verify_activation_manifest(activation, governance_policy.value(), 1'500, 9));
    auto mining_activation          = activation;
    mining_activation.mining_policy = MiningEmissionPolicy { 201, { { 10, 7 }, { 10, 3 } } };
    check("adding an unsigned mining policy invalidates activation",
          !verify_activation_manifest(mining_activation, governance_policy.value(), 1'500, 9));
    const auto sign_mining_activation = [&] {
        mining_activation.authorization =
            authorize_action(governance_policy.value(),
                             9,
                             activation_action_hash(mining_activation),
                             { governance_keys[0], governance_keys[1], governance_keys[2] })
                .value();
    };
    sign_mining_activation();
    check("signed mining policy verifies",
          verify_activation_manifest(mining_activation, governance_policy.value(), 1'500, 9));
    mining_activation.mining_policy.value().segments.front().units_per_epoch += 1;
    check("a changed emission rate invalidates activation",
          !verify_activation_manifest(mining_activation, governance_policy.value(), 1'500, 9));
    mining_activation.mining_policy.value().segments.front().units_per_epoch -= 1;
    mining_activation.mining_policy.value().epoch_ms = 0;
    sign_mining_activation();
    check("even signed mining needs epochs of some block time",
          !verify_activation_manifest(mining_activation, governance_policy.value(), 1'500, 9));
    mining_activation.mining_policy.value().epoch_ms                         = DefaultMiningEpochMs;
    mining_activation.mining_policy.value().segments.front().units_per_epoch = MaximumMiningEmissionUnits;
    sign_mining_activation();
    check("even signed mining cannot exceed the total cap",
          !verify_activation_manifest(mining_activation, governance_policy.value(), 1'500, 9));
    const auto weak_governance_policy = make_multisig_policy(network.id(), 2, public_keys(governance_keys));
    check("activation rejects a policy weaker than three of five",
          !verify_activation_manifest(activation, weak_governance_policy.value(), 1'500, 9));
    activation.activation_dag_section = 4'001;
    check("unaligned Shadow activation is rejected",
          !verify_activation_manifest(activation, governance_policy.value(), 1'500, 9));

    EpochChangeV1 change {
        .network_id                 = network.id(),
        .current_epoch              = 4,
        .activation_epoch           = 6,
        .activation_height          = 1'000,
        .current_validator_set_hash = "current-set",
        .next_validator_set_hash    = "next-set",
        .registry_document_hash     = "exdfs-registry",
    };
    std::vector<Actor<KeyPrivate>> operators;
    std::vector<KeyPrivate>        consensus_keys;
    for (std::size_t index = 0; index < 7; ++index) {
        operators.push_back(make_actor());
        KeyPrivate key;
        key.generate_random();
        consensus_keys.push_back(key);
        change.operators.push_back(OperatorAttestation {
            .operator_id_hash     = Utils::calculate_hash("operator-" + std::to_string(index)),
            .actor_id             = operators.back().id(),
            .node_identifier      = "node-" + std::to_string(index),
            .consensus_public_key = Utils::to_base64(consensus_keys.back().public_key()),
            .document_hash        = Utils::calculate_hash("attestation-" + std::to_string(index)),
        });
    }
    const auto change_authorization =
        authorize_action(governance_policy.value(),
                         8,
                         epoch_change_action_hash(change),
                         { governance_keys[0], governance_keys[1], governance_keys[2] });
    change.authorization = change_authorization.value();
    check("two-step epoch change verifies", verify_epoch_change(change, governance_policy.value(), 900, 8));
    auto duplicate_operator                          = change;
    duplicate_operator.operators[1].operator_id_hash = duplicate_operator.operators[0].operator_id_hash;
    duplicate_operator.authorization.action_hash     = epoch_change_action_hash(duplicate_operator);
    check("duplicate operator identity is rejected",
          !verify_epoch_change(duplicate_operator, governance_policy.value(), 900, 8));

    ValidatorSet governed_set {
        .network_id = network.id(),
        .epoch      = 6,
    };
    for (std::size_t index = 0; index < operators.size(); ++index) {
        const auto record = make_validator_record(network.id(),
                                                  6,
                                                  operators[index],
                                                  consensus_keys[index],
                                                  "node-" + std::to_string(index),
                                                  0);
        governed_set.validators.push_back(record.value());
    }
    const auto governed_action =
        governed_validator_set_action_hash(governed_set, change.registry_document_hash, change.operators);
    const auto governed_authorization =
        authorize_action(governance_policy.value(),
                         10,
                         governed_action,
                         { governance_keys[0], governance_keys[1], governance_keys[2] });
    const auto governed_view = ValidatorSetView::create_governed(governed_set,
                                                                 change.registry_document_hash,
                                                                 change.operators,
                                                                 governance_policy.value(),
                                                                 governed_authorization.value(),
                                                                 10);
    check("multisig creates a governed validator set without a network-actor signature",
          governed_view.has_value() && governed_view.value().active().size() == 7);
    check("governed validator set rejects a repeated authorization sequence",
          !ValidatorSetView::create_governed(governed_set,
                                             change.registry_document_hash,
                                             change.operators,
                                             governance_policy.value(),
                                             governed_authorization.value(),
                                             11)
               .has_value());

    auto transition_change                    = change;
    transition_change.next_validator_set_hash = hash_validator_set(governed_set);
    transition_change.authorization =
        authorize_action(governance_policy.value(),
                         11,
                         epoch_change_action_hash(transition_change),
                         { governance_keys[0], governance_keys[1], governance_keys[2] })
            .value();
    const auto transitioned_view = ValidatorSetView::create_epoch_transition(governed_set,
                                                                             transition_change,
                                                                             governance_policy.value(),
                                                                             900,
                                                                             11);
    check("finalized epoch data creates the next seven-validator view",
          transitioned_view.has_value() && transitioned_view.value().document().epoch == 6);

    auto       recovery_keys   = make_keys(5);
    const auto recovery_policy = make_multisig_policy(network.id(), 4, public_keys(recovery_keys));
    const auto make_epoch_set  = [&](std::uint64_t epoch) {
        std::vector<ValidatorRecord> records;
        for (std::size_t index = 0; index < operators.size(); ++index) {
            records.push_back(make_validator_record(network.id(),
                                                    epoch,
                                                    operators[index],
                                                    consensus_keys[index],
                                                    "node-" + std::to_string(index),
                                                    0)
                                  .value());
        }
        return make_validator_set(network.id(), epoch, std::move(records), network).value();
    };
    const auto current_set  = make_epoch_set(4);
    auto       recovery_set = make_epoch_set(5);
    recovery_set.governance_public_key.clear();
    recovery_set.governance_signature.clear();
    TrustAnchorV1 anchor {
        .network_id         = network.id(),
        .initial_validators = current_set,
        .governance_policy  = governance_policy.value(),
        .recovery_policy    = recovery_policy.value(),
    };
    anchor.authorization = authorize_action(governance_policy.value(),
                                            1,
                                            trust_anchor_action_hash(anchor),
                                            { governance_keys[0], governance_keys[1], governance_keys[2] })
                               .value();
    check("signed trust anchor verifies", verify_trust_anchor(anchor));

    RecoveryDocumentV2 recovery_v2 {
        .network_id                 = network.id(),
        .recovery_sequence          = 1,
        .current_epoch              = 4,
        .activation_epoch           = 5,
        .finalized_height           = 700,
        .finalized_header_hash      = "header-700",
        .finalized_state_commitment = "state-700",
        .current_validator_set_hash = hash_validator_set(current_set),
        .next_validator_set_hash    = hash_validator_set(recovery_set),
        .registry_document_hash     = "recovery-registry-v2",
        .operators                  = change.operators,
        .signed_at_ms               = 1'000,
        .activate_after_ms          = 1'000 + MinimumRecoveryDelayMillis,
    };
    recovery_v2.authorization =
        authorize_action(recovery_policy.value(),
                         1,
                         recovery_action_hash(recovery_v2),
                         { recovery_keys[0], recovery_keys[1], recovery_keys[2], recovery_keys[3] })
            .value();
    check("recovery v2 binds the exact finalized state and both validator sets",
          verify_recovery_document(recovery_v2,
                                   recovery_policy.value(),
                                   current_set,
                                   recovery_set,
                                   1,
                                   700,
                                   "header-700",
                                   "state-700"));
    check("recovery v2 rejects another state commitment",
          !verify_recovery_document(recovery_v2,
                                    recovery_policy.value(),
                                    current_set,
                                    recovery_set,
                                    1,
                                    700,
                                    "header-700",
                                    "state-699"));
    check("three of five keys cannot authorize recovery",
          !authorize_action(recovery_policy.value(),
                            2,
                            recovery_action_hash(recovery_v2),
                            { recovery_keys[0], recovery_keys[1], recovery_keys[2] })
               .has_value());
    auto short_recovery_delay              = recovery_v2;
    short_recovery_delay.recovery_sequence = 2;
    short_recovery_delay.activate_after_ms = short_recovery_delay.signed_at_ms + MinimumRecoveryDelayMillis - 1;
    short_recovery_delay.authorization =
        authorize_action(recovery_policy.value(),
                         2,
                         recovery_action_hash(short_recovery_delay),
                         { recovery_keys[0], recovery_keys[1], recovery_keys[2], recovery_keys[3] })
            .value();
    check("recovery v2 rejects a delay shorter than 24 hours",
          !verify_recovery_document(short_recovery_delay,
                                    recovery_policy.value(),
                                    current_set,
                                    recovery_set,
                                    2,
                                    700,
                                    "header-700",
                                    "state-700"));
    auto duplicate_recovery_operator              = recovery_v2;
    duplicate_recovery_operator.recovery_sequence = 2;
    duplicate_recovery_operator.operators[1].operator_id_hash =
        duplicate_recovery_operator.operators[0].operator_id_hash;
    duplicate_recovery_operator.authorization =
        authorize_action(recovery_policy.value(),
                         2,
                         recovery_action_hash(duplicate_recovery_operator),
                         { recovery_keys[0], recovery_keys[1], recovery_keys[2], recovery_keys[3] })
            .value();
    check("recovery v2 rejects a repeated operator identity",
          !verify_recovery_document(duplicate_recovery_operator,
                                    recovery_policy.value(),
                                    current_set,
                                    recovery_set,
                                    2,
                                    700,
                                    "header-700",
                                    "state-700"));

    EpochBootstrapV1 recovery_bootstrap {
        .network_id                = network.id(),
        .previous_epoch            = 4,
        .epoch                     = 5,
        .activation_height         = 701,
        .previous_finalized_height = 700,
        .first_dag_section         = 14'001,
        .previous_section_root     = "section-700",
        .previous_state_commitment = "state-700",
        .previous_header_hash      = "header-700",
        .epoch_change_hash         = recovery_action_hash(recovery_v2),
        .validator_set_hash        = hash_validator_set(recovery_set),
    };
    EpochStartV1 recovery_start {
        .kind       = EpochStartKind::Recovery,
        .validators = recovery_set,
        .bootstrap  = recovery_bootstrap,
        .recovery   = recovery_v2,
    };
    auto light = LightClientVerifier::bootstrap(anchor);
    check("light client starts from the governed trust anchor", light.has_value());
    BootstrapHistoryPageV1 recovery_page {
        .network_id        = network.id(),
        .trust_anchor_hash = hash_trust_anchor(anchor),
        .after_epoch       = 4,
        .entries           = { recovery_start },
    };
    auto partial_light                     = LightClientVerifier::bootstrap(anchor);
    auto invalid_start                     = recovery_start;
    invalid_start.bootstrap.previous_epoch = 4;
    auto invalid_page                      = recovery_page;
    invalid_page.entries                   = { recovery_start, invalid_start };
    check("invalid history page does not apply a valid prefix",
          partial_light.has_value() && !partial_light.value().apply_history_page(invalid_page).has_value()
              && partial_light.value().active_validators().document().epoch == 4
              && partial_light.value().snapshot().epoch_history.empty());
    auto changed_start                           = recovery_start;
    changed_start.bootstrap.previous_header_hash = "another-header";
    auto changed_page                            = recovery_page;
    changed_page.entries                         = { changed_start };
    check("light client rejects a recovery that starts from another block",
          !partial_light.value().apply_history_page(changed_page).has_value());
    check("light client applies the signed recovery history",
          light.has_value() && light.value().apply_history_page(recovery_page).has_value());
    check("one peer cannot declare the bootstrap current",
          light.has_value()
              && !light.value().confirm_freshness({ { "peer-a", 5, 700, "header-700" } }).has_value());
    check("two matching results from three distinct peers confirm freshness",
          light.has_value()
              && light.value()
                     .confirm_freshness({ { "peer-a", 5, 700, "header-700" },
                                          { "peer-b", 5, 700, "header-700" },
                                          { "peer-c", 5, 699, "header-699" } })
                     .has_value()
              && light.value().freshness() == BootstrapFreshness::Confirmed);
    const auto light_state_path = std::filesystem::temp_directory_path()
                                  / ("shadow-light-bootstrap-" + Utils::generate_random_hex(8) + ".msgpack");
    const auto light_saved  = light.value().save(light_state_path);
    const auto light_loaded = LightClientVerifier::load(light_state_path);
    check("saved light state replays its history from the trust anchor",
          light_saved.has_value() && light_loaded.has_value()
              && light_loaded.value().active_validators().document().epoch == 5
              && light_loaded.value().freshness() == BootstrapFreshness::Unknown);
    auto incomplete_light_state = light.value().snapshot();
    incomplete_light_state.epoch_history.clear();
    check("light state cannot skip the signed epoch history",
          !LightClientVerifier::restore(std::move(incomplete_light_state)).has_value());
    std::filesystem::remove(light_state_path);

    StateCommitmentV2 commitment {
        .network_id                = network.id(),
        .epoch                     = 4,
        .height                    = 700,
        .previous_state_commitment = "previous",
        .section_root              = "sections",
        .account_state_root        = "accounts",
        .contract_state_root       = "contracts",
        .token_registry_root       = "tokens",
        .validator_set_hash        = "validators",
    };
    const auto commitment_hash    = hash_state_commitment(commitment);
    commitment.account_state_root = "changed";
    check("state commitment binds all state roots", commitment_hash != hash_state_commitment(commitment));
    const std::vector<std::pair<std::string, std::string>> state_entries {
        { "alice", "10" },
        { "bob", "20" },
        { "carol", "30" },
    };
    auto reordered_entries = state_entries;
    std::ranges::reverse(reordered_entries);
    check("segmented state roots do not depend on input order",
          segmented_state_root("accounts", state_entries) == segmented_state_root("accounts", reordered_entries));
    reordered_entries.front().second = "31";
    check("segmented state roots detect a changed value",
          segmented_state_root("accounts", state_entries) != segmented_state_root("accounts", reordered_entries));
    auto duplicate_entries = state_entries;
    duplicate_entries.push_back({ "alice", "11" });
    check("segmented state roots reject duplicate keys",
          segmented_state_root("accounts", duplicate_entries).empty());
    const auto state_root = segmented_state_root("accounts", state_entries);
    check("segmented state root preserves the fixed V1 bytes",
          state_root == "d74fa21cdfdcb4595713579058018fd43ddda802c55f3d348a1f82fa87b4ae07");
    const auto state_proof = make_state_entry_proof("accounts", state_entries, "alice");
    check("state entry proof binds the key and value",
          state_proof.has_value()
              && verify_state_entry_proof("accounts", "alice", "10", state_proof.value(), state_root)
              && !verify_state_entry_proof("accounts", "alice", "11", state_proof.value(), state_root)
              && !verify_state_entry_proof("accounts", "bob", "10", state_proof.value(), state_root)
              && !verify_state_entry_proof("contracts", "alice", "10", state_proof.value(), state_root));
    check("state entry proof rejects absent and duplicate keys",
          !make_state_entry_proof("accounts", state_entries, "absent").has_value()
              && !make_state_entry_proof("accounts", duplicate_entries, "alice").has_value());
    if (state_proof.has_value()) {
        auto corrupted                       = state_proof.value();
        corrupted.leaves[corrupted.position] = std::string(64, '0');
        check("state entry proof rejects a changed leaf",
              !verify_state_entry_proof("accounts", "alice", "10", corrupted, state_root));
        corrupted                                            = state_proof.value();
        corrupted.bucket_roots[(corrupted.bucket + 1) % 256] = std::string(64, '0');
        check("state entry proof rejects a changed sibling bucket",
              !verify_state_entry_proof("accounts", "alice", "10", corrupted, state_root));
        corrupted          = state_proof.value();
        corrupted.position = std::numeric_limits<std::uint32_t>::max();
        check("state entry proof bounds the position",
              !verify_state_entry_proof("accounts", "alice", "10", corrupted, state_root));
        corrupted = state_proof.value();
        corrupted.leaves.resize(MaximumStateProofLeaves + 1, std::string(64, '0'));
        check("state entry proof bounds the leaf count",
              !verify_state_entry_proof("accounts", "alice", "10", corrupted, state_root));
        corrupted = state_proof.value();
        corrupted.bucket_roots.pop_back();
        check("state entry proof requires every bucket root",
              !verify_state_entry_proof("accounts", "alice", "10", corrupted, state_root));
    }

    std::printf("CONSENSUS PROTOCOL: %d pass, %d fail\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
