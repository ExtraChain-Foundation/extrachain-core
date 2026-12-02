#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "consensus/consensus_engine.h"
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
            return keys_.size();
        }

        [[nodiscard]] const ValidatorSet& document() const {
            return document_;
        }

        [[nodiscard]] const ValidatorSetView& view() const {
            return view_.front();
        }

        [[nodiscard]] std::string id(std::size_t index) const {
            return validator_id_for(keys_.at(index).public_key());
        }

        [[nodiscard]] std::size_t leader(std::uint64_t view_number) const {
            return index_of(view().leader(view_number).validator_id);
        }

        [[nodiscard]] std::size_t index_of(const std::string& validator_id) const {
            for (std::size_t index = 0; index < keys_.size(); ++index)
                if (id(index) == validator_id)
                    return index;
            throw TestSupport::Failure("unknown validator");
        }

        [[nodiscard]] const KeyPrivate& key(std::size_t index) const {
            return keys_.at(index);
        }

        [[nodiscard]] std::unique_ptr<ConsensusEngine> engine(std::size_t                  index,
                                                              const std::filesystem::path& database) const {
            auto result = std::make_unique<ConsensusEngine>(view(),
                                                            ValidatorIdentity { .validator_id = id(index),
                                                                                .key          = keys_.at(index) },
                                                            std::make_unique<SafetyStore>(database));
            TEST_REQUIRE(result->initialize().has_value());
            return result;
        }

    private:
        void create(const std::vector<std::uint64_t>& weights, const std::string& label) {
            const MasterSeed  master {};
            Actor<KeyPrivate> network;
            network.generate_from_seed(master, label + "network", ActorType::Service);
            keys_.assign(weights.size(), KeyPrivate {});
            std::vector<ValidatorRecord> records;
            for (std::size_t index = 0; index < weights.size(); ++index) {
                Actor<KeyPrivate> actor;
                actor.generate_from_seed(master, label + "actor" + std::to_string(index), ActorType::Service);
                keys_[index].generate_seed(master, label + "key" + std::to_string(index));
                records.push_back(
                    make_validator_record(network.id(), 1, actor, keys_[index], "node-" + std::to_string(index), 0)
                        .value());
                records.back().weight = weights[index];
            }
            document_ = make_validator_set(network.id(), 1, std::move(records), network).value();
            view_     = { ValidatorSetView::create(document_).value() };
        }

        std::vector<KeyPrivate>       keys_;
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
                      .previous_section_root = known.has_value() ? known.value().header.section_root : "activation",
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
