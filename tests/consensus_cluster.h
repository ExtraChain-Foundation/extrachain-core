#pragma once

#include <map>

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "consensus/consensus_engine.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/exc_utils.h"

// A signed committee and blocks with fixed content for tests that use the engine directly.
namespace ConsensusCluster {
    using namespace ExtraChain::Consensus;

    class Committee final {
    public:
        // The keys decide the leaders, so some tests need a committee with given leaders. The keys
        // depend only on the seed.
        explicit Committee(const std::vector<std::uint64_t>&            weights,
                           const std::function<bool(const Committee&)>& accepted = {},
                           std::uint64_t                                seed     = 1) {
            std::size_t attempt = 0;
            do {
                create(weights, std::to_string(seed) + '-' + std::to_string(attempt++) + '-');
            } while (accepted && !accepted(*this));
        }

        [[nodiscard]] std::size_t size() const {
            return participants_.size();
        }

        [[nodiscard]] const ValidatorSet& document() const {
            return document_;
        }

        // The DAG root of the section before the first block. The first set does not change.
        void set_boundary_root(std::string root) {
            start_.boundary_section_root = std::move(root);
            bootstrap_                   = make_start_bootstrap(start_, document_);
        }

        // The start of the first epoch: its genesis certificate and its first sections.
        [[nodiscard]] const EpochBootstrapV1* bootstrap() const {
            return &bootstrap_;
        }

        // The start document of the committee: a ShadowConsensus loaded from it has the same first set.
        [[nodiscard]] const StartDocumentV1& start() const {
            return start_;
        }

        [[nodiscard]] const ValidatorSetView& view() const {
            return view_.front();
        }

        [[nodiscard]] std::string id(std::size_t index) const {
            return participants_.at(index).validator_id();
        }

        // The ranks need one VRF proof of each participant, so a view is computed once.
        [[nodiscard]] std::size_t leader(std::uint64_t view_number) const {
            const auto known = leaders_.find(view_number);
            if (known != leaders_.end())
                return known->second;
            const auto index = OpenConsensus::leader(view(), participants_, view_number);
            leaders_.emplace(view_number, index);
            return index;
        }

        [[nodiscard]] std::size_t index_of(const std::string& validator_id) const {
            for (std::size_t index = 0; index < participants_.size(); ++index)
                if (id(index) == validator_id)
                    return index;
            throw TestSupport::Failure("unknown validator");
        }

        [[nodiscard]] const KeyPrivate& key(std::size_t index) const {
            return participants_.at(index).key;
        }

        [[nodiscard]] const OpenConsensus::Participant& participant(std::size_t index) const {
            return participants_.at(index);
        }

        [[nodiscard]] const std::vector<OpenConsensus::Participant>& participants() const {
            return participants_;
        }

        // An epoch of this duration from the time zero: its first block is its last block.
        void set_epoch_duration(std::uint64_t duration_ms) {
            start_.stake.epoch_duration_ms = duration_ms;
            leaders_.clear();
            document_                      = start_validator_sets(start_).value().first;
            view_                          = { ValidatorSetView::create(document_).value() };
            bootstrap_                     = make_start_bootstrap(start_, document_);
        }

        // A proposal of a participant with its proposal seat of a view, signed.
        [[nodiscard]] Proposal sign_proposal(Proposal proposal, std::size_t proposer, std::uint64_t seat_view) const {
            proposal.proposer_id     = id(proposer);
            proposal.sortition_proof =
                OpenConsensus::proposal_proof(view(), participants_, proposal.proposer_id, seat_view);
            proposal.signature = sign_payload(key(proposer), proposal_signing_payload(proposal)).value();
            return proposal;
        }

        [[nodiscard]] std::unique_ptr<ConsensusEngine> engine(std::size_t                  index,
                                                              const std::filesystem::path& database) const {
            auto result = std::make_unique<ConsensusEngine>(view(),
                                                            participants_.at(index).identity(),
                                                            std::make_unique<SafetyStore>(database),
                                                            ConsensusEngine::ProposalValidator {},
                                                            bootstrap_);
            TEST_REQUIRE(result->initialize().has_value());
            return result;
        }

    private:
        void create(const std::vector<std::uint64_t>& weights, const std::string& label) {
            const MasterSeed  master {};
            Actor<KeyPrivate> network;
            network.generate_from_seed(master, label + "network", ActorType::Service);
            participants_.clear();
            for (std::size_t index = 0; index < weights.size(); ++index)
                participants_.push_back(OpenConsensus::make_participant(
                    network.id(), label + std::to_string(index), "node-" + std::to_string(index), weights[index]));
            start_    = OpenConsensus::make_start(network.id(), participants_);
            leaders_.clear();
            document_ = start_validator_sets(start_).value().first;
            bootstrap_ = make_start_bootstrap(start_, document_);
            view_     = { ValidatorSetView::create(document_).value() };
        }

        std::vector<OpenConsensus::Participant> participants_;
        StartDocumentV1                         start_;
        EpochBootstrapV1                        bootstrap_;
        mutable std::map<std::uint64_t, std::size_t> leaders_;
        ValidatorSet                  document_;
        std::vector<ValidatorSetView> view_;
    };

    class Directory final {
    public:
        // These tests reopen a store but never lose power, so they do not need a real disk.
        explicit Directory(const std::string& name)
            : path_((std::filesystem::is_directory("/dev/shm") ? std::filesystem::path("/dev/shm")
                                                               : std::filesystem::temp_directory_path())
                    / ("extrachain-" + name + '-' + Utils::generate_random_hex(8))) {
            std::filesystem::create_directories(path_);
        }
        ~Directory() {
            std::error_code error;
            std::filesystem::remove_all(path_, error);
        }
        Directory(const Directory&)            = delete;
        Directory& operator=(const Directory&) = delete;

        [[nodiscard]] std::filesystem::path file(const std::string& name) const {
            return path_ / (name + ".sqlite");
        }

    private:
        std::filesystem::path path_;
    };

    inline std::vector<std::pair<std::uint64_t, std::string>> sections_of(std::uint64_t      height,
                                                                          const std::string& label) {
        std::vector<std::pair<std::uint64_t, std::string>> result;
        for (auto section = (height - 1) * ShadowSectionInterval + 1; section <= height * ShadowSectionInterval;
             ++section)
            result.emplace_back(section, label + '-' + std::to_string(section));
        return result;
    }

    // Proposes a block of the engine's current view on its highest certificate.
    inline std::expected<std::pair<Proposal, SectionBatchData>, ConsensusError> propose(ConsensusEngine&   engine,
                                                                                        const std::string& label,
                                                                                        bool ends_epoch = false) {
        const auto& parent = engine.safety_state().highest_certificate.value();
        const auto  height = parent.height + 1;
        const auto known = parent.phase == Phase::Genesis ? std::nullopt : engine.proposal_for(parent.header_hash);
        const auto data  = sections_of(height, label);
        const std::vector<std::string> transactions { label + "-transaction-" + std::to_string(height) };
        SectionBatchManifest           manifest {
                      .first_section      = data.front().first,
                      .last_section       = data.back().first,
                      .transaction_hashes = transactions,
                      .transaction_root   = calculate_transaction_root(transactions),
                      .data_root          = calculate_data_root(data),
                      .previous_section_root = known.has_value()        ? known.value().header.section_root
                                             : engine.epoch_bootstrap().has_value() ? engine.epoch_bootstrap().value().previous_section_root
                                                                                    : "activation",
        };
        for (const auto& [_, bytes] : data)
            manifest.payload_bytes += bytes.size();
        StateCommitmentV2 state {
            .network_id = engine.validators().document().network_id,
            .epoch      = engine.validators().document().epoch,
            .height     = height,
            .previous_state_commitment =
                known.has_value() ? known.value().header.state_commitment : std::string {},
            .section_root        = label + "-root-" + std::to_string(height),
            .account_state_root  = "accounts",
            .contract_state_root = "contracts",
            .token_registry_root = "tokens",
            .validator_set_hash  = engine.validators().hash(),
        };
        auto proposal = engine.make_proposal(std::move(manifest), std::move(state), ends_epoch);
        if (!proposal.has_value())
            return std::unexpected(proposal.error());
        SectionBatchData batch { .header_hash = hash_header(proposal.value().header),
                                 .manifest    = proposal.value().batch,
                                 .sections    = data };
        return std::pair { std::move(proposal.value()), std::move(batch) };
    }

    // Stores the block and its batch. A block that the engine already has does not change.
    inline void store_block(ConsensusEngine& engine, const Proposal& proposal, const SectionBatchData& batch) {
        if (!engine.proposal_for(batch.header_hash).has_value())
            TEST_REQUIRE(engine.observe_certified_proposal(proposal).has_value());
        if (!engine.has_batch(batch.header_hash))
            TEST_REQUIRE(engine.stage_batch(batch).has_value());
    }
} // namespace ConsensusCluster
