#include "consensus/mining_replay.h"

#include "chain/dag.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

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

    std::expected<MiningState, ConsensusError> continued_mining_state(const StartDocumentV1& start) {
        if (!start.continuation.has_value())
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        const auto&           continuation      = start.continuation.value();
        constexpr std::size_t MaximumStateBytes = 16 * 1024 * 1024;
        if (continuation.previous_start_document_hash.empty() || continuation.previous_final_header_hash.empty()
            || continuation.state.size() > MaximumStateBytes || continuation.nonces.size() > MaximumCommitteeSize)
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        for (const auto& [sender, nonce] : continuation.nonces) {
            if (sender.is_zero() || nonce == 0 || nonce > std::numeric_limits<std::int64_t>::max())
                return std::unexpected(ConsensusError::InvalidNonce);
        }
        auto state = MessagePack::deserialize<MiningState>(continuation.state);
        if (!state.has_value() || MessagePack::serialize(state.value()) != continuation.state)
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        auto& value = state.value();
        if (value.network != start.network_id || value.section >= start.activation_dag_section
            || MessagePack::serialize(value.stake) != MessagePack::serialize(start.stake)
            || value.emission_policy_hash != mining_policy_hash(start.mining_policy))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        for (const auto& participant : start.participants) {
            const auto entry = value.stakes.find(participant.actor_id.to_string());
            if (entry == value.stakes.end())
                return std::unexpected(ConsensusError::InvalidValidator);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            if (entry->second.penalized)
                return std::unexpected(ConsensusError::InvalidValidator);
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
            if (entry->second.exit_requested)
                return std::unexpected(ConsensusError::InvalidValidator);
#endif
            const auto& record = entry->second.record;
            if (entry->second.release_time != 0 || entry->second.units != participant.weight
                || record.validator_id != participant.validator_id
                || record.consensus_public_key != participant.consensus_public_key
                || record.vrf_public_key != participant.vrf_public_key
                || record.node_identifier != participant.node_identifier)
                return std::unexpected(ConsensusError::InvalidValidator);
            entry->second.active_time = std::max(entry->second.active_time, start.start_time_ms);
        }
        value.section = start.activation_dag_section;
        return value;
    }

    std::expected<StartDocumentV1, ConsensusError> make_continuation_start(
        const StartDocumentV1&      previous,
        const ContinuationV1&       final_state,
        const std::vector<ActorId>& participants,
        std::uint64_t               activation_dag_section,
        std::string                 boundary_root,
        std::uint64_t               start_time_ms,
        std::string                 seed) {
        if (hash_start_document(previous) != final_state.previous_start_document_hash)
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        const auto state = MessagePack::deserialize<MiningState>(final_state.state);
        if (!state.has_value())
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        auto start                   = previous;
        start.activation_height      = 1;
        start.activation_dag_section = activation_dag_section;
        start.boundary_section_root  = std::move(boundary_root);
        start.start_time_ms          = start_time_ms;
        start.seed                   = std::move(seed);
        start.participants.clear();
        for (const auto& actor : participants) {
            const auto entry = state.value().stakes.find(actor.to_string());
            if (entry == state.value().stakes.end())
                return std::unexpected(ConsensusError::InvalidValidator);
            auto record   = entry->second.record;
            record.epoch  = 0;
            record.weight = entry->second.units;
            start.participants.push_back(std::move(record));
        }
        start.continuation = final_state;
        if (!verify_start_document(start))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        return start;
    }

    std::expected<MiningState, ConsensusError> start_mining_state(const StartDocumentV1& start) {
        if (start.continuation.has_value())
            return continued_mining_state(start);
        return configure_mining_state(start.network_id,
                                      start.activation_dag_section,
                                      start.mining_policy,
                                      start.stake,
                                      start.participants,
                                      start.start_time_ms);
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
        std::string*                               invalid_request,
        std::map<std::string, ConsensusError>*     refused_proofs,
        const StakeReleaseCommittees*              committees) {
        if (invalid_request != nullptr)
            invalid_request->clear();
        if (refused_proofs != nullptr)
            refused_proofs->clear();
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        // Without both committees replay cannot determine when a pending exit starts its evidence window.
        if (!committees && std::ranges::any_of(state.stakes, [](const auto& item) {
                return item.second.exit_requested || item.second.release_time != 0;
            }))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
#endif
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
            const auto released = release_stakes(state, batch.manifest.parent_time, committees);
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
                    // A refused proof changes nothing in the state, so the ones after it are still judged right
                    if (refused_proofs != nullptr && !is_refused && !applied.has_value()
                        && envelope.intent.operation == IntentOperation::StorageProof) {
                        refused_proofs->emplace(hash_intent(envelope.intent), applied.error());
                        break; // The later nonces of this account wait for this one
                    }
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
        if (refused_proofs != nullptr && !refused_proofs->empty())
            return std::unexpected(refused_proofs->begin()->second);
        return state;
    }
} // namespace ExtraChain::Consensus
