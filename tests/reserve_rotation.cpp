#include "consensus/voting_rules.h"
#ifdef EXTRACHAIN_EXPERIMENTAL_PREAPPROVED
    #include "consensus_cluster.h"
#endif
#include "open_consensus_support.h"
#include "test_support.h"

#include <algorithm>
#include <array>
#include <bit>
#include <set>
#include <span>

#include <sodium.h>

using namespace ExtraChain;
using namespace OpenConsensus;

namespace {
    std::set<std::string> identities(const ValidatorSet& set) {
        std::set<std::string> ids;
        for (const auto& member : set.validators)
            ids.insert(member.validator_id);
        return ids;
    }

    std::size_t changed(const ValidatorSet& before, const ValidatorSet& after) {
        const auto previous = identities(before);
        return std::ranges::count_if(after.validators, [&](const auto& member) {
            return !previous.contains(member.validator_id);
        });
    }

    Vote vote_for(const ValidatorSetView& view, const Participant& participant) {
        Vote vote { .network_id   = view.document().network_id,
                    .epoch        = view.document().epoch,
                    .height       = 1,
                    .view         = 1,
                    .header_hash  = Utils::calculate_hash("reserve-rotation-vote"),
                    .validator_id = participant.validator_id(),
                    .seats        = 1 };
        vote.sortition_proof = Vrf::prove(participant.vrf, view.sortition_input(1, Sortition::Step::Vote)).value();
        vote.signature       = sign_payload(participant.key, vote_signing_payload(vote, view.hash())).value();
        return vote;
    }
#ifdef EXTRACHAIN_EXPERIMENTAL_PREAPPROVED
    std::array<std::uint8_t, 2> signer_bitmap(unsigned mask) {
        return { static_cast<std::uint8_t>(mask), static_cast<std::uint8_t>(mask >> 8) };
    }

    ValidatorSetView epoch_view(ValidatorSet set, std::uint64_t epoch, std::size_t count) {
        set.epoch = epoch;
        set.validators.resize(count);
        for (auto& validator : set.validators)
            validator.epoch = epoch;
        return ValidatorSetView::create(std::move(set)).value();
    }

    void check_quorum_family(const ValidatorSetView& view,
                             unsigned                reserve,
                             std::size_t             six_signer_families,
                             int                     minimum_overlap) {
        const auto            size = view.active().size();
        std::vector<unsigned> accepted;
        std::size_t           six_signers    = 0;
        unsigned              common_signers = (1U << size) - 1;
        for (unsigned mask = 0; mask < (1U << size); ++mask) {
            const auto count    = std::popcount(mask);
            const bool expected = count >= 7 || (count == 6 && (mask & reserve) == reserve);
            const bool quorum   = view.has_quorum(count, signer_bitmap(mask));
            TEST_REQUIRE_EQ(quorum, expected);
            if (quorum) {
                accepted.push_back(mask);
                if (count == 6) {
                    common_signers &= mask;
                    ++six_signers;
                }
            }
        }
        TEST_REQUIRE_EQ(six_signers, six_signer_families);
        TEST_REQUIRE_EQ(common_signers, reserve);
        int smallest_overlap = static_cast<int>(size);
        for (const auto first : accepted) {
            for (const auto second : accepted)
                smallest_overlap = std::min(smallest_overlap, std::popcount(first & second));
        }
        // This also excludes two disjoint partitions producing their own certificates.
        TEST_REQUIRE_EQ(smallest_overlap, minimum_overlap);
    }

    void check_certificate_assembly(const ValidatorSetView&         view,
                                    const std::vector<Participant>& participants,
                                    std::span<const std::size_t>    slots,
                                    const std::string&              label) {
        const ConsensusCluster::Directory directory("preapproved");
        std::vector<const Participant*>   signers;
        for (const auto slot : slots)
            signers.push_back(&participant_of(participants, view.active()[slot].validator_id));

        std::uint64_t      proposal_view = 1;
        const Participant* proposer      = nullptr;
        for (; proposal_view <= 100; ++proposal_view) {
            const auto candidate = leader(view, participants, proposal_view);
            if (candidate < participants.size()
                && std::ranges::find(signers, &participants[candidate]) != signers.end()) {
                proposer = &participants[candidate];
                break;
            }
        }
        TEST_REQUIRE(proposer != nullptr);
        ConsensusEngine engine(view, proposer->identity(), std::make_unique<SafetyStore>(directory.file(label)));
        TEST_REQUIRE(engine.initialize().has_value());

        for (std::uint64_t round = 1; round <= proposal_view; ++round) {
            const TimeoutVote timeout { .network_id          = view.document().network_id,
                                        .epoch               = view.document().epoch,
                                        .view                = round,
                                        .highest_certificate = make_genesis_certificate(view) };
            for (std::size_t index = 0; index < signers.size(); ++index) {
                const auto timed_out =
                    engine.accept_timeout_vote(signed_timeout_vote(view, *signers[index], timeout)).value();
                const bool expected = index + 1 == signers.size();
                TEST_REQUIRE_EQ(timed_out.has_value(), expected);
                if (!expected)
                    continue;
                TEST_REQUIRE(verify_timeout_certificate(timed_out.value(), view));
                auto invalid = timed_out.value();
                invalid.signer_bitmap[1] |= 0x80;
                TEST_REQUIRE(!verify_timeout_certificate(invalid, view));

                auto       insufficient = timed_out.value();
                const auto last         = slots.back();
                insufficient.signer_bitmap[last / 8] &= static_cast<std::uint8_t>(~(1U << (last % 8)));
                insufficient.highest_views.pop_back();
                insufficient.signatures.pop_back();
                insufficient.sortition_proofs.pop_back();
                insufficient.seats.pop_back();
                TEST_REQUIRE(!verify_timeout_certificate(insufficient, view));
                if (round < proposal_view)
                    TEST_REQUIRE(engine.accept_timeout_certificate(timed_out.value()).has_value());
            }
        }

        const auto  made   = ConsensusCluster::propose(engine, label).value();
        const auto& header = made.first.header;
        TEST_REQUIRE_EQ(header.view, proposal_view);
        const Vote prepare { .network_id  = header.network_id,
                             .epoch       = header.epoch,
                             .height      = header.height,
                             .view        = header.view,
                             .header_hash = hash_header(header) };
        for (std::size_t index = 0; index < signers.size(); ++index) {
            const auto prepared = engine.accept_vote(signed_vote(view, *signers[index], prepare)).value();
            const bool expected = index + 1 == signers.size();
            TEST_REQUIRE_EQ(prepared.certificate.has_value(), expected);
            if (!expected)
                continue;
            TEST_REQUIRE(verify_certificate(prepared.certificate.value(), view));
            auto invalid = prepared.certificate.value();
            invalid.signer_bitmap[1] |= 0x80;
            TEST_REQUIRE(!verify_certificate(invalid, view));

            auto       insufficient = prepared.certificate.value();
            const auto last         = slots.back();
            insufficient.signer_bitmap[last / 8] &= static_cast<std::uint8_t>(~(1U << (last % 8)));
            insufficient.signatures.pop_back();
            insufficient.sortition_proofs.pop_back();
            insufficient.seats.pop_back();
            TEST_REQUIRE(!verify_certificate(insufficient, view));
        }
    }

    void check_preapproved_committee(const ValidatorSet& set, const std::vector<Participant>& participants) {
        const auto ten = epoch_view(set, 25, 10);
    #ifdef EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM
        check_quorum_family(ten, 0, 210, 2);
        check_quorum_family(epoch_view(set, 41, 10), 0, 210, 2);
        TEST_REQUIRE(validator_set_signing_payload(ten.document())
                         .starts_with("EXC_CONSENSUS_VALIDATOR_SET_FLEX_QUORUM_V1"));
        const auto&                signer  = participant_of(participants, ten.active().front().validator_id);
        auto                       prepare = vote_for(ten, signer);
        auto                       prepare_payload = vote_signing_payload(prepare, ten.hash());
        constexpr std::string_view FlexVoteDomain  = "EXC_CONSENSUS_VOTE_FLEX_QUORUM_V1";
        TEST_REQUIRE(prepare_payload.starts_with(FlexVoteDomain));
        prepare_payload.replace(0, FlexVoteDomain.size(), "EXC_CONSENSUS_VOTE_V1");
        prepare.signature = sign_payload(signer.key, prepare_payload).value();
        TEST_REQUIRE(!verify_vote(prepare, ten));

        auto                       timeout           = signed_timeout_vote(ten,
                                           signer,
                                           TimeoutVote { .network_id = ten.document().network_id,
                                                                                         .epoch = ten.document().epoch,
                                                                                         .view  = 1,
                                                                                         .highest_certificate = make_genesis_certificate(ten) });
        auto                       timeout_payload   = timeout_vote_signing_payload(timeout);
        constexpr std::string_view FlexTimeoutDomain = "EXC_SHADOW_TIMEOUT_VOTE_FLEX_QUORUM_V1";
        TEST_REQUIRE(timeout_payload.starts_with(FlexTimeoutDomain));
        timeout_payload.replace(0, FlexTimeoutDomain.size(), "EXC_SHADOW_TIMEOUT_VOTE_PREAPPROVED_V1");
        timeout.signature = sign_payload(signer.key, timeout_payload).value();
        TEST_REQUIRE(!verify_timeout_vote(timeout, ten));
    #else
        check_quorum_family(ten, 0x007, 35, 3);
        check_quorum_family(epoch_view(set, 40, 10), 0x007, 35, 3);
        check_quorum_family(epoch_view(set, 41, 10), 0x038, 35, 3);
        check_quorum_family(epoch_view(set, 73, 10), 0x203, 35, 3);
        check_quorum_family(epoch_view(set, 185, 10), 0x007, 35, 3);

        check_certificate_assembly(ten, participants, std::array<std::size_t, 6> { 0, 1, 2, 3, 8, 9 }, "reserve");
        check_certificate_assembly(ten,
                                   participants,
                                   std::array<std::size_t, 7> { 2, 3, 4, 5, 6, 7, 8 },
                                   "ordinary");
    #endif

        const auto nine = epoch_view(set, 25, 9);
        check_quorum_family(nine, 0, 84, 3);
        check_certificate_assembly(nine,
                                   participants,
                                   std::array<std::size_t, 6> { 3, 4, 5, 6, 7, 8 },
                                   "transient");

        const auto all_reserves = signer_bitmap(0x03f);
        TEST_REQUIRE(!epoch_view(set, 24, 10).has_quorum(6, all_reserves));
        TEST_REQUIRE(!epoch_view(set, 25, 8).has_quorum(5, signer_bitmap(0x01f)));
        TEST_REQUIRE(!ten.has_quorum(6, signer_bitmap(0x01f)));
        TEST_REQUIRE(!ten.has_quorum(6, signer_bitmap(0x41f)));
        TEST_REQUIRE(!ten.has_quorum(6, std::array<std::uint8_t, 1> { 0x3f }));

        auto weighted = ten.document();
        ++weighted.validators.front().weight;
        TEST_REQUIRE(!ValidatorSetView::create(weighted).value().has_quorum(6, all_reserves));
        auto different_quorum = ten.document();
        --different_quorum.quorum_seats;
        TEST_REQUIRE(!ValidatorSetView::create(different_quorum).value().has_quorum(6, all_reserves));
        auto different_expected = ten.document();
        --different_expected.expected_seats;
        TEST_REQUIRE(!ValidatorSetView::create(different_expected).value().has_quorum(6, all_reserves));
    }
#endif
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    constexpr std::size_t    Nodes   = 12;
    constexpr std::uint64_t  EpochMs = 10'000;
    const auto               network = ActorId::create("0123456789abcdef0123456789abcdef01234567").value();
    std::vector<Participant> participants;
    for (std::size_t index = 0; index < Nodes; ++index) {
        const auto label = "reserve-" + std::to_string(index);
        participants.push_back(make_participant(network, label, label, NativeCoinUnits));
    }
    auto start                      = make_start(network, participants);
    start.sortition                 = { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 };
    start.stake.minimum_stake_units = NativeCoinUnits;
    start.stake.epoch_duration_ms   = EpochMs;
    start.stake.bootstrap_epochs    = 3;
    const auto genesis              = start_validator_sets(start).value();
    const auto initial              = start_mining_state(start).value();
    TEST_REQUIRE_EQ(genesis.first.validators.size(), Nodes);
    TEST_REQUIRE_EQ(genesis.second.validators.size(), Nodes);

    const auto derive =
        [&](const ValidatorSet& current, const ValidatorSet& next, const MiningState& state, std::uint64_t time) {
            const Proposal last { .header = ConsensusHeader { .network_id   = network,
                                                              .epoch        = current.epoch,
                                                              .height       = time,
                                                              .logical_time = time,
                                                              .last_height  = time } };
            return derive_safe_epoch_rotation(start, current, next, last, state);
        };
    const auto prove = [](MiningState& state, std::uint64_t time, const std::set<std::string>& offline = {}) {
        for (auto& [_, entry] : state.stakes) {
            if (offline.contains(entry.record.validator_id))
                continue;
            entry.active_time       = time;
            entry.storage_units     = 1;
            entry.storage_checks[1] = PackedCheckRound { .checked = 1, .passed = 1 };
        }
    };
    const auto stake = [&](MiningState& state, const std::string& validator_id) -> StakeEntry& {
        const auto participant = std::ranges::find_if(participants, [&](const auto& member) {
            return member.validator_id() == validator_id;
        });
        TEST_REQUIRE(participant != participants.end());
        return state.stakes.at(participant->actor.id().to_string());
    };

    auto                    state    = initial;
    constexpr std::uint64_t FormTime = 100'000;
    prove(state, FormTime);
    const auto bootstrap = derive(genesis.first, genesis.second, state, FormTime).value().validators;
    TEST_REQUIRE_EQ(bootstrap.epoch, std::uint64_t(3));
    TEST_REQUIRE_EQ(bootstrap.validators.size(), Nodes);
    const auto first_committee = derive(genesis.second, bootstrap, state, FormTime).value().validators;
    TEST_REQUIRE_EQ(first_committee.epoch, std::uint64_t(4));
    TEST_REQUIRE_EQ(first_committee.validators.size(), MaximumReserveRotationCommittee);
#ifdef EXTRACHAIN_EXPERIMENTAL_PREAPPROVED
    check_preapproved_committee(first_committee, participants);
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM
    const auto  before_losses = epoch_view(first_committee, 24, 10);
    const auto  with_losses   = epoch_view(first_committee, 25, 10);
    std::size_t recovered     = 0;
    for (unsigned mask = 0; mask < (1U << with_losses.active().size()); ++mask) {
        if (std::popcount(mask) != 6)
            continue;
        std::vector<std::size_t> slots;
        std::set<std::string>    offline;
        for (std::size_t index = 0; index < with_losses.active().size(); ++index) {
            if ((mask & (1U << index)) != 0)
                slots.push_back(index);
            else
                offline.insert(with_losses.active()[index].validator_id);
        }
        check_certificate_assembly(with_losses, participants, slots, "survivors-" + std::to_string(mask));

        auto       during_losses = state;
        const auto waiting_time  = FormTime + (InactiveEpochs - 1) * EpochMs;
        prove(during_losses, waiting_time, offline);
        const auto waiting =
            derive(before_losses.document(), with_losses.document(), during_losses, waiting_time).value();
        TEST_REQUIRE_EQ(identities(waiting.validators), identities(with_losses.document()));

        const auto expired_time = FormTime + (InactiveEpochs + 1) * EpochMs;
        prove(during_losses, expired_time, offline);
        const auto recovered_set =
            derive(before_losses.document(), with_losses.document(), during_losses, expired_time).value();
        TEST_REQUIRE_EQ(recovered_set.validators.validators.size(), std::size_t(8));
        TEST_REQUIRE_EQ(changed(with_losses.document(), recovered_set.validators), std::size_t(2));
        for (const auto& member : recovered_set.validators.validators)
            TEST_REQUIRE(!offline.contains(member.validator_id));
        const auto recovered_view = ValidatorSetView::create(recovered_set.validators).value();
        TEST_REQUIRE(recovered_view.has_quorum(6));
        ++recovered;
    }
    TEST_REQUIRE_EQ(recovered, std::size_t(210));
    std::printf("Verified Prepare, Timeout and expiry recovery for %zu survivor sets\n", recovered);
#endif
    TEST_REQUIRE_EQ(hash_validator_set(derive(genesis.second, bootstrap, state, FormTime).value().validators),
                    hash_validator_set(first_committee));
    auto too_large  = bootstrap;
    too_large.epoch = first_committee.epoch;
    TEST_REQUIRE(!valid_reserve_committee_size(too_large, start.stake));

    const auto shifted = derive(bootstrap, first_committee, state, FormTime).value().validators;
    TEST_REQUIRE_EQ(changed(first_committee, shifted), std::size_t(1));
    const auto pre      = ValidatorSetView::create(first_committee).value();
    const auto post     = ValidatorSetView::create(shifted).value();
    const auto promoted = std::ranges::find_if(participants, [&](const auto& member) {
        return pre.find(member.validator_id()) == nullptr && post.find(member.validator_id()) != nullptr;
    });
    TEST_REQUIRE(promoted != participants.end());
    TEST_REQUIRE(!verify_vote(vote_for(pre, *promoted), pre));
    TEST_REQUIRE(verify_vote(vote_for(post, *promoted), post));
    const auto demoted = std::ranges::find_if(participants, [&](const auto& member) {
        return pre.find(member.validator_id()) != nullptr && post.find(member.validator_id()) == nullptr;
    });
    TEST_REQUIRE(demoted != participants.end());
    TEST_REQUIRE(verify_vote(vote_for(pre, *demoted), pre));
    TEST_REQUIRE(!verify_vote(vote_for(post, *demoted), post));

    auto  skewed        = state;
    auto& heavy         = stake(skewed, promoted->validator_id());
    heavy.units         = 5 * NativeCoinUnits;
    heavy.storage_units = 5;
    TEST_REQUIRE_EQ(identities(derive(bootstrap, first_committee, skewed, FormTime).value().validators),
                    identities(first_committee));
    auto unproved = state;
    stake(unproved, promoted->validator_id()).storage_checks.clear();
    TEST_REQUIRE(!identities(derive(bootstrap, first_committee, unproved, FormTime).value().validators)
                      .contains(promoted->validator_id()));

    auto                               current = bootstrap;
    auto                               next    = first_committee;
    std::map<std::string, std::size_t> assignments;
    for (std::size_t step = 0; step < 3 * Nodes; ++step) {
        const auto time = FormTime + step * EpochMs;
        prove(state, time);
        const auto selected = derive(current, next, state, time).value().validators;
        TEST_REQUIRE_EQ(changed(next, selected), std::size_t(1));
        for (const auto& member : selected.validators)
            ++assignments[member.validator_id];
        current = std::move(next);
        next    = selected;
    }
    TEST_REQUIRE_EQ(assignments.size(), Nodes);
    for (const auto& [_, count] : assignments)
        TEST_REQUIRE_EQ(count, std::size_t(3 * MaximumReserveRotationCommittee));

    auto       paused     = initial;
    const auto continuity = derive(bootstrap, first_committee, paused, FormTime).value();
    TEST_REQUIRE(continuity.carried);
    TEST_REQUIRE_EQ(identities(continuity.validators), identities(first_committee));

    auto                        stale = initial;
    const std::set<std::string> two_silent { first_committee.validators[0].validator_id,
                                             first_committee.validators[1].validator_id };
    prove(stale, FormTime);
    prove(stale, FormTime + 2 * EpochMs, two_silent);
    TEST_REQUIRE(pre.has_quorum(pre.total_weight() - two_silent.size()));
    TEST_REQUIRE_EQ(identities(
                        derive(bootstrap, first_committee, stale, FormTime + 2 * EpochMs).value().validators),
                    identities(first_committee));
    prove(stale, FormTime + 4 * EpochMs, two_silent);
    const auto replaced = derive(bootstrap, first_committee, stale, FormTime + 4 * EpochMs).value().validators;
    TEST_REQUIRE_EQ(changed(first_committee, replaced), std::size_t(2));
    for (const auto& id : two_silent)
        TEST_REQUIRE(!identities(replaced).contains(id));

    current                      = bootstrap;
    next                         = first_committee;
    auto                  losses = initial;
    std::set<std::string> offline;
    for (std::size_t count = 1; count <= 7; ++count) {
        const auto  time = FormTime + count * (InactiveEpochs + 1) * EpochMs;
        const auto& lost = next.validators.front().validator_id;
        TEST_REQUIRE(offline.insert(lost).second);
        const auto prior = ValidatorSetView::create(next).value();
        TEST_REQUIRE(prior.has_quorum(prior.total_weight() - 1));
        prove(losses, time, offline);
        const auto replacement = derive(current, next, losses, time).value().validators;
        TEST_REQUIRE_EQ(replacement.validators.size(), std::min(Nodes - count, MaximumReserveRotationCommittee));
        TEST_REQUIRE(!identities(replacement).contains(lost));
        current = std::move(next);
        next    = replacement;
    }
    TEST_REQUIRE_EQ(next.validators.size(), std::size_t(5));

    const auto exiting                  = next.validators[0].validator_id;
    const auto slashed                  = next.validators[1].validator_id;
    stake(losses, exiting).release_time = 1;
    stake(losses, slashed).penalized    = true;
    const auto exhausted                = derive(current, next, losses, FormTime + 40 * EpochMs);
    TEST_REQUIRE(!exhausted.has_value());
    TEST_REQUIRE_EQ(exhausted.error(), ConsensusError::InvalidValidatorSet);
    return 0;
}
