#include "consensus/mining_policy.h"
#include "consensus/mining_epoch.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

#include <algorithm>

namespace ExtraChain::Consensus {
    std::string mining_policy_hash(const std::optional<MiningEmissionPolicy>& policy) {
        return Utils::calculate_hash("EXC_MINING_POLICY_V1:" + MessagePack::serialize(policy));
    }
    std::expected<std::uint64_t, ConsensusError> mining_policy_total(const MiningEmissionPolicy& policy) {
        if (policy.segments.empty() || policy.segments.size() > MaximumMiningEmissionSegments
            || policy.epoch_ms == 0 || policy.epoch_ms > MaximumMiningPeriodMs || policy.proof_window_ms == 0
            || policy.proof_window_ms > MaximumMiningPeriodMs)
            return std::unexpected(ConsensusError::InvalidIntent);
        std::uint64_t next_epoch = policy.first_epoch;
        std::uint64_t total      = 0;
        for (const auto& segment : policy.segments) {
            if (segment.epochs == 0 || segment.epochs > UINT64_MAX - next_epoch
                || next_epoch + segment.epochs - 1 > MaximumMiningEpoch
                || segment.units_per_epoch > (MaximumMiningEmissionUnits - total) / segment.epochs)
                return std::unexpected(ConsensusError::InvalidIntent);
            total += segment.epochs * segment.units_per_epoch;
            next_epoch += segment.epochs;
        }
        return total;
    }

    std::expected<std::uint64_t, ConsensusError> mining_policy_budget(const MiningEmissionPolicy& policy,
                                                                      std::uint64_t               epoch) {
        const auto total = mining_policy_total(policy);
        if (!total.has_value())
            return std::unexpected(total.error());
        if (epoch < policy.first_epoch)
            return 0;
        auto offset = epoch - policy.first_epoch;
        for (const auto& segment : policy.segments) {
            if (offset < segment.epochs)
                return segment.units_per_epoch;
            offset -= segment.epochs;
        }
        return 0;
    }

    std::expected<std::uint64_t, ConsensusError> mining_policy_remaining(const MiningEmissionPolicy& policy,
                                                                         std::uint64_t               epoch) {
        const auto total = mining_policy_total(policy);
        if (!total.has_value())
            return std::unexpected(total.error());
        // mining_policy_total has bounded every segment end and every product below
        std::uint64_t start     = policy.first_epoch;
        std::uint64_t remaining = 0;
        for (const auto& segment : policy.segments) {
            const auto end = start + segment.epochs;
            if (epoch < end)
                remaining += (end - std::max(epoch, start)) * segment.units_per_epoch;
            start = end;
        }
        return remaining;
    }
} // namespace ExtraChain::Consensus
