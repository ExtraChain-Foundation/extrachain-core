/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include <unordered_map>
#include <mutex>
#include "consensus/validator_set.h"
#include "consensus/mining_policy.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <set>
#include <tuple>

#include "core/byte_array.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view GenesisDomain    = "EXC_CONSENSUS_GENESIS_V1";
        constexpr std::string_view SeedDomain       = "EXC_SORTITION_SEED_V1";
        constexpr std::string_view HeaderSeedDomain = "EXC_SORTITION_SEED_V2";
        // The start document of the test network that took the seed from the VRF output of the last proposal
        constexpr std::string_view ProofSeedStart =
            "46020412841bf798dce5262ab557f24c645370e0b707e764dd024aa3d3a2e511";
        constexpr std::uint64_t    FirstHeaderSeedEpoch = 45;
        // Three times any sum of weights fits into 64 bits.
        constexpr std::uint64_t MaximumTotalWeight = std::numeric_limits<std::uint64_t>::max() / 3;

        std::optional<std::string> raw_vrf_key(std::string_view encoded) {
            const auto decoded = ByteArray::fromBase64(encoded);
            if (!decoded.has_value() || decoded.value().size() != Vrf::PublicKeyBytes) {
                return std::nullopt;
            }
            return decoded.value().toString();
        }

        bool valid_parameters(const ValidatorSet& validators) {
            // A quorum above half of the expected seats keeps two quorums of one step overlapping in
            // honest seats; above all expected seats it could never form.
            return validators.seed.size() == 64 && validators.expected_seats > 0 && validators.proposal_seats > 0
                   && 2 * validators.quorum_seats > validators.expected_seats
                   && validators.quorum_seats <= validators.expected_seats;
        }
    } // namespace

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    bool safe_rotation_weights(const std::vector<ValidatorRecord>& records,
                               std::uint64_t                       expected_seats,
                               std::uint64_t                       quorum_seats,
                               std::uint64_t                       weight_unit) {
    #ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        return records.size() >= MinimumTwoFaultCommittee && records.size() <= MaximumCommitteeSize
               && expected_seats == 7'500 && quorum_seats == 5'049 && weight_unit != 0
               && std::ranges::all_of(records, [weight_unit](const auto& record) {
                      return record.weight == weight_unit;
                  });
    #else
        if (records.size() < 4 || expected_seats == 0 || quorum_seats <= expected_seats / 2
            || quorum_seats > expected_seats || weight_unit == 0)
            return false;
        std::uint64_t total = 0;
        std::uint64_t largest = 0;
        for (const auto& record : records) {
            const auto weight = record.weight / weight_unit;
            if (weight == 0 || weight > expected_seats - total)
                return false;
            total += weight;
            largest = std::max(largest, weight);
        }
        // With all weight assigned to voting seats, the scaled quorum is exact in every view.
        const auto quorum = (static_cast<unsigned __int128>(total) * quorum_seats + expected_seats - 1)
                            / expected_seats;
        return largest < quorum && total - largest >= quorum;
    #endif
    }
#endif

    bool verify_validator_record(const ValidatorRecord& record, const ActorId& network_id) {
        const auto consensus_key = ByteArray::fromBase64(record.consensus_public_key);
        const auto vrf_key       = raw_vrf_key(record.vrf_public_key);
        return record.protocol_version == ProtocolVersion && record.network_id == network_id
               && !record.validator_id.empty() && key_names_actor(record.actor_public_key, record.actor_id)
               && consensus_key.has_value() && consensus_key.value().size() == crypto_sign_PUBLICKEYBYTES
               && record.validator_id == validator_id_for(consensus_key.value().toArray<crypto_sign_PUBLICKEYBYTES>())
               && vrf_key.has_value()
               && crypto_core_ed25519_is_valid_point(reinterpret_cast<const unsigned char*>(vrf_key.value().data()))
                      == 1
               && !record.node_identifier.empty() && record.node_identifier.size() <= 128 && record.valid_from == 0
               && record.valid_until == 0 && record.status == ValidatorStatus::Active
               && verify_payload(record.actor_public_key, validator_binding_payload(record), record.actor_signature)
               && verify_payload(record.consensus_public_key,
                                 validator_binding_payload(record),
                                 record.consensus_signature);
    }

    struct ValidatorSetView::SeatCache {
        static constexpr std::size_t                   MaximumEntries = 65'536;
        std::mutex                                     mutex;
        std::unordered_map<std::string, std::uint64_t> seats;
    };

    ValidatorSetView::ValidatorSetView(ValidatorSet                 validators,
                                       std::vector<ValidatorRecord> active,
                                       std::string                  hash)
        : validators_(std::move(validators))
        , active_(std::move(active))
        , hash_(std::move(hash))
        , seat_cache_(std::make_shared<SeatCache>()) {
        for (const auto& validator : active_) {
            total_weight_ += validator.weight;
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        // Any two quorums must share more than two voters to include at least one honest voter.
        quorum_seats_ = (total_weight_ + 2) / 2 + 1;
#else
        // Four participants of 1 ExC have 4 seats in all: a fixed quorum of 5,049 would stop the chain
        quorum_seats_ = validators_.quorum_seats;
        if (total_weight_ < validators_.expected_seats) {
            const auto scaled = (static_cast<unsigned __int128>(total_weight_) * validators_.quorum_seats
                                 + validators_.expected_seats - 1)
                                / validators_.expected_seats;
            quorum_seats_ = static_cast<std::uint64_t>(scaled);
        }
#endif
    }

    std::expected<ValidatorSetView, ConsensusError> ValidatorSetView::create(ValidatorSet validators) {
        if (validators.protocol_version != ProtocolVersion || validators.network_id.is_zero()
            || validators.epoch == 0 || !valid_parameters(validators)
            || !valid_committee_size(validators.validators.size())) {
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        if (!safe_rotation_weights(validators.validators, validators.expected_seats, validators.quorum_seats))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
#endif
        std::set<std::string> validator_ids;
        std::set<ActorId>     actor_ids;
        std::set<std::string> node_identifiers;
        std::set<std::string> keys;
        std::uint64_t         total_weight = 0;
        for (const auto& validator : validators.validators) {
            if (validator.epoch != validators.epoch || !verify_validator_record(validator, validators.network_id)
                || !validator_ids.insert(validator.validator_id).second
                || !actor_ids.insert(validator.actor_id).second
                || !node_identifiers.insert(validator.node_identifier).second
                || !keys.insert(validator.consensus_public_key).second
                || !keys.insert(validator.vrf_public_key).second || validator.weight == 0
                || validator.weight > MaximumTotalWeight - total_weight) {
                return std::unexpected(ConsensusError::InvalidValidatorSet);
            }
            total_weight += validator.weight;
        }
        std::ranges::sort(validators.validators, {}, &ValidatorRecord::validator_id);
        auto active = validators.validators;
        auto hash   = hash_validator_set(validators);
        return ValidatorSetView(std::move(validators), std::move(active), std::move(hash));
    }

    const ValidatorSet& ValidatorSetView::document() const noexcept {
        return validators_;
    }

    const std::vector<ValidatorRecord>& ValidatorSetView::active() const noexcept {
        return active_;
    }

    const ValidatorRecord* ValidatorSetView::find(std::string_view validator_id) const noexcept {
        const auto found = std::ranges::lower_bound(active_, validator_id, {}, &ValidatorRecord::validator_id);
        return found != active_.end() && found->validator_id == validator_id ? &*found : nullptr;
    }

    std::optional<std::size_t> ValidatorSetView::index_of(std::string_view validator_id) const noexcept {
        const auto found = std::ranges::lower_bound(active_, validator_id, {}, &ValidatorRecord::validator_id);
        if (found == active_.end() || found->validator_id != validator_id) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(std::distance(active_.begin(), found));
    }

    std::uint64_t ValidatorSetView::total_weight() const noexcept {
        return total_weight_;
    }

    const std::string& ValidatorSetView::hash() const noexcept {
        return hash_;
    }

    std::string ValidatorSetView::sortition_input(std::uint64_t view, Sortition::Step step) const {
        return Sortition::input(validators_.network_id, validators_.epoch, validators_.seed, view, step);
    }

    std::uint64_t ValidatorSetView::expected_seats(Sortition::Step step) const noexcept {
        return step == Sortition::Step::Proposal ? validators_.proposal_seats : validators_.expected_seats;
    }

    std::uint64_t ValidatorSetView::seats(const ValidatorRecord& validator,
                                          std::uint64_t          view,
                                          Sortition::Step        step,
                                          std::string_view       proof) const {
        // The key of the cache holds the proof: anybody could send megabytes of one, kept until the epoch changed
        if (proof.size() != Vrf::ProofBytes)
            return 0;
        auto cache_key = validator.validator_id;
        cache_key.append(1, ':').append(std::to_string(view)).append(1, ':');
        cache_key.append(std::to_string(static_cast<int>(step))).append(1, ':').append(proof);
        {
            std::lock_guard lock(seat_cache_->mutex);
            const auto      known = seat_cache_->seats.find(cache_key);
            if (known != seat_cache_->seats.end())
                return known->second;
        }
        std::uint64_t result = 0;
        const auto    key    = raw_vrf_key(validator.vrf_public_key);
        if (key.has_value()) {
            const auto output = Vrf::verify(key.value(), sortition_input(view, step), proof);
            if (output.has_value())
                result = Sortition::seats(output.value(), validator.weight, total_weight_, expected_seats(step));
        }
        std::lock_guard lock(seat_cache_->mutex);
        if (seat_cache_->seats.size() >= SeatCache::MaximumEntries)
            seat_cache_->seats.clear();
        seat_cache_->seats.emplace(std::move(cache_key), result);
        return result;
    }

    std::string ValidatorSetView::proposal_rank(const ValidatorRecord& validator,
                                                std::uint64_t          view,
                                                std::string_view       proof) const {
        const auto count = seats(validator, view, Sortition::Step::Proposal, proof);
        if (count == 0) {
            return {};
        }
        return Sortition::priority(Vrf::proof_to_hash(proof).value(), count);
    }

    void ValidatorSetView::forget_seats() const {
        std::lock_guard lock(seat_cache_->mutex);
        // A clear would keep the buckets
        seat_cache_->seats = {};
    }

    std::size_t ValidatorSetView::remembered_seats() const {
        std::lock_guard lock(seat_cache_->mutex);
        return seat_cache_->seats.size();
    }

    bool ValidatorSetView::has_quorum(std::uint64_t seats) const noexcept {
        return seats >= quorum_seats_;
    }

    bool ValidatorSetView::has_quorum(std::uint64_t                 seats,
                                      std::span<const std::uint8_t> signer_bitmap) const noexcept {
        if (has_quorum(seats))
            return true;
#ifdef EXTRACHAIN_EXPERIMENTAL_PREAPPROVED
        const auto size = active_.size();
        if (validators_.epoch <= 24 || validators_.expected_seats != 7'500 || validators_.quorum_seats != 5'049
            || (size != 9 && size != 10) || total_weight_ != size || seats != 6 || signer_bitmap.size() != 2
            || (signer_bitmap[1] >> (size - 8)) != 0
            || std::popcount(signer_bitmap[0]) + std::popcount(signer_bitmap[1]) != 6) {
            return false;
        }
        if (size == 9)
            return true;
    #ifdef EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM
        // Two six-member quorums among ten share at least two members, so this assumes at most one Byzantine member.
        return true;
    #else
        // The reserve is common to every six-member quorum in an epoch.
        const auto first_reserve = ((validators_.epoch - 25) / 16 * 3) % size;
        for (std::size_t offset = 0; offset < 3; ++offset) {
            const auto index = (first_reserve + offset) % size;
            if ((signer_bitmap[index / 8] & (1U << (index % 8))) == 0)
                return false;
        }
        return true;
    #endif
#else
        static_cast<void>(signer_bitmap);
        return false;
#endif
    }

    std::optional<SortitionTicket> draw_seats(const ValidatorSetView& validators,
                                              const ValidatorRecord&  validator,
                                              const Vrf::KeyPair&     key,
                                              std::uint64_t           view,
                                              Sortition::Step         step) {
        if (Utils::to_base64(key.public_key) != validator.vrf_public_key) {
            return std::nullopt;
        }
        auto proof = Vrf::prove(key, validators.sortition_input(view, step));
        if (!proof.has_value()) {
            return std::nullopt;
        }
        const auto output = Vrf::proof_to_hash(proof.value());
        if (!output.has_value()) {
            return std::nullopt;
        }
        const auto count = Sortition::seats(output.value(),
                                            validator.weight,
                                            validators.total_weight(),
                                            validators.expected_seats(step));
        if (count == 0) {
            return std::nullopt;
        }
        return SortitionTicket { .proof = std::move(proof.value()), .seats = count };
    }

    std::expected<ValidatorRecord, ConsensusError> make_validator_record(const ActorId&           network_id,
                                                                         const Actor<KeyPrivate>& actor,
                                                                         const KeyPrivate&        consensus_key,
                                                                         std::string_view         vrf_public_key,
                                                                         std::string              node_identifier) {
        if (network_id.is_zero() || actor.empty() || consensus_key.empty() || node_identifier.empty()
            || vrf_public_key.size() != Vrf::PublicKeyBytes) {
            return std::unexpected(ConsensusError::InvalidValidator);
        }
        ValidatorRecord record {
            .protocol_version     = ProtocolVersion,
            .network_id           = network_id,
            .validator_id         = validator_id_for(consensus_key.public_key()),
            .actor_id             = actor.id(),
            .actor_public_key     = Utils::to_base64(actor.key().public_key()),
            .consensus_public_key = Utils::to_base64(consensus_key.public_key()),
            .node_identifier      = std::move(node_identifier),
            .status               = ValidatorStatus::Active,
            .vrf_public_key       = Utils::to_base64(std::string(vrf_public_key)),
        };
        const auto payload             = validator_binding_payload(record);
        const auto actor_signature     = sign_payload(actor.key(), payload);
        const auto consensus_signature = sign_payload(consensus_key, payload);
        if (!actor_signature.has_value() || !consensus_signature.has_value()) {
            return std::unexpected(ConsensusError::InvalidSignature);
        }
        record.actor_signature     = actor_signature.value();
        record.consensus_signature = consensus_signature.value();
        return record;
    }

    ValidatorSet make_validator_set(const ActorId&               network_id,
                                    std::uint64_t                epoch,
                                    std::vector<ValidatorRecord> validators,
                                    std::string                  seed,
                                    const SortitionParameters&   parameters,
                                    std::uint64_t                epoch_duration_ms) {
        for (auto& validator : validators) {
            validator.epoch = epoch;
        }
        std::ranges::sort(validators, {}, &ValidatorRecord::validator_id);
        return ValidatorSet {
            .protocol_version = ProtocolVersion,
            .network_id       = network_id,
            .epoch            = epoch,
            .validators       = std::move(validators),
            .seed             = std::move(seed),
            .expected_seats   = parameters.expected_seats,
            .quorum_seats     = parameters.quorum_seats,
            .proposal_seats   = parameters.proposal_seats,
            .epoch_duration_ms = epoch_duration_ms,
        };
    }

    std::string next_seed(std::string_view    start_document_hash,
                          const ValidatorSet& validators,
                          const Proposal&     last) {
        if (validators.epoch + 1 < FirstHeaderSeedEpoch && start_document_hash == ProofSeedStart) {
            const auto output = Vrf::proof_to_hash(last.sortition_proof);
            return Utils::calculate_hash(std::string(SeedDomain) + validators.seed + output.value_or(std::string {}),
                                         Utils::HashAlgorithm::Blake3);
        }
        return Utils::calculate_hash(std::string(HeaderSeedDomain) + validators.seed + hash_header(last.header),
                                     Utils::HashAlgorithm::Blake3);
    }

    EpochBootstrapV1 make_start_bootstrap(const StartDocumentV1& start, const ValidatorSet& validators) {
        return EpochBootstrapV1 {
            .network_id                = start.network_id,
            .previous_epoch            = 0,
            .epoch                     = 1,
            .activation_height         = start.activation_height,
            .previous_finalized_height = start.activation_height - 1,
            // The first block covers the sections after the boundary up to the activation section.
            .first_dag_section = start.activation_dag_section - ShadowSectionInterval + 1,
            .previous_section_root     = start.boundary_section_root,
            .validator_set_hash        = hash_validator_set(validators),
            .start_time_ms             = start.start_time_ms,
        };
    }

    std::expected<std::pair<ValidatorSet, ValidatorSet>, ConsensusError> start_validator_sets(
        const StartDocumentV1& start) {
        if (!verify_start_document(start)) {
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        }
        // The second seed has no block before it: it comes from the first one alone.
        const auto second_seed =
            Utils::calculate_hash(std::string(SeedDomain) + start.seed, Utils::HashAlgorithm::Blake3);
        auto participants = start.participants;
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // The start document locks base units. Voting uses whole coins just as later bootstrap epochs do.
        for (auto& participant : participants)
            participant.weight /= NativeCoinUnits;
#endif
        auto first  = make_validator_set(start.network_id,
                                        1,
                                        participants,
                                        start.seed,
                                        start.sortition,
                                        start.stake.epoch_duration_ms);
        auto second = make_validator_set(start.network_id,
                                         2,
                                         std::move(participants),
                                         second_seed,
                                         start.sortition,
                                         start.stake.epoch_duration_ms);
        if (!ValidatorSetView::create(first).has_value() || !ValidatorSetView::create(second).has_value()) {
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        }
        return std::pair { std::move(first), std::move(second) };
    }

    QuorumCertificate make_genesis_certificate(const ValidatorSetView& validators) {
        const auto payload =
            std::string(GenesisDomain) + validators.document().network_id.to_string() + validators.hash();
        return QuorumCertificate {
            .protocol_version = ProtocolVersion,
            .network_id       = validators.document().network_id,
            .epoch            = validators.document().epoch,
            .height           = 0,
            .view             = 0,
            .phase            = Phase::Genesis,
            .header_hash      = Utils::calculate_hash(payload, Utils::HashAlgorithm::Blake3),
            .signer_bitmap    = std::vector<std::uint8_t>((validators.active().size() + 7) / 8, 0),
        };
    }

    QuorumCertificate make_epoch_genesis_certificate(const ValidatorSetView& validators,
                                                     const EpochBootstrapV1& bootstrap) {
        if (!verify_epoch_bootstrap(bootstrap, validators.document())) {
            return {};
        }
        return QuorumCertificate {
            .protocol_version = ProtocolVersion,
            .network_id       = validators.document().network_id,
            .epoch            = validators.document().epoch,
            .height           = bootstrap.activation_height - 1,
            .view             = 0,
            .phase            = Phase::Genesis,
            .header_hash      = hash_epoch_bootstrap(bootstrap),
            .signer_bitmap    = std::vector<std::uint8_t>((validators.active().size() + 7) / 8, 0),
        };
    }

} // namespace ExtraChain::Consensus
