/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "contracts/contract_manager.h"
#include "utils/bignumber.h"

class ActorId;
class DfsService;
class Dag;
namespace ExtraChain::Consensus {
    class ConsensusService;
}

namespace ExtraChain::Contracts {

    class EXTRACHAIN_EXPORT DfsContractStorage final : public ContractStorage {
    public:
        DfsContractStorage(DfsService *dfs, Dag *dag, Consensus::ConsensusService *consensus = nullptr);

        [[nodiscard]] std::expected<ContractRecord, ContractFailure> load(
            std::string_view contract_id) const override;

        [[nodiscard]] std::expected<void, ContractFailure> create(const ContractRecord &record) override;

        [[nodiscard]] std::expected<void, ContractFailure> stage(const ContractRecord &record,
                                                                 bool include_checkpoints = true) override;

        [[nodiscard]] std::expected<void, ContractFailure> replace(const ContractRecord &record,
                                                                   std::uint32_t         expected_version,
                                                                   std::string_view expected_state_hash) override;

        [[nodiscard]] std::expected<void, ContractFailure> refresh(std::string_view contract_id) override;

    private:
        friend class ContractStorageTestFixture;

        [[nodiscard]] std::expected<ContractRecord, ContractFailure> load_from_dag(
            const ActorId &contract_id) const;
        // Whether a section can name the contract. Each section is read one time for all searches.
        [[nodiscard]] bool names_contract(const SectionId &section, const std::string &contract_id) const;
        [[nodiscard]] std::expected<void, ContractFailure> stage_artifacts(const ContractRecord &record,
                                                                           bool include_checkpoints = true) const;

        DfsService                                             *dfs_ = nullptr;
        Dag                                                    *dag_ = nullptr;
        Consensus::ConsensusService                            *consensus_ = nullptr;
        mutable std::mutex                                      mutex_;
        mutable std::unordered_map<std::string, ContractRecord> heads_;
        mutable std::unordered_set<std::string>                 absent_contracts_;
        mutable std::uint64_t                                   absence_revision_ = 0;
        mutable std::string                                     absence_range_;
        // The contracts that each read section names, for the sections after the last indexed one.
        mutable std::map<SectionId, std::unordered_set<std::string>> section_contracts_;
        mutable std::uint64_t                                        section_revision_ = 0;
    };

} // namespace ExtraChain::Contracts
