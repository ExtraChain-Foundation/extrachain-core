#include "consensus/light_client.h"
#include "consensus/voting_evidence.h"
#include "consensus/voting_rules.h"
#include "consensus_cluster.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>

using namespace ConsensusCluster;

namespace {
    struct Block {
        Proposal          proposal;
        SectionBatchData  batch;
        QuorumCertificate certificate;
    };

    // Engines with names. A faulty validator can have two engines with one key.
    class Network final {
    public:
        explicit Network(const Committee& committee)
            : committee_(committee)
            , directory_("fork") {
        }

        void add(const std::string& name, std::size_t validator) {
            engines_[name] = committee_.engine(validator, directory_.file(name));
        }

        ConsensusEngine& at(const std::string& name) {
            return *engines_.at(name);
        }

        Block certify(const std::string&              leader,
                      const std::string&              label,
                      const std::vector<std::string>& voters) {
            auto made = propose(at(leader), label);
            TEST_REQUIRE_MESSAGE(made.has_value(), leader + " cannot propose " + label);
            Block block { made.value().first, made.value().second, {} };
            bool  certified = false;
            for (const auto& voter : voters) {
                store_block(at(voter), block.proposal, block.batch);
                const auto vote = at(voter).accept_proposal(block.proposal);
                TEST_REQUIRE_MESSAGE(vote.has_value(), voter + " refuses " + label);
                const auto accepted = at(leader).accept_vote(vote.value());
                TEST_REQUIRE(accepted.has_value() && !accepted.value().double_vote.has_value());
                if (accepted.value().certificate.has_value()) {
                    block.certificate = accepted.value().certificate.value();
                    certified         = true;
                }
            }
            TEST_REQUIRE_MESSAGE(certified, label + " has no certificate");
            return block;
        }

        std::vector<FinalizedCheckpoint> deliver(const std::string& name, const Block& block) {
            store_block(at(name), block.proposal, block.batch);
            const auto accepted = at(name).accept_certificate(block.certificate);
            TEST_REQUIRE_MESSAGE(accepted.has_value(), name + " refuses a certificate");
            return accepted.value().finalized;
        }

        TimeoutCertificate time_out(const std::vector<std::string>& names) {
            std::optional<TimeoutCertificate> certificate;
            for (const auto& name : names) {
                const auto vote = at(name).make_timeout_vote();
                TEST_REQUIRE(vote.has_value());
                const auto accepted = at(names.front()).accept_timeout_vote(vote.value());
                TEST_REQUIRE(accepted.has_value());
                if (accepted.value().has_value())
                    certificate = accepted.value();
            }
            TEST_REQUIRE(certificate.has_value());
            for (const auto& name : names)
                TEST_REQUIRE(at(name).accept_timeout_certificate(certificate.value()).has_value());
            return certificate.value();
        }

    private:
        const Committee&                                        committee_;
        Directory                                               directory_;
        std::map<std::string, std::unique_ptr<ConsensusEngine>> engines_;
    };

    FinalityProof proof_of(const Block& first, const Block& second, const Block& third) {
        return FinalityProof { .finalized_proposal   = first.proposal,
                               .descendants          = { second.proposal, third.proposal },
                               .decision_certificate = third.certificate };
    }

    std::vector<std::string> without(std::vector<std::string> names, const std::string& name) {
        std::erase(names, name);
        return names;
    }

    // Two branches grow in turns: A1, B1, A2, B2, A3, B3. Only the leader of each block knows its
    // certificate at first, and the others time its view out. All validators are correct. The old rule
    // made A1 and B1 final here, because it did not need consecutive views.
    void branches_in_turns() {
        const Committee          committee(std::vector<std::uint64_t>(7, 1), [](const Committee& candidate) {
            for (std::uint64_t view = 1; view < 8; ++view)
                if (candidate.leader(view) == candidate.leader(view + 1))
                    return false;
            return true;
        });
        Network                  network(committee);
        std::vector<std::string> all;
        for (std::size_t index = 0; index < committee.size(); ++index) {
            all.push_back(std::to_string(index));
            network.add(all.back(), index);
        }
        const auto leader = [&](std::uint64_t view) {
            return std::to_string(committee.leader(view));
        };

        std::vector<Block> blocks;
        for (std::uint64_t view = 1; view <= 6; ++view) {
            auto voters = all;
            if (view > 1) {
                voters = without(all, leader(view - 1));
                // The certificate of the block before the last one arrives late.
                if (view > 2)
                    for (const auto& name : voters)
                        TEST_REQUIRE(network.deliver(name, blocks[view - 3]).empty());
                network.time_out(voters);
            }
            blocks.push_back(network.certify(leader(view), view % 2 == 1 ? "A" : "B", voters));
            TEST_REQUIRE_EQ(blocks.back().proposal.header.height, (view + 1) / 2);
            TEST_REQUIRE(network.deliver(leader(view), blocks.back()).empty());
        }
        const auto light = LightClientVerifier::bootstrap(committee.start()).value();
        TEST_REQUIRE(!light.verify_finality_proof(proof_of(blocks[0], blocks[2], blocks[4])));
        TEST_REQUIRE(!light.verify_finality_proof(proof_of(blocks[1], blocks[3], blocks[5])));
        for (const auto& name : all) {
            for (const auto& block : blocks)
                TEST_REQUIRE(network.deliver(name, block).empty());
            TEST_REQUIRE_EQ(network.at(name).safety_state().finalized_height, std::uint64_t(0));
            TEST_REQUIRE_EQ(network.at(name).safety_state().current_view, std::uint64_t(7));
            TEST_REQUIRE_EQ(network.at(name).safety_state().highest_certificate.value().view, std::uint64_t(6));
        }

        // Two more views after B3 are the first three consecutive views. They make the whole branch
        // final. The proofs of B1 and B2 contain more blocks.
        for (std::uint64_t view = 7; view <= 8; ++view) {
            const auto block = network.certify(leader(view), "B", all);
            for (const auto& name : all)
                TEST_REQUIRE_EQ(network.deliver(name, block).size(), std::size_t(view == 8 ? 3 : 0));
        }
        for (const auto& name : all) {
            const auto proofs = network.at(name).finality_proofs_after(0, 8);
            TEST_REQUIRE(proofs.has_value());
            TEST_REQUIRE_EQ(proofs.value().size(), std::size_t(3));
            for (std::size_t index = 0; index < proofs.value().size(); ++index) {
                const auto& proof = proofs.value()[index];
                TEST_REQUIRE_EQ(hash_header(proof.finalized_proposal.header),
                                blocks[2 * index + 1].batch.header_hash);
                TEST_REQUIRE_EQ(proof.descendants.size(), 4 - index);
                TEST_REQUIRE(light.verify_finality_proof(proof));
                auto changed = proof;
                changed.descendants.erase(changed.descendants.begin());
                TEST_REQUIRE(!light.verify_finality_proof(changed));
            }
        }
    }

    // Two of seven validators are faulty. Each uses one engine for each branch and leads views 2 to 5,
    // so it keeps the certificates of these blocks. No validator votes twice in one view.
    void two_faulty_validators() {
        std::set<std::size_t>    faulty;
        const Committee          committee(std::vector<std::uint64_t>(7, 1), [&](const Committee& candidate) {
            faulty.clear();
            for (std::uint64_t view = 2; view <= 5; ++view)
                faulty.insert(candidate.leader(view));
            return faulty.size() == 2 && !faulty.contains(candidate.leader(1))
                   && !faulty.contains(candidate.leader(6)) && candidate.leader(1) != candidate.leader(6);
        });
        Network                  network(committee);
        std::vector<std::string> honest;
        std::vector<std::string> faulty_a;
        std::vector<std::string> faulty_b;
        for (std::size_t index = 0; index < committee.size(); ++index) {
            const auto name = std::to_string(index);
            if (faulty.contains(index)) {
                faulty_a.push_back(name + "A");
                faulty_b.push_back(name + "B");
                network.add(faulty_a.back(), index);
                network.add(faulty_b.back(), index);
            } else {
                honest.push_back(name);
                network.add(name, index);
            }
        }
        const auto join = [](std::vector<std::string> left, const std::vector<std::string>& right) {
            left.insert(left.end(), right.begin(), right.end());
            return left;
        };
        const auto leader = [&](std::uint64_t view) {
            const auto index = committee.leader(view);
            return std::to_string(index) + (!faulty.contains(index) ? "" : view % 2 == 1 ? "A" : "B");
        };
        const auto first = leader(1);

        std::vector<Block> blocks;
        for (std::uint64_t view = 1; view <= 6; ++view) {
            const bool branch_a = view % 2 == 1;
            const auto active   = view == 2 ? without(honest, first) : honest;
            const auto voters   = join(active, branch_a ? faulty_a : faulty_b);
            if (view > 1) {
                if (view > 2)
                    for (const auto& name : voters)
                        TEST_REQUIRE(network.deliver(name, blocks[view - 3]).empty());
                network.time_out(voters);
            }
            blocks.push_back(network.certify(leader(view), branch_a ? "A" : "B", voters));
            if (view == 1)
                TEST_REQUIRE(network.deliver(first, blocks.back()).empty());
        }
        for (const auto& name : honest) {
            for (const auto& block : blocks)
                TEST_REQUIRE(network.deliver(name, block).empty());
            TEST_REQUIRE_EQ(network.at(name).safety_state().finalized_height, std::uint64_t(0));
        }
        const auto light = LightClientVerifier::bootstrap(committee.start()).value();
        TEST_REQUIRE(!light.verify_finality_proof(proof_of(blocks[0], blocks[2], blocks[4])));
        TEST_REQUIRE(!light.verify_finality_proof(proof_of(blocks[1], blocks[3], blocks[5])));
    }

    TimeoutCertificate sign_timeout(const Committee&                  committee,
                                    std::uint64_t                     view,
                                    const QuorumCertificate&          highest,
                                    const std::vector<std::uint64_t>& highest_views) {
        TimeoutCertificate certificate { .network_id          = committee.document().network_id,
                                         .epoch               = 1,
                                         .view                = view,
                                         .highest_certificate = highest,
                                         .signer_bitmap       = { 0 } };
        for (std::size_t position = 0; position < highest_views.size(); ++position) {
            const auto& validator = committee.view().active()[position];
            TimeoutVote vote { .network_id = certificate.network_id, .epoch = 1, .view = view };
            vote.highest_certificate.view = highest_views[position];
            vote                          = OpenConsensus::signed_timeout_vote(
                committee.view(), committee.participant(committee.index_of(validator.validator_id)), vote);
            certificate.signer_bitmap[0] |= static_cast<std::uint8_t>(1U << position);
            certificate.highest_views.push_back(highest_views[position]);
            certificate.signatures.push_back(vote.signature);
            certificate.sortition_proofs.push_back(vote.sortition_proof);
            certificate.seats.push_back(vote.seats);
        }
        return certificate;
    }

    // A leader cannot go back to an old parent. The timeout certificate shows the newer certificates of
    // correct validators. Their lock also refuses the block if all signers of the timeout hide them.
    void old_parent_is_refused() {
        const Committee          committee(std::vector<std::uint64_t>(7, 1), [](const Committee& candidate) {
            return candidate.leader(4) != candidate.leader(1) && candidate.leader(4) != candidate.leader(2);
        });
        const auto               attacker = committee.leader(4);
        Network                  network(committee);
        std::vector<std::string> others;
        for (std::size_t index = 0; index < committee.size(); ++index) {
            network.add(std::to_string(index), index);
            if (index != attacker)
                others.push_back(std::to_string(index));
        }
        std::vector<Block> chain;
        for (std::uint64_t view = 1; view <= 2; ++view) {
            chain.push_back(network.certify(std::to_string(committee.leader(view)), "A", others));
            for (const auto& name : others)
                TEST_REQUIRE(network.deliver(name, chain.back()).empty());
        }
        const auto timeout = network.time_out(others);
        TEST_REQUIRE_EQ(timeout.view, std::uint64_t(3));
        TEST_REQUIRE_EQ(timeout.highest_certificate.view, std::uint64_t(2));

        // The attacker knows only the genesis certificate, so its engine does not propose.
        auto& engine = network.at(std::to_string(attacker));
        TEST_REQUIRE(engine.accept_timeout_certificate(timeout).has_value());
        TEST_REQUIRE_EQ(engine.safety_state().current_view, std::uint64_t(4));
        const auto refused = propose(engine, "B");
        TEST_REQUIRE(!refused.has_value());
        TEST_REQUIRE_EQ(refused.error(), ConsensusError::DataUnavailable);

        const auto& view       = committee.view();
        const auto  genesis    = engine.genesis_certificate();
        const auto  old_parent = [&](const TimeoutCertificate& certificate) {
            auto proposal                     = chain.front().proposal;
            proposal.header.view              = 4;
            proposal.state.account_state_root = "other accounts";
            proposal.header.state_commitment  = hash_state_commitment(proposal.state);
            proposal.timeout_certificate      = certificate;
            return committee.sign_proposal(proposal, attacker, 4);
        };
        TEST_REQUIRE(verify_timeout_certificate(timeout, view, committee.bootstrap()));
        TEST_REQUIRE(!verify_proposal(old_parent(timeout), view, committee.bootstrap()));

        // One signer with a newer certificate is sufficient.
        const auto one_newer = sign_timeout(committee, 3, chain[1].certificate, { 0, 0, 0, 0, 2 });
        TEST_REQUIRE(verify_timeout_certificate(one_newer, view, committee.bootstrap()));
        TEST_REQUIRE(!verify_proposal(old_parent(one_newer), view, committee.bootstrap()));
        // The certificate cannot hide that signer.
        auto hidden                = one_newer;
        hidden.highest_certificate = genesis;
        TEST_REQUIRE(!verify_timeout_certificate(hidden, view, committee.bootstrap()));
        hidden.highest_views.back() = 0;
        TEST_REQUIRE(!verify_timeout_certificate(hidden, view, committee.bootstrap()));
        TEST_REQUIRE(!verify_timeout_certificate(sign_timeout(committee, 3, genesis, { 0, 0, 0, 0 }), view, committee.bootstrap()));

        // If all signers hide it, the block is valid, but each locked validator refuses it.
        const auto all_old = sign_timeout(committee, 3, genesis, { 0, 0, 0, 0, 0 });
        TEST_REQUIRE(verify_timeout_certificate(all_old, view, committee.bootstrap()));
        const auto hidden_block = old_parent(all_old);
        TEST_REQUIRE(verify_proposal(hidden_block, view, committee.bootstrap()));

        // A proposal needs the proposal seat of its own view, and only a timeout certificate permits a gap.
        const auto sign = [&](const Proposal& proposal, std::size_t proposer) {
            return committee.sign_proposal(proposal, proposer, proposal.header.view);
        };
        TEST_REQUIRE(verify_proposal(sign(hidden_block, attacker), view, committee.bootstrap()));
        TEST_REQUIRE(!verify_proposal(committee.sign_proposal(hidden_block, attacker, 3), view, committee.bootstrap()));
        auto no_timeout = hidden_block;
        no_timeout.timeout_certificate.reset();
        TEST_REQUIRE(!verify_proposal(sign(no_timeout, attacker), view, committee.bootstrap()));
        auto other_view                = hidden_block;
        other_view.timeout_certificate = sign_timeout(committee, 2, genesis, { 0, 0, 0, 0, 0 });
        TEST_REQUIRE(!verify_proposal(sign(other_view, attacker), view, committee.bootstrap()));
        auto direct = chain.front().proposal;
        TEST_REQUIRE(verify_proposal(sign(direct, committee.leader(1)), view, committee.bootstrap()));
        direct.timeout_certificate = all_old;
        TEST_REQUIRE(!verify_proposal(sign(direct, committee.leader(1)), view, committee.bootstrap()));
        auto batch        = chain.front().batch;
        batch.header_hash = hash_header(hidden_block.header);
        for (const auto& name : others) {
            TEST_REQUIRE_EQ(network.at(name).safety_state().locked_view, std::uint64_t(1));
            store_block(network.at(name), hidden_block, batch);
            const auto vote = network.at(name).accept_proposal(hidden_block);
            TEST_REQUIRE(!vote.has_value());
            TEST_REQUIRE_EQ(vote.error(), ConsensusError::UnsafeProposal);
        }
    }

    // Three of seven validators are faulty, which is more than one third. They make two conflicting
    // blocks final. The evidence proves faults of more than one third of the weight, and never of a
    // correct validator.
    void conflict_is_proved(bool same_view) {
        const Committee committee(std::vector<std::uint64_t>(7, 1));
        // Faulty validators sign without an engine, so each vote can be for any block.
        const std::set<std::size_t>    faulty { 0, 1, 2 };
        const std::vector<std::size_t> left { 0, 1, 2, 3, 4 };
        const std::vector<std::size_t> right { 0, 1, 2, 5, 6 };
        const auto&                    view = committee.view();

        const auto certify = [&](const Proposal& proposal, const std::vector<std::size_t>& voters) {
            QuorumCertificate certificate { .network_id    = view.document().network_id,
                                            .epoch         = 1,
                                            .height        = proposal.header.height,
                                            .view          = proposal.header.view,
                                            .header_hash   = hash_header(proposal.header),
                                            .signer_bitmap = { 0 } };
            for (std::size_t position = 0; position < view.active().size(); ++position) {
                const auto index = committee.index_of(view.active()[position].validator_id);
                if (std::ranges::find(voters, index) == voters.end())
                    continue;
                certificate.signer_bitmap[0] |= static_cast<std::uint8_t>(1U << position);
                const auto vote = OpenConsensus::signed_vote(view,
                                                             committee.participant(index),
                                                             Vote { .network_id  = certificate.network_id,
                                                                    .epoch       = 1,
                                                                    .height      = certificate.height,
                                                                    .view        = certificate.view,
                                                                    .header_hash = certificate.header_hash });
                certificate.signatures.push_back(vote.signature);
                certificate.sortition_proofs.push_back(vote.sortition_proof);
                certificate.seats.push_back(vote.seats);
            }
            TEST_REQUIRE(verify_certificate(certificate, view, committee.bootstrap()));
            return certificate;
        };
        const auto branch =
            [&](const std::string& label, std::uint64_t first_view, const std::vector<std::size_t>& voters) {
                std::pair<std::vector<Proposal>, QuorumCertificate> result;
                result.second = make_epoch_genesis_certificate(view, *committee.bootstrap());
                for (std::uint64_t step = 0; step < 3; ++step) {
                    Proposal proposal { .header             = { .network_id              = view.document().network_id,
                                                                .epoch                   = 1,
                                                                .height                  = step + 1,
                                                                .view                    = first_view + step,
                                                                .parent_certificate_hash = hash_certificate(result.second),
                                                                .section_root            = label },
                                        .parent_certificate = result.second };
                    result.second = certify(proposal, voters);
                    result.first.push_back(std::move(proposal));
                }
                return result;
            };

        const auto [first, first_decision]   = branch("A", 1, left);
        const auto [second, second_decision] = branch("B", same_view ? 2 : 4, right);
        for (const bool swapped : { false, true }) {
            const auto evidence = swapped
                                      ? conflict_evidence(second, second_decision, first, first_decision, view)
                                      : conflict_evidence(first, first_decision, second, second_decision, view);
            TEST_REQUIRE_EQ(evidence.double_votes.size(), std::size_t(same_view ? 3 : 0));
            TEST_REQUIRE_EQ(evidence.lock_violations.size(), std::size_t(same_view ? 0 : 3));
            std::uint64_t weight = 0;
            for (const auto& id : evidence.validators()) {
                TEST_REQUIRE(faulty.contains(committee.index_of(id)));
                weight += view.find(id)->weight;
            }
            TEST_REQUIRE(3 * weight > view.total_weight());
            for (auto fault : evidence.double_votes) {
                TEST_REQUIRE(verify_double_vote(fault, view));
                auto same   = fault;
                same.second = same.first;
                TEST_REQUIRE(!verify_double_vote(same, view));
                fault.second.view += 1;
                TEST_REQUIRE(!verify_double_vote(fault, view));
            }
            for (const auto& fault : evidence.lock_violations) {
                TEST_REQUIRE(verify_lock_violation(fault, view));
                // The two votes in the other order are allowed.
                auto reversed = fault;
                std::swap(reversed.earlier, reversed.later);
                TEST_REQUIRE(!verify_lock_violation(reversed, view));
                auto renewed                     = fault;
                renewed.later.parent_certificate = fault.earlier.parent_certificate;
                TEST_REQUIRE(!verify_lock_violation(renewed, view));
                auto unrelated = fault;
                unrelated.earlier_parent.view += 1;
                TEST_REQUIRE(!verify_lock_violation(unrelated, view));
            }
        }
    }

    // A false proof could take the stake of a correct validator. Its real votes, in any order and with
    // any other certificate, must never prove a fault.
    void correct_votes_prove_no_fault() {
        const Committee committee(std::vector<std::uint64_t>(4, 1));
        const auto&     view    = committee.view();
        const auto      context = [&](std::size_t              validator,
                                 std::uint64_t            number,
                                 const QuorumCertificate& parent,
                                 const std::string&       label) {
            VoteContext result { .header             = { .network_id              = view.document().network_id,
                                                              .epoch                   = 1,
                                                              .height                  = parent.height + 1,
                                                              .view                    = number,
                                                              .parent_certificate_hash = hash_certificate(parent),
                                                              .section_root            = label },
                                      .parent_certificate = parent };
            result.vote = Vote { .network_id   = view.document().network_id,
                                      .epoch        = 1,
                                      .height       = result.header.height,
                                      .view         = number,
                                      .header_hash  = hash_header(result.header),
                                      .validator_id = committee.id(validator) };
            result.vote = OpenConsensus::signed_vote(view, committee.participant(validator), result.vote);
            return result;
        };
        const auto certificate_of = [&](const VoteContext& block) {
            return QuorumCertificate { .network_id  = view.document().network_id,
                                       .epoch       = 1,
                                       .height      = block.header.height,
                                       .view        = block.header.view,
                                       .header_hash = block.vote.header_hash };
        };
        const auto               genesis = make_epoch_genesis_certificate(view, *committee.bootstrap());
        std::vector<VoteContext> chain;
        for (std::uint64_t number = 1; number <= 6; ++number)
            chain.push_back(context(0, number, chain.empty() ? genesis : certificate_of(chain.back()), "A"));

        TEST_REQUIRE(!verify_double_vote({ chain[0].vote, chain[1].vote }, view));
        // A faulty leader can show two blocks of one view to two correct validators.
        const auto other = context(1, 1, genesis, "B");
        TEST_REQUIRE(!verify_double_vote({ chain[0].vote, other.vote }, view));
        TEST_REQUIRE(verify_double_vote({ chain[0].vote, context(0, 1, genesis, "B").vote }, view));

        const auto violation = [&](std::size_t earlier, const VoteContext& later) {
            return LockViolation { .earlier            = chain[earlier],
                                   .earlier_parent     = chain[earlier - 1].header,
                                   .locked_certificate = chain[earlier - 1].parent_certificate,
                                   .later              = later };
        };
        for (std::size_t earlier = 1; earlier < chain.size(); ++earlier)
            for (const auto& later : chain)
                TEST_REQUIRE(!verify_lock_violation(violation(earlier, later), view));

        // The real fault: a vote for a block on genesis after a vote that locked view 2.
        const auto fault = violation(3, context(0, 7, genesis, "B"));
        TEST_REQUIRE(verify_lock_violation(fault, view));
        auto changed  = fault;
        changed.later = context(1, 7, genesis, "B");
        TEST_REQUIRE(!verify_lock_violation(changed, view));
        changed                              = fault;
        changed.later.vote.signature.front() = changed.later.vote.signature.front() == 'A' ? 'B' : 'A';
        TEST_REQUIRE(!verify_lock_violation(changed, view));
        // The header names its parent certificate, so nobody can add an older one to a correct vote.
        changed                          = violation(3, chain[5]);
        changed.later.parent_certificate = genesis;
        TEST_REQUIRE(!verify_lock_violation(changed, view));
        // A certificate with a newer view cannot become the lock. Here, the real lock is view 2, and
        // the vote with a parent of view 3 is correct.
        changed                    = violation(3, context(0, 7, certificate_of(chain[2]), "B"));
        changed.locked_certificate = certificate_of(chain[4]);
        TEST_REQUIRE(!verify_lock_violation(changed, view));
        changed.earlier_parent.parent_certificate_hash = hash_certificate(changed.locked_certificate);
        TEST_REQUIRE(!verify_lock_violation(changed, view));
        changed.earlier.parent_certificate.header_hash = hash_header(changed.earlier_parent);
        TEST_REQUIRE(!verify_lock_violation(changed, view));
    }

    // Four small validators are more than half of the committee but only 4/15 of its weight.
    void quorum_uses_weight() {
        const Committee committee({ 4, 4, 3, 1, 1, 1, 1 });
        const auto&     view = committee.view();
        TEST_REQUIRE_EQ(view.total_weight(), std::uint64_t(15));
        TEST_REQUIRE(!view.has_quorum(10));
        TEST_REQUIRE(view.has_quorum(11));

        Network network(committee);
        for (std::size_t index = 0; index < committee.size(); ++index)
            network.add(std::to_string(index), index);
        const auto leader   = std::to_string(committee.leader(1));
        auto       proposed = propose(network.at(leader), "A");
        TEST_REQUIRE(proposed.has_value());
        const auto& [proposal, batch] = proposed.value();
        std::uint64_t weight          = 0;
        // The smallest validators vote first, so five votes are not yet a quorum.
        for (const std::size_t index : { 6, 5, 4, 3, 2, 1, 0 }) {
            const auto name = std::to_string(index);
            store_block(network.at(name), proposal, batch);
            const auto vote = network.at(name).accept_proposal(proposal);
            TEST_REQUIRE(vote.has_value());
            const auto accepted = network.at(leader).accept_vote(vote.value());
            TEST_REQUIRE(accepted.has_value());
            weight += view.find(committee.id(index))->weight;
            TEST_REQUIRE_EQ(accepted.value().certificate.has_value(), view.has_quorum(weight));
        }

        // A change of a weight is another set.
        auto changed = committee.document();
        changed.validators.front().weight += 1;
        TEST_REQUIRE(hash_validator_set(changed) != hash_validator_set(committee.document()));

        // Each validator has the lowest proposal rank in proportion to its weight.
        std::map<std::string, std::uint64_t> views;
        for (std::uint64_t number = 1; number <= 3'000; ++number)
            ++views[committee.id(committee.leader(number))];
        for (const auto& validator : view.active()) {
            const auto expected = 200 * validator.weight;
            TEST_REQUIRE(views[validator.validator_id] > expected * 7 / 10
                         && views[validator.validator_id] < expected * 13 / 10);
        }
    }

    // Blocks after the last block of an epoch make it final, but they are never final. The epoch ends by
    // time: here its first block reaches the duration, so the first block is the last block.
    void epoch_stops_at_its_last_block() {
        Committee committee(std::vector<std::uint64_t>(4, 1));
        committee.set_epoch_duration(1);
        Directory                                     directory("epoch-end");
        std::vector<std::unique_ptr<ConsensusEngine>> engines;
        for (std::size_t index = 0; index < committee.size(); ++index)
            engines.push_back(committee.engine(index, directory.file(std::to_string(index))));
        std::vector<Block> chain;
        for (std::uint64_t view = 1; view <= 6; ++view) {
            auto&      leader = *engines[committee.leader(view)];
            const auto made   = propose(leader, "A");
            TEST_REQUIRE(made.has_value());
            Block block { made.value().first, made.value().second, {} };
            TEST_REQUIRE_EQ(block.proposal.header.last_height, std::uint64_t(1));
            for (auto& engine : engines) {
                store_block(*engine, block.proposal, block.batch);
                const auto vote = engine->accept_proposal(block.proposal);
                TEST_REQUIRE(vote.has_value());
                const auto accepted = leader.accept_vote(vote.value());
                TEST_REQUIRE(accepted.has_value());
                if (accepted.value().certificate.has_value())
                    block.certificate = accepted.value().certificate.value();
            }
            for (auto& engine : engines) {
                const auto accepted = engine->accept_certificate(block.certificate);
                TEST_REQUIRE(accepted.has_value() && !accepted.value().deferred);
                TEST_REQUIRE_EQ(accepted.value().finalized.size(), std::size_t(view == 3 ? 1 : 0));
            }
            chain.push_back(std::move(block));
        }
        for (const auto& engine : engines)
            TEST_REQUIRE_EQ(engine->safety_state().finalized_height, std::uint64_t(1));
        const auto light = LightClientVerifier::bootstrap(committee.start()).value();
        TEST_REQUIRE(light.verify_finality_proof(proof_of(chain[0], chain[1], chain[2])));
        TEST_REQUIRE(!light.verify_finality_proof(proof_of(chain[1], chain[2], chain[3])));

        // A block cannot continue the epoch as if it had no last block.
        auto changed               = chain[2].proposal;
        changed.header.last_height = 0;
        TEST_REQUIRE(extends_proposal(chain[1].proposal, chain[2].proposal));
        TEST_REQUIRE(!extends_proposal(chain[1].proposal, changed));
    }

    // A validator that sent a timeout vote must not vote in that view, also after a restart.
    void no_vote_after_a_timeout() {
        const Committee committee(std::vector<std::uint64_t>(4, 1));
        Directory       directory("timeout");
        const auto      leader = committee.leader(1);
        const auto      voter  = (leader + 1) % committee.size();
        auto            first  = committee.engine(leader, directory.file("leader"));
        auto            second = committee.engine(voter, directory.file("voter"));
        const auto      made   = propose(*first, "A");
        TEST_REQUIRE(made.has_value());
        store_block(*second, made.value().first, made.value().second);
        TEST_REQUIRE(second->make_timeout_vote().has_value());
        for (const bool restarted : { false, true }) {
            if (restarted) {
                second.reset();
                second = committee.engine(voter, directory.file("voter"));
            }
            const auto vote = second->accept_proposal(made.value().first);
            TEST_REQUIRE(!vote.has_value());
            TEST_REQUIRE_EQ(vote.error(), ConsensusError::UnsafeProposal);
        }

        // The same vote again, after a timeout of the same view, is not a new vote.
        store_block(*first, made.value().first, made.value().second);
        const auto vote = first->accept_proposal(made.value().first);
        TEST_REQUIRE(vote.has_value() && first->make_timeout_vote().has_value());
        const auto repeated = first->accept_proposal(made.value().first);
        TEST_REQUIRE(repeated.has_value() && repeated.value().signature == vote.value().signature);
    }

    // A vote for the third block must lock the first one at once. Otherwise the conflict evidence
    // would blame a correct validator.
    void vote_locks_its_parent_certificate() {
        const Committee                               committee(std::vector<std::uint64_t>(4, 1));
        Directory                                     directory("lock");
        std::vector<std::unique_ptr<ConsensusEngine>> engines;
        for (std::size_t index = 0; index < committee.size(); ++index)
            engines.push_back(committee.engine(index, directory.file(std::to_string(index))));
        // This validator never receives a separate certificate message, and it leads no view here.
        std::size_t quiet = 0;
        while (quiet == committee.leader(1) || quiet == committee.leader(2) || quiet == committee.leader(3))
            ++quiet;
        for (std::uint64_t view = 1; view <= 3; ++view) {
            auto&      leader = *engines[committee.leader(view)];
            const auto made   = propose(leader, "A");
            TEST_REQUIRE(made.has_value());
            std::optional<QuorumCertificate> certificate;
            for (auto& engine : engines) {
                store_block(*engine, made.value().first, made.value().second);
                const auto vote = engine->accept_proposal(made.value().first);
                TEST_REQUIRE(vote.has_value());
                const auto accepted = leader.accept_vote(vote.value());
                TEST_REQUIRE(accepted.has_value());
                if (accepted.value().certificate.has_value())
                    certificate = accepted.value().certificate;
            }
            for (std::size_t index = 0; index < engines.size(); ++index)
                if (index != quiet)
                    TEST_REQUIRE(engines[index]->accept_certificate(certificate.value()).has_value());
        }
        for (const bool restarted : { false, true }) {
            if (restarted) {
                engines[quiet].reset();
                engines[quiet] = committee.engine(quiet, directory.file(std::to_string(quiet)));
            }
            const auto& state = engines[quiet]->safety_state();
            TEST_REQUIRE_EQ(state.locked_view, std::uint64_t(1));
            TEST_REQUIRE_EQ(state.highest_certificate.value().view, std::uint64_t(2));
            TEST_REQUIRE_EQ(state.current_view, std::uint64_t(3));
        }
    }

    // A faulty validator can put another view or height into a vote for a known block. Its signature
    // must not make the certificate of the correct votes invalid.
    void wrong_vote_does_not_stop_a_certificate() {
        const Committee committee(std::vector<std::uint64_t>(4, 1));
        Directory       directory("wrong-vote");
        const auto      leader = committee.leader(1);
        auto            engine = committee.engine(leader, directory.file("leader"));
        const auto      made   = propose(*engine, "A");
        TEST_REQUIRE(made.has_value());
        std::size_t votes = 0;
        for (std::size_t index = 0; index < committee.size(); ++index) {
            Vote vote { .network_id   = committee.document().network_id,
                        .epoch        = 1,
                        .height       = 1,
                        .view         = 1,
                        .header_hash  = made.value().second.header_hash,
                        .validator_id = committee.id(index) };
            if (votes == 0) {
                auto wrong = vote;
                wrong.view = 2;
                wrong      = OpenConsensus::signed_vote(committee.view(), committee.participant(index), wrong);
                TEST_REQUIRE(!engine->accept_vote(wrong).has_value());
                wrong.view   = 1;
                wrong.height = 2;
                wrong        = OpenConsensus::signed_vote(committee.view(), committee.participant(index), wrong);
                TEST_REQUIRE(!engine->accept_vote(wrong).has_value());
                ++votes;
                continue;
            }
            vote                = OpenConsensus::signed_vote(committee.view(), committee.participant(index), vote);
            const auto accepted = engine->accept_vote(vote);
            TEST_REQUIRE(accepted.has_value());
            TEST_REQUIRE_EQ(accepted.value().certificate.has_value(), ++votes == 4);
        }
    }

    // One header can come with different timeout certificates. A node keeps its first copy, which can
    // already be on disk, and still accepts the certificate of the block.
    void second_copy_of_a_block_is_ignored() {
        const Committee          committee(std::vector<std::uint64_t>(4, 1));
        Network                  network(committee);
        std::vector<std::string> all;
        for (std::size_t index = 0; index < committee.size(); ++index) {
            all.push_back(std::to_string(index));
            network.add(all.back(), index);
        }
        const auto genesis = network.at("0").genesis_certificate();
        const auto first   = sign_timeout(committee, 1, genesis, { 0, 0, 0 });
        const auto second  = sign_timeout(committee, 1, genesis, { 0, 0, 0, 0 });
        for (const auto& name : all)
            TEST_REQUIRE(network.at(name).accept_timeout_certificate(first).has_value());
        const auto leader        = committee.leader(2);
        auto       block         = network.certify(std::to_string(leader), "A", all);
        auto       copy          = block.proposal;
        copy.timeout_certificate = second;
        copy.signature           = sign_payload(committee.key(leader), proposal_signing_payload(copy)).value();
        TEST_REQUIRE(verify_proposal(copy, committee.view(), committee.bootstrap()));
        TEST_REQUIRE(hash_header(copy.header) == block.batch.header_hash);
        for (const auto& name : all) {
            TEST_REQUIRE(network.at(name).observe_proposal(copy).has_value());
            TEST_REQUIRE(network.at(name).observe_certified_proposal(copy).has_value());
            TEST_REQUIRE(network.at(name).accept_certificate(block.certificate).has_value());
        }
    }

    // If too many validators are faulty, a node must see the other final chain and not follow it.
    void other_final_chain_is_reported() {
        const Committee committee(std::vector<std::uint64_t>(4, 1));
        Network         network(committee);
        for (const std::uint64_t fork_height : { 1, 2 }) {
            std::map<std::string, std::vector<Block>> chains;
            for (const std::string side : { "A", "B" }) {
                const auto               suffix = side + std::to_string(fork_height);
                std::vector<std::string> names;
                for (std::size_t index = 0; index < committee.size(); ++index) {
                    names.push_back(std::to_string(index) + suffix);
                    network.add(names.back(), index);
                }
                // Side B is longer, so its last certificate makes a block above the final height final.
                for (std::uint64_t view = 1; view <= (side == "A" ? 4 : 5); ++view) {
                    auto& chain = chains[side];
                    // With a common first block, both sides use the copy of side A.
                    if (view < fork_height && side == "B") {
                        chain.push_back(chains["A"].front());
                        for (const auto& name : names) {
                            store_block(network.at(name), chain.back().proposal, chain.back().batch);
                            TEST_REQUIRE(network.at(name).accept_proposal(chain.back().proposal).has_value());
                        }
                    } else {
                        chain.push_back(network.certify(std::to_string(committee.leader(view)) + suffix,
                                                        view < fork_height ? "common" : side,
                                                        names));
                    }
                    for (const auto& name : names)
                        network.deliver(name, chain.back());
                }
            }
            auto& engine = network.at("0A" + std::to_string(fork_height));
            TEST_REQUIRE_EQ(engine.safety_state().finalized_height, std::uint64_t(2));
            const auto before = MessagePack::serialize(engine.safety_state());
            for (const auto& block : chains["B"])
                if (!engine.proposal_for(block.batch.header_hash).has_value())
                    TEST_REQUIRE(engine.observe_certified_proposal(block.proposal).has_value());
            for (const std::size_t position : { 3, 4 }) {
                const auto accepted = engine.accept_certificate(chains["B"][position].certificate);
                TEST_REQUIRE(!accepted.has_value());
                TEST_REQUIRE_EQ(accepted.error(), ConsensusError::ConflictingFinality);
                TEST_REQUIRE(MessagePack::serialize(engine.safety_state()) == before);
            }
        }
    }
} // namespace

int main() {
    TestSupport::Runner runner;
    runner.run("two branches in turns are never both final", branches_in_turns);
    runner.run("two faulty validators of seven cannot make a conflict", two_faulty_validators);
    runner.run("a leader cannot go back to an old parent", old_parent_is_refused);
    runner.run("two votes in one view prove a conflict", [] {
        conflict_is_proved(true);
    });
    runner.run("votes against the lock prove a conflict", [] {
        conflict_is_proved(false);
    });
    runner.run("correct votes prove no fault", correct_votes_prove_no_fault);
    runner.run("a quorum and the leaders use the weights", quorum_uses_weight);
    runner.run("an epoch stops at its last block", epoch_stops_at_its_last_block);
    runner.run("a validator does not vote after its timeout", no_vote_after_a_timeout);
    runner.run("a vote locks its parent certificate", vote_locks_its_parent_certificate);
    runner.run("a wrong vote does not stop a certificate", wrong_vote_does_not_stop_a_certificate);
    runner.run("a second copy of a block is ignored", second_copy_of_a_block_is_ignored);
    runner.run("another final chain is reported", other_final_chain_is_reported);
    return runner.result();
}
