#include "consensus/consensus_service.h"

#include <algorithm>
#include <filesystem>
#include <set>
#include <tuple>

#include "chain/dag.h"
#include "chain/actor_index.h"
#include "contracts/contract_manager.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "network/wire_format.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        LightContractSnapshotV1 snapshot_header(const Contracts::ContractSummary& summary) {
            return {
                .contract_id      = summary.contract_id,
                .owner_id         = summary.owner_id,
                .kind             = summary.kind,
                .language         = summary.language,
                .version          = summary.version,
                .revision         = summary.revision,
                .module_hash      = summary.module_hash,
                .state_hash       = summary.state_hash,
                .transaction_hash = summary.transaction_hash,
                .section          = summary.section,
            };
        }
    } // namespace

    std::expected<LightAnswer, ConsensusError> ConsensusService::balance_snapshot(
        const LightSnapshotRequestV1& request) const {
        std::lock_guard lock(mutex_);
        if (!consensus_ || node_.dag()->mode() != DagMode::Full)
            return std::unexpected(ConsensusError::NotReady);
        if (request.owners.size() > MaximumLightContracts || request.contracts.size() > MaximumLightContracts
            || request.intents.size() > MaximumLightReceipts || request.taken_nonces.size() > MaximumLightReceipts)
            return std::unexpected(ConsensusError::DataTooLarge);
        const auto height = consensus_->engine().safety_state().finalized_height;
        if (height == 0)
            return std::unexpected(ConsensusError::NotReady);
        const auto proofs = consensus_->engine().finality_proofs_after(height - 1, 1);
        if (!proofs.has_value() || proofs.value().empty())
            return std::unexpected(ConsensusError::DataUnavailable);
        const auto& proof = proofs.value().front();
        if (proof.finalized_proposal.header.height != height)
            return std::unexpected(ConsensusError::InvalidHeight);
        BalanceSnapshotV2 result {
            .balances =
                node_.dag()->calculate_every_balance(SectionId(proof.finalized_proposal.header.dag_section)),
            .proof  = proof,
            .nonces = committed_nonces_,
        };
        std::erase_if(result.nonces, [](const auto& entry) {
            return entry.second == 0;
        });
        if (result.balances.size() > MaximumSnapshotBalances || result.nonces.size() > MaximumSnapshotBalances
            || balance_snapshot_root(result.balances, result.nonces)
                   != proof.finalized_proposal.state.account_state_root)
            return std::unexpected(ConsensusError::InvalidRoot);
        std::map<std::string, Contracts::ContractSummary> catalog;
        Contracts::ContractCatalogFilter                  filter { .limit = 100 };
        do {
            const auto page = node_.dag()->cache().list_contracts(filter);
            for (const auto& summary : page.items) {
                if (summary.section <= proof.finalized_proposal.header.dag_section)
                    catalog.insert_or_assign(summary.contract_id, summary);
            }
            filter.cursor = page.next_cursor;
        } while (filter.cursor.has_value());
        std::vector<std::pair<std::string, std::string>> entries;
        entries.reserve(catalog.size());
        for (const auto& [id, summary] : catalog)
            entries.emplace_back(id, contract_snapshot_value(snapshot_header(summary)));
        if (segmented_state_root("contracts", entries) != proof.finalized_proposal.state.contract_state_root)
            return std::unexpected(ConsensusError::DataUnavailable);
        std::vector<std::string> selected;
        for (const auto& id : request.contracts) {
            if (catalog.contains(id.to_string()) && std::ranges::find(selected, id.to_string()) == selected.end())
                selected.push_back(id.to_string());
        }
        for (const auto& [id, summary] : catalog) {
            const auto owner = ActorId::create(summary.owner_id);
            if (selected.size() >= MaximumLightContracts)
                break;
            if (owner.has_value() && std::ranges::find(request.owners, owner.value()) != request.owners.end()
                && std::ranges::find(selected, id) == selected.end())
                selected.push_back(id);
        }
        for (const auto& id : selected) {
            const auto& summary = catalog.at(id);
            const auto  record  = node_.contract_manager()->inspect(id);
            if (!record.has_value() || record.value().active_version != summary.version
                || record.value().versions.size() < summary.version)
                return std::unexpected(ConsensusError::DataUnavailable);
            const auto& active = record.value().versions.at(summary.version - 1);
            if (active.revisions.empty() || active.revisions.back().transaction_hash != summary.transaction_hash)
                return std::unexpected(ConsensusError::DataUnavailable);
            const auto transaction =
                node_.dag()->find_transaction(SectionId(summary.section), summary.transaction_hash);
            const auto inclusion = make_state_entry_proof("contracts", entries, id);
            if (!transaction.has_value() || !inclusion.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            auto snapshot        = snapshot_header(summary);
            snapshot.module      = active.module;
            snapshot.state       = active.revisions.back().state;
            snapshot.transaction = transaction.value();
            snapshot.proof       = inclusion.value();
            if (!verify_contract_snapshot(snapshot, proof.finalized_proposal.state.contract_state_root)
                     .has_value())
                return std::unexpected(ConsensusError::InvalidProof);
            result.contracts.push_back(std::move(snapshot));
        }
        std::set<std::string> included;
        for (const auto& hash : request.intents) {
            if (hash.size() != 64 || !included.insert(hash).second)
                continue;
            auto receipt = consensus_->engine().transaction_inclusion_proof(hash);
            // A refused request is in its batch under another leaf
            if (receipt.has_value() && !receipt.value().has_value())
                receipt = consensus_->engine().transaction_inclusion_proof(rejected_intent_leaf(hash));
            if (receipt.has_value() && receipt.value().has_value())
                result.receipts.push_back(receipt.value().value());
        }
        // Another device of the account took the nonce of a request of the client: the client signs its transfer
        // again only with this proof, a missing one must not send it twice
        for (const auto& [sender, nonce] : request.taken_nonces) {
            if (result.receipts.size() >= MaximumLightReceipts)
                break;
            const auto holder = intent_store_ ? intent_store_->nonce_holder(sender, nonce)
                                              : std::expected<std::optional<TransactionIntentV2>, ConsensusError> {};
            if (!holder.has_value() || !holder.value().has_value())
                continue;
            const auto hash = hash_intent(holder.value().value());
            if (!included.insert(hash).second)
                continue;
            auto receipt = consensus_->engine().transaction_inclusion_proof(hash);
            if (receipt.has_value() && !receipt.value().has_value())
                receipt = consensus_->engine().transaction_inclusion_proof(rejected_intent_leaf(hash));
            if (!receipt.has_value() || !receipt.value().has_value() || receipt.value().value().height > height)
                continue;
            result.receipts.push_back(receipt.value().value());
            result.holders.push_back(holder.value().value());
        }
        balance_journal_.advance(height, result.balances, result.nonces);
        LightAnswer answer { .snapshot = std::move(result) };
        if (request.format != 0 && request.base_height != 0 && balance_journal_.covers(request.base_height)) {
            answer.base_height = request.base_height;
            std::tie(answer.snapshot.balances, answer.snapshot.nonces) =
                balance_journal_.changes_after(request.base_height);
        }
        return answer;
    }

    std::expected<BalanceSnapshotV2, std::string> ConsensusService::complete_light_answer(LightAnswer answer) {
        if (answer.base_height == 0)
            return std::move(answer.snapshot);
        std::lock_guard lock(mutex_);
        const auto      lost = [this](std::string reason) {
            light_base_lost_ = true;
            return std::unexpected(std::move(reason));
        };
        if (!light_snapshot_.has_value())
            return lost("changes to balances that are not held here");
        const auto held = light_snapshot_.value().proof.finalized_proposal.header.height;
        if (answer.base_height > held)
            return lost(
                fmt::format("changes after height {}, the balances here are of {}", answer.base_height, held));
        const auto merge = [](auto rows, const auto& changes) {
            for (const auto& [key, value] : changes) {
                if (value == 0)
                    rows.erase(key);
                else
                    rows.insert_or_assign(key, value);
            }
            return rows;
        };
        answer.snapshot.balances = merge(light_snapshot_.value().balances, answer.snapshot.balances);
        answer.snapshot.nonces   = merge(light_snapshot_.value().nonces, answer.snapshot.nonces);
        if (balance_snapshot_root(answer.snapshot.balances, answer.snapshot.nonces)
            != answer.snapshot.proof.finalized_proposal.state.account_state_root)
            return lost(fmt::format("the changes after height {} do not give the root", answer.base_height));
        return std::move(answer.snapshot);
    }

    std::expected<void, ConsensusError> ConsensusService::activate_light(const ActorId& expected_network) {
        auto verifier = load_light_verifier();
        if (!verifier.has_value())
            return std::unexpected(verifier.error());
        if (!expected_network.is_zero()
            && verifier.value().snapshot().active_validators.network_id != expected_network)
            return std::unexpected(ConsensusError::InvalidNetwork);
        if (node_.network_id().is_zero())
            node_.actor_index()->set_network_id(verifier.value().snapshot().active_validators.network_id);
        light_verifier_ = std::move(verifier.value());
        if (!intent_store_)
            intent_store_ = std::make_unique<IntentStore>(directory_ / "intent-pool.sqlite");
        const auto opened = intent_store_->open();
        if (!opened.has_value())
            return std::unexpected(opened.error());
        if (connections_.empty()) {
            connections_.emplace_back(node_.network()->socket_activated_event().subscribe(
                [this](const std::string&, const std::string& identifier) {
                    peer_connected(identifier);
                }));
        }
        std::error_code error;
        const auto      path = directory_ / "light-state.msgpack";
        if (!std::filesystem::exists(path, error))
            return error ? std::expected<void, ConsensusError>(std::unexpected(ConsensusError::StorageFailure))
                         : std::expected<void, ConsensusError> {};
        const auto size = std::filesystem::file_size(path, error);
        if (error || size == 0 || size > MaximumBalanceSnapshotBytes)
            return std::unexpected(ConsensusError::StorageFailure);
        const auto bytes = FileIo::read_all(path);
        if (!bytes.has_value())
            return std::unexpected(ConsensusError::StorageFailure);
        const auto stored = decode_light_answer(bytes.value());
        // The stored snapshot only caches the last peer answer; without it the client waits for the next one.
        if (!stored.has_value() || !apply_light_snapshot(stored.value().snapshot, false).has_value())
            eLog("[Shadow] Stored light snapshot cannot be applied; waiting for a peer snapshot");
        return {};
    }

    std::expected<void, std::string> ConsensusService::apply_light_snapshot(const BalanceSnapshotV2& snapshot,
                                                                            bool                     persist) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        if (!light_verifier_.has_value() || !intent_store_) {
            return std::unexpected("the light client is not ready");
        }
        const auto& header = snapshot.proof.finalized_proposal.header;
        // Three of four answers were refused every 15 s for a day, and the line did not say why
        const auto trusted = fmt::format("trusted height {} of epoch {}",
                                         light_verifier_.value().trusted_height(),
                                         light_verifier_.value().snapshot().active_validators.epoch);
        if (!verify_balance_snapshot(snapshot, light_verifier_.value())) {
            return std::unexpected(fmt::format("its finality proof at height {} of epoch {} does not verify, {}",
                                               header.height,
                                               header.epoch,
                                               trusted));
        }
        auto verifier = light_verifier_.value();
        if (const auto advanced = verifier.advance(snapshot.proof); !advanced.has_value()) {
            return std::unexpected(fmt::format("height {} of epoch {} does not follow the {} (error {})",
                                               header.height,
                                               header.epoch,
                                               trusted,
                                               std::to_underlying(advanced.error())));
        }
        if (persist) {
            const auto bytes = encode_light_answer(snapshot);
            if (bytes.empty() || bytes.size() > MaximumBalanceSnapshotBytes
                || !FileIo::write_atomic(directory_ / "light-state.msgpack", { bytes.data(), bytes.size() })
                        .has_value()
                || !verifier.save(directory_ / "light-client.msgpack").has_value()) {
                return std::unexpected("it could not be stored");
            }
        }
        const auto start = verifier.snapshot().start;
        const auto stored =
            intent_store_->apply_verified_light_state(snapshot.nonces,
                                                      snapshot.receipts,
                                                      snapshot.holders,
                                                      start.has_value() ? hash_start_document(start.value())
                                                                        : std::string());
        if (!stored.has_value()) {
            return std::unexpected(fmt::format("its nonces and receipts could not be stored (error {})",
                                               std::to_underlying(stored.error())));
        }
        const bool advanced = !light_snapshot_.has_value()
                              || snapshot.proof.finalized_proposal.header.height
                                     > light_snapshot_.value().proof.finalized_proposal.header.height;
        committed_nonces_         = snapshot.nonces;
        light_verifier_           = std::move(verifier);
        light_snapshot_           = snapshot;
        light_base_lost_          = false;
        if (persist)
            light_snapshot_received_ = std::chrono::steady_clock::now();
        pending_intents_restored_ = false;
        intent_pool_.discard_committed(committed_nonces_);
        if (!snapshot.holders.empty())
            node_.replace_displaced_intents();
        if (advanced && restore_pending_intents().has_value()) {
            for (const auto& envelope :
                 intent_pool_.ready(committed_nonces_, intent_height(), 64, 4 * 1024 * 1024))
                node_.network()->send_message(envelope,
                                              MessageType::ConsensusIntent,
                                              SendMode::Broadcast,
                                              MessageStatus::NoStatus);
        }
        return {};
    }

    std::expected<void, std::string> ConsensusService::accept_balance_snapshot(const BalanceSnapshotV2& snapshot) {
        std::lock_guard lock(mutex_);
        if (node_.dag()->mode() != DagMode::Light
            || snapshot.proof.finalized_proposal.header.network_id != node_.network_id()) {
            return std::unexpected("it is of another network");
        }
        if (!light_verifier_.has_value()) {
            if (const auto activated = activate_light(); !activated.has_value()) {
                return std::unexpected(fmt::format("the light client cannot start (error {})",
                                                   std::to_underlying(activated.error())));
            }
        }
        const auto trusted = light_verifier_.value().snapshot();
        if (snapshot.proof.finalized_proposal.header.epoch > trusted.active_validators.epoch
            && trusted.start.has_value()) {
            request_light_history();
            return std::unexpected(fmt::format("its epoch {} is after the trusted epoch {}: the history is asked",
                                               snapshot.proof.finalized_proposal.header.epoch,
                                               trusted.active_validators.epoch));
        }
        return apply_light_snapshot(snapshot, true);
    }

    std::optional<std::uint64_t> ConsensusService::verified_light_section() const {
        std::lock_guard lock(mutex_);
        if (!light_snapshot_.has_value())
            return std::nullopt;
        return light_snapshot_.value().proof.finalized_proposal.header.dag_section;
    }

    // Until a snapshot arrives the client asks every half a minute, since an answer can be lost while a fresh
    // node is busy with its first sync; for some minutes after its own intent, until it is final; otherwise
    // rarely, as a snapshot carries every balance of the network
    bool ConsensusService::light_refresh_due() {
        std::lock_guard lock(mutex_);
        if (node_.dag()->mode() != DagMode::Light || !light_verifier_.has_value() || !intent_store_)
            return false;
        const auto now      = std::chrono::steady_clock::now();
        const auto since    = [&](const std::optional<std::chrono::steady_clock::time_point>& moment) {
            return moment.has_value() ? now - moment.value() : std::chrono::steady_clock::duration::max();
        };
        // A transfer of this client is final some 5 s after it is sent, and only a snapshot says so
        bool waiting = false;
        if (since(local_intent_sent_) < std::chrono::minutes(5)) {
            const auto pending = intent_store_->load_pending();
            waiting            = pending.has_value() && !pending.value().empty();
        }
        const auto interval = !light_snapshot_received_.has_value() ? std::chrono::seconds(30)
                              : waiting                             ? std::chrono::seconds(3)
                                                                    : std::chrono::seconds(30 * 60);
        // A request without a usable answer is made again after half a minute, not after the whole interval
        const auto repeat = std::min(interval, std::chrono::seconds(30));
        if (since(light_snapshot_received_) < interval || since(light_refresh_asked_) < repeat)
            return false;
        light_refresh_asked_ = now;
        return true;
    }

    bool ConsensusService::light_snapshot_recent() const {
        std::lock_guard lock(mutex_);
        return light_snapshot_received_.has_value()
               && std::chrono::steady_clock::now() - light_snapshot_received_.value() < std::chrono::minutes(1);
    }

    LightSnapshotRequestV1 ConsensusService::light_snapshot_request() const {
        std::lock_guard        lock(mutex_);
        LightSnapshotRequestV1 request;
        std::set<ActorId>      owners;
        std::set<ActorId>      contracts = watched_light_contracts_;
        // A peer must not learn from each request which wallets are of one client: the balances come without names
        const bool names_owners =
            light_contracts_asked_.has_value()
            && std::chrono::steady_clock::now() - light_contracts_asked_.value() < std::chrono::minutes(1);
        if (node_.account_controller()->has_current_profile()) {
            for (const auto& actor : node_.account_controller()->current_profile().actors()) {
                if (actor.type() == ActorType::Service)
                    contracts.insert(actor.id());
                else if (names_owners)
                    owners.insert(actor.id());
            }
        }
        request.format = 1;
        if (light_snapshot_.has_value()) {
            if (!light_base_lost_)
                request.base_height = light_snapshot_.value().proof.finalized_proposal.header.height;
            // The ones found by their owner stay in the list
            for (const auto& contract : light_snapshot_.value().contracts) {
                if (const auto id = ActorId::create(contract.contract_id); id.has_value())
                    contracts.insert(id.value());
            }
        }
        for (const auto& owner : owners) {
            if (request.owners.size() == MaximumLightContracts)
                break;
            request.owners.push_back(owner);
        }
        for (const auto& contract : contracts) {
            if (request.contracts.size() == MaximumLightContracts)
                break;
            request.contracts.push_back(contract);
        }
        if (intent_store_) {
            const auto pending = intent_store_->load_pending();
            if (pending.has_value()) {
                for (const auto& envelope : pending.value()) {
                    if (request.intents.size() == MaximumLightReceipts)
                        break;
                    request.intents.push_back(hash_intent(envelope.intent));
                    // Final without a receipt: it is in a batch the peer could not prove, or another device of
                    // the account took the nonce
                    const auto committed = committed_nonces_.find(envelope.intent.sender);
                    if (committed != committed_nonces_.end()
                        && envelope.intent.account_nonce <= committed->second)
                        request.taken_nonces.emplace_back(envelope.intent.sender, envelope.intent.account_nonce);
                }
            }
        }
        return request;
    }

    void ConsensusService::ask_light_contracts() {
        std::lock_guard lock(mutex_);
        light_contracts_asked_ = std::chrono::steady_clock::now();
    }

    bool ConsensusService::watch_light_contract(const ActorId& contract) {
        bool added = false;
        {
            std::lock_guard lock(mutex_);
            if (!watched_light_contracts_.contains(contract)) {
                if (watched_light_contracts_.size() >= MaximumLightContracts)
                    return false;
                added = watched_light_contracts_.insert(contract).second;
            }
        }
        if (added && node_.dag()->mode() == DagMode::Light) {
            Responder peers(nullptr);
            for (const auto& peer : node_.network()->active_full_peer_identifiers())
                peers.add_identifier(peer);
            node_.dag()->request_light(peers);
        }
        return true;
    }

    std::expected<Contracts::ContractRecord, Contracts::ContractFailure> ConsensusService::light_contract(
        std::string_view contract_id) const {
        std::lock_guard lock(mutex_);
        const auto      unavailable = [] {
            return std::unexpected(Contracts::ContractFailure {
                     .error  = Contracts::ContractError::StorageError,
                     .detail = "Verified contract state is not available. Refresh the contract and try again.",
            });
        };
        if (!light_snapshot_.has_value())
            return unavailable();
        const auto& contracts = light_snapshot_.value().contracts;
        const auto  found     = std::ranges::find(contracts, contract_id, &LightContractSnapshotV1::contract_id);
        if (found == contracts.end())
            return unavailable();
        const auto record =
            verify_contract_snapshot(*found,
                                     light_snapshot_.value().proof.finalized_proposal.state.contract_state_root);
        return record.has_value()
                   ? std::expected<Contracts::ContractRecord, Contracts::ContractFailure>(record.value())
                   : std::expected<Contracts::ContractRecord, Contracts::ContractFailure>(unavailable());
    }

    Contracts::ContractCatalogPage ConsensusService::light_contracts(
        const Contracts::ContractCatalogFilter& filter) const {
        std::lock_guard                lock(mutex_);
        Contracts::ContractCatalogPage page;
        if (!light_snapshot_.has_value())
            return page;
        std::vector<Contracts::ContractSummary> summaries;
        for (const auto& contract : light_snapshot_.value().contracts) {
            if ((!filter.owner_id.has_value() || contract.owner_id == filter.owner_id.value())
                && (!filter.kind.has_value() || contract.kind == filter.kind.value())
                && (!filter.cursor.has_value() || contract.contract_id > filter.cursor.value()))
                summaries.push_back(light_contract_summary(contract));
        }
        std::ranges::sort(summaries, {}, &Contracts::ContractSummary::contract_id);
        const auto limit = std::clamp<std::size_t>(filter.limit, 1, MaximumLightContracts);
        if (summaries.size() > limit) {
            page.next_cursor = summaries[limit - 1].contract_id;
            summaries.resize(limit);
        }
        page.items = std::move(summaries);
        return page;
    }
} // namespace ExtraChain::Consensus
