#pragma once

#include "chain/transaction.h"
#include "consensus/mining_settlement.h"

#include <map>
#include <memory>

namespace ExtraChain::Consensus {
    inline constexpr std::size_t MaximumMiningSettlementBytes = 8 * 1024 * 1024;

    std::string mining_settlement_identity(const ActorId& network, const SectionId& section);
    std::expected<Transaction, ConsensusError> make_mining_settlement_transaction(
        const MiningSettlementRecord& record);
    std::expected<MiningSettlementRecord, ConsensusError> decode_mining_settlement_transaction(
        const Transaction& transaction);
    std::expected<MiningPayouts, ConsensusError> verify_mining_settlement_transaction(
        const Transaction&         transaction,
        const ActorId&             network,
        const LightClientVerifier& verifier);

    using MiningDeltas = std::map<ActorId, BigNumberFloat>;
    // Balance replay uses records from validated history. Admission must authenticate finality first.
    // A record contains all files of its epoch, so the last results are kept and shared.
    std::expected<std::shared_ptr<const MiningDeltas>, ConsensusError> mining_settlement_deltas(
        const Transaction& transaction);
} // namespace ExtraChain::Consensus
