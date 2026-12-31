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

#include <boost/asio/post.hpp>
#include <fmt/format.h>

#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/base_state.h"
#include "consensus/consensus_service.h"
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
        constexpr std::string_view StatePrefix      = "base-state-";
        constexpr std::string_view StateSuffix      = ".msgpack";
        constexpr std::uint64_t    KeptStates       = 3;
        constexpr auto             AnswerTime       = std::chrono::seconds(5);
        constexpr auto             PatienceForState = std::chrono::minutes(10);
        // Fewer epochs are here faster block by block
        constexpr std::uint64_t EpochsWorthReplay  = 6;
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
            return kept.has_value() ? std::optional(std::max(kept.value(), EpochsWorthReplay + 1)) : std::nullopt;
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
        for (auto oldest = states.begin(); states.size() > std::max(KeptStates, kept_epochs().value_or(0) + 1);
             oldest      = states.erase(oldest))
            std::filesystem::remove(oldest->second, error);
        index_base_states();
        if (kept_epochs().has_value() && epoch > kept_epochs().value())
            drop_old_history(epoch - kept_epochs().value());
    }

    // On the storage worker. The node goes on from the state before this epoch, and the blocks before it go
    void ConsensusService::drop_old_history(std::uint64_t epoch) {
        const auto bytes = FileIo::read_all(state_path(directory_, epoch));
        const auto state = bytes.has_value() ? decode_base_state(bytes.value())
                                             : std::unexpected(ConsensusError::StorageUnavailable);
        if (!state.has_value())
            return;
        const auto section = state.value().last_batch.manifest.last_section;
        const auto control = node_.dag()->read_control(SectionId(section));
        if (!control.has_value())
            return;
        const auto dropped = node_.dag()->drop_history_before(
            { .section = section, .control = control.value().control, .accounts = state.value().accounts });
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
            if (!may_ask(peer_identifier, 1) || !consensus_ || request.protocol_version != ProtocolVersion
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

    bool ConsensusService::state_start_running() {
        if (!state_start_enabled())
            return false;
        std::lock_guard lock(mutex_);
        if (state_start_.has_value())
            return true;
        if (state_start_over_ || consensus_ || node_.dag()->mode() != DagMode::Full)
            return false;
        const auto now   = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                        std::chrono::system_clock::now().time_since_epoch())
                                                        .count());
        const bool known = ShadowConsensus::has_history(directory_);
        // A node that was away for long takes the state as well: it replayed 70 hours of the network in an hour
        if (known ? ShadowConsensus::epochs_behind(directory_, now) < EpochsWorthReplay
                  : !node_.dag()->base().has_value() && node_.dag()->current_section() > SectionId(0)) {
            state_start_over_ = known;
            return false;
        }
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
        auto history = ShadowConsensus::stage_history(directory_, document.value());
        if (!history.has_value()) {
            state_start_over_ = true;
            return false;
        }
        auto hash = hash_start_document(document.value());
        state_start_.emplace(StateStart {
            .document = std::move(document.value()),
            .hash     = std::move(hash),
            .history  = std::move(history.value()),
            // Block times may run ahead of this clock by the allowed drift
            .began_ms = now + 2 * MaximumBlockClockDriftMs,
            .began    = std::chrono::steady_clock::now(),
        });
        if (known) {
            state_start_.value().own_epoch = state_start_.value().history.current().validators.epoch;
            eInfo("[Shadow] This node was away since epoch {}: it goes on from the signed state of the network",
                  state_start_.value().own_epoch);
        } else {
            eInfo("[Shadow] This node begins with the signed state of the network, without the blocks before it");
        }
        return true;
    }

    // A computer that slept for a week wakes up with its consensus running. By the clock alone a network that
    // stands still looks the same, so the node asks a peer for the epochs after its own first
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
                .maximum_entries     = static_cast<std::uint16_t>(MaximumBootstrapEntries),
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
            || page.entries.size() < EpochsWorthReplay || page.entries.size() > MaximumBootstrapEntries)
            return;
        auto history = ShadowConsensus::stage_history(directory_, consensus_->start());
        if (!history.has_value()
            || !ShadowConsensus::extend_history(consensus_->start(), history.value(), page.entries).has_value())
            return;
        eInfo("[Shadow] The network is {} epochs ahead of this node: it starts again from the signed state",
              page.entries.size());
        boost::asio::post(node_.serial_executor(), [this] {
            deactivate();
            state_start_over_ = false;
            node_.activate_consensus();
        });
    }

    void ConsensusService::drive_state_start() {
        std::lock_guard lock(mutex_);
        if (!state_start_.has_value())
            return;
        auto&      start = state_start_.value();
        const auto now   = std::chrono::steady_clock::now();
        if (!start.peer.empty()) {
            if (now - start.asked < AnswerTime)
                return;
            // Its limit of requests can drop one in the middle of a large state
            if (start.download.next_offset() == 0 || ++start.silent > MaximumSilentTurns)
                refuse_state_peer("no answer");
        }
        ask_for_state();
    }

    void ConsensusService::refuse_state_peer(std::string_view reason) {
        auto& start = state_start_.value();
        eWarning("[Shadow] The state start leaves peer {}: {}", start.peer.substr(0, 8), reason);
        start.refused.insert(std::exchange(start.peer, {}));
        start.silent   = 0;
        start.download = {};
    }

    void ConsensusService::ban_state_peer(std::string_view reason) {
        auto& start = state_start_.value();
        start.banned.insert(start.peer);
        refuse_state_peer(reason);
    }

    void ConsensusService::ask_for_state() {
        // A silent peer costs this time and not the turn of the watchdog
        if (!state_start_task_)
            state_start_task_ = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
                drive_state_start();
            });
        state_start_task_->schedule_after(AnswerTime + std::chrono::milliseconds(50));
        auto& start = state_start_.value();
        if (start.peer.empty()) {
            auto peers = node_.network()->active_full_peers_with_capability(BASE_STATE_CAPABILITY);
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
            if (!start.history_done && !start.confirmed.empty() && fresh == peers.end())
                start.history_done = true;
            if (peers.empty()) {
                if (start.refused.empty() && start.banned.empty())
                    return;
                start.refused.clear();
                // Lies come fast: counted in rounds, seven liars around a new node used up its patience in a
                // second
                if (std::chrono::steady_clock::now() - start.began > PatienceForState) {
                    eWarning("[Shadow] No peer gives a state that holds: this node takes the whole chain");
                    state_start_.reset();
                    state_start_over_ = true;
                }
                return;
            }
            start.peer = !start.history_done && fresh != peers.end() ? *fresh : peers.front();
        }
        start.asked = std::chrono::steady_clock::now();
        if (!start.history_done) {
            eLog("[Shadow] State start: peer {} is asked for the epochs after {}",
                 start.peer.substr(0, 8),
                 start.history.current().validators.epoch);
            send_to_peer(
                ShadowBootstrapRequest {
                    .network_id          = start.document.network_id,
                    .start_document_hash = start.hash,
                    .after_epoch         = start.history.current().validators.epoch,
                    .maximum_entries     = static_cast<std::uint16_t>(MaximumBootstrapEntries),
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
            return;
        }
        eLog("[Shadow] State start: peer {} is asked for the state before epoch {} from byte {}",
             start.peer.substr(0, 8),
             start.history.current().validators.epoch,
             start.download.next_offset());
        send_to_peer(
            BaseStateRequest {
                .network_id          = start.document.network_id,
                .start_document_hash = start.hash,
                .epoch               = start.history.current().validators.epoch,
                .offset              = start.download.next_offset(),
            },
            MessageType::ConsensusBaseStateRequest,
            start.peer,
            MessageStatus::Request);
    }

    void ConsensusService::accept_state_history(const BootstrapHistoryPageV1& page,
                                                std::string_view              peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!state_start_.has_value() || state_start_.value().history_done
            || state_start_.value().peer != peer_identifier)
            return;
        auto& start = state_start_.value();
        if (page.network_id != start.document.network_id || page.start_document_hash != start.hash
            || page.after_epoch != start.history.current().validators.epoch
            || page.entries.size() > MaximumBootstrapEntries) {
            refuse_state_peer("a page of another history");
        } else if (!page.entries.empty()
                   && !ShadowConsensus::extend_history(start.document, start.history, page.entries).has_value()) {
            ban_state_peer("a start of an epoch that the epoch before it does not prove");
        } else if (!page.next_after_epoch.has_value() || page.entries.empty()) {
            if (!page.entries.empty())
                start.last_from = start.peer;
            start.confirmed.insert(std::exchange(start.peer, {}));
            if (start.confirmed.size() >= 2)
                start.history_done = true;
        }
        if (start.history_done
            && (start.history.size() < 2
                || (start.own_epoch != 0
                    && start.history.current().validators.epoch < start.own_epoch + EpochsWorthReplay))) {
            eInfo("[Shadow] The network is in epoch {}: this node takes its blocks",
                  start.history.current().validators.epoch);
            state_start_.reset();
            state_start_over_ = true;
            return;
        }
        ask_for_state();
    }

    void ConsensusService::receive_base_state_chunk(BaseStateChunk chunk, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!state_start_.has_value() || !state_start_.value().history_done
            || state_start_.value().peer != peer_identifier)
            return;
        auto& start = state_start_.value();
        if (chunk.protocol_version != ProtocolVersion || chunk.network_id != start.document.network_id
            || chunk.start_document_hash != start.hash
            || chunk.epoch != start.history.current().validators.epoch) {
            refuse_state_peer("a part of another state");
        } else if (chunk.size == 0) {
            // The next epoch may have begun since its answer about the history
            refuse_state_peer("it does not have the state");
        } else if (start.wrong_states.contains(chunk.hash)) {
            // A hundred identities with one false state cost one download
            ban_state_peer("a state that another peer sent already, and it did not hold");
        } else if (chunk.offset != start.download.next_offset()) {
            // The late answer to a part that was asked for twice
            return;
        } else if (!start.download.add(chunk)) {
            refuse_state_peer("a part that does not continue the state");
        } else if (start.silent = 0; start.download.complete()) {
            const auto bytes = start.download.take();
            if (!bytes.has_value()) {
                // The hash may be the one of the right state: it says nothing of the other peers that name it
                ban_state_peer("bytes that do not have the hash it named");
                ask_for_state();
                return;
            }
            const auto state  = decode_base_state(bytes.value());
            const auto starts = start.history.after(start.history.current().validators.epoch - 2, 1);
            if (!starts.has_value() || starts.value().empty())
                return;
            auto checked = state.has_value() ? verify_base_state(state.value(),
                                                                 start.document,
                                                                 starts.value().front(),
                                                                 start.history.current(),
                                                                 genesis_check())
                                             : std::unexpected(state.error());
            if (checked.has_value()) {
                // After a failure the next turn of the watchdog asks again: the account of the network may still
                // come
                static_cast<void>(install_base_state(checked.value()));
                return;
            } else if (checked.error() == ConsensusError::InvalidValidatorSet) {
                // The state is right and the last start of the history is not: its sender chose the next
                // participants
                eWarning("[Shadow] Peer {} sent a start of epoch {} with participants that the stakes do not give",
                         start.last_from.substr(0, 8),
                         start.history.current().validators.epoch);
                auto history = ShadowConsensus::stage_history(directory_, start.document);
                if (!history.has_value())
                    return;
                start.history = std::move(history.value());
                start.banned.insert(std::exchange(start.last_from, {}));
                start.confirmed.clear();
                start.history_done = false;
                start.download     = {};
                start.peer.clear();
            } else {
                start.wrong_states.insert(chunk.hash);
                ban_state_peer(fmt::format("a state that its signed roots do not confirm (error {})",
                                           std::to_underlying(checked.error())));
            }
        }
        ask_for_state();
    }

    bool ConsensusService::install_base_state(const CheckedBaseState& state) {
        auto&       start  = state_start_.value();
        const auto& header = state.end.finalized_proposal.header;
        const auto  failed = [&](std::string_view reason) {
            eWarning("[Shadow] The state at height {} is not in yet: {}", header.height, reason);
            start.peer.clear();
            start.download = {};
            return false;
        };
        if (node_.network_id().is_zero())
            node_.actor_index()->set_network_id(start.document.network_id);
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
        if (!ShadowConsensus::adopt_history(directory_, start.began_ms).has_value())
            return failed("the epochs could not be stored");
        eInfo("[Shadow] The state at height {} (section {}, epoch {}) is in after {} ms: {} accounts",
              header.height,
              header.dag_section,
              header.epoch + 1,
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start.began)
                  .count(),
              state.balances.size());
        state_start_.reset();
        state_start_over_ = true;
        boost::asio::post(node_.serial_executor(), [this] {
            node_.activate_consensus();
            node_.dag()->start_check();
        });
        return true;
    }
} // namespace ExtraChain::Consensus
