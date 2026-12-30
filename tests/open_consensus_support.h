#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "consensus/light_client.h"
#include "consensus/mining_replay.h"
#include "consensus/mining_state.h"
#include "consensus/shadow_consensus.h"
#include "consensus/validator_set.h"
#include "consensus/vrf.h"
#include "utils/exc_utils.h"
#include "voting_guard_folder.h"

// Participants and start documents for tests and stands. Every participant has a seat in every step:
// the expected seats are the total weight, so each unit of weight is drawn, and a test knows the
// quorum exactly as with fixed weights.
namespace OpenConsensus {
    using namespace ExtraChain::Consensus;

    struct Participant {
        Actor<KeyPrivate> actor;
        KeyPrivate        key;
        Vrf::KeyPair      vrf;
        ValidatorRecord   record;

        [[nodiscard]] std::string validator_id() const {
            return record.validator_id;
        }

        [[nodiscard]] ValidatorIdentity identity() const {
            return ValidatorIdentity { .validator_id = record.validator_id, .key = key, .vrf = vrf };
        }

        [[nodiscard]] IdentityDocument identity_document() const {
            return IdentityDocument { .validator_id = record.validator_id, .key = key, .vrf_seed = vrf.seed };
        }
    };

    // The keys depend only on the label, so a test can repeat a committee.
    inline Participant make_participant(const ActorId&     network,
                                        const std::string& label,
                                        std::string        node_identifier,
                                        std::uint64_t      weight = 1) {
        const MasterSeed master {};
        Participant      participant;
        participant.actor.generate_from_seed(master, label + "-actor", ActorType::Service);
        participant.key.generate_seed(master, label + "-key");
        participant.vrf = Vrf::key_from_seed(Utils::calculate_hash(label + "-vrf").substr(0, Vrf::SeedBytes)).value();
        participant.record = make_validator_record(network,
                                                   participant.actor,
                                                   participant.key,
                                                   participant.vrf.public_key,
                                                   std::move(node_identifier))
                                 .value();
        participant.record.weight = weight;
        return participant;
    }

    inline Participant random_participant(const ActorId& network, std::string node_identifier, std::uint64_t weight = 1) {
        Participant participant;
        participant.actor.create(ActorType::Service);
        participant.key.generate_random();
        participant.vrf    = Vrf::generate_key();
        participant.record = make_validator_record(network,
                                                   participant.actor,
                                                   participant.key,
                                                   participant.vrf.public_key,
                                                   std::move(node_identifier))
                                 .value();
        participant.record.weight = weight;
        return participant;
    }

    inline std::uint64_t total_weight(const std::vector<Participant>& participants) {
        std::uint64_t total = 0;
        for (const auto& participant : participants)
            total += participant.record.weight;
        return total;
    }

    // Seats for everybody in each step; a quorum of more than two thirds of the weight.
    inline SortitionParameters full_seats(std::uint64_t total) {
        return SortitionParameters { .expected_seats = total, .quorum_seats = total * 2 / 3 + 1, .proposal_seats = total };
    }

    inline std::vector<ValidatorRecord> records_of(const std::vector<Participant>& participants) {
        std::vector<ValidatorRecord> records;
        for (const auto& participant : participants)
            records.push_back(participant.record);
        return records;
    }

    inline ValidatorSet make_set(const ActorId&                  network,
                                 std::uint64_t                   epoch,
                                 const std::vector<Participant>& participants,
                                 std::uint64_t                   epoch_duration_ms = 0) {
        return make_validator_set(network,
                                  epoch,
                                  records_of(participants),
                                  Utils::calculate_hash("test-seed-" + std::to_string(epoch)),
                                  full_seats(total_weight(participants)),
                                  epoch_duration_ms);
    }

    inline StartDocumentV1 make_start(const ActorId&                  network,
                                      const std::vector<Participant>& participants,
                                      std::uint64_t                   activation_section = ShadowSectionInterval,
                                      std::string                     boundary_root      = "activation") {
        StartDocumentV1 start {
            .network_id             = network,
            .activation_dag_section = activation_section,
            .boundary_section_root  = std::move(boundary_root),
            .proposal_timeout_ms    = 2'000,
            .maximum_timeout_ms     = 16'000,
            .maximum_batch_bytes    = 4ULL * 1024ULL * 1024ULL,
            .sortition              = full_seats(total_weight(participants)),
            .seed                   = Utils::calculate_hash("test-start-" + network.to_string()),
            .participants           = records_of(participants),
        };
        start.stake.minimum_stake_units = 1;
        // A test epoch never ends by time: the tests end it with an explicit last block.
        start.stake.epoch_duration_ms = 1ULL << 50;
        return start;
    }

    // The start document and, for a participant, its keys.
    inline void install(const std::filesystem::path& directory,
                        const StartDocumentV1&       start,
                        const Participant*           participant = nullptr) {
        if (!ShadowConsensus::write_start_document(directory, start).has_value()
            || (participant != nullptr
                && !ShadowConsensus::write_identity(directory, participant->identity_document()).has_value()))
            throw std::runtime_error("cannot install the start document");
    }

    // A vote of a participant with its seats of the vote step, signed.
    inline Vote signed_vote(const ValidatorSetView& validators, const Participant& participant, Vote vote) {
        const auto* record = validators.find(participant.validator_id());
        if (record == nullptr)
            throw std::runtime_error("the participant is not in the set");
        const auto ticket = draw_seats(validators, *record, participant.vrf, vote.view, Sortition::Step::Vote);
        if (!ticket.has_value())
            throw std::runtime_error("the participant has no vote seat");
        vote.validator_id    = participant.validator_id();
        vote.sortition_proof = ticket.value().proof;
        vote.seats           = ticket.value().seats;
        vote.signature = sign_payload(participant.key, vote_signing_payload(vote, validators.hash())).value();
        return vote;
    }

    inline TimeoutVote signed_timeout_vote(const ValidatorSetView& validators,
                                           const Participant&      participant,
                                           TimeoutVote             vote) {
        const auto* record = validators.find(participant.validator_id());
        if (record == nullptr)
            throw std::runtime_error("the participant is not in the set");
        const auto ticket =
            draw_seats(validators, *record, participant.vrf, vote.view, Sortition::Step::TimeoutVote);
        if (!ticket.has_value())
            throw std::runtime_error("the participant has no timeout seat");
        vote.validator_id    = participant.validator_id();
        vote.sortition_proof = ticket.value().proof;
        vote.seats           = ticket.value().seats;
        vote.signature       = sign_payload(participant.key, timeout_vote_signing_payload(vote)).value();
        return vote;
    }

    inline std::string leader_id(const ValidatorSetView&         validators,
                                 const std::vector<Participant>& participants,
                                 std::uint64_t                   view);

    // The participant with the lowest proposal rank of a view: the one whose block the others vote for.
    inline std::size_t leader(const ValidatorSetView&         validators,
                              const std::vector<Participant>& participants,
                              std::uint64_t                   view) {
        std::size_t best = participants.size();
        std::string best_rank;
        for (std::size_t index = 0; index < participants.size(); ++index) {
            const auto* record = validators.find(participants[index].validator_id());
            if (record == nullptr)
                continue;
            const auto ticket =
                draw_seats(validators, *record, participants[index].vrf, view, Sortition::Step::Proposal);
            if (!ticket.has_value())
                continue;
            const auto rank = validators.proposal_rank(*record, view, ticket.value().proof);
            if (!rank.empty() && (best == participants.size() || rank < best_rank)) {
                best      = index;
                best_rank = rank;
            }
        }
        return best;
    }
    inline std::string leader_id(const ValidatorSetView&         validators,
                                 const std::vector<Participant>& participants,
                                 std::uint64_t                   view) {
        return participants.at(leader(validators, participants, view)).validator_id();
    }

    inline const KeyPrivate& key_of(const std::vector<Participant>& participants, const std::string& validator_id) {
        for (const auto& participant : participants)
            if (participant.validator_id() == validator_id)
                return participant.key;
        throw std::runtime_error("unknown participant");
    }

    // The proof of the proposal seat of a participant in a view, for a proposal that a test builds itself.
    inline std::string proposal_proof(const ValidatorSetView&         validators,
                                      const std::vector<Participant>& participants,
                                      const std::string&              validator_id,
                                      std::uint64_t                   view) {
        for (const auto& participant : participants) {
            if (participant.validator_id() != validator_id)
                continue;
            const auto* record = validators.find(validator_id);
            if (record == nullptr)
                break;
            const auto ticket = draw_seats(validators, *record, participant.vrf, view, Sortition::Step::Proposal);
            if (!ticket.has_value())
                break;
            return ticket.value().proof;
        }
        throw std::runtime_error("the participant has no proposal seat");
    }

    inline const Participant& participant_of(const std::vector<Participant>& participants,
                                             const std::string&              validator_id) {
        for (const auto& participant : participants)
            if (participant.validator_id() == validator_id)
                return participant;
        throw std::runtime_error("unknown participant");
    }

    // A certificate of the first `count` participants of the set, in the order of the set.
    inline QuorumCertificate certify(const ValidatorSetView&         validators,
                                     const std::vector<Participant>& participants,
                                     const Vote&                     vote,
                                     std::size_t                     count) {
        QuorumCertificate certificate { .network_id    = vote.network_id,
                                        .epoch         = vote.epoch,
                                        .height        = vote.height,
                                        .view          = vote.view,
                                        .phase         = vote.phase,
                                        .header_hash   = vote.header_hash,
                                        .signer_bitmap = std::vector<std::uint8_t>((validators.active().size() + 7) / 8) };
        for (std::size_t position = 0; position < count && position < validators.active().size(); ++position) {
            const auto signed_one = signed_vote(
                validators, participant_of(participants, validators.active()[position].validator_id), vote);
            certificate.signer_bitmap[position / 8] |= static_cast<std::uint8_t>(1U << (position % 8));
            certificate.signatures.push_back(signed_one.signature);
            certificate.sortition_proofs.push_back(signed_one.sortition_proof);
            certificate.seats.push_back(signed_one.seats);
        }
        return certificate;
    }

    // The proposal of the participant with the lowest rank of its view, signed.
    inline Proposal signed_proposal(const ValidatorSetView&         validators,
                                    const std::vector<Participant>& participants,
                                    Proposal                        proposal) {
        const auto& proposer     = participants.at(leader(validators, participants, proposal.header.view));
        proposal.proposer_id     = proposer.validator_id();
        proposal.sortition_proof = proposal_proof(validators, participants, proposal.proposer_id, proposal.header.view);
        proposal.signature       = sign_payload(proposer.key, proposal_signing_payload(proposal)).value();
        return proposal;
    }

    // The mining state of a test chain without mining records. The first block keeps the start state; each
    // later block replays its sections. A block carries the root, so a node can apply its proof.
    class MiningTrack {
    public:
        explicit MiningTrack(const StartDocumentV1& start)
            : policy_(start.mining_policy)
            , verifier_(LightClientVerifier::bootstrap(start).value())
            , state_(configure_mining_state(start.network_id,
                                            start.activation_dag_section,
                                            start.mining_policy,
                                            start.stake,
                                            start.participants)
                         .value()) {
        }

        std::string root_after(const SectionBatchData& batch, bool first_block) {
            if (!first_block) {
                const auto no_finality = [](std::uint64_t) {
                    return std::expected<std::optional<FinalityProof>, ConsensusError> { std::nullopt };
                };
                auto replayed = replay_mining_batch(state_, policy_, batch, no_finality, verifier_);
                if (!replayed.has_value())
                    throw std::runtime_error("cannot replay the mining state");
                state_ = std::move(replayed.value());
            }
            return mining_state_root(state_);
        }

    private:
        std::optional<MiningEmissionPolicy> policy_;
        LightClientVerifier                 verifier_;
        MiningState                         state_;
    };
} // namespace OpenConsensus
