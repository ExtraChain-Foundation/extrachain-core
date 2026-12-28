#include "consensus/consensus_protocol.h"
#include "consensus/mining_replay.h"
#include "consensus/mining_state.h"
#include "consensus/validator_set.h"
#include "consensus/shadow_consensus.h"
#include "consensus/stake_state.h"
#include "consensus/vrf.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

#include <filesystem>

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

// A participant enters and leaves with its own signed requests. No other key gives a permission.
namespace {
    struct Applicant {
        Actor<KeyPrivate> account;
        IdentityDocument  identity;
        std::string       vrf_public_key;
    };

    Applicant applicant() {
        Applicant value;
        value.account.create(ActorType::Service);
        value.identity       = ShadowConsensus::make_identity();
        value.vrf_public_key = Vrf::key_from_seed(value.identity.vrf_seed).value().public_key;
        return value;
    }

    std::expected<IntentEnvelope, ConsensusError> deposit(const ActorId&     network,
                                                          const Applicant&   value,
                                                          const std::string& node_identifier,
                                                          std::string        amount,
                                                          std::uint64_t      nonce = 1) {
        const auto metadata = stake_deposit_metadata(network,
                                                     value.account,
                                                     value.identity.key,
                                                     value.vrf_public_key,
                                                     node_identifier);
        if (!metadata.has_value())
            return std::unexpected(metadata.error());
        const auto intent = make_intent(TransactionIntentV2 { .network_id    = network,
                                                              .sender        = value.account.id(),
                                                              .amount        = std::move(amount),
                                                              .operation     = IntentOperation::StakeDeposit,
                                                              .account_nonce = nonce,
                                                              .expires_after_height = 100 },
                                        metadata.value(),
                                        value.account);
        if (!intent.has_value())
            return std::unexpected(intent.error());
        return IntentEnvelope { intent.value(), metadata.value() };
    }

    IntentEnvelope stake_request(const ActorId&   network,
                                 const Applicant& value,
                                 std::uint64_t    nonce,
                                 IntentOperation  operation) {
        return { make_intent(TransactionIntentV2 { .network_id           = network,
                                                   .sender               = value.account.id(),
                                                   .receiver             = network,
                                                   .amount               = "0",
                                                   .operation            = operation,
                                                   .account_nonce        = nonce,
                                                   .expires_after_height = 100 },
                             "",
                             value.account)
                     .value(),
                 "" };
    }

    IntentEnvelope exit_request(const ActorId& network, const Applicant& value, std::uint64_t nonce) {
        return stake_request(network, value, nonce, IntentOperation::StakeExit);
    }

    Vote signed_vote(const ActorId&   network,
                     const Applicant& value,
                     std::string      header,
                     std::string_view set_hash) {
        Vote vote { .network_id   = network,
                    .epoch        = 3,
                    .height       = 10,
                    .view         = 7,
                    .header_hash  = Utils::calculate_hash(header, Utils::HashAlgorithm::Blake3),
                    .validator_id = value.identity.validator_id,
                    .seats        = 1 };
        vote.signature = sign_payload(value.identity.key, vote_signing_payload(vote, set_hash)).value();
        return vote;
    }

    IntentEnvelope evidence_request(const ActorId&            network,
                                    const Applicant&          reporter,
                                    std::uint64_t             nonce,
                                    const DoubleVoteEvidence& evidence) {
        auto request     = stake_request(network, reporter, nonce, IntentOperation::StakeEvidence);
        request.metadata = Utils::to_base64(MessagePack::serialize(evidence));
        request.intent   = make_intent(request.intent, request.metadata, reporter.account).value();
        return request;
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    TestSupport::Runner tests;

    Actor<KeyPrivate> network_actor;
    network_actor.create(ActorType::Service);
    const auto network = network_actor.id();

    tests.run("A node makes its own participant keys", [&] {
        const auto first  = ShadowConsensus::make_identity();
        const auto second = ShadowConsensus::make_identity();
        TEST_REQUIRE(first.validator_id != second.validator_id);
        TEST_REQUIRE(first.vrf_seed != second.vrf_seed);
        const auto directory =
            std::filesystem::temp_directory_path() / ("extrachain-stake-entry-" + Utils::generate_random_hex(8));
        TEST_REQUIRE(ShadowConsensus::write_identity(directory, first).has_value());
        std::filesystem::remove_all(directory);
    });

    tests.run("An account enters and leaves the participants by its own requests", [&] {
        auto state                      = create_mining_state(network, 0).value();
        state.stake.minimum_stake_units = 1;
        state.stake.bootstrap_epochs    = 10;
        const auto alice                = applicant();

        // The deposit has no receiver: it burns the coins into the stake state.
        const auto signed_deposit = deposit(network, alice, "node-alice", "25");
        TEST_REQUIRE(signed_deposit.has_value());
        TEST_REQUIRE(signed_deposit.value().intent.receiver.is_zero());
        TEST_REQUIRE(verify_intent(signed_deposit.value(), Utils::to_base64(alice.account.key().public_key())));
        TEST_REQUIRE(apply_stake_deposit(state, signed_deposit.value(), 0).has_value());
        const auto& entry = state.stakes.at(alice.account.id().to_string());
        TEST_REQUIRE_EQ(entry.units, 25 * NativeCoinUnits);
        TEST_REQUIRE_EQ(entry.record.validator_id, alice.identity.validator_id);

        // In the bootstrap epochs the weight is the stake: the next sets contain the new participant.
        const auto participants = stake_participants(state, 3, 0);
        TEST_REQUIRE_EQ(participants.size(), std::size_t(1));
        TEST_REQUIRE_EQ(participants.front().validator_id, alice.identity.validator_id);
        TEST_REQUIRE_EQ(participants.front().weight, std::uint64_t(25));

        // After the bootstrap epochs the weight needs proven storage: no declared unit, no weight.
        const auto& entered = state.stakes.at(alice.account.id().to_string());
        TEST_REQUIRE_EQ(stake_weight(state, entered, 10, 0), std::uint64_t(25));
        TEST_REQUIRE_EQ(stake_weight(state, entered, 11, 0), std::uint64_t(0));
        TEST_REQUIRE(stake_participants(state, 11, 0).empty());

        // The exit keeps the stake for the evidence period, and the account cannot add to it then.
        const std::uint64_t exit_time = 1'000;
        TEST_REQUIRE(apply_stake_request(state, exit_request(network, alice, 2), exit_time).has_value());
        const ValidatorSet           empty;
        const StakeReleaseCommittees committees { empty, empty };
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        TEST_REQUIRE_EQ(state.stakes.at(alice.account.id().to_string()).release_time, 0ULL);
        TEST_REQUIRE(release_stakes(state, exit_time, &committees).empty());
#endif
        const auto release = state.stakes.at(alice.account.id().to_string()).release_time;
        TEST_REQUIRE(release > exit_time);
        TEST_REQUIRE(stake_participants(state, 3, 0).empty());
        TEST_REQUIRE(!apply_stake_request(state, exit_request(network, alice, 3), exit_time).has_value());
        TEST_REQUIRE(
            !apply_stake_deposit(state, deposit(network, alice, "node-alice", "1", 3).value(), 0).has_value());
        TEST_REQUIRE(release_stakes(state, release - 1, &committees).empty());
        const auto released = release_stakes(state, release, &committees);
        TEST_REQUIRE_EQ(released.at(alice.account.id().to_string()), 25 * NativeCoinUnits);
        TEST_REQUIRE(state.stakes.empty());

        // After the release the account can enter again with the same keys.
        TEST_REQUIRE(
            apply_stake_deposit(state, deposit(network, alice, "node-alice", "5", 4).value(), 0).has_value());
    });

    tests.run("A deposit cannot use the keys or the record of another participant", [&] {
        auto state                      = create_mining_state(network, 0).value();
        state.stake.minimum_stake_units = 1;
        const auto alice                = applicant();
        const auto bob                  = applicant();
        TEST_REQUIRE(
            apply_stake_deposit(state, deposit(network, alice, "node-alice", "10").value(), 0).has_value());

        // The same vote and VRF keys, or the same node, under another account.
        auto copy           = bob;
        copy.identity       = alice.identity;
        copy.vrf_public_key = alice.vrf_public_key;
        TEST_REQUIRE(!apply_stake_deposit(state, deposit(network, copy, "node-bob", "10").value(), 0).has_value());
        TEST_REQUIRE(
            !apply_stake_deposit(state, deposit(network, bob, "node-alice", "10").value(), 0).has_value());

        // A record that another account signed, and a record of another network.
        auto forged = deposit(network, bob, "node-bob", "10").value();
        forged.metadata =
            stake_deposit_metadata(network, alice.account, bob.identity.key, bob.vrf_public_key, "node-bob")
                .value();
        TEST_REQUIRE(!apply_stake_deposit(state, forged, 0).has_value());
        Actor<KeyPrivate> other_network;
        other_network.create(ActorType::Service);
        auto foreign     = deposit(network, bob, "node-bob", "10").value();
        foreign.metadata = stake_deposit_metadata(other_network.id(),
                                                  bob.account,
                                                  bob.identity.key,
                                                  bob.vrf_public_key,
                                                  "node-bob")
                               .value();
        TEST_REQUIRE(!apply_stake_deposit(state, foreign, 0).has_value());

        // A deposit needs coins; an exit needs a stake.
        TEST_REQUIRE(!deposit(network, bob, "node-bob", "0").has_value());
        TEST_REQUIRE(!apply_stake_request(state, exit_request(network, bob, 1), 0).has_value());
        TEST_REQUIRE(apply_stake_deposit(state, deposit(network, bob, "node-bob", "10").value(), 0).has_value());
        TEST_REQUIRE_EQ(stake_participants(state, 0, 0).size(), std::size_t(2));
    });

    tests.run("A stake without a request for three epochs has no weight until its node is online again", [&] {
        auto state                      = create_mining_state(network, 0).value();
        state.stake.minimum_stake_units = 1;
        state.stake.bootstrap_epochs    = 100;
        const auto          epoch       = state.stake.epoch_duration_ms;
        const std::uint64_t entered     = 5 * epoch;
        const auto          alice       = applicant();
        const auto          bob         = applicant();
        TEST_REQUIRE(apply_stake_deposit(state, deposit(network, alice, "node-alice", "10").value(), entered));
        TEST_REQUIRE(apply_stake_deposit(state, deposit(network, bob, "node-bob", "10").value(), entered));
        const auto window_end = entered + InactiveEpochs * epoch;
        TEST_REQUIRE_EQ(stake_participants(state, 3, window_end).size(), std::size_t(2));

        // Alice goes offline; Bob says that his node is online. The set keeps only Bob, also in the
        // bootstrap epochs.
        TEST_REQUIRE(
            apply_stake_request(state, stake_request(network, bob, 2, IntentOperation::StakeActive), window_end)
                .has_value());
        const auto later = stake_participants(state, 3, window_end + 1);
        TEST_REQUIRE_EQ(later.size(), std::size_t(1));
        TEST_REQUIRE(later.front().actor_id == bob.account.id());
        TEST_REQUIRE_EQ(stake_weight(state, state.stakes.at(alice.account.id().to_string()), 3, window_end + 1),
                        std::uint64_t(0));

        // Alice comes back: her weight comes back. A block applies the request through the mining state, also
        // in a network without a mining emission policy.
        TEST_REQUIRE(is_stake_operation(IntentOperation::StakeActive));
        TEST_REQUIRE(apply_mining_state_request(state,
                                                std::nullopt,
                                                stake_request(network, alice, 2, IntentOperation::StakeActive),
                                                window_end + 2)
                         .has_value());
        TEST_REQUIRE_EQ(stake_participants(state, 3, window_end + 3).size(), std::size_t(2));

        // A request with metadata other than newer rules, from an account without stake, or after the exit is refused.
        auto with_metadata     = stake_request(network, bob, 3, IntentOperation::StakeActive);
        with_metadata.metadata = "1";
        TEST_REQUIRE(!apply_stake_request(state, with_metadata, window_end).has_value());
        TEST_REQUIRE(
            !apply_stake_request(state, stake_request(network, applicant(), 1, IntentOperation::StakeActive), 0)
                 .has_value());
        TEST_REQUIRE(apply_stake_request(state, exit_request(network, alice, 3), window_end + 4).has_value());
        const auto active_during_exit =
            apply_stake_request(state,
                                stake_request(network, alice, 4, IntentOperation::StakeActive),
                                window_end + 5);
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        TEST_REQUIRE(active_during_exit.has_value());
#else
        TEST_REQUIRE(!active_during_exit.has_value());
#endif
    });

    tests.run("Evidence of a double vote counts only for two votes of one validator set", [&] {
        auto state                      = create_mining_state(network, 0).value();
        state.stake.minimum_stake_units = 1;
        const auto alice                = applicant();
        const auto bob                  = applicant();
        TEST_REQUIRE(apply_stake_deposit(state, deposit(network, alice, "node-alice", "100").value(), 0));
        TEST_REQUIRE(apply_stake_deposit(state, deposit(network, bob, "node-bob", "10").value(), 0));
        const std::string set = "set-of-the-chain";

        // Votes of the chain before a continuation start and of the chain after it have the same network,
        // epoch, and view, but other sets: they do not prove a fault.
        const DoubleVoteEvidence chains { signed_vote(network, alice, "old", "set-before-the-stop"),
                                          signed_vote(network, alice, "new", set),
                                          set };
        TEST_REQUIRE(!apply_stake_request(state, evidence_request(network, bob, 2, chains), 0).has_value());
        TEST_REQUIRE(!state.stakes.at(alice.account.id().to_string()).penalized);

        // Two votes for two blocks in one set remove 5 % and start the exit.
        const DoubleVoteEvidence fault { signed_vote(network, alice, "first", set),
                                         signed_vote(network, alice, "second", set),
                                         set };
        TEST_REQUIRE(apply_stake_request(state, evidence_request(network, bob, 2, fault), 0).has_value());
        const auto& punished = state.stakes.at(alice.account.id().to_string());
        TEST_REQUIRE(punished.penalized);
        TEST_REQUIRE_EQ(punished.units, 95 * NativeCoinUnits);
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        TEST_REQUIRE(punished.exit_requested);
        TEST_REQUIRE_EQ(punished.release_time, 0ULL);
#else
        TEST_REQUIRE(punished.release_time != 0);
#endif
    });

    tests.run("A continuation start carries the final state of a stopped chain", [&] {
        std::vector<Applicant>       first;
        std::vector<ValidatorRecord> records;
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        constexpr std::size_t Online        = 7;
        constexpr auto        StartingStake = NativeCoinUnits;
#else
        constexpr std::size_t Online = 2;
        constexpr auto StartingStake = 10 * NativeCoinUnits;
#endif
        for (std::size_t index = 0; index < Online + 2; ++index) {
            first.push_back(applicant());
            auto record = make_validator_record(network,
                                                first.back().account,
                                                first.back().identity.key,
                                                first.back().vrf_public_key,
                                                "node-" + std::to_string(index))
                              .value();
            record.weight = StartingStake;
            records.push_back(std::move(record));
        }
        StartDocumentV1 previous {
            .network_id             = network,
            .activation_dag_section = 5 * ShadowSectionInterval,
            .boundary_section_root  = std::string(64, 'b'),
            .start_time_ms          = 1'000,
            .sortition              = { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 },
            .seed                   = std::string(64, 'a'),
            .participants           = records
        };
        previous.stake.minimum_stake_units = NativeCoinUnits;
        previous.stake.bootstrap_epochs    = 100;
        TEST_REQUIRE(verify_start_document(previous));
        auto state = start_mining_state(previous).value();

        // A deposit after the start: the continuation keeps it, so the burned coins are not lost.
        const auto newcomer = applicant();
        TEST_REQUIRE(apply_stake_deposit(state, deposit(network, newcomer, "node-new", "3").value(), 9'000));
        const ContinuationV1 final_state { .previous_start_document_hash = hash_start_document(previous),
                                           .previous_final_header_hash   = std::string(64, 'f'),
                                           .state                        = MessagePack::serialize(state) };

        // Leave the last two original participants offline.
        std::vector<ActorId> online;
        for (std::size_t index = 0; index < Online; ++index)
            online.push_back(first[index].account.id());
        const auto next = make_continuation_start(previous,
                                                  final_state,
                                                  online,
                                                  20 * ShadowSectionInterval,
                                                  std::string(64, 'd'),
                                                  50'000,
                                                  std::string(64, 'e'));
        TEST_REQUIRE(next.has_value());
        TEST_REQUIRE(verify_start_document(next.value()));
        TEST_REQUIRE(hash_start_document(next.value()) != hash_start_document(previous));
        TEST_REQUIRE_EQ(next.value().participants.size(), Online);
        TEST_REQUIRE_EQ(next.value().participants.front().weight, StartingStake);

        // The document goes through its bytes; a document without a continuation keeps its old bytes.
        const auto bytes   = MessagePack::serialize(next.value());
        const auto decoded = MessagePack::deserialize<StartDocumentV1>(bytes);
        TEST_REQUIRE(decoded.has_value() && decoded.value().continuation.has_value());
        TEST_REQUIRE_EQ(hash_start_document(decoded.value()), hash_start_document(next.value()));
        const auto plain = MessagePack::serialize(previous);
        TEST_REQUIRE_EQ(static_cast<unsigned char>(plain.front()), static_cast<unsigned char>(0x9e));
        TEST_REQUIRE(!MessagePack::deserialize<StartDocumentV1>(plain).value().continuation.has_value());

        // The state goes on: all stakes, the online participants active from the new start, the others not.
        const auto continued = start_mining_state(next.value());
        TEST_REQUIRE(continued.has_value());
        TEST_REQUIRE_EQ(continued.value().stakes.size(), first.size() + 1);
        TEST_REQUIRE_EQ(continued.value().section, 20 * ShadowSectionInterval);
        TEST_REQUIRE_EQ(continued.value().stakes.at(first[0].account.id().to_string()).active_time,
                        std::uint64_t(50'000));
        TEST_REQUIRE_EQ(continued.value().stakes.at(first.back().account.id().to_string()).active_time,
                        std::uint64_t(1'000));
        const auto later = 50'000 + InactiveEpochs * previous.stake.epoch_duration_ms;
        const auto sets  = stake_participants(continued.value(), 3, later);
        TEST_REQUIRE_EQ(sets.size(), Online);

        // A record that is not the one of the state, another previous document, or an unknown account is refused.
        auto forged                        = next.value();
        forged.participants.front().weight = 20 * NativeCoinUnits;
        TEST_REQUIRE(!verify_start_document(forged));
        auto other = previous;
        other.seed = std::string(64, '9');
        TEST_REQUIRE(!make_continuation_start(other,
                                              final_state,
                                              online,
                                              20 * ShadowSectionInterval,
                                              std::string(64, 'd'),
                                              50'000,
                                              std::string(64, 'e'))
                          .has_value());
        TEST_REQUIRE(!make_continuation_start(previous,
                                              final_state,
                                              { applicant().account.id() },
                                              20 * ShadowSectionInterval,
                                              std::string(64, 'd'),
                                              50'000,
                                              std::string(64, 'e'))
                          .has_value());
        // The new chain must start after the stopped one.
        TEST_REQUIRE(!make_continuation_start(previous,
                                              final_state,
                                              online,
                                              5 * ShadowSectionInterval,
                                              std::string(64, 'd'),
                                              50'000,
                                              std::string(64, 'e'))
                          .has_value());
    });

    tests.run("The first participants have their declared stake from the start", [&] {
        std::vector<Applicant>       first;
        std::vector<ValidatorRecord> records;
        for (std::size_t index = 0; index < 3; ++index) {
            first.push_back(applicant());
            auto record = make_validator_record(network,
                                                first.back().account,
                                                first.back().identity.key,
                                                first.back().vrf_public_key,
                                                "node-first-" + std::to_string(index))
                              .value();
            record.weight = 100 * NativeCoinUnits;
            records.push_back(std::move(record));
        }
        StakeParameters stake;
        stake.minimum_stake_units = NativeCoinUnits;
        stake.bootstrap_epochs    = 24;
        auto state = configure_mining_state(network, 0, std::nullopt, stake, records, 7'000).value();
        TEST_REQUIRE_EQ(state.stakes.at(first.front().account.id().to_string()).active_time, std::uint64_t(7'000));
        TEST_REQUIRE_EQ(state.stakes.size(), std::size_t(3));
        TEST_REQUIRE_EQ(state.stakes.at(first.front().account.id().to_string()).units, 100 * NativeCoinUnits);

        // A small deposit adds a small weight: it does not replace the first participants.
        const auto newcomer = applicant();
        TEST_REQUIRE(
            apply_stake_deposit(state, deposit(network, newcomer, "node-new", "1").value(), 0).has_value());
        const auto participants = stake_participants(state, 3, 0);
        TEST_REQUIRE_EQ(participants.size(), std::size_t(4));
        std::uint64_t total = 0;
        for (const auto& participant : participants)
            total += participant.weight;
        TEST_REQUIRE_EQ(total, std::uint64_t(301));

        // The stake of a first participant leaves like a deposit.
        TEST_REQUIRE(apply_stake_request(state, exit_request(network, first.front(), 1), 0).has_value());
        TEST_REQUIRE_EQ(stake_participants(state, 3, 0).size(), std::size_t(3));

        // One account cannot be two first participants.
        records.push_back(records.front());
        TEST_REQUIRE(!configure_mining_state(network, 0, std::nullopt, stake, records).has_value());
    });

    return tests.result();
}
