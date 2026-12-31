#include "consensus/consensus_service.h"

#include <array>
#include <fstream>

#include "chain/dag.h"
#include "consensus/proof_history.h"
#include "consensus/voting_rules.h"
#include "core/extrachain_node.h"
#include "utils/file_io.h"
#include "utils/msgpack_limits.h"

namespace ExtraChain::Consensus {
    namespace {
        // Every state within the limits of its entries has to fit: one too large could not be read after a restart
        constexpr std::size_t      MaximumMiningSnapshotBytes = 64 * 1024 * 1024;
        constexpr std::size_t      MaximumCachedMiningStates  = 8;
        constexpr std::uint64_t    MaximumPendingMiningNonces = 8;
        // The second format carries the stake state.
        constexpr std::string_view MiningSnapshotFile         = "mining-state-v2.msgpack";
        constexpr std::uint64_t    MiningSnapshotHeights      = 64;

        bool has_mining_records(const SectionBatchData& batch) {
            for (const auto& [_, bytes] : batch.sections) {
                const auto section = Json::deserialize<Section>(bytes);
                if (!section.has_value())
                    return true;
                for (const auto& transaction : section.value().transactions)
                    if (is_mining_request(transaction.type()) || is_system_record(transaction.type())
                        || (transaction.type() == TransactionType::Burn && transaction.consensus_intent().has_value()))
                        return true;
            }
            return false;
        }
    } // namespace

    std::expected<const LightClientVerifier*, ConsensusError> ConsensusService::mining_verifier() const {
        std::unique_ptr<ShadowConsensus> restored;
        const auto*                      source = consensus_.get();
        if (source == nullptr) {
            if (mining_verifier_.has_value())
                return &mining_verifier_.value();
            auto loaded = ShadowConsensus::load(directory_, node_.network_id());
            if (!loaded.has_value())
                return std::unexpected(loaded.error());
            restored = std::move(loaded.value());
            source   = restored.get();
        }
        const auto& validators = source->engine().validators();
        if (mining_verifier_.has_value()
            && mining_verifier_.value().active_validators().hash() == validators.hash())
            return &mining_verifier_.value();
        // A new epoch adds only its own start: the whole history again held the lock of a node 1.6 s at epoch 38
        if (mining_verifier_.has_value() && mining_verifier_.value().follow_checked_history().has_value()
            && mining_verifier_.value().active_validators().hash() == validators.hash())
            return &mining_verifier_.value();
        // The history of the loaded consensus is checked: built again from the start document, the proof of each
        // epoch end took a phone 4.8 s at epoch 97 on top of the same check in the load
        auto verifier = LightClientVerifier::from_checked_history(source->start(), source->epochs());
        if (!verifier.has_value())
            return std::unexpected(verifier.error());
        if (verifier.value().active_validators().hash() != validators.hash())
            return std::unexpected(ConsensusError::InvalidEpoch);
        mining_verifier_ = std::move(verifier.value());
        return &mining_verifier_.value();
    }

    bool ConsensusService::native_mining_enabled() const {
        std::lock_guard lock(mutex_);
        return consensus_ && consensus_->configuration().mode == ShadowMode::Finality
               && consensus_->mining_policy().has_value();
    }

    // The stake state is part of the mining state. It also exists without a mining emission policy: the
    // stake, activity, and storage rules do not depend on the emission.
    std::expected<MiningState, ConsensusError> ConsensusService::finalized_mining_state() const {
        std::lock_guard lock(mutex_);
        if (!consensus_ || consensus_->configuration().mode != ShadowMode::Finality)
            return std::unexpected(ConsensusError::NotReady);
        const auto initialized = initialize_mining_state();
        if (!initialized.has_value())
            return std::unexpected(initialized.error());
        return finalized_mining_.value().state;
    }

    std::expected<MiningState, ConsensusError> ConsensusService::mining_work_state() const {
        std::lock_guard lock(mutex_);
        if (!consensus_ || consensus_->configuration().mode != ShadowMode::Finality
            || !consensus_->engine().safety_state().highest_certificate.has_value()
            || consensus_->engine().safety_state().highest_certificate.value().phase == Phase::Genesis)
            return std::unexpected(ConsensusError::NotReady);
        const auto highest   = consensus_->engine().safety_state().highest_certificate.value();
        const auto certified = mining_state_for(highest);
        const auto verifier  = mining_verifier();
        const auto parent    = consensus_->engine().proposal_for(highest.header_hash);
        if (!verifier.has_value())
            return std::unexpected(verifier.error());
        if (certified.has_value() && parent.has_value()) {
            auto state = *certified.value();
            if (state.section == UINT64_MAX)
                return std::unexpected(ConsensusError::InvalidHeight);
            // The next height's batch carries the time it is collected at, as a leader stamps it
            const auto advanced = advance_mining_state(
                state,
                state.section + 1,
                batch_collection_time(parent.value().header.logical_time),
                consensus_->mining_policy(),
                [&](auto target) {
                    return branch_finality(highest, target);
                },
                *verifier.value());
            if (!advanced.has_value())
                return std::unexpected(advanced.error());
            return state;
        }
        // A node outside the epoch set gets the newest certified blocks without their payloads after an epoch
        // boundary, and its stake, storage and mining requests stopped until a restart. The last final state is
        // always here: the requests build on it, and the leader checks them on its own state anyway
        const auto error = certified.has_value() ? ConsensusError::DataUnavailable : certified.error();
        if (error != ConsensusError::DataUnavailable || !finalized_mining_.has_value())
            return std::unexpected(error);
        // A payload often comes seconds after its certificate: one line per reason, then one each ten minutes
        auto gap = fmt::format("proposal {}, batch {}",
                               parent.has_value() ? "known" : "missing",
                               consensus_->engine().batch_for(highest.header_hash).has_value() ? "known" : "missing");
        const auto now = std::chrono::steady_clock::now();
        ++work_state_fallbacks_;
        if (gap != work_state_gap_ || now - work_state_gap_logged_ >= std::chrono::minutes(10)) {
            eLog("[Mining] The newest certified block at height {} of epoch {} has no state here ({}): local requests "
                 "build on the final state at section {}, {} times since the last note",
                 highest.height,
                 consensus_->engine().validators().document().epoch,
                 gap,
                 finalized_mining_.value().state.section,
                 work_state_fallbacks_);
            work_state_gap_        = std::move(gap);
            work_state_gap_logged_ = now;
            work_state_fallbacks_  = 0;
        }
        auto state      = finalized_mining_.value().state;
        if (state.section == UINT64_MAX)
            return std::unexpected(ConsensusError::InvalidHeight);
        const auto final_block = consensus_->engine().proposal_for(finalized_mining_.value().header_hash);
        const auto advanced    = advance_mining_state(
            state,
            state.section + 1,
            batch_collection_time(final_block.has_value() ? final_block.value().header.logical_time : 0),
            consensus_->mining_policy(),
            [&](auto target) -> std::expected<std::optional<FinalityProof>, ConsensusError> {
                // Only a final block is on this branch: one without a stored proof is not final here
                auto proof = mining_finality(target);
                if (!proof.has_value())
                    return std::optional<FinalityProof> {};
                return std::optional<FinalityProof>(std::move(proof.value()));
            },
            *verifier.value());
        if (!advanced.has_value())
            return std::unexpected(advanced.error());
        return state;
    }

    std::expected<std::string, ConsensusError> ConsensusService::submit_mining_request(
        IntentOperation          operation,
        std::string              metadata,
        const Actor<KeyPrivate>& provider) {
        std::lock_guard lock(mutex_);
        if (!native_mining_enabled())
            return std::unexpected(ConsensusError::NotReady);
        const auto work = mining_work_state();
        if (!work.has_value())
            return std::unexpected(work.error());
        return submit_mining_request(operation, std::move(metadata), provider, work.value());
    }

    std::expected<std::string, ConsensusError> ConsensusService::submit_mining_request(
        IntentOperation          operation,
        std::string              metadata,
        const Actor<KeyPrivate>& provider,
        const MiningState&       work) {
        std::lock_guard lock(mutex_);
        const auto      nonce = next_local_nonce(provider.id());
        if (!nonce.has_value())
            return std::unexpected(nonce.error());
        const auto committed       = committed_nonces_.find(provider.id());
        const auto committed_nonce = committed == committed_nonces_.end() ? 0 : committed->second;
        // Background proofs must leave nonce capacity for wallet operations and gap repair.
        if (nonce.value() - committed_nonce > MaximumPendingMiningNonces)
            return std::unexpected(ConsensusError::PoolFull);
        const auto height   = intent_height();
        const auto duration = operation == IntentOperation::StorageProof ? 1ULL : 64ULL;
        if (height > UINT64_MAX - duration)
            return std::unexpected(ConsensusError::InvalidHeight);
        IntentEnvelope envelope { .intent   = TransactionIntentV2 { .network_id           = work.network,
                                                                    .sender               = provider.id(),
                                                                    .receiver             = work.network,
                                                                    .amount               = "0",
                                                                    .operation            = operation,
                                                                    .account_nonce        = nonce.value(),
                                                                    .valid_after_height   = height,
                                                                    .expires_after_height = height + duration },
                                  .metadata = std::move(metadata) };
        if (operation == IntentOperation::StorageProof) {
            const auto request = decode_mining_request(envelope);
            if (!request.has_value())
                return std::unexpected(request.error());
            const auto& proof = std::get<MiningProofSubmission>(request.value());
            const auto  epoch = work.epochs.find(proof.epoch);
            if (epoch == work.epochs.end() || !mining_window_accepts(epoch->second, work.section))
                return std::unexpected(ConsensusError::InvalidHeight);
            // A window closes by block time, so its last height is unknown while it is open; a request
            // that outlives it is refused by the state machine like any late proof.
            const auto before = (work.section - epoch->second.proof_first_section) / ShadowSectionInterval;
            const auto after  = epoch->second.proof_last_section != 0
                                    ? (epoch->second.proof_last_section - work.section) / ShadowSectionInterval
                                    : MaximumMiningProofHeights;
            if (height < before || height > UINT64_MAX - after)
                return std::unexpected(ConsensusError::InvalidHeight);
            envelope.intent.valid_after_height   = height - before;
            envelope.intent.expires_after_height = height + after;
        }
        const auto intent = make_intent(std::move(envelope.intent), envelope.metadata, provider);
        if (!intent.has_value())
            return std::unexpected(intent.error());
        envelope.intent           = intent.value();
        auto           scratch    = work;
        const auto     applicable = apply_mining_request(scratch, envelope);
        if (!applicable.has_value())
            return std::unexpected(applicable.error());
        return accept_intent(envelope, true);
    }

    std::uint64_t ConsensusService::epoch() const {
        std::lock_guard lock(mutex_);
        return consensus_ ? consensus_->engine().validators().document().epoch : 0;
    }

    bool ConsensusService::verify_mining_transaction(const Transaction& transaction) const {
        std::lock_guard lock(mutex_);
        const auto      network =
            consensus_ ? consensus_->engine().validators().document().network_id : node_.network_id();
        if (transaction.type() == TransactionType::MiningSettlement) {
            const auto verifier = mining_verifier();
            return verifier.has_value()
                   && verify_mining_settlement_transaction(transaction, network, *verifier.value()).has_value();
        }
        // The state replay checks the amounts; only a final batch adds a release.
        if (transaction.type() == TransactionType::StakeRelease)
            return transaction.receiver() == network && decode_stake_release_transaction(transaction).has_value();
        if (!is_mining_request(transaction.type()))
            return false;
        const auto intent = intent_from_transaction(transaction);
        if (!intent.has_value() || intent.value().intent.network_id != network)
            return false;
        if (transaction.type() == TransactionType::StakeRequest)
            return is_stake_operation(intent.value().intent.operation)
                   && intent.value().intent.operation != IntentOperation::StakeDeposit;
        return decode_mining_request(intent.value()).has_value();
    }

    std::expected<FinalityProof, ConsensusError> ConsensusService::mining_finality(std::uint64_t section) const {
        const auto verifier = mining_verifier();
        if (!verifier.has_value())
            return std::unexpected(verifier.error());
        auto proof = [&]() -> std::expected<std::optional<FinalityProof>, ConsensusError> {
            const auto& bootstrap = consensus_->engine().epoch_bootstrap();
            if (!bootstrap.has_value() || section >= bootstrap.value().first_dag_section)
                return consensus_->engine().finality_proof_for_section(section);
            const auto epoch = consensus_->epoch_at_section(section);
            if (epoch == 0)
                return std::unexpected(ConsensusError::DataUnavailable);
            // The proof of the last block of an epoch is in the start of the next one, also when the blocks are
            // not here
            if (const auto next = consensus_->epoch_starts_after(epoch, 1);
                !next.empty() && next.front().previous_end.has_value()
                && next.front().previous_end.value().finalized_proposal.header.dag_section == section)
                return next.front().previous_end;
            const auto path = directory_ / fmt::format("safety-epoch-{}.sqlite", epoch);
            std::error_code error;
            if (!std::filesystem::is_regular_file(path, error) || error)
                return std::unexpected(ConsensusError::StorageUnavailable);
            SafetyStore store(path);
            const auto  opened = store.open_past();
            if (!opened.has_value())
                return std::unexpected(opened.error());
            return store.load_finality_proof_for_section(section);
        }();
        if (!proof.has_value())
            return std::unexpected(proof.error());
        if (!proof.value().has_value())
            return std::unexpected(ConsensusError::DataUnavailable);
        if (proof.value().value().finalized_proposal.header.dag_section != section
            || !verifier.value()->verify_finality_proof(proof.value().value()))
            return std::unexpected(ConsensusError::InvalidProof);
        return std::move(proof.value().value());
    }

    std::expected<void, ConsensusError> ConsensusService::initialize_mining_state() const {
        if (finalized_mining_.has_value())
            return { };
        if (!consensus_)
            return std::unexpected(ConsensusError::InvalidEpoch);
        const auto verifier = mining_verifier();
        if (!verifier.has_value())
            return std::unexpected(verifier.error());
        const auto& network  = consensus_->engine().validators().document().network_id;
        const auto  boundary = consensus_->configuration().activation_dag_section;
        const auto  initial  = start_mining_state(consensus_->start());
        if (!initial.has_value())
            return std::unexpected(initial.error());
        MiningSnapshot  snapshot { { }, initial.value() };
        ProofHistory    previous_proof_history;
        std::uint64_t   snapshot_height = 0;
        const auto      path            = directory_ / MiningSnapshotFile;
        std::error_code error;
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        // A tip snapshot authenticates the current stake, but not the stake at each recorded rotation: it is
        // enough only after this node derived them all. Without it a start took a minute for each hour of the
        // chain
        const bool  exists             = consensus_->rotations_derived() && std::filesystem::exists(path, error);
        std::size_t verified_rotations = 0;
        // The start of the epoch that the replay is in, and the next one
        std::vector<EpochStartV1> starts;
        const auto                load_starts = [&](std::uint64_t epoch) {
            if (epoch != 0 && (starts.empty() || starts.front().validators.epoch != epoch))
                starts = consensus_->epoch_starts_after(epoch - 1, 2);
            return epoch != 0 && !starts.empty() && starts.front().validators.epoch == epoch;
        };
#else
        const bool      exists = std::filesystem::exists(path, error);
#endif
        if (error)
            return std::unexpected(ConsensusError::StorageFailure);
        bool          from_snapshot    = false;
        std::uint64_t replayed_heights = 0;
        // The snapshot is derived state. One that no longer matches this node's finality (a consensus store reset
        // under it, a copy from another node) stopped every checkpoint for good; rebuilt from the installed
        // history as when it is missing, it costs one replay
        const auto load_snapshot = [&]() -> std::expected<std::pair<MiningSnapshot, std::uint64_t>, ConsensusError> {
            // Read at most the fixed budget, including when the file changes during the read.
            std::ifstream input(path, std::ios::binary);
            if (!input)
                return std::unexpected(ConsensusError::StorageUnavailable);
            std::string bytes(MaximumMiningSnapshotBytes + 1, '\0');
            input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            bytes.resize(static_cast<std::size_t>(input.gcount()));
            if (input.bad() || bytes.size() > MaximumMiningSnapshotBytes
                || !MessagePack::has_bounded_structure(bytes, 1048576, MaximumMiningRegistrations, 32))
                return std::unexpected(ConsensusError::StorageFailure);
            const auto decoded = MessagePack::deserialize<MiningSnapshot>(bytes);
            if (!decoded.has_value() || MessagePack::serialize(decoded.value()) != bytes)
                return std::unexpected(ConsensusError::StorageFailure);
            const auto& loaded = decoded.value();
            // The older root cannot authenticate the signals carried across the activation section.
            if (loaded.state.section < rules_signals_commitment_section())
                return std::unexpected(ConsensusError::InvalidProof);
            const auto root = mining_state_root(loaded.state);
            if (loaded.state.network != network || loaded.state.section < boundary || root.empty()
                || loaded.state.emission_policy_hash != mining_policy_hash(consensus_->mining_policy()))
                return std::unexpected(ConsensusError::InvalidRoot);
            const auto proof = mining_finality(loaded.state.section);
            if (!proof.has_value() || loaded.header_hash != hash_header(proof.value().finalized_proposal.header)
                || proof.value().finalized_proposal.state.mining_state_root != root
                || !valid_proof_history(proof.value().finalized_proposal.state.proof_history))
                return std::unexpected(ConsensusError::InvalidProof);
            const auto height = proof.value().finalized_proposal.header.height;
            const auto applied =
                applied_checkpoint_.has_value()
                    ? applied_checkpoint_.value().height
                    : std::max<std::uint64_t>(1, consensus_->configuration().activation_height) - 1;
            if (height > applied && height - applied > 1)
                return std::unexpected(ConsensusError::InvalidHeight);
            if (applied_checkpoint_.has_value() && height == applied
                && loaded.header_hash != applied_checkpoint_.value().header_hash)
                return std::unexpected(ConsensusError::InvalidProof);
            previous_proof_history = proof.value().finalized_proposal.state.proof_history;
            return std::pair { loaded, height };
        };
        if (exists) {
            const auto loaded = load_snapshot();
            if (loaded.has_value()) {
                snapshot        = loaded.value().first;
                snapshot_height = loaded.value().second;
                from_snapshot   = true;
#ifndef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            } else if (loaded.error() != ConsensusError::InvalidProof
                       && loaded.error() != ConsensusError::InvalidHeight) {
                // A damaged or incompatible file is not silently replaced
                return std::unexpected(loaded.error());
#endif
            } else {
                eWarning("[Shadow] The mining snapshot does not match this node's finality (error {}): rebuilding it "
                         "from the installed history",
                         std::to_underlying(loaded.error()));
                auto stale = path;
                stale += ".stale";
                std::filesystem::rename(path, stale, error);
            }
        }
        // Recover a missing or older derived snapshot once from authenticated installed history.
        // This never resets counters when an applied checkpoint already exists.
        while (applied_checkpoint_.has_value() && snapshot_height < applied_checkpoint_.value().height) {
            auto section = snapshot.state.section;
            if (!snapshot.header_hash.empty()) {
                if (section > UINT64_MAX - ShadowSectionInterval)
                    return std::unexpected(ConsensusError::InvalidHeight);
                section += ShadowSectionInterval;
            }
            const auto proof = mining_finality(section);
            if (!proof.has_value())
                return std::unexpected(proof.error());
            const auto& proposal = proof.value().finalized_proposal;
            if (proposal.header.height > applied_checkpoint_.value().height)
                break;
            const auto& committed_history = proposal.state.proof_history;
            if (proposal.parent_certificate.phase == Phase::Genesis)
                previous_proof_history = { };
            else if (committed_history.samples != previous_proof_history.samples)
                return std::unexpected(ConsensusError::InvalidProof);
            std::vector<std::string> proof_leaves;
            if (section != boundary || !snapshot.header_hash.empty()) {
                const auto batch = node_.dag()->build_shadow_batch(SectionId(proposal.batch.first_section),
                                                                   SectionId(proposal.batch.last_section),
                                                                   hash_header(proposal.header),
                                                                   proposal.batch.parent_time);
                if (!batch.has_value()
                    || hash_batch_manifest(batch.value().manifest) != proposal.header.batch_root)
                    return std::unexpected(ConsensusError::DataUnavailable);
                if (committed_history.samples != 0) {
                    for (const auto& [_, bytes] : batch.value().sections) {
                        const auto decoded = Json::deserialize<Section>(bytes);
                        if (!decoded.has_value())
                            return std::unexpected(ConsensusError::InvalidProof);
                        for (const auto& transaction : decoded.value().transactions)
                            if (auto leaf = storage_proof_leaf(transaction); leaf.has_value())
                                proof_leaves.push_back(std::move(leaf.value()));
                    }
                }
                const StakeReleaseCommittees* committees = nullptr;
#ifdef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
                if (!load_starts(proposal.header.epoch))
                    return std::unexpected(ConsensusError::InvalidEpoch);
                const auto&                  epoch_start = starts.front();
                const StakeReleaseCommittees historical { epoch_start.validators, epoch_start.next_validators };
                committees = &historical;
#endif
                auto replayed = replay_mining_batch(
                    std::move(snapshot.state),
                    consensus_->mining_policy(),
                    batch.value(),
                    [&](auto target) {
                        return branch_finality(proposal.parent_certificate, target);
                    },
                    *verifier.value(),
                    nullptr,
                    nullptr,
                    committees);
                if (!replayed.has_value())
                    return std::unexpected(replayed.error());
                snapshot.state = std::move(replayed.value());
            }
            if (committed_history.samples != 0) {
                const auto rebuilt =
                    extend_proof_history(previous_proof_history, committed_history.samples, proof_leaves);
                if (!rebuilt.has_value() || rebuilt.value() != committed_history)
                    return std::unexpected(ConsensusError::InvalidProof);
            }
            previous_proof_history = committed_history;
            if (proposal.state.mining_state_root != mining_state_root(snapshot.state))
                return std::unexpected(ConsensusError::InvalidRoot);
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            if (proposal.header.height == proposal.header.last_height) {
                if (!load_starts(proposal.header.epoch))
                    return std::unexpected(ConsensusError::InvalidEpoch);
                // The last epoch has no next one yet
                if (starts.size() == 2) {
                    const auto& previous   = starts.front();
                    const auto& transition = starts.back();
                    const auto  rotation   = derive_safe_epoch_rotation(consensus_->start(),
                                                                     previous.validators,
                                                                     previous.next_validators,
                                                                     proposal,
                                                                     snapshot.state);
                    if (!rotation.has_value() || !transition.previous_end.has_value()
                        || hash_header(transition.previous_end.value().finalized_proposal.header)
                               != hash_header(proposal.header)
                        || hash_validator_set(rotation.value().validators)
                               != hash_validator_set(transition.next_validators))
                        return std::unexpected(ConsensusError::InvalidValidatorSet);
                    ++verified_rotations;
                }
            }
#endif
            snapshot.header_hash = hash_header(proposal.header);
            snapshot_height      = proposal.header.height;
            ++replayed_heights;
            if (proposal.header.height == applied_checkpoint_.value().height) {
                if (snapshot.header_hash != applied_checkpoint_.value().header_hash)
                    return std::unexpected(ConsensusError::InvalidProof);
                break;
            }
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        if (!from_snapshot && verified_rotations + 1 != consensus_->epoch_count())
            return std::unexpected(ConsensusError::InvalidEpoch);
#endif
        if (!snapshot.header_hash.empty()) {
            const auto bytes = MessagePack::serialize(snapshot);
            if (bytes.size() > MaximumMiningSnapshotBytes || !FileIo::write_atomic(path, bytes).has_value())
                return std::unexpected(ConsensusError::StorageFailure);
            saved_mining_section_ = snapshot.state.section;
        }
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
        if (!consensus_->rotations_derived())
            consensus_->mark_rotations_derived();
#endif
        if (replayed_heights != 0)
            eInfo("[Shadow] The mining state is ready: {} heights replayed from {}",
                  replayed_heights,
                  from_snapshot ? "the saved state" : "the start of the chain");
        finalized_mining_ = std::move(snapshot);
        return { };
    }

    std::expected<std::shared_ptr<const MiningState>, ConsensusError> ConsensusService::mining_state_for(
        const QuorumCertificate& parent,
        std::size_t              depth) const {
        const auto initialized = initialize_mining_state();
        if (!initialized.has_value())
            return std::unexpected(initialized.error());
        const auto state_of = [](const SharedMiningState& projection) {
            return std::shared_ptr<const MiningState>(projection, &projection->state);
        };
        if (parent.phase == Phase::Genesis) {
            const auto& bootstrap = consensus_->engine().epoch_bootstrap();
            // The mining state of the first epoch starts at the activation section: its first block is
            // the end of the history before the start document.
            const auto boundary = bootstrap.has_value() && bootstrap.value().previous_epoch != 0
                                      ? bootstrap.value().first_dag_section - 1
                                      : consensus_->configuration().activation_dag_section;
            if (finalized_mining_.value().state.section != boundary)
                return std::unexpected(ConsensusError::InvalidParent);
            return std::make_shared<const MiningState>(finalized_mining_.value().state);
        }
        if (parent.header_hash == finalized_mining_.value().header_hash)
            return std::make_shared<const MiningState>(finalized_mining_.value().state);
        const auto cached = staged_mining_.find(parent.header_hash);
        if (cached != staged_mining_.end())
            return state_of(cached->second);
        if (depth >= MaximumStagedAncestors)
            return std::unexpected(ConsensusError::InvalidParent);
        const auto proposal = consensus_->engine().proposal_for(parent.header_hash);
        const auto batch    = consensus_->engine().batch_for(parent.header_hash);
        if (!proposal.has_value() || !batch.has_value())
            return std::unexpected(ConsensusError::DataUnavailable);
        if (proposal.value().header.height != parent.height
            || batch.value().manifest.last_section < finalized_mining_.value().state.section)
            return std::unexpected(ConsensusError::InvalidParent);
        const auto projected = project_mining_state(batch.value(), proposal.value().parent_certificate, depth + 1);
        if (!projected.has_value())
            return std::unexpected(projected.error());
        if (projected.value()->root != proposal.value().state.mining_state_root)
            return std::unexpected(ConsensusError::InvalidRoot);
        if (staged_mining_.size() >= MaximumCachedMiningStates)
            staged_mining_.erase(staged_mining_.begin());
        staged_mining_.insert_or_assign(parent.header_hash, projected.value());
        return state_of(projected.value());
    }

    std::expected<ConsensusService::SharedMiningState, ConsensusError> ConsensusService::project_mining_state(
        const SectionBatchData&  batch,
        const QuorumCertificate& parent,
        std::size_t              depth) const {
        // A leader and a validator check one batch several times, and each time copied and hashed all
        // registered files. The manifest is not enough for the key: it does not contain the sections.
        const auto key = Utils::calculate_hash(hash_certificate(parent) + hash_batch_manifest(batch.manifest)
                                               + calculate_data_root(batch.sections));
        if (const auto known = projected_mining_.find(key); known != projected_mining_.end())
            return known->second;
        const auto state = mining_state_for(parent, depth);
        if (!state.has_value())
            return std::unexpected(state.error());
        auto projection = std::make_shared<MiningProjection>();
        const auto& bootstrap = consensus_->engine().epoch_bootstrap();
        if (parent.phase == Phase::Genesis && (!bootstrap.has_value() || bootstrap.value().previous_epoch == 0)
            && batch.manifest.last_section == consensus_->configuration().activation_dag_section) {
            if (has_mining_records(batch))
                return std::unexpected(ConsensusError::InvalidIntent);
            projection->state = *state.value();
        } else {
            const auto verifier = mining_verifier();
            if (!verifier.has_value())
                return std::unexpected(verifier.error());
            const StakeReleaseCommittees committees { consensus_->engine().validators().document(),
                                                      consensus_->next_validators() };
            auto                         replayed = replay_mining_batch(
                *state.value(),
                consensus_->mining_policy(),
                batch,
                [&](auto section) {
                    return branch_finality(parent, section);
                },
                *verifier.value(),
                nullptr,
                nullptr,
                &committees);
            if (!replayed.has_value())
                return std::unexpected(replayed.error());
            projection->state = std::move(replayed.value());
        }
        projection->root = mining_state_root(projection->state);
        if (projected_mining_.size() >= MaximumCachedMiningStates)
            projected_mining_.erase(std::ranges::min_element(projected_mining_, {}, [](const auto& entry) {
                return entry.second->state.section;
            }));
        projected_mining_.insert_or_assign(key, projection);
        return projection;
    }

    std::expected<std::optional<FinalityProof>, ConsensusError> ConsensusService::branch_finality(
        const QuorumCertificate& parent,
        std::uint64_t            section) const {
        std::array<Proposal, 3> blocks;
        auto                    certificate = parent;
        for (std::size_t index = blocks.size(); index-- > 0;) {
            // An earlier epoch can be final here, but its blocks are not on this branch.
            if (certificate.phase == Phase::Genesis)
                return std::optional<FinalityProof> {};
            auto block = consensus_ ? consensus_->engine().proposal_for(certificate.header_hash) : std::nullopt;
            if (!block.has_value()) {
                // Old heights are replayed at a start, after the engine has removed them from memory.
                auto proof = mining_finality(section + index * ShadowSectionInterval);
                if (!proof.has_value()
                    || hash_header(proof.value().finalized_proposal.header) != certificate.header_hash)
                    return std::unexpected(ConsensusError::DataUnavailable);
                block = std::move(proof.value().finalized_proposal);
            }
            certificate   = block.value().parent_certificate;
            blocks[index] = std::move(block.value());
        }
        if (blocks.front().header.dag_section != section)
            return std::unexpected(ConsensusError::InvalidParent);
        if (!consecutive_views(blocks[0], blocks[1], blocks[2]))
            return std::optional<FinalityProof> {};
        return FinalityProof { .finalized_proposal   = std::move(blocks[0]),
                               .descendants          = { std::move(blocks[1]), std::move(blocks[2]) },
                               .decision_certificate = parent };
    }

    std::expected<std::optional<Transaction>, ConsensusError> ConsensusService::next_mining_settlement(
        const MiningState&       state,
        const QuorumCertificate& parent,
        std::uint64_t            first_section) const {
        for (const auto& [epoch, frozen] : state.epochs) {
            const auto settlement = mining_settlement_section(frozen);
            if (!settlement.has_value() || settlement.value() != first_section)
                continue;
            const auto verifier = mining_verifier();
            const auto closure  = branch_finality(parent, frozen.proof_last_section);
            if (!verifier.has_value() || !closure.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            if (!closure.value().has_value())
                continue;
            auto       settled = frozen;
            const auto valid   = settle_mining_epoch(settled, closure.value().value(), *verifier.value());
            if (!valid.has_value())
                return std::unexpected(valid.error());
            if (settled.rewards.empty())
                return std::optional<Transaction> { };
            if (!finalized_mining_.has_value()
                || finalized_mining_.value().state.section != frozen.proof_last_section)
                return std::unexpected(ConsensusError::DataUnavailable);
            const auto witness = make_mining_epoch_witness(finalized_mining_.value().state, epoch);
            if (!witness.has_value())
                return std::unexpected(witness.error());
            const auto transaction =
                make_mining_settlement_transaction({ witness.value(), closure.value().value() });
            if (!transaction.has_value())
                return std::unexpected(transaction.error());
            return std::optional<Transaction> { transaction.value() };
        }
        return std::optional<Transaction> { };
    }

    std::expected<void, ConsensusError> ConsensusService::persist_mining_state(const FinalityProof& proof,
                                                                               MiningState          state) {
        const auto initialized = initialize_mining_state();
        if (!initialized.has_value())
            return std::unexpected(initialized.error());
        const auto& proposal = proof.finalized_proposal;
        const auto  header   = hash_header(proposal.header);
        if (finalized_mining_.value().header_hash == header)
            return { };
        MiningSnapshot snapshot { header, std::move(state) };
        // The snapshot grows to megabytes and was rewritten durably at every height. A full DAG replays
        // the heights after an older snapshot on start, so write it when a payout changes it and
        // every MiningSnapshotHeights otherwise. A light node cannot rebuild batches and writes each one.
        // Behind the network the payouts come many a second, and each file waited for the disk: a tenth of a catch-up
        const bool due = node_.dag()->mode() != DagMode::Full
                         || proposal.header.height % MiningSnapshotHeights == 0
                         || (finalized_mining_.value().state.section < rules_signals_commitment_section()
                             && snapshot.state.section >= rules_signals_commitment_section())
                         || (snapshot.state.minted_units != finalized_mining_.value().state.minted_units
                             && !catching_up());
        if (due) {
            const auto bytes = MessagePack::serialize(snapshot);
            if (bytes.size() > MaximumMiningSnapshotBytes
                || !FileIo::write_atomic(directory_ / MiningSnapshotFile, bytes).has_value())
                return std::unexpected(ConsensusError::StorageFailure);
            saved_mining_section_ = snapshot.state.section;
        }
        finalized_mining_ = std::move(snapshot);
        // Each kept state depends only on its batch and ancestry, so states above the
        // finalized section stay valid. Clearing them all made
        // the next mining_state_for() replay a batch this node had just projected.
        const auto old = [section = finalized_mining_.value().state.section](const auto& entry) {
            return entry.second->state.section <= section;
        };
        std::erase_if(staged_mining_, old);
        std::erase_if(projected_mining_, old);
        return { };
    }
} // namespace ExtraChain::Consensus
