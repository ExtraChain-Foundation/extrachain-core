#include "consensus/mining_transaction.h"

#include "utils/exc_utils.h"
#include "utils/serialization.h"
#include "utils/msgpack_limits.h"

#include <deque>
#include <mutex>

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::size_t MaximumCachedSettlements = 8;

        // All fields without the record itself.
        bool valid_settlement_fields(const Transaction& transaction) {
            return transaction.type() == TransactionType::MiningSettlement && transaction.sender().is_zero()
                   && !transaction.receiver().is_zero() && transaction.token().is_zero()
                   && transaction.amount() == 0 && transaction.timestamp() == 0 && transaction.prev_hashs().empty()
                   && !transaction.consensus_intent().has_value()
                   && Utils::is_container_empty(transaction.signature()) && transaction.meta().has_value()
                   && transaction.meta().value().size() <= 4 * ((MaximumMiningSettlementBytes + 2) / 3)
                   && transaction.hash()
                          == mining_settlement_identity(transaction.receiver(), transaction.section());
        }

        struct SettlementDeltas {
            std::string                         record;
            ActorId                             network;
            SectionId                           section;
            std::shared_ptr<const MiningDeltas> deltas;
        };
    } // namespace

    std::string mining_settlement_identity(const ActorId& network, const SectionId& section) {
        const auto value = section.to_int();
        if (network.is_zero() || !value.has_value() || value.value() < 0)
            return { };
        return Utils::calculate_hash("EXC_NATIVE_MINING_SETTLEMENT_V1:" + network.to_string() + ":"
                                     + std::to_string(value.value()));
    }

    std::expected<Transaction, ConsensusError> make_mining_settlement_transaction(
        const MiningSettlementRecord& record) {
        const auto settlement = mining_settlement_section(record.witness.epoch);
        if (!settlement.has_value() || record.witness.epoch.network.is_zero()
            || record.witness.epoch.epoch > MaximumMiningEpoch)
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto bytes = MessagePack::serialize(record);
        if (bytes.size() > MaximumMiningSettlementBytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        Transaction transaction;
        transaction.set_type(TransactionType::MiningSettlement);
        transaction.set_receiver(record.witness.epoch.network);
        transaction.set_section(SectionId(settlement.value()));
        transaction.set_meta(Utils::to_base64(bytes));
        transaction.update_hash();
        return transaction;
    }

    std::expected<MiningSettlementRecord, ConsensusError> decode_mining_settlement_transaction(
        const Transaction& transaction) {
        if (!valid_settlement_fields(transaction))
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto bytes = Utils::from_base64(transaction.meta().value());
        if (!bytes.has_value() || bytes.value().size() > MaximumMiningSettlementBytes
            || !MessagePack::has_bounded_structure(bytes.value(), 262144, MaximumMiningRegistrations, 32))
            return std::unexpected(ConsensusError::DataTooLarge);
        const auto record = MessagePack::deserialize<MiningSettlementRecord>(bytes.value());
        if (!record.has_value() || MessagePack::serialize(record.value()) != bytes.value()
            || record.value().witness.epoch.network != transaction.receiver())
            return std::unexpected(ConsensusError::InvalidProof);
        const auto settlement = mining_settlement_section(record.value().witness.epoch);
        if (!settlement.has_value() || record.value().witness.epoch.epoch > MaximumMiningEpoch
            || transaction.section() != SectionId(settlement.value()))
            return std::unexpected(ConsensusError::InvalidHeight);
        return record.value();
    }

    std::expected<MiningPayouts, ConsensusError> verify_mining_settlement_transaction(
        const Transaction&         transaction,
        const ActorId&             network,
        const LightClientVerifier& verifier) {
        if (transaction.receiver() != network)
            return std::unexpected(ConsensusError::InvalidNetwork);
        const auto record = decode_mining_settlement_transaction(transaction);
        if (!record.has_value())
            return std::unexpected(record.error());
        // The epoch arrives from the wire. decode_ already refuses one with no closed window, so this
        // lookup succeeds today — but that makes the safety of an unchecked .value() here a property of
        // a function two calls away. Check it where it is used, so a later change to decode_ cannot turn
        // a peer's message into std::bad_optional_access.
        const auto settlement = mining_settlement_section(record.value().witness.epoch);
        if (!settlement.has_value())
            return std::unexpected(ConsensusError::InvalidHeight);
        return verify_mining_settlement(record.value(), settlement.value(), verifier);
    }

    std::expected<std::shared_ptr<const MiningDeltas>, ConsensusError> mining_settlement_deltas(
        const Transaction& transaction) {
        static std::mutex                   mutex;
        static std::deque<SettlementDeltas> known;
        if (!valid_settlement_fields(transaction))
            return std::unexpected(ConsensusError::InvalidIntent);
        // The transaction hash contains only the network and the section. Two different records can have
        // the same one, so the key is the hash of the record.
        const auto key = Utils::calculate_hash(transaction.meta().value());
        {
            std::lock_guard lock(mutex);
            for (const auto& entry : known)
                if (entry.record == key && entry.network == transaction.receiver()
                    && entry.section == transaction.section())
                    return entry.deltas;
        }
        // A record of the history before protocol 9 has shorter consensus types: it reads without the
        // fields that came later, and its commitment hash has the earlier layout.
        auto       record = decode_mining_settlement_transaction(transaction);
        const bool legacy = !record.has_value();
        if (legacy) {
            const auto bytes = Utils::from_base64(transaction.meta().value());
            if (!bytes.has_value() || bytes.value().size() > MaximumMiningSettlementBytes
                || !MessagePack::has_bounded_structure(bytes.value(), 262144, MaximumMiningRegistrations, 32))
                return std::unexpected(record.error());
            const auto earlier = MessagePack::deserialize<MiningSettlementRecord>(bytes.value());
            const auto section = earlier.has_value() ? mining_settlement_section(earlier.value().witness.epoch)
                                                     : std::nullopt;
            if (!earlier.has_value() || earlier.value().witness.epoch.network != transaction.receiver()
                || !section.has_value() || transaction.section() != SectionId(section.value()))
                return std::unexpected(record.error());
            record = earlier.value();
        }
        const auto& proposal   = record.value().closure.finalized_proposal;
        const auto  commitment = legacy ? hash_legacy_state_commitment(proposal.state)
                                        : hash_state_commitment(proposal.state);
        if (!verify_mining_epoch_witness(record.value().witness, proposal.state.mining_state_root)
            || commitment != proposal.header.state_commitment)
            return std::unexpected(ConsensusError::InvalidProof);
        auto       epoch   = record.value().witness.epoch;
        const auto settled = settle_mining_epoch(epoch, proposal.header.dag_section);
        if (!settled.has_value())
            return std::unexpected(settled.error());
        MiningDeltas deltas;
        for (const auto& [provider, units] : epoch.rewards) {
            const auto actor = ActorId::create(provider);
            const auto amount =
                BigNumberFloat::create(fmt::format("{}.{:08}", units / NativeCoinUnits, units % NativeCoinUnits));
            if (!actor.has_value() || actor.value().is_zero() || !amount.has_value())
                return std::unexpected(ConsensusError::InvalidIntent);
            deltas.emplace(actor.value(), amount.value());
        }
        auto            result = std::make_shared<const MiningDeltas>(std::move(deltas));
        std::lock_guard lock(mutex);
        if (known.size() >= MaximumCachedSettlements)
            known.pop_front();
        known.push_back({ key, transaction.receiver(), transaction.section(), result });
        return result;
    }
} // namespace ExtraChain::Consensus
