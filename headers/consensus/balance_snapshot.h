#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "chain/transaction.h"
#include "consensus/balance_journal.h"
#include "consensus/light_client.h"
#include "contracts/contract_types.h"
#include "utils/bignumber_float.h"
#include "utils/exc_msgpack_describe.h"

namespace ExtraChain::Consensus {
    inline constexpr std::size_t MaximumSnapshotBalances      = 100'000;
    inline constexpr std::size_t MaximumBalanceSnapshotBytes  = 64 * 1024 * 1024;
    inline constexpr std::size_t MaximumLightContracts        = 32;
    inline constexpr std::size_t MaximumLightContractVersions = 4096;
    inline constexpr std::size_t MaximumLightReceipts         = 64;

    struct LightSnapshotRequestV1 {
        std::vector<ActorId>     owners;
        std::vector<ActorId>     contracts;
        std::vector<std::string> intents;
        // Requests of the client whose nonce became final without them: which request took each nonce
        std::vector<std::pair<ActorId, std::uint64_t>> taken_nonces;
        // 0: a client that knows only the whole list as BalanceSnapshotV2
        std::uint64_t format = 0;
        // The height whose balances the client holds: only what changed after it is sent. 0: every balance
        std::uint64_t base_height = 0;

        MSGPACK_DEFINE(owners, contracts, intents, taken_nonces, format, base_height)
    };

    struct LightContractSnapshotV1 {
        std::string               contract_id;
        std::string               owner_id;
        std::string               kind;
        std::string               language;
        std::uint32_t             version  = 1;
        std::uint64_t             revision = 0;
        std::string               module_hash;
        std::string               state_hash;
        std::string               transaction_hash;
        std::uint64_t             section = 0;
        std::vector<std::uint8_t> module;
        std::vector<std::uint8_t> state;
        Transaction               transaction;
        StateEntryProofV1         proof;

        MSGPACK_DEFINE(contract_id,
                       owner_id,
                       kind,
                       language,
                       version,
                       revision,
                       module_hash,
                       state_hash,
                       transaction_hash,
                       section,
                       module,
                       state,
                       transaction,
                       proof)
    };

    struct BalanceSnapshotV2 {
        std::map<std::pair<ActorId, ActorId>, BigNumberFloat> balances;
        FinalityProof                                         proof;
        std::map<ActorId, std::uint64_t>                      nonces;
        std::vector<LightContractSnapshotV1>                  contracts;
        std::vector<TransactionInclusionProofV1>              receipts;
        // The requests that took the asked nonces; the proof of each is among the receipts
        std::vector<TransactionIntentV2>                      holders;

        MSGPACK_DEFINE(balances, proof, nonces, contracts, receipts, holders)
    };

    // The same snapshot with the balances in packed columns: an account takes 20 bytes instead of 40 characters
    struct LightBalancesV3 {
        std::uint64_t                            base_height = 0;
        std::vector<std::uint8_t>                rows;
        FinalityProof                            proof;
        std::vector<LightContractSnapshotV1>     contracts;
        std::vector<TransactionInclusionProofV1> receipts;
        std::vector<TransactionIntentV2>         holders;

        MSGPACK_DEFINE(base_height, rows, proof, contracts, receipts, holders)
    };

    // With a base height the balances and nonces are changes to that height, and a zero removes a row
    struct LightAnswer {
        std::uint64_t     base_height = 0;
        BalanceSnapshotV2 snapshot;
    };

    // Nothing when an amount has no packed form
    EXTRACHAIN_EXPORT std::optional<std::vector<std::uint8_t>> pack_balances(const AccountBalances& balances,
                                                                             const AccountNonces&   nonces);
    EXTRACHAIN_EXPORT std::optional<std::pair<AccountBalances, AccountNonces>> unpack_balances(
        std::span<const std::uint8_t> bytes,
        std::size_t                   maximum = MaximumSnapshotBalances);
    EXTRACHAIN_EXPORT std::string encode_light_answer(const BalanceSnapshotV2& snapshot,
                                                      std::uint64_t            base_height = 0);
    // Takes a BalanceSnapshotV2 as well
    EXTRACHAIN_EXPORT std::expected<LightAnswer, ConsensusError> decode_light_answer(std::string_view bytes);

    EXTRACHAIN_EXPORT std::string balance_snapshot_root(
        const std::map<std::pair<ActorId, ActorId>, BigNumberFloat>& balances,
        const std::map<ActorId, std::uint64_t>&                      nonces = {});
    EXTRACHAIN_EXPORT std::expected<BalanceSnapshotV2, ConsensusError> decode_balance_snapshot(
        std::string_view bytes);
    EXTRACHAIN_EXPORT std::string contract_snapshot_value(const LightContractSnapshotV1& snapshot);
    EXTRACHAIN_EXPORT std::expected<Contracts::ContractRecord, ConsensusError> verify_contract_snapshot(
        const LightContractSnapshotV1& snapshot,
        std::string_view               root);
    EXTRACHAIN_EXPORT Contracts::ContractSummary light_contract_summary(const LightContractSnapshotV1& snapshot);
    EXTRACHAIN_EXPORT bool                       verify_balance_snapshot(const BalanceSnapshotV2&   snapshot,
                                                                         const LightClientVerifier& verifier);
} // namespace ExtraChain::Consensus
