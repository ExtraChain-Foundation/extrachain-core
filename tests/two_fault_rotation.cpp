#include "consensus/mining_state.h"
#include "consensus_cluster.h"
#include "utils/serialization.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <set>
#include <span>

#include <sodium.h>

using namespace ExtraChain;
using namespace OpenConsensus;

namespace {
    constexpr SortitionParameters Sortition { .expected_seats = 7'500,
                                              .quorum_seats   = 5'049,
                                              .proposal_seats = 26 };
    constexpr std::uint64_t       EpochMs = 10'000;

    ValidatorSet make_committee(const ActorId& network, std::span<const Participant> members) {
        std::vector<ValidatorRecord> records;
        for (const auto& member : members) {
            records.push_back(member.record);
            records.back().weight = 1;
        }
        return make_validator_set(network,
                                  3,
                                  std::move(records),
                                  Utils::calculate_hash("two-fault-set"),
                                  Sortition,
                                  0);
    }

    StartDocumentV1 make_network(const ActorId& network, std::vector<Participant> members) {
        auto start                      = make_start(network, members);
        start.sortition                 = Sortition;
        start.stake.minimum_stake_units = NativeCoinUnits;
        start.stake.epoch_duration_ms   = EpochMs;
        return start;
    }

    std::set<std::string> identities(const ValidatorSet& set) {
        std::set<std::string> ids;
        for (const auto& member : set.validators)
            ids.insert(member.validator_id);
        return ids;
    }

    void mark_active(MiningState& state, std::uint64_t time, const std::set<std::string>& online) {
        for (auto& [_, entry] : state.stakes) {
            if (!online.contains(entry.record.validator_id))
                continue;
            entry.active_time       = time;
            entry.storage_units     = 1;
            entry.storage_checks[1] = PackedCheckRound { .checked = 1, .passed = 1 };
        }
    }

    std::vector<const Participant*> signers_for(const ValidatorSetView&         view,
                                                const std::vector<Participant>& participants,
                                                unsigned                        mask) {
        std::vector<const Participant*> result;
        for (std::size_t index = 0; index < view.active().size(); ++index) {
            if ((mask & (1U << index)) != 0)
                result.push_back(&participant_of(participants, view.active()[index].validator_id));
        }
        return result;
    }

    void check_boundaries(const ActorId& network, const std::vector<Participant>& members) {
        constexpr std::array<int, 6> thresholds { 5, 6, 6, 7, 7, 8 };
        for (std::size_t count = 7; count <= 12; ++count) {
            const auto view =
                ValidatorSetView::create(make_committee(network, std::span(members).first(count))).value();
            const auto            quorum = thresholds[count - 7];
            std::vector<unsigned> masks;
            for (unsigned mask = 0; mask < (1U << count); ++mask) {
                const auto seats = std::popcount(mask);
                TEST_REQUIRE_EQ(view.has_quorum(seats), seats >= quorum);
                if (seats >= quorum)
                    masks.push_back(mask);
            }
            int minimum = static_cast<int>(count);
            for (const auto left : masks)
                for (const auto right : masks)
                    minimum = std::min(minimum, std::popcount(left & right));
            TEST_REQUIRE_EQ(minimum, 2 * quorum - static_cast<int>(count));
            TEST_REQUIRE(minimum >= 3);
            TEST_REQUIRE(view.has_quorum(count - 2));
        }

        TEST_REQUIRE(!ValidatorSetView::create(make_committee(network, std::span(members).first(6))).has_value());
        const auto ten                    = make_committee(network, std::span(members).first(10));
        auto       invalid                = ten;
        invalid.validators.front().weight = 2;
        TEST_REQUIRE(!ValidatorSetView::create(invalid).has_value());
        invalid = ten;
        --invalid.quorum_seats;
        TEST_REQUIRE(!ValidatorSetView::create(invalid).has_value());
        invalid = ten;
        --invalid.expected_seats;
        TEST_REQUIRE(!ValidatorSetView::create(invalid).has_value());
        TEST_REQUIRE(validator_set_signing_payload(ten).starts_with("EXC_CONSENSUS_VALIDATOR_SET_TWO_FAULT_V1"));

        auto start = make_network(network, members);
        TEST_REQUIRE(verify_start_document(start));
        start.participants.front().weight += 1;
        TEST_REQUIRE(!verify_start_document(start));
    }

    void check_ballots(ConsensusEngine&                       engine,
                       const Proposal&                        proposal,
                       const std::vector<const Participant*>& signers,
                       bool                                   expect_quorum) {
        const auto&                       view   = engine.validators();
        const auto&                       header = proposal.header;
        const auto                        hash   = hash_header(header);
        const auto                        count  = (view.active().size() + 7) / 8;
        QuorumCertificate                 offered_qc { .network_id    = header.network_id,
                                                       .epoch         = header.epoch,
                                                       .height        = header.height,
                                                       .view          = header.view,
                                                       .phase         = Phase::Prepare,
                                                       .header_hash   = hash,
                                                       .signer_bitmap = std::vector<std::uint8_t>(count) };
        TimeoutCertificate                offered_tc { .network_id          = header.network_id,
                                                       .epoch               = header.epoch,
                                                       .view                = header.view,
                                                       .highest_certificate = proposal.parent_certificate,
                                                       .signer_bitmap       = std::vector<std::uint8_t>(count) };
        std::optional<QuorumCertificate>  qc;
        std::optional<TimeoutCertificate> tc;
        for (std::size_t index = 0; index < signers.size(); ++index) {
            const auto& signer = *signers[index];
            const auto  vote   = signed_vote(view,
                                          signer,
                                          Vote { .network_id  = header.network_id,
                                                    .epoch       = header.epoch,
                                                    .height      = header.height,
                                                    .view        = header.view,
                                                    .header_hash = hash });
            const auto  timeout =
                signed_timeout_vote(view,
                                    signer,
                                    TimeoutVote { .network_id          = header.network_id,
                                                  .epoch               = header.epoch,
                                                  .view                = header.view,
                                                  .highest_certificate = proposal.parent_certificate });
            const auto prepared = engine.accept_vote(vote);
            TEST_REQUIRE(prepared.has_value());
            qc                  = prepared.value().certificate;
            tc                  = engine.accept_timeout_vote(timeout).value();
            const auto expected = expect_quorum && (index + 1 == signers.size());
            TEST_REQUIRE_EQ(qc.has_value(), expected);
            TEST_REQUIRE_EQ(tc.has_value(), expected);

            const auto slot = view.index_of(signer.validator_id()).value();
            const auto bit  = static_cast<std::uint8_t>(1U << (slot % 8));
            offered_qc.signer_bitmap[slot / 8] |= bit;
            offered_qc.signatures.push_back(vote.signature);
            offered_qc.sortition_proofs.push_back(vote.sortition_proof);
            offered_qc.seats.push_back(vote.seats);
            offered_tc.signer_bitmap[slot / 8] |= bit;
            offered_tc.highest_views.push_back(timeout.highest_certificate.view);
            offered_tc.signatures.push_back(timeout.signature);
            offered_tc.sortition_proofs.push_back(timeout.sortition_proof);
            offered_tc.seats.push_back(timeout.seats);
        }
        TEST_REQUIRE_EQ(engine.verify_certificate(offered_qc), expect_quorum);
        TEST_REQUIRE_EQ(engine.verify_timeout_certificate(offered_tc), expect_quorum);
        if (expect_quorum) {
            TEST_REQUIRE_EQ(hash_certificate(qc.value()), hash_certificate(offered_qc));
            TEST_REQUIRE_EQ(hash_timeout_certificate(tc.value()), hash_timeout_certificate(offered_tc));
        }
        const auto old_hash = view.hash();
        const auto old_view = engine.safety_state().current_view;
        TEST_REQUIRE_EQ(engine.accept_timeout_certificate(offered_tc).has_value(), expect_quorum);
        TEST_REQUIRE_EQ(engine.safety_state().current_view, old_view + (expect_quorum ? 1 : 0));
        TEST_REQUIRE_EQ(engine.validators().hash(), old_hash);
        TEST_REQUIRE_EQ(engine.validators().has_quorum(signers.size()), expect_quorum);
    }

    void check_loss_masks(const ActorId& network, const std::vector<Participant>& members) {
        const ConsensusCluster::Directory directory("two-fault-masks");
        constexpr std::array<unsigned, 2> sizes { 10, 11 };
        for (const auto count : sizes) {
            const auto view =
                ValidatorSetView::create(make_committee(network, std::span(members).first(count))).value();
            std::size_t cases = 0;
            for (unsigned mask = 0; mask < (1U << count); ++mask) {
                if (std::popcount(mask) != static_cast<int>(count - 4))
                    continue;
                const auto      signers = signers_for(view, members, mask);
                const auto      label   = std::to_string(count) + "-" + std::to_string(mask);
                ConsensusEngine engine(view,
                                       signers.front()->identity(),
                                       std::make_unique<SafetyStore>(directory.file(label)));
                TEST_REQUIRE(engine.initialize().has_value());
                const auto proposal = ConsensusCluster::propose(engine, label).value().first;
                check_ballots(engine, proposal, signers, count == 11);
                ++cases;
            }
            TEST_REQUIRE_EQ(cases, count == 10 ? std::size_t(210) : std::size_t(330));
            std::printf("Checked signed Prepare and Timeout certificates for %zu four-loss groups of %u voters\n",
                        cases,
                        count);
        }
    }

    ValidatorSet finalize_epoch(ShadowConsensus&                       shadow,
                                const StartDocumentV1&                 start,
                                MiningState&                           state,
                                const std::vector<const Participant*>& signers,
                                std::uint64_t                          time) {
        auto&       engine         = shadow.engine();
        const auto& view           = engine.validators();
        const auto& bootstrap      = engine.epoch_bootstrap().value();
        auto        previous_root  = bootstrap.previous_section_root;
        auto        previous_state = bootstrap.previous_state_commitment;
        Proposal    last;
        for (std::uint64_t index = 0; index < 3; ++index) {
            const auto                     height   = bootstrap.activation_height + index;
            const auto                     label    = "two-fault-finality-" + std::to_string(height);
            const auto                     sections = ConsensusCluster::sections_of(height, label);
            const std::vector<std::string> transactions { label };
            SectionBatchManifest           batch { .first_section      = sections.front().first,
                                                   .last_section       = sections.back().first,
                                                   .transaction_hashes = transactions,
                                                   .transaction_root   = calculate_transaction_root(transactions),
                                                   .data_root          = calculate_data_root(sections),
                                                   .previous_section_root = previous_root };
            if (index == 0) {
                batch.parent_time = time;
                state.section     = batch.last_section;
            }
            for (const auto& [_, bytes] : sections)
                batch.payload_bytes += bytes.size();
            StateCommitmentV2 commitment { .network_id                = start.network_id,
                                           .epoch                     = view.document().epoch,
                                           .height                    = height,
                                           .previous_state_commitment = previous_state,
                                           .section_root              = label + "-root",
                                           .account_state_root        = "accounts",
                                           .contract_state_root       = "contracts",
                                           .token_registry_root       = "tokens",
                                           .mining_state_root         = mining_state_root(state),
                                           .validator_set_hash        = view.hash(),
                                           .next_validator_set_hash =
                                               hash_validator_set(shadow.next_validators()) };
            const auto        proposal = engine.make_proposal(std::move(batch), std::move(commitment)).value();
            const auto&       header   = proposal.header;
            TEST_REQUIRE_EQ(header.last_height, bootstrap.activation_height);
            if (index == 0)
                last = proposal;

            SectionBatchData data { .header_hash = hash_header(header),
                                    .manifest    = proposal.batch,
                                    .sections    = sections };
            TEST_REQUIRE(engine.stage_batch(data).has_value());
            std::optional<QuorumCertificate> certificate;
            for (const auto* signer : signers) {
                const auto vote = signed_vote(view,
                                              *signer,
                                              Vote { .network_id  = header.network_id,
                                                     .epoch       = header.epoch,
                                                     .height      = header.height,
                                                     .view        = header.view,
                                                     .header_hash = data.header_hash });
                certificate     = engine.accept_vote(vote).value().certificate;
                if (certificate.has_value())
                    break;
            }
            TEST_REQUIRE(certificate.has_value());
            const auto accepted = engine.accept_certificate(certificate.value()).value();
            TEST_REQUIRE_EQ(accepted.finalized.size(), index == 2 ? std::size_t(1) : std::size_t(0));
            if (index < 2)
                TEST_REQUIRE(!shadow.start_next_epoch(shadow.next_validators(), &state).value());
            previous_root  = header.section_root;
            previous_state = header.state_commitment;
        }
        const auto proofs = engine.finality_proofs_after(bootstrap.previous_finalized_height, 1).value();
        TEST_REQUIRE_EQ(proofs.size(), std::size_t(1));
        TEST_REQUIRE(engine.verify_finality_proof(proofs.front()));
        TEST_REQUIRE_EQ(hash_header(proofs.front().finalized_proposal.header), hash_header(last.header));

        const auto rotation =
            derive_safe_epoch_rotation(start, view.document(), shadow.next_validators(), last, state).value();
        const auto old_epoch = view.document().epoch;
        TEST_REQUIRE(shadow.start_next_epoch(rotation.validators, &state).value());
        TEST_REQUIRE_EQ(shadow.engine().validators().document().epoch, old_epoch + 1);
        return rotation.validators;
    }

    void check_staged_loss(const ActorId& network, const std::vector<Participant>& members) {
        const ConsensusCluster::Directory directory("two-fault-finalized");
        const auto                        root  = directory.file("shadow");
        auto                              start = make_network(network, { members.begin(), members.begin() + 10 });
        start.start_time_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                             std::chrono::system_clock::now().time_since_epoch())
                                                             .count());
        auto state          = start_mining_state(start).value();
        OpenConsensus::install(root, start, &members.front());
        auto shadow = ShadowConsensus::load(root, network).value();

        std::vector<const Participant*> signers;
        std::set<std::string>           online;
        for (std::size_t index = 0; index < 7; ++index) {
            signers.push_back(&members[index]);
            online.insert(members[index].validator_id());
        }

        auto time = start.start_time_ms + (InactiveEpochs + 1) * EpochMs;
        mark_active(state, time, online);
        const auto seven = finalize_epoch(*shadow, start, state, signers, time);
        TEST_REQUIRE_EQ(identities(seven), online);
        TEST_REQUIRE_EQ(shadow->engine().validators().active().size(), std::size_t(10));
        TEST_REQUIRE(!shadow->engine().validators().has_quorum(6));

        time += EpochMs + 1;
        mark_active(state, time, online);
        const auto upcoming = finalize_epoch(*shadow, start, state, signers, time);
        TEST_REQUIRE_EQ(identities(upcoming), online);
        const auto& stable = shadow->engine().validators();
        TEST_REQUIRE_EQ(identities(stable.document()), online);
        TEST_REQUIRE(stable.has_quorum(5));
        TEST_REQUIRE(!stable.has_quorum(4));

        const auto fourth = members[6].validator_id();
        online.erase(fourth);
        time += (InactiveEpochs + 1) * EpochMs;
        mark_active(state, time, online);
        TEST_REQUIRE_EQ(stake_participants(state, upcoming.epoch + 1, time).size(), std::size_t(6));

        const auto check_survivors = [&](unsigned mask, bool expected, const std::string& label) {
            auto current              = stable.document();
            current.epoch_duration_ms = 0;
            const auto      view      = ValidatorSetView::create(std::move(current)).value();
            const auto      voters    = signers_for(view, members, mask);
            ConsensusEngine engine(view,
                                   voters.front()->identity(),
                                   std::make_unique<SafetyStore>(directory.file(label)));
            TEST_REQUIRE(engine.initialize().has_value());
            const auto proposal = ConsensusCluster::propose(engine, label).value().first;
            check_ballots(engine, proposal, voters, expected);
        };
        auto survivor_mask = (1U << stable.active().size()) - 1;
        survivor_mask &= ~(1U << stable.index_of(fourth).value());
        check_survivors(survivor_mask & (survivor_mask - 1), true, "one-more-loss");
        const auto one_more_withheld = survivor_mask & (survivor_mask - 1);
        check_survivors(one_more_withheld & (one_more_withheld - 1), false, "two-withheld");

        signers.pop_back();
        const auto carried = finalize_epoch(*shadow, start, state, signers, time);
        TEST_REQUIRE_EQ(identities(carried), identities(upcoming));
        TEST_REQUIRE_EQ(shadow->engine().validators().active().size(), std::size_t(7));
    }

    void check_continuation(const ActorId& network, const std::vector<Participant>& members) {
        auto previous = make_network(network, members);
        auto state    = start_mining_state(previous).value();
        // Four original validators, with eight later deposits present at the final height.
        previous.participants.resize(4);
        std::vector<ActorId> actors;
        for (const auto& member : members)
            actors.push_back(member.record.actor_id);
        auto resume = [&] {
            const ContinuationV1 final_state { .previous_start_document_hash = hash_start_document(previous),
                                               .previous_final_header_hash   = std::string(64, 'f'),
                                               .state                        = MessagePack::serialize(state) };
            return make_continuation_start(previous,
                                           final_state,
                                           actors,
                                           previous.activation_dag_section + ShadowSectionInterval,
                                           std::string(64, 'b'),
                                           10'000,
                                           std::string(64, 'a'));
        };
        const auto next = resume();
        TEST_REQUIRE(next.has_value());
        TEST_REQUIRE(next->network_id == network);
        TEST_REQUIRE_EQ(next->activation_height, 1ULL);
        TEST_REQUIRE_EQ(next->participants.size(), members.size());
        TEST_REQUIRE(next->continuation->state == MessagePack::serialize(state));
        TEST_REQUIRE_EQ(start_mining_state(next.value()).value().stakes.size(), members.size());
        auto& stake        = state.stakes.at(actors.back().to_string());
        stake.release_time = 1;
        TEST_REQUIRE(!resume().has_value());
        stake.release_time = 0;
        stake.penalized    = true;
        TEST_REQUIRE(!resume().has_value());
        stake.penalized = false;
        stake.units += 1;
        TEST_REQUIRE(!resume().has_value());
        state.stakes.erase(actors.back().to_string());
        TEST_REQUIRE(!resume().has_value());
    }

    void check_bootstrap_reserve(const ActorId& network, const std::vector<Participant>& members) {
        auto start                   = make_network(network, members);
        start.stake.bootstrap_epochs = 2;
        const auto [first, second]   = start_validator_sets(start).value();
        TEST_REQUIRE_EQ(first.validators.size(), std::size_t(12));
        TEST_REQUIRE(ValidatorSetView::create(first).value().has_quorum(8));
        TEST_REQUIRE(!ValidatorSetView::create(first).value().has_quorum(7));
        const auto all    = identities(first);
        auto       state  = start_mining_state(start).value();
        const auto derive = [&](const ValidatorSet& current, const ValidatorSet& next, std::uint64_t time) {
            const Proposal last { .header = ConsensusHeader { .network_id   = network,
                                                              .epoch        = current.epoch,
                                                              .height       = 1,
                                                              .logical_time = time } };
            return derive_safe_epoch_rotation(start, current, next, last, state).value().validators;
        };
        const auto boot_time = (InactiveEpochs + 1) * EpochMs;
        mark_active(state, boot_time, all);
        const auto selected     = derive(first, second, boot_time);
        const auto selected_ids = identities(selected);
        TEST_REQUIRE_EQ(selected_ids.size(), std::size_t(11));
        const auto reserve = std::ranges::find_if(all, [&](const auto& id) {
            return !selected_ids.contains(id);
        });
        TEST_REQUIRE(reserve != all.end());

        const auto lost      = *selected_ids.begin();
        auto       remaining = all;
        remaining.erase(lost);
        const auto later = boot_time + (InactiveEpochs + 1) * EpochMs;
        mark_active(state, later, remaining);
        const auto replaced = derive(second, selected, later);
        TEST_REQUIRE_EQ(identities(replaced), remaining);
        TEST_REQUIRE(identities(replaced).contains(*reserve));
        TEST_REQUIRE_EQ(replaced.validators.size(), std::size_t(11));

        auto oversized  = first;
        oversized.epoch = selected.epoch;
        TEST_REQUIRE(!valid_reserve_committee_size(oversized, start.stake));
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    const auto               network = ActorId::create("0123456789abcdef0123456789abcdef01234567").value();
    std::vector<Participant> participants;
    for (std::size_t index = 0; index < 12; ++index) {
        const auto label = "two-fault-" + std::to_string(index);
        participants.push_back(make_participant(network, label, label, NativeCoinUnits));
    }

    TestSupport::Runner tests;
    tests.run("quorum boundaries and intersections", [&] {
        check_boundaries(network, participants);
    });
    tests.run("all four-loss cases in ten and eleven voters", [&] {
        check_loss_masks(network, participants);
    });
    tests.run("finalized three-plus-one loss and unchanged seven-member carry", [&] {
        check_staged_loss(network, participants);
    });
    tests.run("continue with twelve eligible stakes from the last final state", [&] {
        check_continuation(network, participants);
    });
    tests.run("bootstrap from twelve and promote a proved reserve", [&] {
        check_bootstrap_reserve(network, participants);
    });
    return tests.result();
}
