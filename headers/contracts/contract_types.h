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

#include <boost/describe/class.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "extrachain_global.h"

namespace ExtraChain::Contracts {

    inline constexpr std::uint32_t ContractAbiVersion         = 5;
    inline constexpr std::uint64_t ContractCheckpointInterval = 256;
    inline constexpr std::uint32_t ContractMaximumCallDepth   = 8;
    inline constexpr std::uint32_t ContractMaximumCalls       = 32;
    inline constexpr std::uint32_t ContractMaximumEvents      = 64;
    inline constexpr std::uint32_t ContractMaximumEffects     = 64;
    inline constexpr std::uint32_t ContractMaximumProofs      = 64;
    // An inline checkpoint is the base64 state in the transaction metadata, which is at most
    // 8 MiB. A fungible balance entry uses about 40 bytes, so 4 MiB hold 100,000 holders.
    inline constexpr std::size_t   ContractMaximumStateBytes      = 4 * 1024 * 1024;
    inline constexpr std::size_t   ContractMaximumRootBytes       = 1024 * 1024;
    inline constexpr std::size_t   ContractMaximumEntryKeyBytes   = 128;
    inline constexpr std::size_t   ContractMaximumEntryValueBytes = 64 * 1024;
    inline constexpr std::uint32_t ContractMaximumEntryReads      = 8192;
    inline constexpr std::uint32_t ContractMaximumEntryWrites     = 4096;
    // Keys and values that one call reads and writes. The instruction budget does not count
    // host copies, and the writes stay in host memory until the end of the call.
    inline constexpr std::size_t ContractMaximumEntryBytes = 16 * 1024 * 1024;

    struct ExecutionLimits {
        std::size_t   module_bytes        = 2 * 1024 * 1024;
        std::int32_t  instructions        = 5'000'000;
        std::uint32_t linear_memory_bytes = 32 * 1024 * 1024;
        std::uint32_t stack_bytes         = 256 * 1024;
        std::size_t   input_bytes         = 8 * 1024 * 1024;
        std::size_t   result_bytes        = 256 * 1024;
    };

    enum class ExecutionError {
        RuntimeUnavailable,
        ModuleTooLarge,
        InputTooLarge,
        InvalidModule,
        InstantiateFailed,
        MissingEntryPoint,
        InvalidEntryPoint,
        MemoryLimit,
        InstructionLimit,
        ExecutionFailed,
        InvalidResult,
        ResultTooLarge
    };

    struct ExecutionResult {
        std::vector<std::uint8_t> output;
    };

    struct ExecutionFailure {
        ExecutionError error;
        std::string    detail;
    };

    struct ContractEvent {
        std::string               topic;
        std::vector<std::uint8_t> data;
    };

    struct DagProof {
        std::string   transaction_hash;
        std::uint64_t section       = 0;
        std::uint64_t confirmations = 0;
    };
    BOOST_DESCRIBE_STRUCT(DagProof, (), (transaction_hash, section, confirmations))

    struct DfsProof {
        std::string file_id;
        std::string owner_id;
        std::string content_hash;
    };
    BOOST_DESCRIBE_STRUCT(DfsProof, (), (file_id, owner_id, content_hash))

    struct VerifiedInputs {
        std::vector<DagProof> dag;
        std::vector<DfsProof> dfs;
    };
    BOOST_DESCRIBE_STRUCT(VerifiedInputs, (), (dag, dfs))

    struct ExecutionContext {
        std::string   sender;
        std::string   caller;
        std::string   contract_id;
        std::uint64_t block = 0;
        std::uint32_t depth = 0;
    };

    enum class ContractEffectKind {
        ContractCall,
        TokenDelta,
        DfsWrite
    };

    struct ContractEffect {
        ContractEffectKind        kind = ContractEffectKind::ContractCall;
        std::string               target;
        std::string               operation;
        std::vector<std::uint8_t> arguments;
    };

    struct ContractOutput {
        bool                        ok = false;
        std::vector<std::uint8_t>   state;
        std::vector<std::uint8_t>   data;
        std::vector<ContractEvent>  events;
        std::vector<ContractEffect> effects;
        std::optional<std::string>  error;
    };

    struct StateRevision {
        std::uint64_t             revision = 0;
        std::uint64_t             block    = 0;
        std::string               previous_hash;
        std::string               state_hash;
        std::string               transaction_hash;
        std::string               author_id;
        std::string               storage_id;
        std::vector<std::uint8_t> state;
        std::uint64_t             checkpoint_revision = 0;
        std::uint64_t             checkpoint_block    = 0;
        std::string               checkpoint_hash;
        std::string               checkpoint_transaction_hash;
        std::string               checkpoint_storage_id;
        std::string               checkpoint_author_id;
    };

    struct ContractVersion {
        std::uint32_t              version = 1;
        std::string                module_hash;
        std::string                previous_module_hash;
        std::string                module_storage_id;
        std::vector<std::uint8_t>  module;
        std::vector<StateRevision> revisions;
    };

    struct ContractRecord {
        std::string                  contract_id;
        std::string                  owner_id;
        std::string                  kind;
        std::string                  language;
        std::uint32_t                active_version = 1;
        std::vector<ContractVersion> versions;
    };

    struct ContractSummary {
        std::string   contract_id;
        std::string   owner_id;
        std::string   kind;
        std::string   language;
        std::uint32_t version  = 1;
        std::uint64_t revision = 1;
        std::string   module_hash;
        std::string   state_hash;
        std::string   transaction_hash;
        std::uint64_t section = 0;
        std::string   deploy_transaction_hash;
        std::uint64_t deploy_section      = 0;
        std::uint64_t checkpoint_revision = 0;
        std::uint64_t checkpoint_section  = 0;
        std::string   checkpoint_state_hash;
        std::string   checkpoint_transaction_hash;
        std::uint64_t replay_depth = 0;
    };
    BOOST_DESCRIBE_STRUCT(ContractSummary,
                          (),
                          (contract_id,
                           owner_id,
                           kind,
                           language,
                           version,
                           revision,
                           module_hash,
                           state_hash,
                           transaction_hash,
                           section,
                           deploy_transaction_hash,
                           deploy_section,
                           checkpoint_revision,
                           checkpoint_section,
                           checkpoint_state_hash,
                           checkpoint_transaction_hash,
                           replay_depth))

    struct ContractCatalogFilter {
        std::optional<std::string> owner_id;
        std::optional<std::string> kind;
        std::size_t                limit = 50;
        std::optional<std::string> cursor;
    };

    struct ContractCatalogPage {
        std::vector<ContractSummary> items;
        std::optional<std::string>   next_cursor;
    };
    BOOST_DESCRIBE_STRUCT(ContractCatalogPage, (), (items, next_cursor))

    enum class ContractError {
        NotFound,
        AlreadyExists,
        InvalidOwner,
        InvalidModule,
        InvalidArguments,
        InvalidResponse,
        ExecutionFailed,
        StateTooLarge,
        TooManyEvents,
        TooManyEffects,
        TooManyProofs,
        CallDepthExceeded,
        CallCycle,
        InvalidProof,
        Conflict,
        StorageError,
        UpgradeDenied,
        SubmissionNotReady ///< Local submission has not entered the intent store
    };

    struct ContractFailure {
        ContractError error;
        std::string   detail;
    };

    struct ContractReceipt {
        std::string                contract_id;
        std::uint32_t              version  = 1;
        std::uint64_t              revision = 0;
        std::string                previous_state_hash;
        std::string                state_hash;
        std::vector<std::uint8_t>  data;
        std::vector<ContractEvent> events;
    };

    enum class ContractChangeKind {
        Create,
        Replace,
        ReadOnly
    };

    struct PreparedContractChange {
        ContractChangeKind                  kind = ContractChangeKind::ReadOnly;
        ContractRecord                      record;
        ContractOutput                      output;
        std::uint32_t                       expected_version = 0;
        std::string                         expected_state_hash;
        bool                                checkpoint = false;
        std::vector<PreparedContractChange> children;
    };

    // The records that earlier, not yet applied calls changed. A copy shares the records.
    class EXTRACHAIN_EXPORT ContractOverlay {
    public:
        [[nodiscard]] std::shared_ptr<const ContractRecord> find(std::string_view contract_id) const;

        void apply(const PreparedContractChange &change, std::string_view transaction_hash);

        // Keeps only the named contracts.
        void retain(const std::set<std::string> &contract_ids);

        [[nodiscard]] const std::map<std::string, std::shared_ptr<const ContractRecord>, std::less<>> &records()
            const;

    private:
        std::map<std::string, std::shared_ptr<const ContractRecord>, std::less<>> records_;
    };

    // The contract transactions of one batch. The signed instruction limits bound the time,
    // and the record bytes bound the memory and the host copies. One transaction can use the
    // complete budget, and a batch takes transactions until the budget is used, so a batch
    // uses less than two budgets.
    struct EXTRACHAIN_EXPORT ContractBatchUsage {
        static constexpr std::uint64_t MaximumInstructions = 50'000'000;
        static constexpr std::uint64_t MaximumBytes        = 128 * 1024 * 1024;

        std::uint32_t transactions = 0;
        std::uint64_t instructions = 0;
        std::uint64_t bytes        = 0;

        [[nodiscard]] bool full() const;
        void               add(const ContractBatchUsage &other);
    };

    // Where a call reads its contracts and how much it can execute. The defaults are the
    // applied state and the runtime limit. Each execution adds its use to `spent` and stops
    // when one transaction exceeds the budget, so a failed call has a bounded use too.
    struct ExecutionScope {
        const ContractOverlay *overlay      = nullptr;
        std::int32_t           instructions = 0;
        ContractBatchUsage    *spent        = nullptr;
    };

    // The execution of ordered contract intents. A replay of certified ancestors has no usage.
    struct EXTRACHAIN_EXPORT ContractExecution {
        ContractOverlay                      *overlay = nullptr;
        ContractBatchUsage                   *usage   = nullptr;
        ContractBatchUsage                    spent   = {};
        std::optional<PreparedContractChange> change  = std::nullopt;

        // Adds the checked change to the overlay and the use of the transaction to the batch.
        void accept(std::string_view transaction_hash);
        // Adds only the use of the transaction.
        void refuse();
    };

} // namespace ExtraChain::Contracts
