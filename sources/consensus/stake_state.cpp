#include "consensus/stake_state.h"

#include <algorithm>
#include <charconv>
#include <map>

#include "consensus/mining_policy.h"
#include "consensus/mining_state.h"
#include "consensus/storage_checks.h"
#include "consensus/validator_set.h"
#include "utils/exc_utils.h"
#include "utils/msgpack_limits.h"
#include "utils/serialization.h"
#include "utils/uint128.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::size_t   MaximumStakeMetadataBytes = 64 * 1024;
        constexpr std::size_t   MaximumReleaseBytes       = 256 * 1024;

        template <class T>
        std::expected<T, ConsensusError> decode_metadata(const std::string& metadata) {
            if (metadata.size() > 4 * ((MaximumStakeMetadataBytes + 2) / 3))
                return std::unexpected(ConsensusError::DataTooLarge);
            const auto bytes = Utils::from_base64(metadata);
            if (!bytes.has_value() || !MessagePack::has_bounded_structure(bytes.value(), 8192, 1024, 16))
                return std::unexpected(ConsensusError::InvalidIntent);
            const auto value = MessagePack::deserialize<T>(bytes.value());
            if (!value.has_value() || MessagePack::serialize(value.value()) != bytes.value())
                return std::unexpected(ConsensusError::InvalidIntent);
            return value.value();
        }

        std::uint64_t evidence_period(const StakeParameters& stake) {
            const auto limit = std::numeric_limits<std::uint64_t>::max();
            return stake.evidence_epochs != 0 && stake.epoch_duration_ms > limit / stake.evidence_epochs
                       ? limit
                       : stake.evidence_epochs * stake.epoch_duration_ms;
        }

        std::uint64_t saturating_add(std::uint64_t left, std::uint64_t right) {
            return left > std::numeric_limits<std::uint64_t>::max() - right ? std::numeric_limits<std::uint64_t>::max()
                                                                            : left + right;
        }

        std::uint64_t activity_window(const StakeParameters& stake) {
            const auto limit = std::numeric_limits<std::uint64_t>::max();
            return stake.epoch_duration_ms > limit / InactiveEpochs ? limit
                                                                    : InactiveEpochs * stake.epoch_duration_ms;
        }

        void mark_active(MiningState& state, const ActorId& account, std::uint64_t time) {
            if (const auto entry = state.stakes.find(account.to_string()); entry != state.stakes.end())
                entry->second.active_time = std::max(entry->second.active_time, time);
        }

        // A set holds no key twice, be it for votes or for the VRF: such a record stopped the next epoch for good
        bool shares_key(const ValidatorRecord& left, const ValidatorRecord& right) {
            const auto same = [](const std::string& one, const std::string& other) {
                return !one.empty() && one == other;
            };
            return same(left.consensus_public_key, right.consensus_public_key)
                   || same(left.vrf_public_key, right.vrf_public_key)
                   || same(left.consensus_public_key, right.vrf_public_key)
                   || same(left.vrf_public_key, right.consensus_public_key);
        }

        // The other entries must not use the keys or the node of the new record: one participant has one
        // record in a set.
        bool unique_record(const MiningState& state, const std::string& actor, const ValidatorRecord& record) {
            if (record.consensus_public_key == record.vrf_public_key)
                return false;
            return std::ranges::none_of(state.stakes, [&](const auto& item) {
                const auto& other = item.second.record;
                return item.first != actor
                       && (other.validator_id == record.validator_id || shares_key(other, record)
                           || other.node_identifier == record.node_identifier);
            });
        }

        bool valid_evidence(const DoubleVoteEvidence& evidence, const ActorId& network, const ValidatorRecord& record) {
            const auto& first  = evidence.first;
            const auto& second = evidence.second;
            return first.network_id == network && second.network_id == network && first.epoch == second.epoch
                   && first.view == second.view && first.phase == second.phase
                   && first.header_hash != second.header_hash && first.validator_id == record.validator_id
                   && second.validator_id == record.validator_id && !evidence.validator_set_hash.empty()
                   && verify_payload(record.consensus_public_key,
                                     vote_signing_payload(first, evidence.validator_set_hash),
                                     first.signature)
                   && verify_payload(record.consensus_public_key,
                                     vote_signing_payload(second, evidence.validator_set_hash),
                                     second.signature);
        }

    } // namespace

    bool is_stake_operation(IntentOperation operation) {
        return operation == IntentOperation::StakeDeposit || operation == IntentOperation::StakeExit
               || operation == IntentOperation::StakeEvidence || operation == IntentOperation::StakeActive
               || is_storage_operation(operation);
    }

    std::optional<std::uint64_t> native_units(std::string_view amount) {
        const auto decimal  = amount.find('.');
        const auto integer  = amount.substr(0, decimal);
        const auto fraction = decimal == std::string_view::npos ? std::string_view {} : amount.substr(decimal + 1);
        if (integer.empty() || integer.size() > 11 || fraction.size() > 8
            || !std::ranges::all_of(integer, [](char c) { return c >= '0' && c <= '9'; })
            || !std::ranges::all_of(fraction, [](char c) { return c >= '0' && c <= '9'; }))
            return std::nullopt;
        std::uint64_t units = 0;
        for (const auto c : integer)
            units = units * 10 + static_cast<std::uint64_t>(c - '0');
        units *= NativeCoinUnits;
        std::uint64_t scale = NativeCoinUnits;
        for (const auto c : fraction) {
            scale /= 10;
            units += static_cast<std::uint64_t>(c - '0') * scale;
        }
        return units;
    }

    std::expected<std::string, ConsensusError> stake_deposit_metadata(const ActorId&           network,
                                                                      const Actor<KeyPrivate>& account,
                                                                      const KeyPrivate&        vote_key,
                                                                      std::string_view         vrf_public_key,
                                                                      std::string              node_identifier) {
        const auto record =
            make_validator_record(network, account, vote_key, vrf_public_key, std::move(node_identifier));
        if (!record.has_value())
            return std::unexpected(record.error());
        return Utils::to_base64(MessagePack::serialize(record.value()));
    }

    std::expected<void, ConsensusError> apply_stake_deposit(MiningState&          state,
                                                            const IntentEnvelope& envelope,
                                                            std::uint64_t         parent_time) {
        const auto& intent = envelope.intent;
        if (intent.operation != IntentOperation::StakeDeposit || intent.network_id != state.network
            || !intent.receiver.is_zero() || !intent.token.is_zero())
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto units  = native_units(intent.amount);
        auto       record = decode_metadata<ValidatorRecord>(envelope.metadata);
        if (!units.has_value() || units.value() == 0 || !record.has_value()
            || record.value().actor_id != intent.sender || !verify_validator_record(record.value(), state.network))
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto actor = intent.sender.to_string();
        if (!unique_record(state, actor, record.value()))
            return std::unexpected(ConsensusError::InvalidValidator);
        // An entry below the minimum takes no part and stays in the state of every node for good
        const auto known = state.stakes.find(actor);
        if (known == state.stakes.end() && units.value() < state.stake.minimum_stake_units)
            return std::unexpected(ConsensusError::InvalidIntent);
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        if (known != state.stakes.end()
            && (known->second.exit_requested
                || validator_binding_payload(known->second.record) != validator_binding_payload(record.value())))
            return std::unexpected(ConsensusError::InvalidIntent);
#endif
        auto& entry = state.stakes[actor];
        if (entry.release_time != 0 || entry.units > std::numeric_limits<std::uint64_t>::max() - units.value())
            return std::unexpected(ConsensusError::InvalidIntent);
        record.value().epoch  = 0;
        record.value().weight = 1;
        entry.record          = std::move(record.value());
        entry.units += units.value();
        entry.active_time = std::max(entry.active_time, parent_time);
        return { };
    }

    std::expected<void, ConsensusError> apply_stake_request(MiningState&          state,
                                                            const IntentEnvelope& envelope,
                                                            std::uint64_t         parent_time) {
        const auto& intent = envelope.intent;
        if (is_storage_operation(intent.operation)) {
            const auto applied = apply_storage_request(state, envelope, parent_time);
            if (applied.has_value())
                mark_active(state, intent.sender, parent_time);
            return applied;
        }
        if (intent.operation == IntentOperation::StakeActive) {
            const auto entry  = state.stakes.find(intent.sender.to_string());
            const auto signal = rules_signal(envelope.metadata);
            if (intent.network_id != state.network || intent.receiver != state.network || !intent.token.is_zero()
                || intent.amount != "0" || !signal.has_value() || entry == state.stakes.end()
                || entry->second.release_time != 0 || entry->second.penalized)
                return std::unexpected(ConsensusError::InvalidIntent);
            mark_active(state, intent.sender, parent_time);
            if (signal.value() > 1)
                state.rules_signals[intent.sender.to_string()] = signal.value();
            else
                state.rules_signals.erase(intent.sender.to_string());
            return {};
        }
        if (intent.network_id != state.network || intent.receiver != state.network || !intent.token.is_zero()
            || intent.amount != "0")
            return std::unexpected(ConsensusError::InvalidIntent);
#ifndef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        const auto release = saturating_add(parent_time, evidence_period(state.stake));
#endif
        if (intent.operation == IntentOperation::StakeExit) {
            const auto entry = state.stakes.find(intent.sender.to_string());
            if (!envelope.metadata.empty() || entry == state.stakes.end() || entry->second.release_time != 0)
                return std::unexpected(ConsensusError::InvalidIntent);
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
            if (entry->second.exit_requested)
                return std::unexpected(ConsensusError::InvalidIntent);
            entry->second.exit_requested = true;
#else
            entry->second.release_time = release;
#endif
            return { };
        }
        if (intent.operation != IntentOperation::StakeEvidence)
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto evidence = decode_metadata<DoubleVoteEvidence>(envelope.metadata);
        if (!evidence.has_value())
            return std::unexpected(evidence.error());
        const auto entry = std::ranges::find_if(state.stakes, [&](const auto& item) {
            return item.second.record.validator_id == evidence.value().first.validator_id;
        });
        if (entry == state.stakes.end() || entry->second.penalized
            || !valid_evidence(evidence.value(), state.network, entry->second.record))
            return std::unexpected(ConsensusError::InvalidProof);
        // The penalty is never released: it leaves the supply.
        const auto penalty = static_cast<std::uint64_t>(static_cast<UInt128>(entry->second.units)
                                                        * state.stake.penalty_basis_points / 10'000);
        entry->second.units -= penalty;
        entry->second.penalized = true;
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        entry->second.exit_requested = true;
#else
        if (entry->second.release_time == 0)
            entry->second.release_time = release;
#endif
        return { };
    }

    std::optional<std::uint32_t> rules_signal(std::string_view metadata) {
        // One spelling for each version: version 1 is only the empty metadata
        if (metadata.empty())
            return 1;
        if (metadata.size() > 7 || metadata.front() == '0' || metadata == "1")
            return std::nullopt;
        std::uint32_t version = 0;
        const auto    parsed  = std::from_chars(metadata.data(), metadata.data() + metadata.size(), version);
        if (parsed.ec != std::errc { } || parsed.ptr != metadata.data() + metadata.size() || version == 0
            || version > MaximumRulesVersion)
            return std::nullopt;
        return version;
    }

    std::uint32_t next_rules_version(const MiningState& state, const ValidatorSet& validators) {
        const auto                              current = std::max<std::uint32_t>(validators.rules_version, 1);
        std::uint64_t                           total   = 0;
        std::map<std::uint32_t, std::uint64_t> weight;
        for (const auto& record : validators.validators) {
            const auto signal = state.rules_signals.find(record.actor_id.to_string());
            total += record.weight;
            weight[signal == state.rules_signals.end() ? 1 : signal->second] += record.weight;
        }
        if (total == 0 || validators.expected_seats == 0)
            return current;
        // The highest version that the weight of a quorum knows: a node that knows a version knows the older ones
        std::uint64_t known = 0;
        for (auto version = weight.rbegin(); version != weight.rend() && version->first > current; ++version) {
            known += version->second;
            const auto scaled_known = static_cast<UInt128>(known) * validators.expected_seats;
            const auto scaled_total = static_cast<UInt128>(total) * validators.quorum_seats;
            if (scaled_known >= scaled_total)
                return version->first;
        }
        return current;
    }

    StakeReleases release_stakes(MiningState&                                   state,
                                 std::uint64_t                                  parent_time,
                                 [[maybe_unused]] const StakeReleaseCommittees* committees) {
        StakeReleases released;
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        if (committees == nullptr)
            return released;
        std::set<std::string> scheduled;
        for (const auto& member : committees->current.validators)
            scheduled.insert(member.actor_id.to_string());
        for (const auto& member : committees->next.validators)
            scheduled.insert(member.actor_id.to_string());
#endif
        for (auto entry = state.stakes.begin(); entry != state.stakes.end();) {
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
            if ((entry->second.exit_requested || entry->second.release_time != 0)
                && scheduled.contains(entry->first)) {
                ++entry;
                continue;
            }
            if (entry->second.exit_requested && entry->second.release_time == 0)
                entry->second.release_time = saturating_add(parent_time, evidence_period(state.stake));
#endif
            if (entry->second.release_time == 0 || entry->second.release_time > parent_time) {
                ++entry;
                continue;
            }
            if (entry->second.units != 0)
                released.emplace(entry->first, entry->second.units);
            state.rules_signals.erase(entry->first);
            entry = state.stakes.erase(entry);
        }
        return released;
    }

    bool stake_active(const MiningState& state, const StakeEntry& entry, std::uint64_t time) {
        return saturating_add(entry.active_time, activity_window(state.stake)) >= time;
    }

    static std::uint64_t qualifying_weight(const MiningState& state,
                                           const StakeEntry&  entry,
                                           std::uint64_t      epoch,
                                           std::uint64_t      time) {
        const auto& stake = state.stake;
        const auto  coins = stake_active(state, entry, time) ? active_stake_coins(state, entry) : 0;
        if (coins == 0 || epoch <= stake.bootstrap_epochs)
            return coins;
        const auto bound =
            stake.storage_factor != 0 && coins > std::numeric_limits<std::uint64_t>::max() / stake.storage_factor
                ? std::numeric_limits<std::uint64_t>::max()
                : coins * stake.storage_factor;
        return std::min(proven_storage_units(entry, stake), bound);
    }

    std::uint64_t stake_weight(const MiningState& state,
                               const StakeEntry&  entry,
                               std::uint64_t      epoch,
                               std::uint64_t      time) {
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        if (entry.exit_requested)
            return 0;
#endif
        return qualifying_weight(state, entry, epoch, time);
    }

    std::vector<ValidatorRecord> stake_participants(const MiningState& state,
                                                    std::uint64_t      epoch,
                                                    std::uint64_t      time) {
        std::vector<ValidatorRecord> records;
        std::set<std::string>        keys;
        for (const auto& [actor, entry] : state.stakes) {
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            if (actor != entry.record.actor_id.to_string())
                continue;
#endif
            const auto weight = stake_weight(state, entry, epoch, time);
            if (weight == 0)
                continue;
            auto record = entry.record;
            // Deposits refuse such a record; one that is in the state already takes no part instead of the epoch
            const auto& vote = record.consensus_public_key;
            const auto& vrf  = record.vrf_public_key;
            if (!vote.empty() && !vrf.empty()) {
                if (vote == vrf || keys.contains(vote) || keys.contains(vrf))
                    continue;
                keys.insert(vote);
                keys.insert(vrf);
            }
            record.weight = std::min<std::uint64_t>(weight, std::numeric_limits<std::uint32_t>::max());
            records.push_back(std::move(record));
        }
        // A set has at most MaximumCommitteeSize participants: the largest weights stay.
        if (records.size() > MaximumCommitteeSize) {
            std::ranges::sort(records, [](const auto& left, const auto& right) {
                return left.weight != right.weight ? left.weight > right.weight
                                                   : left.validator_id < right.validator_id;
            });
            records.resize(MaximumCommitteeSize);
        }
        return records;
    }

#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
    namespace {
        void rotate_by_epoch(std::vector<ValidatorRecord>& records, std::uint64_t epoch) {
            std::ranges::sort(records, {}, &ValidatorRecord::validator_id);
            if (!records.empty())
                std::rotate(records.begin(), records.begin() + epoch % records.size(), records.end());
        }

        struct ReserveCandidates {
            std::vector<ValidatorRecord>                stable;
            std::optional<std::vector<ValidatorRecord>> planned;
        };

        ReserveCandidates reserve_candidates(std::vector<ValidatorRecord> eligible,
                                            const ValidatorSet&          next,
                                            const MiningState&           state,
                                            std::uint64_t                epoch,
                                            std::uint64_t                time) {
            std::map<std::string, const ValidatorRecord*> incumbents;
            for (const auto& member : next.validators)
                incumbents.emplace(member.validator_id, &member);
            const auto incumbent = [&](const ValidatorRecord& record) {
                const auto existing = incumbents.find(record.validator_id);
                return existing != incumbents.end()
                       && validator_binding_payload(*existing->second) == validator_binding_payload(record);
            };
            const auto fresh = [&](const ValidatorRecord& record) {
                const auto& stake = state.stakes.at(record.actor_id.to_string());
                return saturating_add(stake.active_time, state.stake.epoch_duration_ms) >= time;
            };
            std::erase_if(eligible, [&](const auto& record) {
                return !incumbent(record) && !fresh(record);
            });
            rotate_by_epoch(eligible, epoch);

            ReserveCandidates result;
            const auto append = [&](bool retain) {
                for (const auto& record : eligible) {
                    if (result.stable.size() == MaximumReserveRotationCommittee)
                        break;
                    if (incumbent(record) == retain)
                        result.stable.push_back(record);
                }
            };
            append(true);
            if (result.stable.size() < MaximumReserveRotationCommittee) {
                append(false);
                return result;
            }
            // Stale activity precedes stake expiry. Keep this interval free of optional churn.
            if (next.validators.size() != MaximumReserveRotationCommittee
                || eligible.size() <= MaximumReserveRotationCommittee || !std::ranges::all_of(result.stable, fresh))
                return result;

            const auto preferred_end = eligible.begin() + MaximumReserveRotationCommittee;
            const auto incoming = std::find_if_not(eligible.begin(), preferred_end, incumbent);
            if (incoming == preferred_end)
                return result;
            const auto outgoing = std::find_if(preferred_end, eligible.end(), incumbent);
            result.planned = result.stable;
            const auto position = std::ranges::find(result.planned.value(), outgoing->validator_id,
                                                    &ValidatorRecord::validator_id);
            *position = *incoming;
            return result;
        }
    } // namespace
#endif

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    std::expected<SafeEpochRotation, ConsensusError> derive_safe_epoch_rotation(const StartDocumentV1& start,
                                                                                const ValidatorSet&    current,
                                                                                const ValidatorSet&    next,
                                                                                const Proposal&        last,
                                                                                const MiningState&     state) {
        if (state.network != start.network_id || next.epoch == std::numeric_limits<std::uint64_t>::max()
            || !safe_rotation_weights(next.validators, start.sortition.expected_seats, start.sortition.quorum_seats))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        const auto epoch = next.epoch + 1;
        const auto seed  = next_seed(hash_start_document(start), next, last);
        const auto rules = std::max(next.rules_version, next_rules_version(state, current));
        const auto build = [&](std::vector<ValidatorRecord> records) {
            auto set = make_validator_set(
                start.network_id, epoch, std::move(records), seed, start.sortition, start.stake.epoch_duration_ms);
            set.rules_version = rules;
            return set;
        };
        const auto valid = [&](const ValidatorSet& set) {
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
            if (!valid_reserve_committee_size(set, start.stake))
                return false;
#endif
            return ValidatorSetView::create(set).has_value();
        };
        auto eligible = stake_participants(state, epoch, last.header.logical_time);
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        for (auto& record : eligible)
            record.weight = 1;
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
        if (!valid_reserve_committee_size(next, start.stake))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        const auto limited = reserve_rotation_applies(start.stake, epoch);
        if (limited) {
            auto choices = reserve_candidates(std::move(eligible), next, state, epoch, last.header.logical_time);
            if (choices.planned.has_value()) {
                auto planned = build(std::move(choices.planned.value()));
                if (valid(planned))
                    return SafeEpochRotation { .validators = std::move(planned) };
            }
            eligible = std::move(choices.stable);
        }
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        // Fill vacancies before shrinking an otherwise viable committee for voluntary exits.
        // Below the minimum the full carry checks still apply.
        const auto target = limited ? std::min(next.validators.size(), MaximumReserveRotationCommittee)
                                    : next.validators.size();
        if (eligible.size() >= MinimumTwoFaultCommittee && eligible.size() < target) {
            for (const auto& member : next.validators) {
                const auto entry = state.stakes.find(member.actor_id.to_string());
                if (entry == state.stakes.end() || !entry->second.exit_requested
                    || validator_binding_payload(entry->second.record) != validator_binding_payload(member))
                    continue;
                if (qualifying_weight(state, entry->second, epoch, last.header.logical_time) == 0)
                    continue;
                eligible.push_back(member);
                if (eligible.size() == target)
                    break;
            }
        }
#endif
        auto candidate = build(std::move(eligible));
        if (valid(candidate))
            return SafeEpochRotation { .validators = std::move(candidate) };

        // Missing checks, activity, or voluntary exits may leave too few candidates. An exit request
        // keeps its stake locked for the carry. A penalty revokes eligibility even for the carry.
        std::vector<ValidatorRecord> retained;
        retained.reserve(next.validators.size());
        for (auto record : next.validators) {
            const auto entry = state.stakes.find(record.actor_id.to_string());
            if (entry == state.stakes.end()
                || validator_binding_payload(entry->second.record) != validator_binding_payload(record))
                continue;
            const auto coins = active_stake_coins(state, entry->second);
            if (coins == 0)
                continue;
    #ifndef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
            const auto factor = epoch <= state.stake.bootstrap_epochs ? 1 : state.stake.storage_factor;
            const auto stake_bound = static_cast<UInt128>(coins) * factor;
            record.weight          = static_cast<std::uint64_t>(std::min<UInt128>(record.weight, stake_bound));
    #endif
            retained.push_back(std::move(record));
        }
    #if defined(EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION)
        if (retained.size() != next.validators.size())
            return std::unexpected(ConsensusError::InvalidValidatorSet);
    #elif defined(EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION)
        if (limited) {
            rotate_by_epoch(retained, epoch);
            auto active = retained;
            std::erase_if(active, [&](const ValidatorRecord& record) {
                return !stake_active(state, state.stakes.at(record.actor_id.to_string()), last.header.logical_time);
            });
            if (candidate.validators.size() < 4) {
                auto mixed = candidate.validators;
                for (const auto& record : active) {
                    if (mixed.size() == MaximumReserveRotationCommittee)
                        break;
                    const auto duplicate = std::ranges::find(mixed, record.validator_id, &ValidatorRecord::validator_id);
                    if (duplicate == mixed.end())
                        mixed.push_back(record);
                }
                auto supplemented = build(std::move(mixed));
                if (valid(supplemented))
                    return SafeEpochRotation { .validators = std::move(supplemented), .carried = true };
            }
            if (active.size() > MaximumReserveRotationCommittee)
                active.resize(MaximumReserveRotationCommittee);
            auto available = build(std::move(active));
            if (valid(available))
                return SafeEpochRotation { .validators = std::move(available), .carried = true };
            if (retained.size() > MaximumReserveRotationCommittee)
                retained.resize(MaximumReserveRotationCommittee);
        }
    #endif
        auto carried = build(std::move(retained));
        if (!valid(carried))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        return SafeEpochRotation { .validators = std::move(carried), .carried = true };
    }
#endif

    std::expected<ValidatorSet, ConsensusError> derive_next_participants(const StartDocumentV1& start,
                                                                         const ValidatorSet&    current,
                                                                         const ValidatorSet&    next,
                                                                         const Proposal&        last,
                                                                         const MiningState&     state) {
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        auto rotation = derive_safe_epoch_rotation(start, current, next, last, state);
        if (!rotation.has_value())
            return std::unexpected(rotation.error());
        return std::move(rotation.value().validators);
#else
        if (next.epoch == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        // When the stake state gives nobody, the participants stay, so that the network does not stop
        auto participants = stake_participants(state, next.epoch + 1, last.header.logical_time);
        if (participants.empty())
            participants = next.validators;
        auto set          = make_validator_set(start.network_id,
                                      next.epoch + 1,
                                      std::move(participants),
                                      next_seed(hash_start_document(start), next, last),
                                      start.sortition,
                                      start.stake.epoch_duration_ms);
        set.rules_version = std::max(next.rules_version, next_rules_version(state, current));
        return set;
#endif
    }

    std::string stake_release_identity(const ActorId& network, const SectionId& section) {
        const auto value = section.to_int();
        if (network.is_zero() || !value.has_value() || value.value() < 0)
            return { };
        return Utils::calculate_hash("EXC_STAKE_RELEASE_V1:" + network.to_string() + ":"
                                     + std::to_string(value.value()));
    }

    std::expected<Transaction, ConsensusError> make_stake_release_transaction(const ActorId&       network,
                                                                              std::uint64_t        section,
                                                                              const StakeReleases& releases) {
        const auto bytes = MessagePack::serialize(releases);
        if (network.is_zero() || releases.empty() || bytes.size() > MaximumReleaseBytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        Transaction transaction;
        transaction.set_type(TransactionType::StakeRelease);
        transaction.set_receiver(network);
        transaction.set_section(SectionId(section));
        transaction.set_meta(Utils::to_base64(bytes));
        transaction.update_hash();
        return transaction;
    }

    std::expected<StakeReleases, ConsensusError> decode_stake_release_transaction(const Transaction& transaction) {
        if (transaction.type() != TransactionType::StakeRelease || !transaction.sender().is_zero()
            || transaction.receiver().is_zero() || !transaction.token().is_zero() || transaction.amount() != 0
            || transaction.timestamp() != 0 || !transaction.prev_hashs().empty()
            || transaction.consensus_intent().has_value() || !Utils::is_container_empty(transaction.signature())
            || !transaction.meta().has_value()
            || transaction.meta().value().size() > 4 * ((MaximumReleaseBytes + 2) / 3)
            || transaction.hash() != stake_release_identity(transaction.receiver(), transaction.section()))
            return std::unexpected(ConsensusError::InvalidIntent);
        const auto bytes = Utils::from_base64(transaction.meta().value());
        if (!bytes.has_value()
            || !MessagePack::has_bounded_structure(bytes.value(), 65536, MaximumCommitteeSize * 4, 4))
            return std::unexpected(ConsensusError::DataTooLarge);
        const auto releases = MessagePack::deserialize<StakeReleases>(bytes.value());
        if (!releases.has_value() || releases.value().empty()
            || MessagePack::serialize(releases.value()) != bytes.value()
            || !std::ranges::all_of(releases.value(), [](const auto& item) {
                   return item.second != 0 && ActorId::create(item.first).has_value();
               }))
            return std::unexpected(ConsensusError::InvalidProof);
        return releases.value();
    }

    std::expected<std::map<ActorId, BigNumberFloat>, ConsensusError> stake_release_deltas(
        const Transaction& transaction) {
        const auto releases = decode_stake_release_transaction(transaction);
        if (!releases.has_value())
            return std::unexpected(releases.error());
        std::map<ActorId, BigNumberFloat> deltas;
        for (const auto& [actor, units] : releases.value()) {
            const auto id = ActorId::create(actor);
            const auto amount =
                BigNumberFloat::create(fmt::format("{}.{:08}", units / NativeCoinUnits, units % NativeCoinUnits));
            if (!id.has_value() || id.value().is_zero() || !amount.has_value())
                return std::unexpected(ConsensusError::InvalidIntent);
            deltas.emplace(id.value(), amount.value());
        }
        return deltas;
    }
} // namespace ExtraChain::Consensus
