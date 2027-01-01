/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include <charconv>
#include <cstdlib>
#include <algorithm>
#include <random>
#include <thread>

#include <boost/asio/post.hpp>
#include <fmt/format.h>

#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/base_state.h"
#include "consensus/consensus_service.h"
#include "consensus/thin_history.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "network/wire_format.h"
#include "utils/exc_logs.h"
#include "utils/file_io.h"
#include "utils/hash.h"
#include "utils/serialization.h"

// A new full node takes the signed state of the last finished epoch and goes on from there. Before it replayed
// every block of the chain: 37 minutes for the first 43 hours of a network, and as much again for each two days
// more.
namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view StatePrefix = "base-state-";
        constexpr std::string_view StateSuffix = ".msgpack";
        constexpr std::uint64_t    KeptStates  = 3;
        constexpr auto             AnswerTime  = std::chrono::seconds(8);
        // 256 KB in this time is 4 MB a second
        constexpr auto PauseBetweenParts = std::chrono::milliseconds(60);
        constexpr auto PauseAfterFailure = std::chrono::minutes(1);
        constexpr auto OfferTime         = std::chrono::seconds(2);
        // So many peers name their state at once
        constexpr std::size_t MaximumOffers  = 8;
        constexpr auto        LookAgainAfter = std::chrono::hours(1);
        // A known node has another way to go on, block by block
        constexpr auto PatienceOfNewNode   = std::chrono::minutes(10);
        constexpr auto PatienceOfKnownNode = std::chrono::minutes(2);
        // 32 KB a second: a page of epochs or a part of the state fits into the time for an answer
        constexpr std::uint64_t SlowestPeerBytes = 32 * 1024;
        constexpr std::uint16_t EpochsPerPage    = 16;
        // Fewer epochs are here faster block by block
        constexpr std::uint16_t EpochsWorthReplay  = 6;
        constexpr unsigned      MaximumSilentTurns = 2;

        std::optional<std::uint64_t> number_of(const char* text) {
            if (text == nullptr)
                return std::nullopt;
            const std::string_view view(text);
            std::uint64_t          value  = 0;
            const auto             parsed = std::from_chars(view.data(), view.data() + view.size(), value);
            return parsed.ec == std::errc {} && parsed.ptr == view.data() + view.size() ? std::optional(value)
                                                                                        : std::nullopt;
        }

        // Experimental, both: a start from a state, and how many finished epochs a full node keeps
        bool state_start_enabled() {
            static const bool enabled = number_of(std::getenv("EXC_STATE_START")).value_or(0) == 1;
            return enabled;
        }

        std::optional<std::uint64_t> kept_epochs() {
            static const auto kept = number_of(std::getenv("EXC_KEEP_EPOCHS"));
            return kept.has_value() ? std::optional(std::max<std::uint64_t>(kept.value(), EpochsWorthReplay + 1))
                                    : std::nullopt;
        }

        std::filesystem::path state_path(const std::filesystem::path& directory, std::uint64_t epoch) {
            return directory / fmt::format("{}{}{}", StatePrefix, epoch, StateSuffix);
        }

        std::map<std::uint64_t, std::filesystem::path> stored_states(const std::filesystem::path& directory) {
            std::map<std::uint64_t, std::filesystem::path> states;
            std::error_code                                error;
            for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
                const auto name = entry.path().filename().string();
                if (!name.starts_with(StatePrefix) || !name.ends_with(StateSuffix))
                    continue;
                const auto epoch = number_of(
                    name.substr(StatePrefix.size(), name.size() - StatePrefix.size() - StateSuffix.size())
                        .c_str());
                if (epoch.has_value())
                    states.emplace(epoch.value(), entry.path());
            }
            return states;
        }
    } // namespace

    GenesisCheck ConsensusService::genesis_check() const {
        return [this](const Transaction& genesis) {
            const auto signer = node_.actor_index()->read_actor(genesis.sender(), ActorGetType::NoRequest);
            return signer.has_value() && genesis.verify(signer.value());
        };
    }

    void ConsensusService::keep_base_state() {
        if (!consensus_ || node_.dag()->mode() != DagMode::Full || !finalized_mining_.has_value())
            return;
        const auto& start = consensus_->epochs()->current();
        if (!start.previous_end.has_value())
            return;
        const auto starts = consensus_->epoch_starts_after(start.validators.epoch - 2, 1);
        const auto header = hash_header(start.previous_end.value().finalized_proposal.header);
        if (starts.empty() || finalized_mining_.value().header_hash != header)
            return;
        // Only the copies are made here, under the lock that the next block waits for. To pack and check the state
        // of many accounts takes longer than a block
        const auto& last = start.previous_end.value().finalized_proposal;
        auto        work = std::make_shared<EndedState>(EndedState {
                   .document = consensus_->start(),
                   .before   = starts.front(),
                   .start    = start,
                   .balances = node_.dag()->calculate_every_balance(SectionId(last.header.dag_section)),
                   .nonces   = committed_nonces_,
                   .mining   = finalized_mining_.value().state,
        });
        node_.post_storage([this, work] {
            store_base_state(*work);
        });
    }

    void ConsensusService::store_base_state(EndedState& ended) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        const auto        began = std::chrono::steady_clock::now();
        const auto        epoch = ended.start.validators.epoch;
        const auto&       last  = ended.start.previous_end.value().finalized_proposal;
        const auto        zero  = [](const auto& row) {
            return row.second == 0;
        };
        std::erase_if(ended.balances, zero);
        std::erase_if(ended.nonces, zero);
        auto accounts = pack_balances(ended.balances, ended.nonces);
        auto batch    = node_.dag()->build_shadow_batch(SectionId(last.batch.first_section),
                                                     SectionId(last.batch.last_section),
                                                     hash_header(last.header),
                                                     last.batch.parent_time);
        auto genesis  = node_.dag()->read_section(SectionId(0));
        if (!batch.has_value() || !genesis.has_value() || !accounts.has_value()) {
            eWarning("[Shadow] The state before epoch {} cannot be kept: a part of it is not here", epoch);
            return;
        }
        genesis.value().control.reset();
        const BaseStateV1 state {
            .network_id          = ended.document.network_id,
            .start_document_hash = hash_start_document(ended.document),
            .epoch               = epoch,
            .accounts            = std::move(accounts.value()),
            .mining              = MessagePack::serialize(ended.mining),
            .genesis             = Json::serialize(genesis.value()),
            .last_batch          = std::move(batch.value()),
        };
        // What a new node would refuse is not worth keeping, and the reason belongs in this log
        const auto checked = verify_base_state(state, ended.document, ended.before, ended.start, genesis_check());
        if (!checked.has_value()) {
            if (checked.error() != ConsensusError::NotReady)
                eWarning("[Shadow] The state before epoch {} does not match its signed roots (error {})",
                         epoch,
                         std::to_underlying(checked.error()));
            return;
        }
        const auto bytes = encode_base_state(state);
        if (!FileIo::write_atomic(state_path(directory_, epoch), bytes).has_value()) {
            eWarning("[Shadow] The state before epoch {} could not be stored", epoch);
            return;
        }
        eInfo("[Shadow] The state before epoch {} is kept: {} KB, {} accounts, {} ms",
              epoch,
              bytes.size() / 1024,
              checked.value().balances.size(),
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began)
                  .count());
        auto            states = stored_states(directory_);
        std::error_code error;
        // The record of an epoch goes from the state before it to the one after it, and the blocks go after that
        for (auto oldest = states.begin(); states.size() > std::max(KeptStates, kept_epochs().value_or(0) + 2);
             oldest      = states.erase(oldest))
            std::filesystem::remove(oldest->second, error);
        index_base_states();
        // Every full node makes the records, also one that keeps all blocks: a new node asks for them
        if (state_start_enabled() || kept_epochs().has_value()) {
            // A record is made as soon as a later epoch has chosen its samples, long before the blocks go: a new node
            // would have neither for the days in between
            const bool made = epoch <= ThinChoiceDelay + 1 || thin_history_to(epoch - ThinChoiceDelay);
            if (made && kept_epochs().has_value() && epoch > kept_epochs().value())
                drop_old_history(epoch - kept_epochs().value());
            fetch_thin_history();
        }
    }

    void ConsensusService::begin_thin_history() {
        if (state_start_enabled() || kept_epochs().has_value())
            fetch_thin_history();
    }

    // On the storage worker. The node goes on from the state before this epoch, and the blocks before it go
    void ConsensusService::drop_old_history(std::uint64_t epoch) {
        const auto bytes = FileIo::read_all(state_path(directory_, epoch));
        const auto state = bytes.has_value() ? decode_base_state(bytes.value())
                                             : std::unexpected(ConsensusError::StorageUnavailable);
        if (!state.has_value())
            return;
        const auto section = state.value().last_batch.manifest.last_section;
        if (section < rules_signals_commitment_section())
            return;
        const auto control = node_.dag()->read_control(SectionId(section));
        if (!control.has_value())
            return;
        const auto kept   = node_.dag()->base();
        const auto before = kept == nullptr ? 0 : kept->section;
        if (section <= before)
            return;
        std::uint64_t recorded_from = 0;
        std::uint64_t first          = 1;
        std::uint64_t height         = 0;
        {
            std::lock_guard lock(mutex_);
            if (!consensus_)
                return;
            if (!saved_mining_section_.has_value() || saved_mining_section_.value() < section) {
                eLog("[Shadow] The blocks before epoch {} stay until the mining snapshot reaches section {}",
                     epoch,
                     section);
                return;
            }
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
            if (!consensus_->saved_rotations_derived()) {
                eWarning("[Shadow] The blocks before epoch {} stay until the rotation check is stored", epoch);
                return;
            }
#endif
            read_history_from_records();
            recorded_from = consensus_->epochs()->first_sections().front();
            if (kept != nullptr && kept->prune_from != 0)
                first = std::max<std::uint64_t>(1, consensus_->epochs()->epoch_at_section(before + 1));
            const auto starts = consensus_->epoch_starts_after(epoch - 1, 1);
            height            = starts.empty() ? 0 : starts.front().bootstrap.activation_height;
        }
        // Index the short records before the blocks they replace disappear.
        if (!index_thin_records(first, epoch, section)) {
            eWarning("[Shadow] The blocks before epoch {} stay until the thin records and index hold", epoch);
            return;
        }
        const auto dropped = node_.dag()->drop_history_before({ .section  = section,
                                                                .control  = control.value().control,
                                                                .accounts = state.value().accounts },
                                                              SectionId(recorded_from));
        if (!dropped.has_value()) {
            eWarning("[Shadow] The history before epoch {} stays: {}", epoch, dropped.error());
            return;
        }
        std::error_code error;
        std::size_t     archives = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
            constexpr std::string_view Prefix = "safety-epoch-";
            const auto                 name   = entry.path().filename().string();
            if (!name.starts_with(Prefix))
                continue;
            const auto ended = number_of(name.substr(Prefix.size(), name.find('.') - Prefix.size()).c_str());
            if (ended.has_value() && ended.value() + 1 < epoch) {
                std::error_code removal;
                archives += std::filesystem::remove(entry.path(), removal) ? 1 : 0;
            }
        }
        node_.dag()->forget_controls_before(SectionId(section));
        std::uint64_t receipts = 0;
        for (bool more = height != 0; more;) {
            {
                std::lock_guard lock(mutex_);
                const auto gone = intent_store_ ? intent_store_->forget_receipts_before(height).value_or(0) : 0;
                receipts += gone;
                more = gone != 0 && !leaving_;
            }
            // The next turn took the lock before any vote could: 135,000 answers silenced a validator for 5 s
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        eLog("[Shadow] {} answers of old requests are gone", receipts);
        eInfo("[Shadow] The chain here begins with epoch {} now: {} packs and {} files of older epochs are gone",
              epoch,
              dropped.value(),
              archives);
    }

    // Hashed once: two peers that ask for two states in turn would make this node read and hash both again and
    // again
    void ConsensusService::index_base_states() {
        const auto stored = stored_states(directory_);
        for (const auto& [epoch, path] : stored) {
            {
                std::lock_guard lock(served_states_mutex_);
                if (served_states_.contains(epoch))
                    continue;
            }
            const auto bytes = FileIo::read_all(path);
            if (!bytes.has_value() || bytes.value().empty())
                continue;
            const ServedState state { .size = bytes.value().size(), .hash = Utils::calculate_hash(bytes.value()) };
            std::lock_guard   lock(served_states_mutex_);
            served_states_.insert_or_assign(epoch, state);
        }
        std::lock_guard lock(served_states_mutex_);
        std::erase_if(served_states_, [&](const auto& entry) {
            return !stored.contains(entry.first);
        });
    }

    void ConsensusService::receive_base_state_request(const BaseStateRequest& request,
                                                      const Responder&        responder,
                                                      std::string_view        peer_identifier) {
        {
            std::lock_guard lock(mutex_);
            if (!may_ask(peer_identifier, 4) || !consensus_ || request.protocol_version != ProtocolVersion
                || request.network_id != consensus_->start().network_id
                || request.start_document_hash != hash_start_document(consensus_->start()))
                return;
        }
        // An answer without bytes: this node does not have the state, so the other one asks elsewhere at once
        BaseStateChunk answer {
            .network_id          = request.network_id,
            .start_document_hash = request.start_document_hash,
            .epoch               = request.epoch,
            .offset              = request.offset,
        };
        answer.file = request.file;
        if (request.file != std::to_underlying(HistoryFile::State)) {
            serve_history_file(request, answer);
            responder.send_response(answer,
                                    MessageType::ConsensusBaseStateChunk,
                                    SendMode::Focused,
                                    MessageStatus::Response);
            return;
        }
        {
            std::lock_guard lock(served_states_mutex_);
            const auto      held = request.epoch == 0 && !served_states_.empty() ? std::prev(served_states_.end())
                                                                                 : served_states_.find(request.epoch);
            if (held != served_states_.end()) {
                answer.epoch = held->first;
                answer.size  = held->second.size;
                answer.hash  = held->second.hash;
            }
        }
        if (request.offset < answer.size && request.offset % BaseStateChunkBytes == 0) {
            std::ifstream file(state_path(directory_, answer.epoch), std::ios::binary);
            std::string   bytes(static_cast<std::size_t>(
                                  std::min(BaseStateChunkBytes, answer.size - request.offset)),
                              '\0');
            file.seekg(static_cast<std::streamoff>(request.offset));
            if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
                return;
            answer.bytes = std::move(bytes);
        }
        responder.send_response(answer,
                                MessageType::ConsensusBaseStateChunk,
                                SendMode::Focused,
                                MessageStatus::Response);
    }

    // Written before the first file of the state and removed after the last one. A node that stopped in between
    // has parts of two chains, and nothing but another state start puts them right
    std::filesystem::path ConsensusService::unfinished_state_path() const {
        return directory_ / "state-start.pending";
    }

    bool ConsensusService::state_start_running() {
        if (!state_start_enabled())
            return false;
        std::lock_guard lock(mutex_);
        if (state_start_.has_value())
            return true;
        if (state_start_over_ || consensus_ || node_.dag()->mode() != DagMode::Full)
            return false;
        std::error_code error;
        const bool      known      = ShadowConsensus::has_history(directory_);
        auto            unfinished = std::filesystem::exists(unfinished_state_path(), error);
        // It stopped after the last file and before the marker went: the epoch of the history begins after the
        // state
        if (unfinished && known) {
            const auto own  = EpochHistory::load(ShadowConsensus::history_path(directory_));
            const auto base = node_.dag()->base();
            if (own.has_value() && base != nullptr
                && own.value().current().bootstrap.first_dag_section == base->section + 1) {
                std::filesystem::remove(unfinished_state_path(), error);
                unfinished = false;
            }
        }
        // A node with a history goes on block by block, unless a peer proved how far the network is
        if (!unfinished
            && (known ? !far_ahead_
                      : node_.dag()->base() == nullptr && node_.dag()->current_section() > SectionId(0)))
            return false;
        auto network = node_.network_id();
        if (network.is_zero()) {
            const auto installed = ShadowConsensus::installed_network(directory_);
            if (!installed.has_value())
                return false;
            network = installed.value();
        }
        auto document = ShadowConsensus::start_document(directory_, network);
        if (!document.has_value())
            return false;
        auto history = StagedHistory::begin(directory_, document.value());
        if (!history.has_value()) {
            state_start_over_ = !unfinished;
            return false;
        }
        auto hash = hash_start_document(document.value());
        state_start_.emplace(StateStart {
            .document = std::move(document.value()),
            .hash     = std::move(hash),
            .history  = std::move(history.value()),
            // Block times may run ahead of this clock by the allowed drift
            .began_ms = Utils::current_date_ms() + 2 * MaximumBlockClockDriftMs,
            .began    = std::chrono::steady_clock::now(),
        });
        if (known && !unfinished) {
            state_start_.value().own_epoch = state_start_.value().history.current().validators.epoch;
            eInfo("[Shadow] This node was away since epoch {}: it goes on from the signed state of the network",
                  state_start_.value().own_epoch);
        } else {
            eInfo("[Shadow] This node begins with the signed state of the network, without the blocks before it");
        }
        return true;
    }

    // The node takes the blocks as before. It must not stay between the two ways: without its consensus it would
    // take sections from any peer
    void ConsensusService::leave_state_start(std::string_view reason) {
        std::error_code error;
        if (std::filesystem::exists(unfinished_state_path(), error)) {
            auto& start = state_start_.value();
            eWarning("[Shadow] {}, but this node has parts of a state already: it asks again", reason);
            start.began = std::chrono::steady_clock::now();
            start.banned.clear();
            start.wrong_states.clear();
            return;
        }
        eInfo("[Shadow] {}: this node takes the blocks", reason);
        state_start_.reset();
        state_start_over_ = true;
        far_ahead_        = false;
        far_look_         = std::chrono::steady_clock::now() + LookAgainAfter;
        boost::asio::post(node_.serial_executor(), [this] {
            node_.activate_consensus();
            node_.dag()->start_check();
        });
    }

    // A node that was away for long, also a computer that slept with its consensus running: it replayed 70 hours
    // of the network in an hour. By the clock alone a network that stands still looks the same, so a peer has to
    // show the epochs first, and until then nothing changes here
    void ConsensusService::look_far_ahead() {
        const auto now = std::chrono::steady_clock::now();
        if (!state_start_enabled() || !consensus_ || node_.dag()->mode() != DagMode::Full
            || now - far_look_ < std::chrono::seconds(20))
            return;
        const auto& current  = consensus_->epochs()->current();
        const auto  duration = current.validators.epoch_duration_ms;
        const auto  time     = Utils::current_date_ms();
        if (duration == 0 || time <= current.bootstrap.start_time_ms
            || (time - current.bootstrap.start_time_ms) / duration < EpochsWorthReplay)
            return;
        auto peers = node_.network()->active_full_peers_with_capability(BASE_STATE_CAPABILITY);
        std::erase(peers, node_.node_identifier());
        if (peers.empty())
            return;
        std::ranges::shuffle(peers, std::random_device {});
        far_look_      = now;
        far_look_peer_ = peers.front();
        send_to_peer(
            ShadowBootstrapRequest {
                .network_id          = consensus_->start().network_id,
                .start_document_hash = hash_start_document(consensus_->start()),
                .after_epoch         = current.validators.epoch,
                .maximum_entries     = EpochsWorthReplay,
            },
            MessageType::ConsensusBootstrapRequest,
            far_look_peer_,
            MessageStatus::Request);
    }

    void ConsensusService::accept_far_look(const BootstrapHistoryPageV1& page, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || state_start_.has_value() || far_look_peer_.empty() || far_look_peer_ != peer_identifier)
            return;
        far_look_peer_.clear();
        if (page.after_epoch != consensus_->epochs()->current().validators.epoch
            || page.entries.size() != EpochsWorthReplay)
            return;
        auto history = StagedHistory::begin(directory_, consensus_->start());
        if (!history.has_value() || !history.value().take(consensus_->start(), page.entries).has_value())
            return;
        eInfo(
            "[Shadow] The network is {} epochs ahead of this node or more: it starts again from the signed state",
            page.entries.size());
        boost::asio::post(node_.serial_executor(), [this] {
            deactivate();
            {
                std::lock_guard again(mutex_);
                state_start_over_ = false;
                far_ahead_        = true;
            }
            node_.activate_consensus();
        });
    }

    void ConsensusService::drive_state_start() {
        std::lock_guard lock(mutex_);
        if (!state_start_.has_value())
            return;
        auto&      start = state_start_.value();
        const auto now   = std::chrono::steady_clock::now();
        if (now < start.not_before) {
            schedule_state_turn(start.not_before - now);
            return;
        }
        if (!start.peer.empty() && start.waiting) {
            if (const auto left = AnswerTime - (now - start.asked);
                left > std::chrono::steady_clock::duration::zero()) {
                schedule_state_turn(left);
                return;
            }
            // The limit of requests of an honest peer can drop one in the middle of a large state
            if (start.download.next_offset() == 0 || ++start.silent > MaximumSilentTurns)
                refuse_state_peer("no answer");
        }
        ask_for_state();
    }

    void ConsensusService::schedule_state_turn(std::chrono::steady_clock::duration delay) {
        if (!state_start_task_)
            state_start_task_ = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
                drive_state_start();
            });
        state_start_task_->schedule_after(std::chrono::duration_cast<std::chrono::milliseconds>(delay)
                                          + std::chrono::milliseconds(1));
    }

    void ConsensusService::refuse_state_peer(std::string_view reason) {
        auto& start = state_start_.value();
        eWarning("[Shadow] The state start leaves peer {}: {}", start.peer.substr(0, 8), reason);
        start.refused.insert(std::exchange(start.peer, {}));
        start.silent   = 0;
        start.waiting  = false;
        start.download = {};
    }

    void ConsensusService::ban_state_peer(std::string_view reason) {
        auto& start = state_start_.value();
        start.banned.insert(start.peer);
        refuse_state_peer(reason);
    }

    // The end of the history is open again: the network went on, or the peers that knew no later epoch hid it
    void ConsensusService::reopen_state_history() {
        auto& start        = state_start_.value();
        start.history_done = false;
        start.download     = {};
        start.confirmed.clear();
        start.offers.clear();
        start.offer_asked.clear();
    }

    BaseStateRequest ConsensusService::base_state_request(std::uint64_t offset) const {
        const auto& start = state_start_.value();
        return BaseStateRequest {
            .network_id          = start.document.network_id,
            .start_document_hash = start.hash,
            .epoch               = start.history.current().validators.epoch,
            .offset              = offset,
        };
    }

    std::optional<std::string> ConsensusService::choose_offer(const std::vector<std::string>& peers) {
        auto&      start = state_start_.value();
        const auto now   = std::chrono::steady_clock::now();
        const auto best  = [&]() -> std::optional<std::string> {
            const std::string* smallest = nullptr;
            for (const auto& peer : peers) {
                const auto offer = start.offers.find(peer);
                if (offer != start.offers.end()
                    && (smallest == nullptr || offer->second.first < start.offers.at(*smallest).first))
                    smallest = &peer;
            }
            return smallest == nullptr ? std::nullopt : std::optional(*smallest);
        };
        const bool open = std::ranges::any_of(start.offer_asked, [&](const auto& peer) {
            return !start.offers.contains(peer) && std::ranges::contains(peers, peer);
        });
        if (open && now - start.offers_since < OfferTime) {
            schedule_state_turn(OfferTime - (now - start.offers_since));
            return std::nullopt;
        }
        if (const auto chosen = best(); chosen.has_value())
            return chosen;
        // Those that were asked had nothing or said nothing: the next ones
        std::size_t asked = 0;
        for (const auto& peer : peers) {
            if (start.offer_asked.contains(peer)) {
                start.refused.insert(peer);
                continue;
            }
            if (asked == MaximumOffers)
                continue;
            ++asked;
            start.offer_asked.insert(peer);
            send_to_peer(base_state_request(BaseStateOffer),
                         MessageType::ConsensusBaseStateRequest,
                         peer,
                         MessageStatus::Request);
        }
        start.offers_since = now;
        // Without a new one to ask the next turn begins with an open history
        schedule_state_turn(asked == 0 ? std::chrono::steady_clock::duration::zero() : OfferTime);
        return std::nullopt;
    }

    // False: this peer sends so little at a time that a hundred like it would hold the node for days
    bool ConsensusService::state_peer_keeps_pace(std::size_t bytes) {
        auto&      start   = state_start_.value();
        const auto elapsed = std::chrono::steady_clock::now() - start.peer_since;
        start.peer_bytes += bytes;
        if (elapsed < 2 * AnswerTime
            || start.peer_bytes
                       / static_cast<std::uint64_t>(
                           std::chrono::duration_cast<std::chrono::seconds>(elapsed).count())
                   >= SlowestPeerBytes)
            return true;
        refuse_state_peer("it is too slow");
        return false;
    }

    void ConsensusService::ask_for_state() {
        auto&      start = state_start_.value();
        const auto now   = std::chrono::steady_clock::now();
        if (now < start.not_before) {
            schedule_state_turn(start.not_before - now);
            return;
        }
        if (start.peer.empty()) {
            auto peers = node_.network()->active_full_peers_with_capability(BASE_STATE_CAPABILITY);
            if (peers.empty()) {
                schedule_state_turn(AnswerTime);
                // Without a connection nothing is lost by waiting. A network of older nodes has no states
                if (node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY).empty())
                    start.began = now;
                else if (now - start.began > PatienceOfKnownNode)
                    leave_state_start("No peer here keeps states");
                return;
            }
            std::erase_if(peers, [&](const auto& peer) {
                return peer == node_.node_identifier() || start.refused.contains(peer)
                       || start.banned.contains(peer);
            });
            // A peer chooses its own identifier: in their order the same one would be the first for every new node
            std::ranges::shuffle(peers, std::random_device {});
            // The history names the participants, and an identity among them costs a stake: a thousand strangers
            // that each send a false state wait behind them
            std::ranges::stable_partition(peers, [&](const auto& peer) {
                return std::ranges::contains(start.history.current().validators.validators,
                                             peer,
                                             &ValidatorRecord::node_identifier);
            });
            // One peer can hide the newest epochs; it cannot forge one. A second one has to know no more
            const auto fresh = std::ranges::find_if(peers, [&](const auto& peer) {
                return !start.confirmed.contains(peer);
            });
            if (!start.history_done && start.history.has_checkpoint() && !start.confirmed.empty()
                && !peers.empty() && fresh == peers.end())
                start.history_done = true;
            if (peers.empty()) {
                schedule_state_turn(AnswerTime);
                // Lies come fast: counted in rounds, seven liars around a new node used up its patience in a
                // second
                if (now - start.began > (start.own_epoch != 0 ? PatienceOfKnownNode : PatienceOfNewNode)) {
                    leave_state_start("No peer gives a state that holds");
                    return;
                }
                start.refused.clear();
                reopen_state_history();
                return;
            }
            if (start.history_done) {
                const auto& end = start.history.current().previous_end;
                if (end.has_value()
                    && end.value().finalized_proposal.header.dag_section < rules_signals_commitment_section()) {
                    leave_state_start("The signed mining state does not commit the rules signals yet");
                    return;
                }
                const auto chosen = choose_offer(peers);
                if (!chosen.has_value())
                    return;
                start.peer = chosen.value();
            } else {
                start.peer = fresh != peers.end() ? *fresh : peers.front();
            }
            start.peer_since = now;
            start.peer_bytes = 0;
        }
        start.asked   = now;
        start.waiting = true;
        schedule_state_turn(AnswerTime);
        if (!start.history_done) {
            eLog("[Shadow] State start: peer {} is asked for the epochs after {}",
                 start.peer.substr(0, 8),
                 start.history.ask_after());
            send_to_peer(
                ShadowBootstrapRequest {
                    .network_id          = start.document.network_id,
                    .start_document_hash = start.hash,
                    .after_epoch         = start.history.ask_after(),
                    .maximum_entries     = EpochsPerPage,
                },
                MessageType::ConsensusBootstrapRequest,
                start.peer,
                MessageStatus::Request);
            return;
        }
        // The first section holds by the signature of the network alone, and a peer that is right must not be
        // refused because the account came later than its answer
        if (!node_.actor_index()->read_actor(start.document.network_id, ActorGetType::Request).has_value()) {
            start.peer.clear();
            start.waiting = false;
            return;
        }
        eLog("[Shadow] State start: peer {} is asked for the state before epoch {} from byte {}",
             start.peer.substr(0, 8),
             start.history.current().validators.epoch,
             start.download.next_offset());
        send_to_peer(base_state_request(start.download.next_offset()),
                     MessageType::ConsensusBaseStateRequest,
                     start.peer,
                     MessageStatus::Request);
    }

    void ConsensusService::accept_state_history(const BootstrapHistoryPageV1& page,
                                                std::string_view              peer_identifier,
                                                std::size_t                   bytes) {
        std::lock_guard lock(mutex_);
        if (!state_start_.has_value() || state_start_.value().history_done || !state_start_.value().waiting
            || state_start_.value().peer != peer_identifier)
            return;
        auto& start = state_start_.value();
        // The late answer to an earlier question
        if (page.after_epoch != start.history.ask_after())
            return;
        start.waiting = false;
        if (page.network_id != start.document.network_id || page.start_document_hash != start.hash
            || page.entries.size() > EpochsPerPage) {
            ban_state_peer("a page of another history");
        } else if (const auto step = start.history.take(start.document, page.entries); !step.has_value()) {
            // The page begins with the last start that is proven here, so what it contradicts is itself
            ban_state_peer(step.error() == ConsensusError::InvalidRoot
                               ? "an epoch end that differs from the release checkpoint"
                               : "a start of an epoch that the epoch before it does not prove");
        } else {
            const bool longer =
                step.value() == StagedHistory::Step::Extended || step.value() == StagedHistory::Step::Replaced;
            if (step.value() == StagedHistory::Step::Replaced && !start.last_from.empty()) {
                eWarning("[Shadow] Peer {} sent a last start that a later one proves false",
                         start.last_from.substr(0, 8));
                start.banned.insert(start.last_from);
            }
            if (longer) {
                start.last_from = start.peer;
                start.confirmed.clear();
            }
            if (longer && page.next_after_epoch.has_value()) {
                static_cast<void>(state_peer_keeps_pace(bytes));
            } else if (!start.history.has_checkpoint()) {
                refuse_state_peer("its history does not reach the release checkpoint");
            } else {
                start.confirmed.insert(std::exchange(start.peer, {}));
                if (start.confirmed.size() >= 2)
                    start.history_done = true;
            }
        }
        if (start.history_done
            && (start.history.size() < 2
                || (start.own_epoch != 0
                    && start.history.current().validators.epoch < start.own_epoch + EpochsWorthReplay))) {
            leave_state_start(fmt::format("The network is in epoch {}", start.history.current().validators.epoch));
            if (!state_start_.has_value())
                return;
        }
        ask_for_state();
    }

    void ConsensusService::receive_base_state_chunk(BaseStateChunk chunk, std::string_view peer_identifier) {
        if (chunk.file != std::to_underlying(HistoryFile::State)) {
            receive_thin_chunk(std::move(chunk), peer_identifier);
            return;
        }
        std::lock_guard lock(mutex_);
        if (!state_start_.has_value() || !state_start_.value().history_done)
            return;
        if (chunk.offset == BaseStateOffer) {
            auto&             asking = state_start_.value();
            const std::string peer(peer_identifier);
            if (!asking.offer_asked.contains(peer) || asking.offers.contains(peer)
                || chunk.epoch != asking.history.current().validators.epoch)
                return;
            if (chunk.size == 0 || chunk.size > MaximumBaseStateBytes || asking.wrong_states.contains(chunk.hash))
                asking.refused.insert(peer);
            else
                asking.offers.emplace(peer, std::pair { chunk.size, chunk.hash });
            const bool all = std::ranges::all_of(asking.offer_asked, [&](const auto& name) {
                return asking.offers.contains(name) || asking.refused.contains(name)
                       || asking.banned.contains(name);
            });
            if (all && asking.peer.empty())
                ask_for_state();
            return;
        }
        if (!state_start_.value().waiting || state_start_.value().peer != peer_identifier)
            return;
        auto& start = state_start_.value();
        // The late answer to a part that was asked for twice, or to an earlier question
        if (chunk.epoch != start.history.current().validators.epoch
            || chunk.offset != start.download.next_offset())
            return;
        start.waiting = false;
        if (chunk.protocol_version != ProtocolVersion || chunk.network_id != start.document.network_id
            || chunk.start_document_hash != start.hash) {
            ban_state_peer("a part of another state");
        } else if (chunk.size == 0) {
            refuse_state_peer("it does not have the state");
        } else if (const auto offer = start.offers.find(start.peer);
                   offer != start.offers.end()
                   && (offer->second.first != chunk.size || offer->second.second != chunk.hash)) {
            ban_state_peer("another state than it named");
        } else if (start.wrong_states.contains(chunk.hash)) {
            // A hundred identities with one false state cost one download
            ban_state_peer("a state that another peer sent already, and it did not hold");
        } else if (!start.download.add(chunk)) {
            ban_state_peer("a part that does not continue the state");
        } else if (start.silent = 0; !start.download.complete()) {
            // A state of a million accounts is a hundred parts: they come at the pace a participant can serve
            if (state_peer_keeps_pace(chunk.bytes.size())) {
                schedule_state_turn(
                    std::max(std::chrono::steady_clock::duration::zero(),
                             PauseBetweenParts - (std::chrono::steady_clock::now() - start.asked)));
                return;
            }
        } else if (check_downloaded_state(chunk.hash)) {
            return;
        }
        ask_for_state();
    }

    // True: the state is in, or it waits for this node
    bool ConsensusService::check_downloaded_state(const std::string& hash) {
        auto&      start = state_start_.value();
        const auto bytes = start.download.take();
        if (!bytes.has_value()) {
            // The hash may be the one of the right state: it says nothing of the other peers that name it
            ban_state_peer("bytes that do not have the hash it named");
            return false;
        }
        const auto state   = decode_base_state(bytes.value());
        const auto checked = state.has_value() ? verify_base_state(state.value(),
                                                                   start.document,
                                                                   start.history.before().value(),
                                                                   start.history.current(),
                                                                   genesis_check())
                                               : std::unexpected(state.error());
        if (checked.has_value()) {
            if (!install_base_state(checked.value())) {
                // A full disk, for example: the epoch may be another one after the pause
                start.peer.clear();
                start.not_before = std::chrono::steady_clock::now() + PauseAfterFailure;
                reopen_state_history();
                schedule_state_turn(PauseAfterFailure);
            }
            return true;
        }
        if (checked.error() != ConsensusError::InvalidValidatorSet) {
            start.wrong_states.insert(hash);
            ban_state_peer(fmt::format("a state that its signed roots do not confirm (error {})",
                                       std::to_underlying(checked.error())));
            return false;
        }
        // The state is right and the last start of the history is not: its sender chose the next participants
        eWarning("[Shadow] Peer {} sent a start of epoch {} with participants that the stakes do not give",
                 start.last_from.substr(0, 8),
                 start.history.current().validators.epoch);
        if (!start.last_from.empty())
            start.banned.insert(std::exchange(start.last_from, {}));
        start.peer.clear();
        auto history = StagedHistory::begin(directory_, start.document);
        if (!history.has_value()) {
            start.not_before = std::chrono::steady_clock::now() + PauseAfterFailure;
        } else {
            start.history = std::move(history.value());
        }
        reopen_state_history();
        return false;
    }

    bool ConsensusService::install_base_state(const CheckedBaseState& state) {
        auto&       start  = state_start_.value();
        const auto& header = state.end.finalized_proposal.header;
        const auto  failed = [&](std::string_view reason) {
            eWarning("[Shadow] The state at height {} is not in yet: {}", header.height, reason);
            return false;
        };
        if (!start.history.has_checkpoint())
            return failed("the epoch history does not reach the release checkpoint");
        if (header.dag_section < rules_signals_commitment_section())
            return failed("the mining root does not commit the rules signals");
        if (node_.network_id().is_zero())
            node_.actor_index()->set_network_id(start.document.network_id);
        if (!FileIo::write_atomic(unfinished_state_path(), std::to_string(header.height)).has_value())
            return failed("the disk takes nothing");
        const auto adopted = node_.dag()->adopt_base_state(state);
        if (!adopted.has_value())
            return failed(adopted.error());
        const auto header_hash = hash_header(header);
        const auto mining      = MessagePack::serialize(MiningSnapshot { header_hash, state.mining });
        if (!FileIo::write_atomic(directory_ / "mining-state-v2.msgpack", mining).has_value())
            return failed("the mining state could not be stored");
        {
            IntentStore intents(directory_ / "intent-pool.sqlite");
            if (!intents.open().has_value()
                || !intents.adopt_state(state.nonces, { .height = header.height, .header_hash = header_hash })
                        .has_value())
                return failed("the nonces could not be stored");
        }
        if (!start.history.adopt(start.began_ms).has_value())
            return failed("the epochs could not be stored");
        std::error_code error;
        std::filesystem::remove(unfinished_state_path(), error);
        eInfo("[Shadow] The state at height {} (section {}, epoch {}) is in after {} ms: {} accounts",
              header.height,
              header.dag_section,
              header.epoch + 1,
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start.began)
                  .count(),
              state.balances.size());
        state_start_.reset();
        state_start_over_ = true;
        far_ahead_        = false;
        boost::asio::post(node_.serial_executor(), [this] {
            node_.activate_consensus();
            node_.dag()->start_check();
        });
        return true;
    }
} // namespace ExtraChain::Consensus
