#include "consensus/mining_replay.h"

#include "chain/dag.h"
#include "utils/exc_utils.h"

namespace ExtraChain::Consensus {
    std::expected<MiningState, ConsensusError> configure_mining_state(
        const ActorId&                             network,
        std::uint64_t                              boundary,
        const std::optional<MiningEmissionPolicy>& policy,
        const StakeParameters&                     stake,
        const std::vector<ValidatorRecord>&        participants,
        std::uint64_t                              start_time) {
        auto state = create_mining_state(network, boundary);
        if (!state.has_value())
            return std::unexpected(state.error());
        state.value().stake = stake;
        for (const auto& participant : participants) {
            auto& entry = state.value().stakes[participant.actor_id.to_string()];
            if (entry.units != 0)
                return std::unexpected(ConsensusError::InvalidValidatorSet);
            entry.record        = participant;
            entry.record.epoch  = 0;
            entry.record.weight = 1;
            entry.units         = participant.weight;
            entry.active_time   = start_time;
        }
        // Policy epochs are periods of block time, so one before activation is simply never started.
        if (policy.has_value() && !mining_policy_total(policy.value()).has_value())
            return std::unexpected(ConsensusError::InvalidPolicy);
        state.value().emission_policy_hash = mining_policy_hash(policy);
        return state.value();
    }

    std::expected<MiningState, ConsensusError> replay_mining_batch(
        MiningState                                state,
        const std::optional<MiningEmissionPolicy>& policy,
        const SectionBatchData&                    batch,
        const MiningFinalityReader&                read_finality,
        const LightClientVerifier&                 verifier) {
        return replay_mining_batch(std::move(state), policy, batch, read_finality, verifier, nullptr);
    }

    std::expected<void, ConsensusError> apply_mining_state_request(MiningState&                               state,
                                                                   const std::optional<MiningEmissionPolicy>& policy,
                                                                   const IntentEnvelope& envelope,
                                                                   std::uint64_t         parent_time) {
        const auto operation = envelope.intent.operation;
        if (operation == IntentOperation::StakeDeposit)
            return apply_stake_deposit(state, envelope, parent_time);
        if (is_stake_operation(operation))
            return apply_stake_request(state, envelope, parent_time);
        if (!policy.has_value())
            return std::unexpected(ConsensusError::InvalidPolicy);
        return apply_mining_request(state, envelope);
    }

    std::expected<MiningState, ConsensusError> replay_mining_batch(
        MiningState                                state,
        const std::optional<MiningEmissionPolicy>& policy,
        const SectionBatchData&                    batch,
        const MiningFinalityReader&                read_finality,
        const LightClientVerifier&                 verifier,
        std::string*                               invalid_request) {
        if (invalid_request != nullptr)
            invalid_request->clear();
        if (state.emission_policy_hash != mining_policy_hash(policy) || state.section == UINT64_MAX
            || batch.manifest.first_section != state.section + 1
            || batch.manifest.last_section < batch.manifest.first_section
            || batch.manifest.last_section - batch.manifest.first_section >= ShadowSectionInterval
            || batch.sections.size() != batch.manifest.last_section - batch.manifest.first_section + 1)
            return std::unexpected(ConsensusError::InvalidHeight);
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        for (const auto& [section, bytes] : batch.sections) {
            if (section != state.section + 1)
                return std::unexpected(ConsensusError::InvalidHeight);
            const auto decoded = Json::deserialize<Section>(bytes);
            if (!decoded.has_value() || decoded.value().transactions.size() > 256)
                return std::unexpected(ConsensusError::InvalidIntent);
            const auto payouts =
                advance_mining_state(state, section, batch.manifest.parent_time, policy, read_finality, verifier);
            if (!payouts.has_value())
                return std::unexpected(payouts.error());
            expire_storage_checks(state, batch.manifest.parent_time);
            const auto released = release_stakes(state, batch.manifest.parent_time);
            bool       settled  = false;
            bool       returned = false;
            std::map<ActorId, std::map<std::uint64_t, IntentEnvelope>> requests;
            std::set<std::pair<ActorId, std::uint64_t>>                refused;
            for (const auto& transaction : decoded.value().transactions) {
                if (transaction.section() != SectionId(section))
                    return std::unexpected(ConsensusError::InvalidHeight);
                if (transaction.type() == TransactionType::MiningSettlement) {
                    const auto verified =
                        verify_mining_settlement_transaction(transaction, state.network, verifier);
                    if (settled || payouts.value().empty() || !verified.has_value()
                        || verified.value() != payouts.value())
                        return std::unexpected(ConsensusError::InvalidProof);
                    settled = true;
                } else if (transaction.type() == TransactionType::StakeRelease) {
                    const auto decoded_release = decode_stake_release_transaction(transaction);
                    if (returned || transaction.receiver() != state.network || !decoded_release.has_value()
                        || decoded_release.value() != released)
                        return std::unexpected(ConsensusError::InvalidProof);
                    returned = true;
                } else if (is_mining_request(transaction.type())
                           || transaction.type() == TransactionType::MiningRejected
                           || (transaction.type() == TransactionType::Burn
                               && transaction.consensus_intent().has_value())) {
                    const auto envelope = intent_from_transaction(transaction);
                    if (!envelope.has_value())
                        return std::unexpected(envelope.error());
                    if (!requests[envelope.value().intent.sender]
                             .emplace(envelope.value().intent.account_nonce, envelope.value())
                             .second)
                        return std::unexpected(ConsensusError::InvalidNonce);
                    if (transaction.type() == TransactionType::MiningRejected)
                        refused.emplace(envelope.value().intent.sender, envelope.value().intent.account_nonce);
                }
            }
            // Section storage is ordered by transaction hash. Account mutations must follow signed nonces.
            for (const auto& [sender, account_requests] : requests) {
                for (const auto& [nonce, envelope] : account_requests) {
                    // A refused request must fail on this state too, and it changes nothing
                    const bool is_refused = refused.contains({ sender, nonce });
                    auto       scratch    = is_refused ? std::optional<MiningState>(state) : std::nullopt;
                    auto&      target     = is_refused ? scratch.value() : state;
                    const auto applied =
                        apply_mining_state_request(target, policy, envelope, batch.manifest.parent_time);
                    if (applied.has_value() == is_refused) {
                        if (invalid_request != nullptr)
                            *invalid_request = hash_intent(envelope.intent);
                        return std::unexpected(is_refused ? ConsensusError::InvalidProof : applied.error());
                    }
                }
            }
            if (settled != !payouts.value().empty() || returned != !released.empty())
                return std::unexpected(ConsensusError::InvalidProof);
        }
        return state;
    }
} // namespace ExtraChain::Consensus
