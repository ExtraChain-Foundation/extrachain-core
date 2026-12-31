#pragma once

#include <algorithm>
#include <chrono>
#include <expected>
#include <optional>
#include <string>

#include "consensus/consensus_types.h"

namespace ExtraChain::Consensus {
    class StorageRequestSchedule {
        std::optional<std::chrono::steady_clock::time_point> last_attempt_;
        std::chrono::seconds                                 retry_delay_ {};
        bool                                                 was_catching_up_ = false;

    public:
        [[nodiscard]] bool deferred() const {
            return retry_delay_ != std::chrono::seconds::zero();
        }

        void clear_retry() {
            if (deferred())
                last_attempt_.reset();
            retry_delay_ = std::chrono::seconds::zero();
        }

        [[nodiscard]] bool retry_due(std::chrono::steady_clock::time_point now, bool catching_up) const {
            return deferred()
                   && ((was_catching_up_ && !catching_up) || now - last_attempt_.value() >= retry_delay_);
        }

        [[nodiscard]] bool ready(std::chrono::steady_clock::time_point now,
                                 std::chrono::steady_clock::duration   interval,
                                 bool                                  periodic,
                                 bool                                  catching_up) const {
            if (deferred())
                return retry_due(now, catching_up);
            return periodic && (!last_attempt_.has_value() || now - last_attempt_.value() >= interval);
        }

        void record_attempt(std::chrono::steady_clock::time_point             now,
                            const std::expected<std::string, ConsensusError>& result,
                            bool                                               catching_up) {
            last_attempt_ = now;
            const auto retry = !result.has_value()
                               && (catching_up || result.error() == ConsensusError::NotReady
                                   || result.error() == ConsensusError::DataUnavailable
                                   // The own transfers fill the part of this account in the pool
                                   || result.error() == ConsensusError::PoolFull);
            if (!retry)
                retry_delay_ = std::chrono::seconds::zero();
            else if (!deferred() || was_catching_up_ != catching_up)
                retry_delay_ = catching_up ? std::chrono::seconds(10) : std::chrono::seconds(1);
            else
                retry_delay_ = std::min(retry_delay_ * 2, std::chrono::seconds(40));
            was_catching_up_ = catching_up;
        }
    };
} // namespace ExtraChain::Consensus
