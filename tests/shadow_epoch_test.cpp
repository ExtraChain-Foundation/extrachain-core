#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "consensus/consensus_service.h"
#include "consensus/shadow_consensus.h"
#include "consensus/vrf.h"
#include "core/extrachain_node.h"
#include "open_consensus_support.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService& service, std::unique_ptr<ShadowConsensus> shadow) {
            service.consensus_ = std::move(shadow);
        }
        static std::unique_ptr<ShadowConsensus> detach(ConsensusService& service) {
            return std::move(service.consensus_);
        }
        static std::uint64_t mining_verifier_epoch(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            const auto      verifier = service.mining_verifier();
            return verifier.has_value() ? verifier.value()->active_validators().document().epoch : 0;
        }
        static auto respond(ConsensusService& service, const ShadowSyncRequest& request) {
            std::lock_guard lock(service.mutex_);
            return service.make_sync_response(request);
        }
        static void repair(ConsensusService& service, std::uint64_t epoch, const BootstrapHistoryPageV1& page) {
            {
                std::lock_guard lock(service.mutex_);
                service.epoch_repair_ = epoch;
            }
            service.repair_epoch_start(page);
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

    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-shadow-epoch-" + Utils::generate_random_hex(8));
    // The folder of a node is around it, and the voting record of a validator has to be outside of that one
    const auto root = directory / "consensus";
    std::filesystem::create_directories(root);
    try {
        Actor<KeyPrivate> network;
        network.create(ActorType::Service);
        for (const std::size_t size : std::initializer_list<std::size_t> { 1, 2, 3, 4, 15, 64 }) {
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
        check("a set has from one participant up to the maximum",
              !valid_committee_size(0) && valid_committee_size(1) && valid_committee_size(MaximumCommitteeSize)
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
                                      next_seed(hash_start_document(start),
                                                current.next_validators,
                                                end.value().front().finalized_proposal),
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
            const auto first_section = shadow.value()->epoch_starts().back().bootstrap.first_dag_section;
            check("historical section lookup changes at the exact epoch boundary",
                  first_section > 0 && shadow.value()->epoch_at_section(first_section - 1) == epoch
                      && shadow.value()->epoch_at_section(first_section) == epoch + 1
                      && shadow.value()->epoch_at_section(first_section + 1) == epoch + 1);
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

        // Two proposers of one last block send one header with two VRF proofs: the seed comes from the header
        {
            const auto end   = shadow.value()->epoch_starts().back().previous_end.value().finalized_proposal;
            auto       one   = end;
            auto       other = end;
            one.sortition_proof   = Vrf::prove(Vrf::generate_key(), "view").value();
            other.sortition_proof = Vrf::prove(Vrf::generate_key(), "view").value();
            auto later            = other;
            ++later.header.height;
            auto       set = shadow.value()->next_validators();
            const auto own = hash_start_document(start);
            check("two proposals of one last block give one seed",
                  next_seed(own, set, one) == next_seed(own, set, other));
            check("another last block gives another seed", next_seed(own, set, one) != next_seed(own, set, later));
            const auto test_network = ActorId(std::string("e4aaea28702b62c44d06c380d7fe112ea918f117"));
            const auto test_start =
                std::string("46020412841bf798dce5262ab557f24c645370e0b707e764dd024aa3d3a2e511");
            {
                std::ifstream     in(EXTRACHAIN_TEST_START_DOCUMENT, std::ios::binary);
                const std::string bytes { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
                const auto        document = MessagePack::deserialize<StartDocumentV1>(bytes);
                // The test network restarted on 14.12 with a new document: the rule of the old one stays out of it
                check("the carried start document of the test network takes the seed of the header",
                      document.has_value() && hash_start_document(document.value()) != test_start);
            }
            set.network_id = test_network;
            set.epoch      = 43;
            check("the test network keeps the seed of the proof before epoch 45",
                  next_seed(test_start, set, one) != next_seed(test_start, set, other));
            check("another network of the same actor takes the seed of the header from its first epochs",
                  next_seed(own, set, one) == next_seed(own, set, other));
            set.epoch = 44;
            check("the test network takes the seed of the header from epoch 45",
                  next_seed(test_start, set, one) == next_seed(test_start, set, other));
        }

        // The node took other participants of epoch 4 than the final blocks of epoch 3 name: here one participant
        // less; on the test network another proposal of the last block of epoch 2. It stopped at the epoch for good
        auto fewer = participants;
        fewer.pop_back();
        const auto named = make_validator_set(network.id(),
                                              4,
                                              OpenConsensus::records_of(fewer),
                                              shadow.value()->next_validators().seed,
                                              start.sortition,
                                              start.stake.epoch_duration_ms);
        run_epoch(3, hash_validator_set(named));
        check("the last block of epoch 3 is final", shadow.value()->engine().safety_state().finalized_height == 3);
        check("the node sees that the final blocks name other participants",
              shadow.value()->disputed_next_validators() == hash_validator_set(named));
        const auto halted = shadow.value()->start_next_epoch(after_next());
        check("the next epoch does not start with the participants the node took",
              !halted.has_value() && shadow.value()->engine().validators().document().epoch == 3);
        const auto disputed  = shadow.value()->epoch_starts().back();
        auto       confirmed = disputed;
        confirmed.next_validators = named;
        auto other_set            = disputed;
        fewer.pop_back();
        other_set.next_validators = make_validator_set(network.id(),
                                                       4,
                                                       OpenConsensus::records_of(fewer),
                                                       named.seed,
                                                       start.sortition,
                                                       start.stake.epoch_duration_ms);
        auto other_end         = confirmed;
        other_end.previous_end = shadow.value()->epoch_starts()[1].previous_end;
        check("a start with participants the final blocks do not name is refused",
              !shadow.value()->replace_current_start(other_set).has_value());
        check("a start after another last block is refused",
              !shadow.value()->replace_current_start(other_end).has_value());

        // A peer sends the start of epoch 3 while the activation of the node stops at that epoch
        shadow.value().reset();
        {
            const auto original = std::filesystem::current_path();
            std::filesystem::create_directories(root / "repair-node");
            std::filesystem::current_path(root / "repair-node");
            auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
            node->process();
            {
                ConsensusService       service(*node, root);
                BootstrapHistoryPageV1 answer { .network_id          = network.id(),
                                                .start_document_hash = hash_start_document(start),
                                                .after_epoch         = 2,
                                                .entries             = { other_set } };
                ConsensusStateTestFixture::repair(service, 3, answer);
                answer.entries = { confirmed };
                ConsensusStateTestFixture::repair(service, 3, answer);
                service.deactivate();
            }
            node->cleanUp();
            node.reset();
            std::filesystem::current_path(original);
        }
        shadow = ShadowConsensus::load(root, network.id());
        check("the node keeps the start the final blocks confirm",
              shadow.has_value()
                  && hash_validator_set(shadow.value()->next_validators()) == hash_validator_set(named)
                  && !shadow.value()->disputed_next_validators().has_value());
        const auto repaired = shadow.value()->start_next_epoch(after_next());
        check("then epoch 4 starts with the participants the final blocks name",
              repaired.has_value() && repaired.value()
                  && shadow.value()->engine().validators().hash() == hash_validator_set(named));

        // A light client that took the start of epoch 3 before the node took it again
        {
            const auto starts = shadow.value()->epoch_starts();
            auto       early  = LightClientVerifier::bootstrap(start);
            BootstrapHistoryPageV1 before { .network_id          = network.id(),
                                            .start_document_hash = hash_start_document(start),
                                            .after_epoch         = 1,
                                            .entries             = { starts[1], disputed } };
            BootstrapHistoryPageV1 after { .network_id          = network.id(),
                                           .start_document_hash = hash_start_document(start),
                                           .after_epoch         = 3,
                                           .entries             = { starts[3] } };
            check("a light client follows the participants the final block names, not the ones it derived",
                  early.has_value() && early.value().apply_history_page(before).has_value()
                      && early.value().apply_history_page(after).has_value()
                      && early.value().active_validators().hash() == hash_validator_set(named)
                      && LightClientVerifier::restore(early.value().snapshot()).has_value());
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

        // A node builds its mining verifier from the history its consensus checked, without the proofs again
        const auto from_checked = LightClientVerifier::from_checked_history(start, shadow.value()->epochs());
        check("the verifier of the checked history is the verifier of the whole check",
              from_checked.has_value()
                  && from_checked.value().active_validators().hash() == light.value().active_validators().hash()
                  && from_checked.value().trusted_height() == light.value().trusted_height()
                  && std::ranges::all_of(starts, [&](const EpochStartV1& entry) {
                         return !entry.previous_end.has_value()
                                || from_checked.value().verify_finality_proof(entry.previous_end.value());
                     }));
        check("it keeps a few ended epochs in memory and the others on the disk",
              starts.size() > 2 && from_checked.value().kept_epochs() <= 2 * LightKeptEpochs);

        // Each start checked the proof of every epoch end again: the history this node checked is marked, and one
        // changed after the mark is checked in full
        {
            const auto history_path = root / "epoch-history.msgpack";
            const auto write        = [&](const std::vector<EpochStartV1>& history) {
                std::ofstream file(history_path, std::ios::binary | std::ios::trunc);
                const auto    bytes = MessagePack::serialize(history);
                file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            };
            check("the node marks the epoch history it checked",
                  std::filesystem::exists(root / "epoch-history.checked"));
            auto changed = starts;
            auto& signature = changed[2].previous_end.value().decision_certificate.signatures.front();
            signature[signature.size() / 2] = signature[signature.size() / 2] == 'A' ? 'B' : 'A';
            write(changed);
            check("a history changed after the mark is checked again and refused",
                  !ShadowConsensus::load(root, network.id()).has_value());
            write(starts);
            check("the history the node checked loads without the check",
                  ShadowConsensus::load(root, network.id()).has_value());
        }

        // A phone keeps the last two epochs before the active one, and its saved state starts without the
        // history before them.
        auto phone = LightClientVerifier::bootstrap(start, LightHistory::Recent);
        check("a phone follows the epoch history of the node",
              phone.has_value() && phone.value().apply_history_page(page).has_value());
        const auto kept   = phone.value().snapshot();
        const auto active = kept.active_validators.epoch;
        check("the history has more epochs than a phone keeps", active > LightKeptEpochs + 1);
        check("a phone keeps only the two epochs before the active one",
              kept.recent_epochs.size() == LightKeptEpochs
                  && kept.recent_epochs.front().validators.epoch == active - 2
                  && kept.recent_epochs.back().validators.epoch == active - 1);
        check("a phone no longer checks proofs of the epochs before the kept ones",
              light.value().verify_finality_proof(starts[1].previous_end.value())
                  && !phone.value().verify_finality_proof(starts[1].previous_end.value()));
        const auto restored = LightClientVerifier::restore(kept);
        check("a phone starts from its saved state",
              restored.has_value()
                  && restored.value().active_validators().hash() == light.value().active_validators().hash()
                  && restored.value().trusted_height() == light.value().trusted_height());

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
                check("an epoch the node has not reached is not answered", !answer(5, 3).has_value());
                service.deactivate();
            }
            node->cleanUp();
            node.reset();
            std::filesystem::current_path(original);
        }

        // At an epoch change the verifier of mining proofs takes only the new start: checking the whole history
        // again held the lock of a node 1.6 s at epoch 38, longer with each epoch
        {
            shadow = ShadowConsensus::load(root, network.id());
            check("the node continues epoch 4",
                  shadow.has_value() && shadow.value()->engine().validators().document().epoch == 4);
            // Epoch 4 has the participants the final blocks of epoch 3 named: one less
            const auto everyone = participants;
            participants.pop_back();
            bool started = true;
            for (std::uint64_t epoch = 4; epoch < 12; ++epoch) {
                run_epoch(epoch, hash_validator_set(shadow.value()->next_validators()));
                participants    = everyone;
                const auto next = shadow.value()->start_next_epoch(after_next());
                started         = started && next.has_value() && next.value();
            }
            check("epochs 5 to 12 start", started && shadow.value()->engine().validators().document().epoch == 12);
            const auto original = std::filesystem::current_path();
            std::filesystem::create_directories(root / "verifier-node");
            std::filesystem::current_path(root / "verifier-node");
            auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
            node->process();
            {
                ConsensusService service(*node, root);
                const auto       timed = [&] {
                    const auto began = std::chrono::steady_clock::now();
                    const auto epoch = ConsensusStateTestFixture::mining_verifier_epoch(service);
                    return std::pair { epoch, std::chrono::steady_clock::now() - began };
                };
                ConsensusStateTestFixture::attach(service, std::move(shadow.value()));
                const auto whole = timed();
                shadow           = ConsensusStateTestFixture::detach(service);
                run_epoch(12, hash_validator_set(shadow.value()->next_validators()));
                const auto next = shadow.value()->start_next_epoch(after_next());
                ConsensusStateTestFixture::attach(service, std::move(shadow.value()));
                const auto added = timed();
                const auto ms    = [](auto duration) {
                    return static_cast<long long>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
                };
                std::printf("  mining verifier: 11 epochs %lld ms, then one more %lld ms\n",
                            ms(whole.second),
                            ms(added.second));
                check("the verifier of mining proofs follows the epochs",
                      whole.first == 12 && next.has_value() && next.value() && added.first == 13);
                // Both take a few milliseconds since the history comes checked, too little to compare them closely
                check("a new epoch does not check the whole history again for the verifier of mining proofs",
                      added.second < whole.second + std::chrono::milliseconds(50));
                service.deactivate();
            }
            node->cleanUp();
            node.reset();
            std::filesystem::current_path(original);
        }

        // A new node takes only the starts of the epochs from a peer, each one proven by the one before it. A
        // participant that lost its folder does not know what it signed, and votes only in epochs that begin later
        {
            shadow.value().reset();
            shadow              = ShadowConsensus::load(root, network.id());
            const auto recorded = shadow.value()->epoch_starts();
            const auto entries  = std::vector<EpochStartV1>(recorded.begin() + 1, recorded.end());
            const auto lost     = directory / "lost" / "consensus";
            using Step          = StagedHistory::Step;
            OpenConsensus::install(lost, start, &participants[1]);
            const auto takes = [&](const std::vector<EpochStartV1>& sent) {
                auto history = StagedHistory::begin(lost, start);
                return history.has_value() && history.value().take(start, sent).has_value();
            };
            const auto part = [&](std::size_t from, std::size_t to) {
                return std::vector<EpochStartV1>(entries.begin() + static_cast<std::ptrdiff_t>(from),
                                                 entries.begin() + static_cast<std::ptrdiff_t>(to));
            };
            check("a new node follows the starts of the epochs", entries.size() > 5 && takes(entries));
            auto changed = entries;
            changed.erase(changed.begin() + 3);
            check("it refuses a history without one epoch", !takes(changed));
            changed = entries;
            std::swap(changed[2], changed[3]);
            check("it refuses epochs in another order", !takes(changed));
            check("it refuses a history that begins later", !takes(part(1, entries.size())));
            changed = entries;
            changed[4].next_validators.validators.front().weight += 1;
            check("it refuses participants that the next epoch does not have", !takes(changed));
            changed = entries;
            changed[4].previous_end.value().finalized_proposal.state.account_state_root = "another";
            check("it refuses an end of an epoch with another state", !takes(changed));
            changed = entries;
            changed[4].previous_end.value().decision_certificate.signatures.pop_back();
            check("it refuses an end of an epoch with a signature less", !takes(changed));

            // Nobody signed the next participants in the last start of a page. The peer that made them up came first,
            // and every honest one after it seemed to lie
            {
                auto history = StagedHistory::begin(lost, start).value();
                auto false_page = part(0, 4);
                false_page.back().next_validators.validators.front().weight += 1;
                check("a page with a false last start looks like any other",
                      history.take(start, false_page) == Step::Extended);
                check("the next page begins with the last start once more",
                      history.ask_after() + 1 == false_page.back().validators.epoch);
                check("another version of the last start alone proves nothing",
                      history.take(start, part(3, 4)) == Step::Disputed
                          && history.take(start, { false_page.back() }) == Step::Same
                          && history.take(start, {}) == Step::Nothing);
                check("a later start proves the last one false",
                      history.take(start, part(3, entries.size())) == Step::Replaced
                          && history.size() == recorded.size()
                          && hash_validator_set(history.current().next_validators)
                                 == hash_validator_set(entries.back().next_validators));
                check("pages in turn give the same epochs", [&] {
                    auto paged = StagedHistory::begin(lost, start).value();
                    for (std::size_t from = 0; from < entries.size(); from += 2)
                        if (paged.take(start, part(from == 0 ? 0 : from - 1, std::min(from + 2, entries.size())))
                            != Step::Extended)
                            return false;
                    return paged.adopt(1).has_value();
                }());
                std::ifstream     file(lost / "epoch-history.msgpack", std::ios::binary);
                const std::string bytes { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
                check("the file is the one of a node that saw all epochs", bytes == MessagePack::serialize(recorded));
            }
            check("a history is taken once", [&] {
                auto again = StagedHistory::begin(lost, start);
                return again.has_value() && again.value().size() == recorded.size()
                       && !again.value().adopt(1).has_value();
            }());

            // The clock of the computer says 1970, and the epoch began long after that: still no vote in it
            const auto silent = [&] {
                const auto loaded = ShadowConsensus::load(lost, network.id());
                if (!loaded.has_value() || !loaded.value()->identity().has_value()
                    || loaded.value()->engine().validators().document().epoch != entries.back().validators.epoch)
                    throw std::runtime_error("the node does not go on from the epochs it took");
                return !loaded.value()->engine().identity().has_value();
            };
            check("a participant does not vote in the epoch it came back in", silent());
            check("it knows that it did not follow the live network yet", !ShadowConsensus::follows_live(lost));
            ShadowConsensus::mark_live(lost);
            check("it stays silent in that epoch also when it is live again",
                  ShadowConsensus::follows_live(lost) && silent());
            check("a node without a state start needs no mark", ShadowConsensus::follows_live(root));
        }
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "FAIL: %s\n", exception.what());
        ++failed;
    }

    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::printf("SHADOW EPOCH: %d pass, %d fail\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
