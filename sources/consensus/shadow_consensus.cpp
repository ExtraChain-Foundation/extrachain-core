/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/shadow_consensus.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>

#include <fmt/format.h>

#include "consensus/builtin_start_documents.h"
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    #include "consensus/mining_state.h"
    #include "consensus/stake_state.h"
#endif
#include "consensus/proof_history.h"
#include "consensus/safety_store.h"
#include "consensus/state_checkpoint.h"
#include "consensus/voting_guard.h"
#include "consensus/voting_rules.h"
#include "utils/exc_logs.h"
#include "utils/exc_utils_base64.h"
#include "utils/file_io.h"
#include "utils/hash.h"
#include "utils/msgpack_limits.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view IdentityFile      = "identity.msgpack";
        constexpr std::string_view StartDocumentFile = "start.msgpack";
        constexpr std::size_t      MaximumStartDocumentBytes   = 24 * 1024 * 1024;
        constexpr std::size_t      MaximumStartDocumentObjects = 128 * 1024;
        constexpr std::string_view EpochHistoryFile  = "epoch-history.msgpack";
        // The hash of the epoch history this node checked or wrote: each start checked again the proof of every
        // epoch end, 4.7 s of a phone at epoch 97 and an epoch more each hour
        constexpr std::string_view CheckedHistoryFile = "epoch-history.checked";
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // The epoch history whose rotations this node derived from its own states. A participant signs it with its
        // own key: a folder copied from somebody else says nothing about that history
        constexpr std::string_view DerivedRotationsFile   = "epoch-rotations.checked";
        constexpr std::string_view DerivedRotationsDomain = "extrachain-rotations-derived:";
#endif

        template <typename T>
        std::expected<T, ConsensusError> read_document(const std::filesystem::path& path) {
            const auto data = FileIo::read_all(path);
            if (!data.has_value()) {
                return std::unexpected(ConsensusError::StorageUnavailable);
            }
            const auto value = MessagePack::deserialize<T>(data.value());
            if (!value.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return value.value();
        }

        template <typename T>
        std::expected<void, ConsensusError> write_document(const std::filesystem::path& path, const T& value) {
            const auto result = FileIo::write_atomic(path, MessagePack::serialize(value));
            if (!result.has_value()) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
            return {};
        }

        constexpr std::string_view StagedHistoryFile = "state-start-history.part";
        constexpr std::string_view StateStartFile    = "state-start.time";
        constexpr std::string_view LiveMark          = " live";

        // The time up to which this participant does not know its votes, and whether the node followed the live network
        // since. A file that cannot be read keeps the participant silent
        struct StateStartMark {
            std::uint64_t time = 0;
            bool          live = false;
        };

        std::optional<StateStartMark> read_state_start(const std::filesystem::path& directory) {
            std::error_code error;
            if (!std::filesystem::exists(directory / StateStartFile, error) && !error)
                return std::nullopt;
            const auto text = FileIo::read_all(directory / StateStartFile);
            if (!text.has_value())
                return StateStartMark { UINT64_MAX, false };
            std::string_view view(text.value());
            const bool       live = view.ends_with(LiveMark);
            if (live)
                view.remove_suffix(LiveMark.size());
            std::uint64_t value  = 0;
            const auto    parsed = std::from_chars(view.data(), view.data() + view.size(), value);
            if (parsed.ec != std::errc {} || parsed.ptr != view.data() + view.size())
                return StateStartMark { UINT64_MAX, false };
            return StateStartMark { value, live };
        }

        bool write_state_start(const std::filesystem::path& directory, const StateStartMark& mark) {
            return FileIo::write_atomic(directory / StateStartFile,
                                        std::to_string(mark.time) + std::string(mark.live ? LiveMark : ""))
                .has_value();
        }

        // What a participant signed before a state start is not known here
        bool may_have_voted(const std::filesystem::path& directory, const EpochBootstrapV1& epoch) {
            const auto mark = read_state_start(directory);
            return mark.has_value() && epoch.start_time_ms <= mark.value().time;
        }

        // The mark follows the file: a stop between them leaves a mark of the old history, and the next start
        // checks the whole new one
        void mark_checked(const std::filesystem::path& directory, const EpochHistory& history) {
            static_cast<void>(FileIo::write_atomic(directory / CheckedHistoryFile, history.hash()));
        }

        std::filesystem::path epoch_safety_path(const std::filesystem::path& directory, std::uint64_t epoch) {
            return directory / fmt::format("safety-epoch-{}.sqlite", epoch);
        }

        bool valid_identity(const IdentityDocument& identity) {
            return identity.protocol_version == ProtocolVersion && !identity.key.empty()
                   && identity.validator_id == validator_id_for(identity.key.public_key())
                   && Vrf::key_from_seed(identity.vrf_seed).has_value();
        }

        std::expected<std::optional<IdentityDocument>, ConsensusError> read_identity(
            const std::filesystem::path& directory) {
            const auto path = directory / IdentityFile;
            if (!std::filesystem::exists(path)) {
                return std::optional<IdentityDocument> {};
            }
#ifndef _WIN32
            std::error_code permission_error;
            const auto      permissions = std::filesystem::status(path, permission_error).permissions();
            constexpr auto  public_permissions =
                std::filesystem::perms::group_all | std::filesystem::perms::others_all;
            if (permission_error || (permissions & public_permissions) != std::filesystem::perms::none) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
#endif
            const auto document = read_document<IdentityDocument>(path);
            if (!document.has_value() || !valid_identity(document.value())) {
                return std::unexpected(ConsensusError::InvalidValidator);
            }
            return std::optional<IdentityDocument>(document.value());
        }

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        bool checked_derivation(const std::filesystem::path& directory,
                                const std::optional<IdentityDocument>& identity,
                                const std::string& history_hash) {
            const auto mark = FileIo::read_all(directory / DerivedRotationsFile);
            return mark.has_value()
                   && (identity.has_value()
                           ? verify_payload(Utils::to_base64(identity.value().key.public_key()),
                                            std::string(DerivedRotationsDomain) + history_hash,
                                            mark.value())
                           : mark.value() == history_hash);
        }

        std::optional<std::string> derived_mark(const std::optional<IdentityDocument>& identity,
                                                const std::string&                     history_hash) {
            if (!identity.has_value())
                return history_hash;
            const auto signature =
                sign_payload(identity.value().key, std::string(DerivedRotationsDomain) + history_hash);
            return signature.has_value() ? std::optional(signature.value()) : std::nullopt;
        }
#endif

        // The identity is a participant of the epoch only when the epoch's set contains its record.
        std::optional<ValidatorIdentity> epoch_identity(const std::optional<IdentityDocument>& identity,
                                                        const ValidatorSetView&                validators) {
            if (!identity.has_value() || validators.find(identity.value().validator_id) == nullptr) {
                return std::nullopt;
            }
            return ValidatorIdentity {
                .validator_id = identity.value().validator_id,
                .key          = identity.value().key,
                .vrf          = Vrf::key_from_seed(identity.value().vrf_seed).value(),
            };
        }

        constexpr std::string_view StartHashFile = "start-document.hash";

        std::expected<std::string, ConsensusError> read_bounded_file(const std::filesystem::path& path,
                                                                     std::size_t                  maximum_bytes) {
            std::ifstream input(path, std::ios::binary | std::ios::ate);
            if (!input)
                return std::unexpected(ConsensusError::StorageUnavailable);
            const auto size = input.tellg();
            if (size < 0)
                return std::unexpected(ConsensusError::StorageFailure);
            if (size > static_cast<std::streamoff>(maximum_bytes))
                return std::unexpected(ConsensusError::DataTooLarge);
            std::string bytes(static_cast<std::size_t>(size), '\0');
            input.seekg(0);
            if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))
                || input.peek() != std::char_traits<char>::eof() || input.bad())
                return std::unexpected(ConsensusError::StorageFailure);
            return bytes;
        }

        std::expected<StartDocumentV1, ConsensusError> read_pinned_start(const std::filesystem::path& directory,
                                                                         const ActorId&               network_id) {
            const auto bytes = read_bounded_file(directory / StartDocumentFile, MaximumStartDocumentBytes);
            if (!bytes.has_value())
                return std::unexpected(bytes.error());
            return verify_pinned_start(bytes.value(), network_id);
        }

        std::expected<bool, ConsensusError> pinned_profile_marker(const std::filesystem::path& directory) {
            const auto      marker = directory / StartHashFile;
            std::error_code error;
            const auto      exists = std::filesystem::exists(marker, error);
            if (error)
                return std::unexpected(ConsensusError::StorageFailure);
            if (!exists)
                return false;
            const auto stored = read_bounded_file(marker, pinned_start_hash().size());
            if (!stored.has_value() || stored.value() != pinned_start_hash())
                return std::unexpected(ConsensusError::InvalidEpoch);
            return true;
        }

        // The hash of the start document that the epoch history of the folder begins with
        std::optional<std::string> history_start(const std::filesystem::path& directory,
                                                 const StartDocumentV1&       start,
                                                 const std::string&           start_hash) {
            if (!std::filesystem::exists(directory / EpochHistoryFile))
                return std::nullopt;
            const auto first = EpochHistory::first_of(directory / EpochHistoryFile);
            const auto sets  = start_validator_sets(start);
            if (first.has_value() && sets.has_value()
                && hash_validator_set(first.value().validators) == hash_validator_set(sets.value().first))
                return start_hash;
            return std::string("unknown");
        }

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // Never retire a local voting history just because a binary carries another start for the same ID.
        bool matches_local_start(const std::filesystem::path&      directory,
                                 const StartDocumentV1&            start,
                                 const std::optional<std::string>& history,
                                 const std::string&                hash) {
            const auto      marker = directory / StartHashFile;
            const auto      stored = FileIo::read_all(marker);
            std::error_code error;
            if (!stored.has_value() && (std::filesystem::exists(marker, error) || error))
                return false;
            if (stored.has_value() && stored.value().empty())
                return false;
            if (stored.has_value() && stored.value() == hash)
                return !history.has_value() || history.value() == hash;
            if (history.has_value() && history.value() == hash)
                return !stored.has_value();
            const auto final_path = directory / FinalStateFile;
            if (!stored.has_value() && !history.has_value() && !std::filesystem::exists(final_path, error)
                && !error)
                return true;
            if (!start.continuation.has_value())
                return false;
            const auto& carried = start.continuation.value();
            const auto  local   = read_document<ContinuationV1>(final_path);
            return local.has_value()
                   && (!stored.has_value() || stored.value() == carried.previous_start_document_hash)
                   && local->previous_start_document_hash == carried.previous_start_document_hash
                   && local->previous_final_header_hash == carried.previous_final_header_hash
                   && local.value().state == carried.state && local.value().nonces == carried.nonces;
        }
#endif

        std::string previous_start_hash(const StartDocumentV1& start) {
            return start.continuation.has_value() ? start.continuation.value().previous_start_document_hash
                                                  : std::string();
        }

        // A new start document of the same network (a continuation after a stop) starts a new chain: the
        // files of the old chain have the same names, and the start stops on them. They go into a folder
        // beside them; the keys of the participant stay, because its stake record names them. A folder
        // without the hash file names its chain by its epoch history, or has no chain yet.
        bool set_aside_old_chain(const std::filesystem::path& directory,
                                 const StartDocumentV1&       start,
                                 std::optional<std::string>   known,
                                 const std::string&           start_hash) {
            std::error_code error;
            const auto      marker = directory / StartHashFile;
            // The epoch history names its chain better than the hash file: a build that wrote the file over
            // an old chain left a hash of the new document beside the old history
            if (!known.has_value())
                if (const auto stored = FileIo::read_all(marker); stored.has_value())
                    known = stored.value();
            if (known.has_value() && known.value() == start_hash)
                return true;
            if (known.has_value() && !known.value().empty()) {
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
                const auto aside =
                    directory / fmt::format("set-aside-start-{}-{}", known.value().substr(0, 16), now);
                if (!std::filesystem::create_directories(aside, error)) {
                    eWarning("[Shadow] The files of the old chain cannot be set aside: {}", error.message());
                    return false;
                }
                for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
                    const auto name = entry.path().filename().string();
                    // The validator votes on in the new chain, and its record says that this folder is the latest
                    if (!entry.is_regular_file(error) || name == IdentityFile || name == StartDocumentFile
                        || VotingGuard::is_local_record(name))
                        continue;
                    std::filesystem::rename(entry.path(), aside / entry.path().filename(), error);
                    if (error) {
                        eWarning("[Shadow] {} was not set aside: {}", name, error.message());
                        return false;
                    }
                }
                if (error)
                    return false;
                eWarning("[Shadow] A new start document of this network: the files of the old chain are in {}",
                         aside.string());
            }
            std::filesystem::create_directories(directory, error);
            if (error || !FileIo::write_atomic(marker, start_hash).has_value()) {
                eWarning("[Shadow] {} was not written", marker.string());
                return false;
            }
            return true;
        }

        // An update in place leaves the files of protocol 8 in the folder. They have the same names as the
        // files of this protocol, and the start stops on them (InvalidValidatorSet, InvalidValidator). Files
        // of another protocol or network go into a folder beside them; nothing is deleted. Files of this
        // network stay: the safety state keeps a validator from signing twice.
        void set_aside_foreign_files(const std::filesystem::path& directory, const ActorId& network_id) {
            std::error_code                    error;
            std::optional<std::uint16_t>       foreign;
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
                if (!entry.is_regular_file(error))
                    continue;
                files.push_back(entry.path());
                const auto name = entry.path().filename().string();
                if (name.starts_with("safety-epoch-") && name.ends_with(".sqlite")) {
                    SafetyStore store(entry.path());
                    if (!store.open_past().has_value())
                        continue;
                    const auto state = store.load_state();
                    if (state.has_value() && state.value().has_value()
                        && (state.value()->protocol_version != ProtocolVersion
                            || state.value()->network_id != network_id))
                        foreign = state.value()->protocol_version;
                } else if (name == IdentityFile) {
                    const auto identity = read_document<IdentityDocument>(entry.path());
                    if (identity.has_value() && identity.value().protocol_version != ProtocolVersion)
                        foreign = identity.value().protocol_version;
                }
            }
            if (error || !foreign.has_value())
                return;
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
            const auto aside = directory / fmt::format("set-aside-protocol-{}-{}", foreign.value(), now);
            std::filesystem::create_directories(aside, error);
            if (error) {
                eWarning("[Shadow] The files of protocol {} cannot be set aside: {}",
                         foreign.value(),
                         error.message());
                return;
            }
            for (const auto& path : files) {
                // The built-in start document decides the network: an installed one of this network stays.
                if (path.filename() == StartDocumentFile) {
                    const auto installed = read_document<StartDocumentV1>(path);
                    if (installed.has_value() && installed.value().network_id == network_id)
                        continue;
                }
                std::filesystem::rename(path, aside / path.filename(), error);
                if (error) {
                    eWarning("[Shadow] {} was not set aside: {}", path.filename().string(), error.message());
                    error.clear();
                }
            }
            eWarning(
                "[Shadow] The consensus folder had the files of protocol {} or of another network: they are "
                "in {}",
                foreign.value(),
                aside.string());
        }

        bool same_parameters(const ValidatorSet& validators, const StartDocumentV1& start) {
            return validators.network_id == start.network_id
                   && validators.expected_seats == start.sortition.expected_seats
                   && validators.quorum_seats == start.sortition.quorum_seats
                   && validators.proposal_seats == start.sortition.proposal_seats
                   && validators.epoch_duration_ms == start.stake.epoch_duration_ms;
        }

        bool matches_initial_epoch(const StartDocumentV1& start, const EpochStartV1& first) {
            const auto sets = start_validator_sets(start);
            if (!sets.has_value())
                return false;
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            if (!ValidatorSetView::create(first.validators).has_value()
                || !ValidatorSetView::create(first.next_validators).has_value())
                return false;
#endif
            return !first.previous_end.has_value()
                   && hash_validator_set(first.validators) == hash_validator_set(sets.value().first)
                   && hash_validator_set(first.next_validators) == hash_validator_set(sets.value().second)
                   && hash_epoch_bootstrap(first.bootstrap)
                          == hash_epoch_bootstrap(make_start_bootstrap(start, sets.value().first));
        }

        // Each entry continues the previous one: the final last block of the previous epoch names the
        // participants of this one, and its proof holds under the previous participants.
        std::expected<void, ConsensusError> verify_epoch_start(const StartDocumentV1& start,
                                                               const std::string&     start_hash,
                                                               const EpochStartV1&    previous,
                                                               const EpochStartV1&    entry) {
            const auto view = ValidatorSetView::create(previous.validators);
#ifdef EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION
            if (!valid_reserve_committee_size(entry.next_validators, start.stake))
                return std::unexpected(ConsensusError::InvalidEpoch);
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            if (!ValidatorSetView::create(entry.validators).has_value()
                || !ValidatorSetView::create(entry.next_validators).has_value())
                return std::unexpected(ConsensusError::InvalidEpoch);
#endif
            if (!view.has_value() || !entry.previous_end.has_value()
                || hash_validator_set(entry.validators) != hash_validator_set(previous.next_validators)
                || !same_parameters(entry.next_validators, start)
                || entry.next_validators.epoch != entry.validators.epoch + 1
                || entry.next_validators.seed
                       != next_seed(start_hash, entry.validators, entry.previous_end.value().finalized_proposal)
                || !verify_finality_proof(entry.previous_end.value(), view.value(), &previous.bootstrap)) {
                return std::unexpected(ConsensusError::InvalidEpoch);
            }
            const auto bootstrap = make_epoch_bootstrap(entry.previous_end.value(), entry.validators);
            if (!bootstrap.has_value()
                || hash_epoch_bootstrap(bootstrap.value()) != hash_epoch_bootstrap(entry.bootstrap)) {
                return std::unexpected(ConsensusError::InvalidEpoch);
            }
            return {};
        }

        std::expected<void, ConsensusError> verify_history(const StartDocumentV1& start,
                                                           const EpochHistory&    history) {
            const auto start_hash = hash_start_document(start);
            return history.visit([&](const EpochStartV1* previous,
                                     const EpochStartV1& entry) -> std::expected<void, ConsensusError> {
                if (previous != nullptr)
                    return verify_epoch_start(start, start_hash, *previous, entry);
                if (!matches_initial_epoch(start, entry))
                    return std::unexpected(ConsensusError::InvalidEpoch);
                return {};
            });
        }

        ShadowConfiguration configuration_of(const StartDocumentV1& start) {
            return ShadowConfiguration {
                .mode                   = ShadowMode::Finality,
                .activation_height      = start.activation_height,
                .activation_dag_section = start.activation_dag_section,
                .proposal_timeout_ms    = start.proposal_timeout_ms,
                .maximum_timeout_ms     = start.maximum_timeout_ms,
                .maximum_batch_bytes    = start.maximum_batch_bytes,
            };
        }

        // Experimental builds only carry an explicitly configured test network.
        std::optional<StartDocumentV1> carried_start_document() {
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            const auto& bytes = Builtin::experimental_start;
#elif !defined(NDEBUG) || defined(EXTRACHAIN_TEST_NETWORK)
            const auto& bytes = Builtin::test_network_start;
#else
            const auto& bytes = Builtin::main_network_start;
#endif
            if (bytes.empty())
                return std::nullopt;
            static const auto document = [&]() -> std::optional<StartDocumentV1> {
                auto decoded = MessagePack::deserialize<StartDocumentV1>(
                    std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
                if (!decoded.has_value() || !verify_start_document(decoded.value()))
                    return std::nullopt;
                return std::move(decoded.value());
            }();
            return document;
        }
    } // namespace

    std::string_view pinned_start_hash() {
        return Builtin::start_document_hash;
    }

    std::optional<StateStartCheckpoint> pinned_state_checkpoint() {
        if (Builtin::state_checkpoint_epoch == 0)
            return std::nullopt;
        return StateStartCheckpoint {
            .start_document_hash   = Builtin::state_checkpoint_start_hash,
            .epoch                 = Builtin::state_checkpoint_epoch,
            .finalized_header_hash = Builtin::state_checkpoint_header_hash,
        };
    }

    std::expected<void, ConsensusError> verify_state_checkpoint(const StateStartCheckpoint& checkpoint,
                                                                std::string_view            start_hash,
                                                                const EpochStartV1&         next) {
        if (start_hash != checkpoint.start_document_hash)
            return std::unexpected(ConsensusError::InvalidNetwork);
        if (checkpoint.epoch == 0 || checkpoint.epoch == std::numeric_limits<std::uint64_t>::max()
            || next.validators.epoch != checkpoint.epoch + 1 || !next.previous_end.has_value())
            return std::unexpected(ConsensusError::InvalidEpoch);
        const auto& header = next.previous_end.value().finalized_proposal.header;
        if (header.epoch != checkpoint.epoch || header.last_height != header.height)
            return std::unexpected(ConsensusError::InvalidEpoch);
        if (hash_header(header) != checkpoint.finalized_header_hash)
            return std::unexpected(ConsensusError::InvalidRoot);
        return {};
    }

    std::expected<StartDocumentV1, ConsensusError> verify_pinned_start(std::string_view bytes,
                                                                       const ActorId&   network_id) {
        if (pinned_start_hash().empty())
            return std::unexpected(ConsensusError::InvalidProtocol);
        if (bytes.size() > MaximumStartDocumentBytes)
            return std::unexpected(ConsensusError::DataTooLarge);
        if (!MessagePack::has_bounded_structure(bytes, MaximumStartDocumentObjects, MaximumCommitteeSize, 16))
            return std::unexpected(ConsensusError::InvalidProtocol);
        auto start = MessagePack::deserialize<StartDocumentV1>(bytes);
        if (!start.has_value() || MessagePack::serialize(start.value()) != bytes)
            return std::unexpected(ConsensusError::InvalidProtocol);
        if (!network_id.is_zero() && start.value().network_id != network_id)
            return std::unexpected(ConsensusError::InvalidNetwork);
        if (hash_start_document(start.value()) != pinned_start_hash())
            return std::unexpected(ConsensusError::InvalidRoot);
        // start_validator_sets also runs verify_start_document.
        const auto sets = start_validator_sets(start.value());
        if (!sets.has_value())
            return std::unexpected(sets.error());
        return std::move(start.value());
    }

    std::optional<StartDocumentV1> builtin_start_document(const ActorId& network_id) {
        auto document = carried_start_document();
        if (!document.has_value() || document.value().network_id != network_id)
            return std::nullopt;
        return document;
    }

    ShadowConsensus::ShadowConsensus(std::filesystem::path              directory,
                                     StartDocumentV1                    start,
                                     std::unique_ptr<ConsensusEngine>   engine,
                                     std::shared_ptr<EpochHistory>      epochs,
                                     std::optional<IdentityDocument>    identity,
                                     ConsensusEngine::ProposalValidator proposal_validator)
        : directory_(std::move(directory))
        , start_(std::move(start))
        , configuration_(configuration_of(start_))
        , engine_(std::move(engine))
        , epochs_(std::move(epochs))
        , identity_(std::move(identity))
        , proposal_validator_(std::move(proposal_validator)) {
    }

    std::optional<StartDocumentV1> ShadowConsensus::start_document(const std::filesystem::path& directory,
                                                                   const ActorId&               network_id) {
        if (!pinned_start_hash().empty()) {
            auto installed = read_pinned_start(directory, network_id);
            if (!installed.has_value())
                return std::nullopt;
            return std::move(installed.value());
        }
        if (auto builtin = builtin_start_document(network_id); builtin.has_value()) {
            return builtin;
        }
        const auto installed = read_document<StartDocumentV1>(directory / StartDocumentFile);
        if (!installed.has_value() || installed.value().network_id != network_id
            || !verify_start_document(installed.value())) {
            return std::nullopt;
        }
        return installed.value();
    }

    std::expected<StartDocumentV1, ConsensusError> ShadowConsensus::pinned_profile_start(
        const std::filesystem::path& directory, const ActorId& network_id) {
        auto start = read_pinned_start(directory, network_id);
        if (!start.has_value())
            return std::unexpected(start.error());
        const auto marker = pinned_profile_marker(directory);
        if (!marker.has_value())
            return std::unexpected(marker.error());
        std::error_code error;
        if (std::filesystem::exists(directory / EpochHistoryFile, error)) {
            const auto first = EpochHistory::first_of(directory / EpochHistoryFile);
            if (!first.has_value() || !matches_initial_epoch(*start, first.value()))
                return std::unexpected(ConsensusError::InvalidEpoch);
        }
        if (error)
            return std::unexpected(ConsensusError::StorageFailure);
        return start;
    }

    std::expected<ActorId, ConsensusError> ShadowConsensus::installed_network(
        const std::filesystem::path& directory) {
        if (!pinned_start_hash().empty()) {
            const auto start = pinned_profile_start(directory, ActorId {});
            if (!start.has_value())
                return std::unexpected(start.error());
            return start.value().network_id;
        }
        const auto start = read_document<StartDocumentV1>(directory / StartDocumentFile);
        if (!start.has_value()) {
            // A node that has not learned its network yet takes the network of the built-in document.
            const auto carried = carried_start_document();
            if (!carried.has_value())
                return std::unexpected(start.error());
            return carried.value().network_id;
        }
        return start.value().network_id;
    }

    bool ShadowConsensus::has_history(const std::filesystem::path& directory) {
        std::error_code error;
        return std::filesystem::exists(directory / EpochHistoryFile, error) || error;
    }

    std::filesystem::path ShadowConsensus::history_path(const std::filesystem::path& directory) {
        return directory / EpochHistoryFile;
    }

    bool ShadowConsensus::follows_live(const std::filesystem::path& directory) {
        const auto mark = read_state_start(directory);
        return !mark.has_value() || mark.value().live;
    }

    void ShadowConsensus::mark_live(const std::filesystem::path& directory) {
        if (const auto mark = read_state_start(directory); mark.has_value() && mark.value().time != UINT64_MAX)
            static_cast<void>(write_state_start(directory, { mark.value().time, true }));
    }

    std::expected<StagedHistory, ConsensusError> StagedHistory::begin(const std::filesystem::path& directory,
                                                                      const StartDocumentV1&       start) {
        const auto pin = pinned_state_checkpoint();
        if (pin.has_value() && hash_start_document(start) != pin.value().start_document_hash)
            return std::unexpected(ConsensusError::InvalidNetwork);
        StagedHistory   staged;
        std::error_code error;
        staged.directory_ = directory;
        std::filesystem::create_directories(directory, error);
        // What an earlier attempt left is asked for again
        std::filesystem::remove(directory / StagedHistoryFile, error);
        if (error)
            return std::unexpected(ConsensusError::StorageFailure);
        // A node that was away goes on from the epochs it checked itself
        if (ShadowConsensus::has_history(directory)) {
            const auto own = EpochHistory::load(directory / EpochHistoryFile);
            if (!own.has_value())
                return std::unexpected(own.error());
            const auto mark = FileIo::read_all(directory / CheckedHistoryFile);
            if (!(mark.has_value() && mark.value() == own.value().hash())
                && !verify_history(start, own.value()).has_value())
                return std::unexpected(ConsensusError::InvalidEpoch);
            const auto starts = own.value().after(0, own.value().size());
            if (!starts.has_value())
                return std::unexpected(starts.error());
            if (!std::ranges::all_of(starts.value(), [](const auto& entry) {
                    return !entry.previous_end.has_value()
                           || matches_proof_history_policy(entry.previous_end.value().finalized_proposal.state);
                }))
                return std::unexpected(ConsensusError::InvalidProof);
            if (pin.has_value() && own.value().current().validators.epoch > pin.value().epoch) {
                const auto checkpoint = std::ranges::find_if(starts.value(), [&](const auto& entry) {
                    return entry.validators.epoch == pin.value().epoch + 1;
                });
                if (checkpoint == starts.value().end())
                    return std::unexpected(ConsensusError::InvalidEpoch);
                const auto checked = verify_state_checkpoint(pin.value(), hash_start_document(start), *checkpoint);
                if (!checked.has_value())
                    return std::unexpected(checked.error());
                staged.checkpoint_verified_ = true;
            }
            const auto written = staged.write(starts.value(), false);
            return written.has_value() ? std::expected<StagedHistory, ConsensusError>(std::move(staged))
                                       : std::unexpected(written.error());
        }
        const auto sets = start_validator_sets(start);
        if (!sets.has_value())
            return std::unexpected(sets.error());
        const auto written = staged.write({ EpochStartV1 {
                                              .validators      = sets.value().first,
                                              .next_validators = sets.value().second,
                                              .bootstrap       = make_start_bootstrap(start, sets.value().first),
                                          } },
                                          false);
        return written.has_value() ? std::expected<StagedHistory, ConsensusError>(std::move(staged))
                                   : std::unexpected(written.error());
    }

    const EpochStartV1& StagedHistory::current() const noexcept {
        return current_;
    }

    const std::optional<EpochStartV1>& StagedHistory::before() const noexcept {
        return before_;
    }

    std::size_t StagedHistory::size() const noexcept {
        return count_;
    }

    bool StagedHistory::has_checkpoint() const noexcept {
        return !pinned_state_checkpoint().has_value() || checkpoint_verified_;
    }

    std::uint64_t StagedHistory::ask_after() const noexcept {
        return current_.validators.epoch - (before_.has_value() ? 1 : 0);
    }

    std::expected<void, ConsensusError> StagedHistory::write(const std::vector<EpochStartV1>& entries,
                                                             bool                             replace_current) {
        const auto path = directory_ / StagedHistoryFile;
        auto       end  = replace_current ? last_offset_ : end_;
        // Only the new starts are written: a year of the network is 190 MB of them
        std::error_code error;
        if (replace_current)
            std::filesystem::resize_file(path, end, error);
        std::ofstream file(path, std::ios::binary | std::ios::app);
        auto          last = last_offset_;
        for (const auto& entry : entries) {
            const auto packed = MessagePack::serialize(entry);
            file.write(packed.data(), static_cast<std::streamsize>(packed.size()));
            last = end;
            end += packed.size();
        }
        file.close();
        if (error || !file)
            return std::unexpected(ConsensusError::StorageFailure);
        if (entries.size() > 1)
            before_ = entries[entries.size() - 2];
        else if (!replace_current && count_ != 0)
            before_ = current_;
        current_     = entries.back();
        count_       = count_ - (replace_current ? 1 : 0) + entries.size();
        last_offset_ = last;
        end_         = end;
        return {};
    }

    std::expected<StagedHistory::Step, ConsensusError> StagedHistory::take(const StartDocumentV1&    start,
                                                                           std::vector<EpochStartV1> entries) {
        if (entries.empty())
            return Step::Nothing;
        const bool  overlaps   = before_.has_value()
                                 && entries.front().validators.epoch == current_.validators.epoch;
        const auto  start_hash = hash_start_document(start);
        const auto* previous            = overlaps ? &before_.value() : &current_;
        const auto  pin                 = pinned_state_checkpoint();
        auto        checkpoint_verified = checkpoint_verified_;
        for (const auto& entry : entries) {
            const auto verified = verify_epoch_start(start, start_hash, *previous, entry);
            if (!verified.has_value())
                return std::unexpected(verified.error());
            if (!matches_proof_history_policy(entry.previous_end.value().finalized_proposal.state))
                return std::unexpected(ConsensusError::InvalidProof);
            if (pin.has_value() && entry.validators.epoch == pin.value().epoch + 1) {
                const auto checked = verify_state_checkpoint(pin.value(), start_hash, entry);
                if (!checked.has_value())
                    return std::unexpected(checked.error());
                checkpoint_verified = true;
            }
            previous = &entry;
        }
        const bool same = overlaps
                          && hash_validator_set(entries.front().next_validators)
                                 == hash_validator_set(current_.next_validators);
        if (overlaps && entries.size() == 1)
            return same ? Step::Same : Step::Disputed;
        if (same)
            entries.erase(entries.begin());
        const auto written = write(entries, overlaps && !same);
        if (!written.has_value())
            return std::unexpected(written.error());
        checkpoint_verified_ = checkpoint_verified;
        return overlaps && !same ? Step::Replaced : Step::Extended;
    }

    std::expected<void, ConsensusError> StagedHistory::adopt(std::uint64_t began_ms) {
        if (!has_checkpoint())
            return std::unexpected(ConsensusError::InvalidEpoch);
        if (ShadowConsensus::has_history(directory_)) {
            const auto own = EpochHistory::load(directory_ / EpochHistoryFile);
            if (own.has_value() && own.value().current().validators.epoch >= current_.validators.epoch)
                return std::unexpected(ConsensusError::InvalidEpoch);
        }
        const auto starts = FileIo::read_all(directory_ / StagedHistoryFile);
        if (!starts.has_value() || starts.value().size() != end_)
            return std::unexpected(ConsensusError::StorageFailure);
        msgpack::sbuffer header;
        msgpack::packer  packer(header);
        packer.pack_array(static_cast<std::uint32_t>(count_));
        const auto bytes    = std::string(header.data(), header.size()) + starts.value();
        const auto hash     = Utils::calculate_hash(bytes);
        const auto identity = read_identity(directory_);
        if (!identity.has_value())
            return std::unexpected(identity.error());
        // Also silent in the epoch of the state itself: a clock that is behind would let it vote there twice
        if (!write_state_start(directory_, { std::max(began_ms, current_.bootstrap.start_time_ms), false }))
            return std::unexpected(ConsensusError::StorageFailure);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // Here the node takes the word of the participants that signed the epoch ends for the rotations before the
        // state. From the state on it derives each one
        const auto mark = derived_mark(identity.value(), hash);
        if (!mark.has_value() || !FileIo::write_atomic(directory_ / DerivedRotationsFile, mark.value()).has_value())
            return std::unexpected(ConsensusError::StorageFailure);
#endif
        if (!FileIo::write_atomic(directory_ / CheckedHistoryFile, hash).has_value()
            || !FileIo::write_atomic(directory_ / EpochHistoryFile, bytes).has_value())
            return std::unexpected(ConsensusError::StorageFailure);
        std::error_code error;
        std::filesystem::remove(directory_ / StagedHistoryFile, error);
        return {};
    }

    std::expected<std::unique_ptr<ShadowConsensus>, ConsensusError> ShadowConsensus::load(
        const std::filesystem::path&       directory,
        const ActorId&                     network_id,
        ConsensusEngine::ProposalValidator proposal_validator) {
        const auto pinned = !pinned_start_hash().empty();
        auto       start  = [&]() -> std::expected<StartDocumentV1, ConsensusError> {
            if (pinned)
                return read_pinned_start(directory, network_id);
            auto document = start_document(directory, network_id);
            if (!document.has_value())
                return std::unexpected(ConsensusError::StorageUnavailable);
            return std::move(document.value());
        }();
        if (!start.has_value())
            return std::unexpected(start.error());

        const auto start_hash       = hash_start_document(start.value());
        bool       write_pin_marker = false;
        if (pinned) {
            const auto marker = pinned_profile_marker(directory);
            if (!marker.has_value())
                return std::unexpected(marker.error());
            write_pin_marker = !marker.value();
        } else {
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            const auto known = history_start(directory, start.value(), start_hash);
            if (!matches_local_start(directory, start.value(), known, start_hash)) {
                eWarning("[Shadow] Start document does not match local history or final state");
                return std::unexpected(ConsensusError::InvalidEpoch);
            }
#endif
            set_aside_foreign_files(directory, start.value().network_id);
#ifndef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            const auto known = history_start(directory, start.value(), start_hash);
#endif
            if (!set_aside_old_chain(directory, start.value(), known, start_hash))
                return std::unexpected(ConsensusError::StorageFailure);
        }
        std::shared_ptr<EpochHistory> history;
        const auto                    history_path = directory / EpochHistoryFile;
        const bool                    installed    = std::filesystem::exists(history_path);
        if (installed) {
            auto loaded = EpochHistory::load(history_path);
            if (!loaded.has_value()) {
                return std::unexpected(ConsensusError::InvalidEpoch);
            }
            history = std::make_shared<EpochHistory>(std::move(loaded.value()));
        } else {
            const auto sets = start_validator_sets(start.value());
            if (!sets.has_value()) {
                return std::unexpected(sets.error());
            }
            history = std::make_shared<EpochHistory>(history_path,
                                                     EpochStartV1 {
                                                         .validators      = sets.value().first,
                                                         .next_validators = sets.value().second,
                                                         .bootstrap       = make_start_bootstrap(start.value(),
                                                                                           sets.value().first),
                                                     });
        }
        const auto mark    = FileIo::read_all(directory / CheckedHistoryFile);
        const bool checked = installed && mark.has_value() && mark.value() == history->hash();
        if (!checked) {
            const auto verified = verify_history(start.value(), *history);
            if (!verified.has_value()) {
                return std::unexpected(verified.error());
            }
            if (installed) {
                mark_checked(directory, *history);
            }
        } else if (pinned) {
            const auto first = EpochHistory::first_of(history_path);
            if (!first.has_value() || !matches_initial_epoch(start.value(), first.value()))
                return std::unexpected(ConsensusError::InvalidEpoch);
        }

        auto identity = read_identity(directory);
        if (!identity.has_value()) {
            return std::unexpected(identity.error());
        }
        const auto& current    = history->current();
        auto        validators = ValidatorSetView::create(current.validators);
        if (!validators.has_value()) {
            return std::unexpected(validators.error());
        }
        auto participant = epoch_identity(identity.value(), validators.value());
        if (may_have_voted(directory, current.bootstrap))
            participant.reset();
        auto engine      = std::make_unique<ConsensusEngine>(std::move(validators.value()),
                                                        std::move(participant),
                                                        std::make_unique<SafetyStore>(
                                                            epoch_safety_path(directory, current.validators.epoch)),
                                                        proposal_validator,
                                                        current.bootstrap);
        engine->protect_voting(directory, start_hash, previous_start_hash(start.value()));
        const auto initialized = engine->initialize();
        if (!initialized.has_value()) {
            return std::unexpected(initialized.error());
        }
        if (write_pin_marker && !FileIo::write_atomic(directory / StartHashFile, start_hash).has_value())
            return std::unexpected(ConsensusError::StorageFailure);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // The sets of the first epoch come from the start document
        const bool derived = history->size() == 1
                             || (installed && checked_derivation(directory, identity.value(), history->hash()));
#endif
        auto shadow = std::unique_ptr<ShadowConsensus>(new ShadowConsensus(directory,
                                                                           std::move(start.value()),
                                                                           std::move(engine),
                                                                           std::move(history),
                                                                           std::move(identity.value()),
                                                                           std::move(proposal_validator)));
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        shadow->rotations_derived_ = derived;
#endif
        return shadow;
    }

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    bool ShadowConsensus::rotations_derived() const noexcept {
        return rotations_derived_;
    }

    bool ShadowConsensus::saved_rotations_derived() const {
        return rotations_derived_ && (epochs_->size() == 1 || checked_derivation(directory_, identity_, epochs_->hash()));
    }

    // Without the file the next start replays the whole chain and derives them again
    void ShadowConsensus::mark_rotations_derived() {
        rotations_derived_ = true;
        if (const auto mark = derived_mark(identity_, epochs_->hash()); mark.has_value())
            static_cast<void>(FileIo::write_atomic(directory_ / DerivedRotationsFile, mark.value()));
    }
#endif

    std::expected<void, ConsensusError> ShadowConsensus::write_identity(const std::filesystem::path& directory,
                                                                        const IdentityDocument&      identity) {
        if (!valid_identity(identity)) {
            return std::unexpected(ConsensusError::InvalidValidator);
        }
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        const auto identity_path = directory / IdentityFile;
        const auto written       = write_document(identity_path, identity);
        if (!written.has_value()) {
            return written;
        }
#ifndef _WIN32
        std::filesystem::permissions(identity_path,
                                     std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace,
                                     error);
        if (error) {
            return std::unexpected(ConsensusError::StorageFailure);
        }
#endif
        return {};
    }

    IdentityDocument ShadowConsensus::make_identity() {
        KeyPrivate key;
        key.generate_random();
        auto validator_id = validator_id_for(key.public_key());
        return IdentityDocument { .validator_id = std::move(validator_id),
                                  .key          = std::move(key),
                                  .vrf_seed     = Vrf::generate_key().seed };
    }

    const std::optional<IdentityDocument>& ShadowConsensus::identity() const noexcept {
        return identity_;
    }

    std::expected<void, ConsensusError> ShadowConsensus::adopt_identity(const IdentityDocument& identity) {
        if (identity_.has_value()) {
            if (identity_.value().validator_id != identity.validator_id)
                return std::unexpected(ConsensusError::InvalidValidator);
            return {};
        }
        const auto written = write_identity(directory_, identity);
        if (!written.has_value())
            return written;
        identity_ = identity;
        return {};
    }

    std::expected<void, ConsensusError> ShadowConsensus::write_start_document(
        const std::filesystem::path& directory,
        const StartDocumentV1&       start) {
        const auto      pinned = !pinned_start_hash().empty();
        std::error_code error;
        if (pinned) {
            const auto verified = verify_pinned_start(MessagePack::serialize(start), start.network_id);
            if (!verified.has_value())
                return std::unexpected(verified.error());
            const auto marker = pinned_profile_marker(directory);
            if (!marker.has_value())
                return std::unexpected(marker.error());

            const auto installed = std::filesystem::exists(directory / StartDocumentFile, error);
            if (error)
                return std::unexpected(ConsensusError::StorageFailure);
            if (installed) {
                const auto existing = read_pinned_start(directory, start.network_id);
                if (!existing.has_value())
                    return std::unexpected(existing.error());
                return {};
            }

            const auto history_path = directory / EpochHistoryFile;
            const auto has_history  = std::filesystem::exists(history_path, error);
            if (error)
                return std::unexpected(ConsensusError::StorageFailure);
            if (has_history) {
                const auto history = read_document<std::vector<EpochStartV1>>(history_path);
                if (!history.has_value() || history.value().empty()
                    || !matches_initial_epoch(start, history.value().front()))
                    return std::unexpected(ConsensusError::InvalidEpoch);
            }
        } else if (!verify_start_document(start) || builtin_start_document(start.network_id).has_value()) {
            return std::unexpected(ConsensusError::InvalidProtocol);
        }
        std::filesystem::create_directories(directory, error);
        if (error) {
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        return write_document(directory / StartDocumentFile, start);
    }

    std::expected<std::optional<Proposal>, ConsensusError> ShadowConsensus::make_checkpoint_proposal(
        ShadowCheckpoint checkpoint) {
        auto proposal = engine_->make_proposal(std::move(checkpoint.batch),
                                               std::move(checkpoint.state),
                                               checkpoint.ends_epoch);
        if (!proposal.has_value()) {
            if (proposal.error() == ConsensusError::NotSelected) {
                return std::optional<Proposal> {};
            }
            return std::unexpected(proposal.error());
        }
        return std::optional<Proposal>(std::move(proposal.value()));
    }

    std::expected<std::optional<Vote>, ConsensusError> ShadowConsensus::receive_proposal(
        const Proposal&  proposal,
        std::string_view peer_identifier) {
        if (!peer_matches_validator(proposal.proposer_id, peer_identifier)) {
            return std::unexpected(ConsensusError::InvalidValidator);
        }
        if (!engine_->identity().has_value()) {
            const auto observed = engine_->observe_proposal(proposal);
            if (!observed.has_value()) {
                return std::unexpected(observed.error());
            }
            return std::optional<Vote> {};
        }
        auto vote = engine_->accept_proposal(proposal);
        if (!vote.has_value()) {
            if (vote.error() == ConsensusError::NotSelected) {
                return std::optional<Vote> {};
            }
            return std::unexpected(vote.error());
        }
        return std::optional<Vote>(std::move(vote.value()));
    }

    std::expected<VoteAcceptance, ConsensusError> ShadowConsensus::receive_vote(const Vote&      vote,
                                                                                std::string_view peer_identifier) {
        if (!peer_matches_validator(vote.validator_id, peer_identifier)) {
            return std::unexpected(ConsensusError::InvalidValidator);
        }
        return engine_->accept_vote(vote);
    }

    std::expected<std::optional<TimeoutVote>, ConsensusError> ShadowConsensus::make_timeout_vote() {
        auto vote = engine_->make_timeout_vote();
        if (!vote.has_value()) {
            if (vote.error() == ConsensusError::NotSelected) {
                return std::optional<TimeoutVote> {};
            }
            return std::unexpected(vote.error());
        }
        return std::optional<TimeoutVote>(std::move(vote.value()));
    }

    std::expected<std::optional<TimeoutCertificate>, ConsensusError> ShadowConsensus::receive_timeout_vote(
        const TimeoutVote& vote,
        std::string_view   peer_identifier) {
        if (!peer_matches_validator(vote.validator_id, peer_identifier)) {
            return std::unexpected(ConsensusError::InvalidValidator);
        }
        return engine_->accept_timeout_vote(vote);
    }

    std::expected<void, ConsensusError> ShadowConsensus::receive_timeout_certificate(
        const TimeoutCertificate& certificate) {
        return engine_->accept_timeout_certificate(certificate);
    }

    std::expected<CertificateAcceptance, ConsensusError> ShadowConsensus::receive_certificate(
        const QuorumCertificate& certificate) {
        return engine_->accept_certificate(certificate);
    }

#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    std::expected<bool, ConsensusError> ShadowConsensus::start_next_epoch(ValidatorSet        after_next,
                                                                         const MiningState* stake_state) {
#else
    std::expected<bool, ConsensusError> ShadowConsensus::start_next_epoch(ValidatorSet after_next) {
#endif
        const auto& state = engine_->safety_state();
        if (state.finalized_height == 0) {
            return false;
        }
        const auto proofs = engine_->finality_proofs_after(state.finalized_height - 1, 1);
        if (!proofs.has_value()) {
            return std::unexpected(proofs.error());
        }
        if (proofs.value().size() != 1) {
            return false;
        }
        const auto& end  = proofs.value().front();
        const auto& last = end.finalized_proposal;
        if (last.header.last_height != last.header.height
            || last.header.epoch != engine_->validators().document().epoch) {
            return false;
        }

        const auto& current = epochs_->current();
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        if (stake_state == nullptr || stake_state->section != last.header.dag_section
            || mining_state_root(*stake_state) != last.state.mining_state_root)
            return std::unexpected(ConsensusError::InvalidRoot);
        const auto rotation = derive_safe_epoch_rotation(
            start_, current.validators, current.next_validators, last, *stake_state);
        if (!rotation.has_value()
            || hash_validator_set(after_next) != hash_validator_set(rotation.value().validators))
            return std::unexpected(ConsensusError::InvalidValidatorSet);
#endif
        if (!same_parameters(after_next, start_) || after_next.epoch != current.next_validators.epoch + 1
            || after_next.seed != next_seed(hash_start_document(start_), current.next_validators, last)) {
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        }
        const auto bootstrap = make_epoch_bootstrap(end, current.next_validators);
        if (!bootstrap.has_value()) {
            return std::unexpected(bootstrap.error());
        }
        auto validators = ValidatorSetView::create(current.next_validators);
        if (!validators.has_value()) {
            return std::unexpected(validators.error());
        }
        if (!ValidatorSetView::create(after_next).has_value()) {
            return std::unexpected(ConsensusError::InvalidValidatorSet);
        }

        auto participant = epoch_identity(identity_, validators.value());
        // The clock of this computer may be behind: an epoch that began while the node was still behind the network is
        // one it may have voted in, whatever the clock says
        if (const auto mark = read_state_start(directory_);
            mark.has_value() && !mark.value().live && mark.value().time < bootstrap.value().start_time_ms
            && !write_state_start(directory_, { bootstrap.value().start_time_ms, false }))
            return std::unexpected(ConsensusError::StorageFailure);
        if (may_have_voted(directory_, bootstrap.value()))
            participant.reset();
        auto next_engine = std::make_unique<ConsensusEngine>(
            std::move(validators.value()),
            std::move(participant),
            std::make_unique<SafetyStore>(epoch_safety_path(directory_, current.next_validators.epoch)),
            proposal_validator_,
            bootstrap.value());
        next_engine->protect_voting(directory_,
                                    hash_start_document(start_),
                                    previous_start_hash(start_),
                                    engine_.get());
        const auto initialized = next_engine->initialize();
        if (!initialized.has_value()) {
            return std::unexpected(initialized.error());
        }

        const auto written = epochs_->append(EpochStartV1 {
            .validators      = current.next_validators,
            .next_validators = std::move(after_next),
            .bootstrap       = bootstrap.value(),
            .previous_end    = end,
        });
        if (!written.has_value()) {
            return std::unexpected(written.error());
        }
        mark_checked(directory_, *epochs_);
        next_engine->advance_guard();
        engine_ = std::move(next_engine);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // The new one was derived above
        if (rotations_derived_)
            mark_rotations_derived();
#endif
        return true;
    }

    std::optional<std::string> ShadowConsensus::disputed_next_validators() const {
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        return std::nullopt;
#else
        const auto& state = engine_->safety_state();
        if (state.finalized_height == 0 || epochs_->size() < 2) {
            return std::nullopt;
        }
        const auto proofs = engine_->finality_proofs_after(state.finalized_height - 1, 1);
        if (!proofs.has_value() || proofs.value().size() != 1) {
            return std::nullopt;
        }
        const auto& last = proofs.value().front().finalized_proposal;
        if (last.header.epoch != engine_->validators().document().epoch
            || last.state.next_validator_set_hash.empty()
            || last.state.next_validator_set_hash == hash_validator_set(epochs_->current().next_validators)) {
            return std::nullopt;
        }
        return last.state.next_validator_set_hash;
#endif
    }

    std::expected<void, ConsensusError> ShadowConsensus::replace_current_start(const EpochStartV1& start) {
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // A peer's proof commits the set hash but does not prove the stake used to derive it.
        static_cast<void>(start);
        return std::unexpected(ConsensusError::InvalidEpoch);
#else
        const auto named = disputed_next_validators();
        if (!named.has_value()) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        const auto& current = epochs_->current();
        if (start.protocol_version != ProtocolVersion || !start.previous_end.has_value()
            || !current.previous_end.has_value() || start.validators.epoch != current.validators.epoch
            || hash_validator_set(start.validators) != hash_validator_set(current.validators)
            || hash_epoch_bootstrap(start.bootstrap) != hash_epoch_bootstrap(current.bootstrap)
            || hash_header(start.previous_end.value().finalized_proposal.header)
                   != hash_header(current.previous_end.value().finalized_proposal.header)
            || hash_validator_set(start.next_validators) != named.value()) {
            return std::unexpected(ConsensusError::InvalidEpoch);
        }
        // The starts before it hold already
        const auto before = epochs_->after(current.validators.epoch - 2, 1);
        if (!before.has_value() || before.value().size() != 1) {
            return std::unexpected(before.has_value() ? ConsensusError::InvalidEpoch : before.error());
        }
        const auto verified =
            verify_epoch_start(start_, hash_start_document(start_), before.value().front(), start);
        if (!verified.has_value()) {
            return std::unexpected(verified.error());
        }
        const auto written = epochs_->replace_current(start);
        if (!written.has_value()) {
            return std::unexpected(written.error());
        }
        mark_checked(directory_, *epochs_);
        return {};
#endif
    }

    const ConsensusEngine& ShadowConsensus::engine() const noexcept {
        return *engine_;
    }

    ConsensusEngine& ShadowConsensus::engine() noexcept {
        return *engine_;
    }

    const ShadowConfiguration& ShadowConsensus::configuration() const noexcept {
        return configuration_;
    }

    const StartDocumentV1& ShadowConsensus::start() const noexcept {
        return start_;
    }

    const std::optional<MiningEmissionPolicy>& ShadowConsensus::mining_policy() const noexcept {
        return start_.mining_policy;
    }

    const ValidatorSet& ShadowConsensus::next_validators() const noexcept {
        return epochs_->current().next_validators;
    }

    std::uint64_t ShadowConsensus::epoch_at_section(std::uint64_t section) const noexcept {
        return epochs_->epoch_at_section(section);
    }

    std::vector<EpochStartV1> ShadowConsensus::epoch_starts() const {
        return epoch_starts_after(0, epochs_->size());
    }

    std::vector<EpochStartV1> ShadowConsensus::epoch_starts_after(std::uint64_t epoch, std::size_t maximum) const {
        return epochs_->after(epoch, maximum).value_or(std::vector<EpochStartV1> {});
    }

    std::size_t ShadowConsensus::epoch_count() const noexcept {
        return epochs_->size();
    }

    std::shared_ptr<const EpochHistory> ShadowConsensus::epochs() const noexcept {
        return epochs_;
    }

    bool ShadowConsensus::peer_matches_validator(std::string_view validator_id,
                                                 std::string_view peer_identifier) const {
        const auto* validator = engine_->validators().find(validator_id);
        return validator != nullptr && validator->node_identifier == peer_identifier;
    }

} // namespace ExtraChain::Consensus
