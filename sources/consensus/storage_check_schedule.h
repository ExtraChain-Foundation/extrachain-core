#pragma once

#include <algorithm>
#include <bit>
#include <string_view>

#include "consensus/mining_state.h"

namespace ExtraChain::Consensus {
    struct StorageCheckCandidate {
        std::uint64_t     seats = 0;
        std::string       output;
        ActorId           participant;
        const StakeEntry* entry = nullptr;
        std::string       proof;
        bool              readiness_available = false;
        bool              adaptive_priority   = false;
    };

    [[nodiscard]] inline bool needs_storage_recheck(const MiningState& state,
                                                    const StakeEntry&  entry,
                                                    std::uint64_t      time) {
        return entry.storage_units != 0 && entry.active_time <= time
               && time - entry.active_time <= state.stake.epoch_duration_ms
               && std::ranges::any_of(entry.storage_checks,
                                      [](const auto& item) {
                                          return item.second.passed < item.second.checked;
                                      })
               && proven_storage_units(entry, state.stake) == 0;
    }

    [[nodiscard]] inline std::uint64_t storage_recheck_interval(const StakeEntry& entry) {
        std::uint64_t failures = 0;
        for (auto check = entry.storage_checks.rbegin(); check != entry.storage_checks.rend(); ++check) {
            if (check->second.passed != 0)
                break;
            if (check->second.checked != 0 && ++failures == 8)
                return 8;
        }
        if (failures >= 4)
            return 4;
        if (failures >= 2)
            return 2;
        return 1;
    }

    [[nodiscard]] inline unsigned storage_check_digit(char digit) {
        return static_cast<unsigned>(digit >= 'a' ? digit - 'a' + 10 : digit - '0');
    }

    class SharedStorageRecovery {
        std::vector<std::string_view> checkers_;
        std::uint64_t                 round_;
        std::string_view              checker_;

    public:
        enum class Block {
            None,
            Spacing,
            Checker
        };

        SharedStorageRecovery(const MiningState& state, std::uint64_t round, std::string_view checker)
            : round_(round)
            , checker_(checker) {
            // Use the round boundary to age out stale checkers. A newer finalized heartbeat is still active.
            const auto time = round * std::max<std::uint64_t>(state.stake.check_round_ms, 1);
            for (const auto& [actor, stake] : state.stakes) {
                const auto& id = stake.record.validator_id;
                if (!id.empty() && round % 2 == static_cast<unsigned char>(id.back()) % 2
                    && !stake.record.node_identifier.empty() && active_stake_coins(state, stake) != 0
                    && stake_active(state, stake, time))
                    checkers_.push_back(actor);
            }
        }

        [[nodiscard]] Block blocked(std::string_view  participant,
                                    const StakeEntry& entry,
                                    std::uint64_t     interval) const {
            // Powers of two 2, 4 and 8 map to minimum distances of 2, 3 and 4 rounds.
            const auto spacing = static_cast<std::uint64_t>(std::bit_width(interval));
            for (auto check = entry.storage_checks.rbegin(); check != entry.storage_checks.rend(); ++check) {
                if (check->second.checked == 0)
                    continue;
                if (round_ < check->first || round_ - check->first < spacing)
                    return Block::Spacing;
                break;
            }

            // The stake map orders the pool by actor. Skip the participant without rebuilding the pool.
            const auto self          = std::ranges::lower_bound(checkers_, participant);
            const auto contains_self = self != checkers_.end() && *self == participant;
            const auto count         = checkers_.size() - std::size_t(contains_self);
            if (count == 0)
                return Block::Checker;
            std::uint64_t offset = 0;
            for (const auto digit : participant)
                offset = 16 * offset + storage_check_digit(digit);

            // Rotate across full adaptive cadence blocks so sparse phases cannot pin the assignment.
            const auto cycle = round_ / (2 * interval);
            auto       index = (cycle % count + offset % count) % count;
            if (contains_self && index >= static_cast<std::size_t>(self - checkers_.begin()))
                ++index;
            return checkers_[index] == checker_ ? Block::None : Block::Checker;
        }
    };

    enum class StorageCheckPriority {
        Disabled,
        Legacy,
        Adaptive,
        Readiness
    };

    struct StorageCheckSelection {
        std::size_t            promoted        = 0;
        std::size_t            spacing_blocked = 0;
        std::size_t            checker_blocked = 0;
        std::optional<ActorId> readiness_probe;
    };

    inline StorageCheckSelection limit_storage_checks(
        std::vector<StorageCheckCandidate>& candidates,
        const MiningState&                  state,
        std::size_t                         budget,
        std::uint64_t                       epoch,
        std::uint64_t                       time,
        std::uint64_t                       round,
        std::string_view                    checker,
        StorageCheckPriority                priority      = StorageCheckPriority::Readiness,
        std::string_view                    checker_actor = {}) {
        if (candidates.size() <= budget)
            return {};
        const auto rank = [](const StorageCheckCandidate& left, const StorageCheckCandidate& right) {
            return left.seats != right.seats ? left.seats > right.seats : left.output < right.output;
        };
        std::ranges::sort(candidates, rank);

        StorageCheckSelection selection;
        // Stagger the recovery rounds so regular checks keep half of each checker's rounds.
        if (priority != StorageCheckPriority::Disabled && budget != 0 && epoch > state.stake.bootstrap_epochs
            && !checker.empty() && round % 2 == static_cast<unsigned char>(checker.back()) % 2) {
            // Use a different digit from the checker's parity to stagger checks within its recovery rounds.
            const auto                           phase = round / 2 + storage_check_digit(checker.front());
            std::optional<SharedStorageRecovery> shared;
            for (auto& candidate : candidates) {
                candidate.adaptive_priority = false;
                if (!needs_storage_recheck(state, *candidate.entry, time))
                    continue;
                const auto  interval          = storage_recheck_interval(*candidate.entry);
                const auto& participant       = candidate.participant.to_string();
                const auto  participant_phase = participant.empty() ? 0u : storage_check_digit(participant.back());
                candidate.adaptive_priority =
                    priority == StorageCheckPriority::Legacy || (phase + participant_phase) % interval == 0;
                if (checker_actor.empty() || interval < 2
                    || (!candidate.adaptive_priority && !candidate.readiness_available))
                    continue;
                if (!shared.has_value())
                    shared.emplace(state, round, checker_actor);

                const auto blocked = shared.value().blocked(participant, *candidate.entry, interval);
                if (blocked == SharedStorageRecovery::Block::None)
                    continue;
                candidate.adaptive_priority   = false;
                candidate.readiness_available = false;
                if (blocked == SharedStorageRecovery::Block::Spacing)
                    ++selection.spacing_blocked;
                else
                    ++selection.checker_blocked;
            }
            const auto recovering      = &StorageCheckCandidate::adaptive_priority;
            auto       regular         = candidates.begin();
            auto       recovery_budget = std::max<std::size_t>(1, budget / 2);
            const auto probe           = priority == StorageCheckPriority::Readiness
                                             ? std::find_if(candidates.begin() + budget,
                                                  candidates.end(),
                                                  [](const auto& candidate) {
                                                      return candidate.readiness_available;
                                                  })
                                             : candidates.end();
            std::optional<std::pair<std::uint64_t, std::string>> ordinary_cutoff;
            if (probe != candidates.end()) {
                const auto& cutoff = candidates[budget - 1];
                ordinary_cutoff.emplace(cutoff.seats, cutoff.output);
                selection.readiness_probe = probe->participant;
                std::rotate(candidates.begin(), probe, std::next(probe));
                ++regular;
                --recovery_budget;
            }

            const auto already_selected =
                static_cast<std::size_t>(std::ranges::count_if(regular, candidates.begin() + budget, recovering));
            const auto first_regular =
                std::ranges::stable_partition(regular, candidates.end(), recovering).begin();
            const auto reserved = std::min(recovery_budget, static_cast<std::size_t>(first_regular - regular));
            const auto first_unreserved = regular + reserved;
            std::inplace_merge(first_unreserved, first_regular, candidates.end(), rank);
            if (ordinary_cutoff.has_value()) {
                const auto& [seats, output] = ordinary_cutoff.value();
                selection.promoted =
                    std::count_if(candidates.begin(), candidates.begin() + budget, [&](const auto& candidate) {
                        return candidate.seats < seats || (candidate.seats == seats && candidate.output > output);
                    });
            } else if (reserved > already_selected) {
                selection.promoted = reserved - already_selected;
            }
        }
        candidates.resize(budget);
        return selection;
    }
} // namespace ExtraChain::Consensus
