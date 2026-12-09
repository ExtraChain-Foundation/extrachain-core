#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "consensus/consensus_service.h"
#include "consensus/shadow_consensus.h"
#include "core/extrachain_node.h"
#include "open_consensus_support.h"
#include "utils/exc_utils.h"

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService& service, std::unique_ptr<ShadowConsensus> shadow) {
            service.consensus_ = std::move(shadow);
        }
        static auto respond(ConsensusService& service, const ShadowSyncRequest& request) {
            std::lock_guard lock(service.mutex_);
            return service.make_sync_response(request);
        }
    };
} // namespace ExtraChain::Consensus

// A node changes its epoch when the last block of the epoch is final, and a restart continues the newest
// epoch from the epoch history it wrote.
namespace {
    using namespace ExtraChain::Consensus;

    std::vector<std::pair<std::uint64_t, std::string>> sections_of(std::uint64_t height, std::uint64_t first) {
        std::vector<std::pair<std::uint64_t, std::string>> sections;
        for (auto section = first; section < first + ShadowSectionInterval; ++section)
            sections.emplace_back(section, "epoch-section-" + std::to_string(height) + '-' + std::to_string(section));
        return sections;
    }

    SectionBatchManifest batch_manifest(std::uint64_t height, std::uint64_t first, std::string previous_root) {
        const auto    sections = sections_of(height, first);
        std::uint64_t payload  = 0;
        for (const auto& [_, bytes] : sections)
            payload += bytes.size();
        const std::vector<std::string> hashes { "epoch-transaction-" + std::to_string(height) };
        return SectionBatchManifest {
            .first_section         = first,
            .last_section          = first + ShadowSectionInterval - 1,
            .transaction_hashes    = hashes,
            .transaction_root      = calculate_transaction_root(hashes),
            .data_root             = calculate_data_root(sections),
            .previous_section_root = std::move(previous_root),
            .payload_bytes         = payload,
        };
    }

    StateCommitmentV2 state_commitment(ConsensusEngine& engine, std::uint64_t height, std::string next_set_hash) {
        std::string previous;
        const auto& parent = engine.safety_state().highest_certificate;
        if (parent.has_value() && parent.value().phase != Phase::Genesis)
            previous = engine.proposal_for(parent.value().header_hash).value().header.state_commitment;
        else if (engine.epoch_bootstrap().has_value())
            previous = engine.epoch_bootstrap().value().previous_state_commitment;
        return StateCommitmentV2 {
            .network_id                = engine.validators().document().network_id,
            .epoch                     = engine.validators().document().epoch,
            .height                    = height,
            .previous_state_commitment = std::move(previous),
            .section_root              = "epoch-root-" + std::to_string(height),
            .account_state_root        = "epoch-accounts-" + std::to_string(height),
            .contract_state_root       = "epoch-contracts-" + std::to_string(height),
            .token_registry_root       = "epoch-tokens-" + std::to_string(height),
            .validator_set_hash        = engine.validators().hash(),
            .next_validator_set_hash   = std::move(next_set_hash),
        };
    }
} // namespace

int main() {
    int        passed = 0;
    int        failed = 0;
    const auto check  = [&](const std::string& name, bool result) {
        std::printf("  [%s] %s\n", result ? "PASS" : "FAIL", name.c_str());
        result ? ++passed : ++failed;
    };

    const auto root =
        std::filesystem::temp_directory_path() / ("extrachain-shadow-epoch-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(root);
    try {
        Actor<KeyPrivate> network;
        network.create(ActorType::Service);
        for (const std::size_t size : std::initializer_list<std::size_t> { 3, 4, 15, 64, 65 }) {
            std::vector<OpenConsensus::Participant> sized;
            for (std::size_t index = 0; index < size; ++index)
                sized.push_back(OpenConsensus::random_participant(network.id(), "sized-" + std::to_string(index)));
            const auto view     = ValidatorSetView::create(OpenConsensus::make_set(network.id(), 1, sized));
            const bool accepted = view.has_value();
            const bool quorum   = !accepted
                                || (view.value().has_quorum(2 * size / 3 + 1) && !view.value().has_quorum(2 * size / 3));
            check("a committee of " + std::to_string(size) + " participants is "
                      + (valid_committee_size(size) ? "accepted" : "rejected"),
                  accepted == valid_committee_size(size) && quorum);
        }
        check("a set has from four participants up to the maximum",
              !valid_committee_size(3) && valid_committee_size(4) && valid_committee_size(MaximumCommitteeSize)
                  && !valid_committee_size(MaximumCommitteeSize + 1));

        // The node is the first participant. An epoch of one millisecond ends at its first block.
        std::vector<OpenConsensus::Participant> participants;
        for (std::size_t index = 0; index < 7; ++index)
            participants.push_back(OpenConsensus::random_participant(network.id(), "node-" + std::to_string(index)));
        auto start                    = OpenConsensus::make_start(network.id(), participants);
        start.stake.epoch_duration_ms = 1;
        OpenConsensus::install(root, start, &participants.front());
        auto shadow = ShadowConsensus::load(root, network.id());
        check("the node loads its start document", shadow.has_value());
        check("a document of the build belongs only to its own network",
              !builtin_start_document(network.id()).has_value());
        check("no epoch starts before the last block is final",
              shadow.value()->start_next_epoch(shadow.value()->next_validators()).value_or(true) == false);

        // Each epoch: three blocks of seven participants. The first block is the last block of the epoch,
        // and the two blocks after it make it final.
        const auto run_epoch = [&](std::uint64_t epoch, const std::string& next_set_hash) {
            const auto                                    current   = shadow.value()->epoch_starts().back();
            const auto                                    view      = ValidatorSetView::create(current.validators).value();
            const auto&                                   bootstrap = current.bootstrap;
            std::vector<std::unique_ptr<ConsensusEngine>> peers;
            for (std::size_t index = 1; index < participants.size(); ++index) {
                peers.push_back(std::make_unique<ConsensusEngine>(
                    view,
                    participants[index].identity(),
                    std::make_unique<SafetyStore>(root / ("peer-" + std::to_string(epoch) + '-' + std::to_string(index)
                                                          + ".sqlite")),
                    ConsensusEngine::ProposalValidator {},
                    bootstrap));
                check("a peer of the epoch initializes", peers.back()->initialize().has_value());
            }
            const auto engine_at = [&](std::size_t index) -> ConsensusEngine& {
                return index == 0 ? shadow.value()->engine() : *peers[index - 1];
            };
            auto first         = bootstrap.first_dag_section;
            auto previous_root = bootstrap.previous_section_root;
            for (auto height = bootstrap.activation_height; height < bootstrap.activation_height + 3; ++height) {
                const auto leader =
                    OpenConsensus::leader(view, participants, height - bootstrap.previous_finalized_height);
                const auto proposal = engine_at(leader).make_proposal(
                    batch_manifest(height, first, previous_root),
                    state_commitment(engine_at(leader), height, next_set_hash));
                check("the leader proposes", proposal.has_value());
                if (!proposal.has_value())
                    return;
                check("the first block of the epoch is its last block",
                      proposal.value().header.last_height == bootstrap.activation_height);
                const SectionBatchData data { .header_hash = hash_header(proposal.value().header),
                                              .manifest    = proposal.value().batch,
                                              .sections    = sections_of(height, first) };
                std::optional<QuorumCertificate> certificate;
                for (std::size_t index = 0; index < participants.size(); ++index) {
                    auto& engine = engine_at(index);
                    if (index != leader)
                        check("a participant observes the proposal", engine.observe_proposal(proposal.value()).has_value());
                    check("a participant stages the batch", engine.stage_batch(data).has_value());
                    const auto vote = engine.accept_proposal(proposal.value());
                    check("a participant votes", vote.has_value());
                    if (!vote.has_value())
                        continue;
                    const auto accepted = engine_at(leader).accept_vote(vote.value());
                    if (accepted.has_value() && accepted.value().certificate.has_value())
                        certificate = accepted.value().certificate;
                }
                check("the votes form a certificate", certificate.has_value());
                if (!certificate.has_value())
                    return;
                for (std::size_t index = 0; index < participants.size(); ++index)
                    check("a participant accepts the certificate",
                          engine_at(index).accept_certificate(certificate.value()).has_value());
                first += ShadowSectionInterval;
                previous_root = "epoch-root-" + std::to_string(height);
            }
        };

        // The participants of the epoch after next come from the stake state of the last block; here they do
        // not change.
        const auto after_next = [&] {
            const auto  current = shadow.value()->epoch_starts().back();
            const auto  end     = shadow.value()->engine().finality_proofs_after(
                shadow.value()->engine().safety_state().finalized_height - 1, 1);
            return make_validator_set(network.id(),
                                      current.next_validators.epoch + 1,
                                      OpenConsensus::records_of(participants),
                                      next_seed(current.next_validators.seed,
                                                end.value().front().finalized_proposal.sortition_proof),
                                      start.sortition,
                                      start.stake.epoch_duration_ms);
        };

        for (std::uint64_t epoch = 1; epoch <= 2; ++epoch) {
            run_epoch(epoch, hash_validator_set(shadow.value()->next_validators()));
            const auto& state = shadow.value()->engine().safety_state();
            check("the last block of epoch " + std::to_string(epoch) + " is final",
                  state.finalized_height == epoch && shadow.value()->engine().validators().document().epoch == epoch);
            auto other_seed = after_next();
            other_seed.seed = Utils::calculate_hash("another seed");
            const auto refused = shadow.value()->start_next_epoch(other_seed);
            check("a node refuses participants of another seed",
                  !refused.has_value() && refused.error() == ConsensusError::InvalidValidatorSet
                      && shadow.value()->engine().validators().document().epoch == epoch);
            const auto started = shadow.value()->start_next_epoch(after_next());
            check("the final last block starts epoch " + std::to_string(epoch + 1),
                  started.has_value() && started.value()
                      && shadow.value()->engine().validators().document().epoch == epoch + 1
                      && shadow.value()->engine().genesis_certificate().height == epoch);
            shadow.value().reset();
            shadow = ShadowConsensus::load(root, network.id());
            check("a restart continues epoch " + std::to_string(epoch + 1) + " from the epoch history",
                  shadow.has_value() && shadow.value()->engine().validators().document().epoch == epoch + 1
                      && shadow.value()->epoch_starts().size() == epoch + 1
                      && shadow.value()->next_validators().epoch == epoch + 2
                      && std::filesystem::exists(root / ("safety-epoch-" + std::to_string(epoch + 1) + ".sqlite")));
        }

        // A light client takes the same epochs from the history of the node.
        auto                   light = LightClientVerifier::bootstrap(start);
        BootstrapHistoryPageV1 page { .network_id          = network.id(),
                                      .start_document_hash = hash_start_document(start),
                                      .after_epoch         = 1 };
        const auto             starts = shadow.value()->epoch_starts();
        page.entries.assign(starts.begin() + 1, starts.end());
        check("a light client follows the epoch history of the node",
              light.has_value() && light.value().apply_history_page(page).has_value()
                  && light.value().active_validators().hash() == shadow.value()->engine().validators().hash());

        // A node that missed the end of an epoch asks for that epoch. Answered only for the current one, a
        // validator behind at the end of epoch 2 and every phone that mines stayed behind for good
        {
            const auto original = std::filesystem::current_path();
            std::filesystem::create_directories(root / "node");
            std::filesystem::current_path(root / "node");
            auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
            node->process();
            {
                ConsensusService service(*node, root);
                ConsensusStateTestFixture::attach(service, std::move(shadow.value()));
                const auto answer = [&](std::uint64_t epoch, std::uint64_t height) {
                    return ConsensusStateTestFixture::respond(
                        service,
                        ShadowSyncRequest { .network_id = network.id(), .epoch = epoch, .finalized_height = height });
                };
                const auto first  = answer(1, 0);
                const auto second = answer(2, 1);
                check("a past epoch is answered from the store of that epoch",
                      first.has_value() && first.value().proofs.size() == 1 && first.value().batches.size() == 1
                          && first.value().proofs.front().finalized_proposal.header.epoch == 1
                          && second.has_value() && second.value().proofs.size() == 1
                          && second.value().proofs.front().finalized_proposal.header.height == 2);
                check("an epoch the node has not reached is not answered", !answer(4, 2).has_value());
                service.deactivate();
            }
            node->cleanUp();
            node.reset();
            std::filesystem::current_path(original);
        }
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "FAIL: %s\n", exception.what());
        ++failed;
    }

    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::printf("SHADOW EPOCH: %d pass, %d fail\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
