#pragma once

#include "storage_check_schedule.h"

namespace ExtraChain::Consensus {
    [[nodiscard]] inline bool storage_readiness_target(const MiningState& state,
                                                       const StakeEntry&  entry,
                                                       std::uint64_t      time) {
        return needs_storage_recheck(state, entry, time) && storage_recheck_interval(entry) >= 2;
    }

    class StorageReadiness {
        static constexpr std::size_t   MaximumNotices = 4096;
        static constexpr std::uint64_t ProbeCooldown  = 8;

        struct Notice {
            std::uint64_t                units;
            std::uint64_t                round;
            std::string                  peer;
            std::optional<std::uint64_t> probed;
        };

        std::map<std::string, Notice> notices_;

        [[nodiscard]] static bool fresh(std::uint64_t round, std::uint64_t notice_round) {
            return round >= notice_round && round - notice_round <= 1;
        }

        [[nodiscard]] static bool cooled(const Notice& notice, std::uint64_t round) {
            return !notice.probed.has_value()
                   || (round >= notice.probed.value() && round - notice.probed.value() >= ProbeCooldown);
        }

        void expire(std::uint64_t round) {
            std::erase_if(notices_, [&](const auto& item) {
                return !fresh(round, item.second.round) && cooled(item.second, round);
            });
        }

    public:
        [[nodiscard]] bool accept(const MiningState&     state,
                                  const PackedReadiness& notice,
                                  const ActorId&         authenticated_origin,
                                  std::string_view       peer,
                                  std::uint64_t          time,
                                  std::uint64_t          round) {
            if (notice.network != state.network || notice.participant.is_zero()
                || notice.participant != authenticated_origin || !fresh(round, notice.round) || peer.empty())
                return false;
            const auto& actor = notice.participant.to_string();
            const auto  stake = state.stakes.find(actor);
            if (stake == state.stakes.end() || stake->second.record.node_identifier != peer
                || notice.units != stake->second.storage_units || active_stake_coins(state, stake->second) == 0
                || !storage_readiness_target(state, stake->second, time))
                return false;
            const auto prior = notices_.find(actor);
            if (prior != notices_.end()) {
                if (notice.round <= prior->second.round || !cooled(prior->second, round))
                    return false;
                prior->second = { notice.units, notice.round, std::string(peer), prior->second.probed };
                return true;
            }
            if (notices_.size() == MaximumNotices)
                expire(round);
            if (notices_.size() == MaximumNotices)
                return false;
            notices_.emplace(actor, Notice { notice.units, notice.round, std::string(peer), std::nullopt });
            return true;
        }

        [[nodiscard]] bool available(const std::string& actor,
                                     const StakeEntry&  entry,
                                     std::uint64_t      round) const {
            const auto found = notices_.find(actor);
            if (found == notices_.end())
                return false;
            const auto& notice = found->second;
            return notice.units == entry.storage_units && notice.peer == entry.record.node_identifier
                   && fresh(round, notice.round) && cooled(notice, round);
        }

        void used(const std::string& actor, std::uint64_t round) {
            const auto found = notices_.find(actor);
            if (found != notices_.end())
                found->second.probed = round;
        }
    };
} // namespace ExtraChain::Consensus
