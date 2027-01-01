/*
 * ExtraChain Core
 * Copyright (C) 2026 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include <algorithm>
#include <set>

#include "chain/actor_index.h"
#include "chain/chain_index.h"
#include "chain/dag.h"
#include "consensus/balance_snapshot.h"
#include "consensus/base_state.h"
#include "consensus/consensus_service.h"
#include "consensus/light_client.h"
#include "consensus/safety_store.h"
#include "consensus/thin_history.h"
#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "network/wire_format.h"
#include "utils/compression.h"
#include "utils/exc_logs.h"
#include "utils/file_io.h"

// The records of the old epochs of a node that does not keep their blocks: folder consensus/thin
namespace ExtraChain::Consensus {
    std::filesystem::path ConsensusService::thin_folder() const {
        return directory_ / ThinFolderName;
    }

    bool ConsensusService::store_thin_record(const ThinEpochV1& record) {
        const auto bytes  = encode_thin_epoch(record);
        const auto packed = bytes.has_value() ? Compression::compress(bytes.value(), {}, 19)
                                              : std::unexpected(Compression::Error::InvalidInput);
        return packed.has_value()
               && FileIo::write_atomic(thin_folder() / thin_record_name(record.epoch), packed.value()).has_value();
    }

    // The state after the newest record, so that the next one goes on from it
    struct ThinTip {
        std::uint64_t             epoch   = 0;
        std::uint64_t             section = 0;
        std::vector<std::uint8_t> accounts;
        std::string               rewarded;
        std::uint64_t             opened  = 0;
        std::uint64_t             periods = 0;
        std::uint64_t             skipped = 0;
        std::uint64_t             paused  = 0;
        std::uint64_t             missing = 0;

        MSGPACK_DEFINE(epoch, section, accounts, rewarded, opened, periods, skipped, paused, missing)
    };

    void ConsensusService::store_thin_state(std::uint64_t epoch, const ThinState& state) {
        const auto accounts = pack_balances(state.balances, state.nonces);
        if (accounts.has_value())
            static_cast<void>(
                FileIo::write_atomic(thin_folder() / ThinTipName,
                                     MessagePack::serialize(ThinTip { .epoch    = epoch,
                                                                      .section  = state.section,
                                                                      .accounts = accounts.value(),
                                                                      .rewarded = state.rewarded.to_string(),
                                                                      .opened   = state.opened,
                                                                      .periods  = state.periods,
                                                                      .skipped  = state.skipped,
                                                                      .paused   = state.paused,
                                                                      .missing  = state.missing })));
    }

    std::optional<ThinState> ConsensusService::stored_thin_state(std::uint64_t epoch) const {
        const auto bytes = FileIo::read_all(thin_folder() / ThinTipName);
        if (epoch == 0 || !bytes.has_value())
            return std::nullopt;
        const auto tip = MessagePack::deserialize<ThinTip>(bytes.value());
        if (!tip.has_value() || tip.value().epoch != epoch)
            return std::nullopt;
        const auto accounts = unpack_balances(tip.value().accounts, MaximumBaseStateAccounts);
        const auto rewarded = BigNumberFloat::create(tip.value().rewarded);
        if (!accounts.has_value() || !rewarded.has_value())
            return std::nullopt;
        return ThinState { .section  = tip.value().section,
                           .balances = accounts.value().first,
                           .nonces   = accounts.value().second,
                           .rewarded = rewarded.value(),
                           .paused   = tip.value().paused,
                           .missing  = tip.value().missing,
                           .skipped  = tip.value().skipped,
                           .periods  = tip.value().periods,
                           .opened   = tip.value().opened };
    }

    // On the storage worker. Each record goes from one signed state to the next one before it is stored, so the
    // blocks of an epoch are not needed once its record is here. False: a record cannot be made, and the blocks
    // stay
    bool ConsensusService::thin_history_to(std::uint64_t until) {
        WireFormat::Scope                   canonical(WireFormat::Mode::Canonical);
        StartDocumentV1                     document;
        std::shared_ptr<const EpochHistory> epochs;
        {
            std::lock_guard lock(mutex_);
            if (!consensus_)
                return false;
            document = consensus_->start();
            epochs   = consensus_->epochs();
        }
        const auto refuse = [&](std::uint64_t epoch, ConsensusError error) {
            // An epoch with contracts keeps its blocks: nothing is wrong with it
            if (error == ConsensusError::NotReady)
                eLog("[Shadow] The blocks of epoch {} stay: a thinned record cannot hold them", epoch);
            else
                eWarning("[Shadow] The blocks of epoch {} stay: no thinned record holds (error {})",
                         epoch,
                         std::to_underlying(error));
            return false;
        };
        const auto start_of = [&](std::uint64_t epoch) -> std::optional<EpochStartV1> {
            const auto found = epochs->after(epoch - 1, 1);
            if (!found.has_value() || found.value().empty() || found.value().front().validators.epoch != epoch)
                return std::nullopt;
            return found.value().front();
        };
        const auto kept_state = [&](std::uint64_t epoch, std::uint64_t section) -> std::optional<ThinState> {
            const auto bytes    = FileIo::read_all(directory_ / fmt::format("base-state-{}.msgpack", epoch));
            const auto state    = bytes.has_value() ? decode_base_state(bytes.value())
                                                    : std::unexpected(ConsensusError::StorageUnavailable);
            const auto accounts = state.has_value()
                                      ? unpack_balances(state.value().accounts, MaximumBaseStateAccounts)
                                      : std::nullopt;
            if (!accounts.has_value())
                return std::nullopt;
            return ThinState { .section  = section,
                               .balances = accounts.value().first,
                               .nonces   = accounts.value().second };
        };

        const auto floor = static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, node_.dag()->history_floor().to_int().value_or(0)));
        const auto      oldest = std::max<std::uint64_t>(1, epochs->epoch_at_section(floor + 1));
        auto            first  = oldest;
        std::error_code error;
        std::filesystem::create_directories(thin_folder(), error);
        while (first < until && std::filesystem::exists(thin_folder() / thin_record_name(first), error))
            ++first;
        // A stop came between the records and the state after them: they are made again from that state on, or the
        // counts of the periods would begin anew
        auto again = first;
        while (again > oldest && !stored_thin_state(again - 1).has_value())
            --again;
        if (stored_thin_state(again - 1).has_value())
            first = again;
        if (first >= until)
            return true;

        auto light = LightClientVerifier::from_checked_history(document, epochs);
        if (!light.has_value())
            return refuse(first, light.error());
        std::optional<std::pair<std::uint64_t, std::unique_ptr<SafetyStore>>> archive;
        const auto read_section = [&](std::uint64_t section) {
            return node_.dag()->read_section(SectionId(section));
        };
        const auto read_key = [&](const ActorId& account) -> std::optional<std::string> {
            const auto actor = node_.actor_index()->read_actor(account, ActorGetType::NoRequest);
            if (!actor.has_value())
                return std::nullopt;
            const auto key = actor.value().key().public_key();
            return std::string(key.begin(), key.end());
        };
        const auto read_proofs = [&](std::uint64_t epoch, std::uint64_t height, std::size_t limit)
            -> std::expected<std::vector<FinalityProof>, ConsensusError> {
            const auto path = directory_ / fmt::format("safety-epoch-{}.sqlite", epoch);
            if (!std::filesystem::exists(path, error))
                return std::unexpected(ConsensusError::DataUnavailable);
            if (!archive || archive->first != epoch) {
                archive.emplace(epoch, std::make_unique<SafetyStore>(path));
                if (const auto opened = archive->second->open_past(); !opened.has_value())
                    return std::unexpected(opened.error());
            }
            return archive->second->load_finality_proofs_after(height, limit);
        };

        const auto               began = std::chrono::steady_clock::now();
        std::vector<ThinEpochV1> waiting;
        // Where the records on the disk end
        auto          state  = stored_thin_state(first - 1);
        std::uint64_t made   = 0;
        const auto    follow = [&](const ThinEpochV1& record) -> std::expected<void, ConsensusError> {
            const auto starts = thin_epoch_starts(start_of, record.epoch);
            if (!starts.has_value())
                return std::unexpected(ConsensusError::DataUnavailable);
            const auto followed =
                follow_thin_epoch(state.value(), record, document, starts.value(), light.value());
            if (!followed.has_value())
                return followed;
            if (thin_startup_sample_missing(document, starts.value(), record, light.value())) {
                const auto evidence =
                    make_thin_startup_evidence(document, starts.value(), read_proofs, light.value());
                if (evidence.has_value()) {
                    if (!FileIo::write_atomic(thin_folder() / ThinStartupEvidenceName, evidence.value())
                             .has_value())
                        return std::unexpected(ConsensusError::StorageFailure);
                } else {
                    eWarning("[Shadow] A sampled startup period has no proof of an empty storage registry");
                }
            }
            if (!store_thin_record(record))
                return std::unexpected(ConsensusError::StorageFailure);
            ++made;
            return {};
        };
        // The first time on a long chain the states of its first epochs are not here: the records go on in memory
        // to the first kept state, and the way back from it gives the state before them
        const auto newest = epochs->current().validators.epoch;
        for (auto epoch = first; epoch < until || (!state.has_value() && epoch < newest); ++epoch) {
            const auto starts = thin_epoch_starts(start_of, epoch);
            if (!starts.has_value())
                return refuse(epoch, ConsensusError::DataUnavailable);
            const auto section = starts.value().own.bootstrap.first_dag_section;
            auto       record  = make_thin_epoch(document, starts.value(), read_section, read_key, read_proofs);
            if (!record.has_value())
                return refuse(epoch, record.error());
            if (!state.has_value() && waiting.empty())
                state = kept_state(epoch, section - 1);
            if (state.has_value()) {
                if (const auto followed = follow(record.value()); !followed.has_value())
                    return refuse(epoch, followed.error());
                continue;
            }
            waiting.push_back(std::move(record.value()));
            const auto after = kept_state(epoch + 1, waiting.back().last_section);
            if (!after.has_value())
                continue;
            auto before = thin_state_before(waiting, after.value().balances, after.value().nonces);
            if (!before.has_value())
                return refuse(epoch, before.error());
            state = std::move(before.value());
            if (waiting.front().epoch == 1) {
                const auto origin = pack_balances(state.value().balances, state.value().nonces);
                if (!origin.has_value()
                    || !FileIo::write_atomic(thin_folder() / ThinOriginName,
                                             std::string(origin.value().begin(), origin.value().end()))
                            .has_value())
                    return refuse(epoch, ConsensusError::StorageFailure);
            }
            for (const auto& kept : waiting)
                if (kept.epoch < until)
                    if (const auto followed = follow(kept); !followed.has_value())
                        return refuse(kept.epoch, followed.error());
            waiting.clear();
        }
        if (!waiting.empty())
            return refuse(waiting.front().epoch, ConsensusError::DataUnavailable);
        store_thin_state(until - 1, state.value());
        eInfo("[Shadow] {} old epochs are thinned: {} requests stay whole, {} are summed up, {} ms",
              made,
              state.value().transactions,
              state.value().summed,
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began)
                  .count());
        return true;
    }

    // A node that began with a signed state takes the records of the epochs before it and goes with them from the
    // start of the network to that state. After that it knows as much of the old epochs as any other node, and
    // serves them
    struct ConsensusService::ThinFetch {
        StartDocumentV1                     document;
        std::string                         hash;
        std::shared_ptr<const EpochHistory> epochs;
        LightClientVerifier                 verifier;
        // The epochs before this one are wanted
        std::uint64_t until = 0;
        // Zero while the state before the first record is not here
        std::uint64_t epoch = 0;
        ThinState     state;
        // Not proven before the first record holds
        std::string origin;
        std::string origin_peer;

        BaseStateDownload                     download;
        std::string                           peer;
        std::chrono::steady_clock::time_point asked {};
        std::set<std::string>                 refused;
        std::set<std::string>                 banned;
        std::uint64_t                         taken = 0;
        std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
        std::shared_ptr<Core::DeadlineTask>   timer;
    };

    namespace {
        constexpr auto                                ThinAnswerTime = std::chrono::seconds(8);
        constexpr std::chrono::steady_clock::duration ThinFirstPeers = std::chrono::seconds(10);
        constexpr std::chrono::steady_clock::duration ThinRetryAfter = std::chrono::minutes(10);

        std::optional<EpochStartV1> epoch_start(const EpochHistory& epochs, std::uint64_t epoch) {
            const auto found = epochs.after(epoch - 1, 1);
            return found.has_value() && !found.value().empty() && found.value().front().validators.epoch == epoch
                       ? std::optional(found.value().front())
                       : std::nullopt;
        }

    } // namespace

    // On the storage worker, at each new epoch. What is here already is not asked for again
    void ConsensusService::fetch_thin_history() {
        StartDocumentV1                     document;
        std::shared_ptr<const EpochHistory> epochs;
        {
            // Not under the lock of the fetch: a stop takes the two in the other order
            std::lock_guard lock(mutex_);
            if (!consensus_)
                return;
            document = consensus_->start();
            epochs   = consensus_->epochs();
        }
        std::lock_guard lock(thin_fetch_mutex_);
        const auto      floor = static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, node_.dag()->history_floor().to_int().value_or(0)));
        std::error_code error;
        if (thin_fetch_) {
            // The peers have one record more now
            if (thin_fetch_->peer.empty()) {
                thin_fetch_->refused.clear();
                ask_thin_file();
            }
            return;
        }
        if (thin_complete_ || floor == 0)
            return;
        const auto until = epochs->epoch_at_section(floor + 1);
        // Each file was checked before it was stored
        bool here = std::filesystem::exists(thin_folder() / ThinOriginName, error);
        for (std::uint64_t epoch = 1; here && epoch < until; ++epoch)
            here = std::filesystem::exists(thin_folder() / thin_record_name(epoch), error);
        if (here) {
            thin_complete_ = true;
            return;
        }
        // Until then the history of this node has a hole, and it does not answer for the whole of it
        node_.dag()->set_history_complete(false);
        auto verifier = LightClientVerifier::from_checked_history(document, epochs);
        if (until < 2 || !verifier.has_value())
            return;
        std::filesystem::create_directories(thin_folder(), error);
        thin_fetch_        = std::make_shared<ThinFetch>(ThinFetch { .document = document,
                                                                     .hash     = hash_start_document(document),
                                                                     .epochs   = epochs,
                                                                     .verifier = std::move(verifier.value()),
                                                                     .until    = until });
        thin_fetch_->timer = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
            std::lock_guard timer_lock(thin_fetch_mutex_);
            if (!thin_fetch_)
                return;
            if (thin_fetch_->peer.empty())
                ask_thin_file();
            else if (std::chrono::steady_clock::now() - thin_fetch_->asked >= ThinAnswerTime)
                refuse_thin_peer("no answer", false);
            // Otherwise the file is here and is checked
        });
        // Files of a fetch that a restart cut short
        auto&      fetch  = *thin_fetch_;
        const auto origin = FileIo::read_all(thin_folder() / ThinOriginName);
        if (origin.has_value() && take_thin_origin(origin.value())) {
            while (fetch.epoch < fetch.until) {
                const auto file = FileIo::read_all(thin_folder() / thin_record_name(fetch.epoch));
                if (!file.has_value() || !follow_thin_file(file.value()).has_value())
                    break;
                ++fetch.epoch;
            }
        }
        if (fetch.epoch >= fetch.until) {
            finish_thin_fetch();
            return;
        }
        eInfo("[Shadow] The thinned history of epochs {} to {} is asked from peers",
              std::max<std::uint64_t>(fetch.epoch, 1),
              until - 1);
        ask_thin_file();
    }

    void ConsensusService::ask_thin_file() {
        auto& fetch = *thin_fetch_;
        if (fetch.peer.empty()) {
            auto peers = node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY);
            std::erase_if(peers, [&](const auto& peer) {
                return peer == node_.node_identifier() || fetch.refused.contains(peer)
                       || fetch.banned.contains(peer);
            });
            if (peers.empty()) {
                // Nobody is connected yet, or nobody has the file
                fetch.timer->schedule_after(fetch.refused.empty() && fetch.banned.empty() ? ThinFirstPeers
                                                                                          : ThinRetryAfter);
                fetch.refused.clear();
                return;
            }
            // Each new node asks others in another order: all of them asked the same peer for the same epoch
            fetch.peer     = peers[std::hash<std::string> {}(node_.node_identifier() + std::to_string(fetch.epoch)
                                                         + std::to_string(fetch.refused.size()))
                               % peers.size()];
            fetch.download = {};
        }
        fetch.asked = std::chrono::steady_clock::now();
        Responder responder(node_.network());
        responder.add_identifier(fetch.peer);
        node_.network()->send_message(BaseStateRequest { .network_id          = fetch.document.network_id,
                                                         .start_document_hash = fetch.hash,
                                                         .epoch               = fetch.epoch,
                                                         .offset              = fetch.download.next_offset(),
                                                         .file                = std::to_underlying(
                                                             fetch.epoch == 0 ? HistoryFile::ThinOrigin
                                                                              : HistoryFile::ThinRecord) },
                                      MessageType::ConsensusBaseStateRequest,
                                      SendMode::Focused,
                                      MessageStatus::Request,
                                      responder);
        fetch.timer->schedule_after(ThinAnswerTime);
    }

    void ConsensusService::refuse_thin_peer(std::string_view reason, bool lied) {
        auto& fetch = *thin_fetch_;
        eLog("[Shadow] The thinned history leaves peer {} at epoch {}: {}",
             fetch.peer.substr(0, 8),
             fetch.epoch,
             reason);
        (lied ? fetch.banned : fetch.refused).insert(std::exchange(fetch.peer, {}));
        ask_thin_file();
    }

    void ConsensusService::receive_thin_chunk(BaseStateChunk chunk, std::string_view peer_identifier) {
        std::lock_guard lock(thin_fetch_mutex_);
        if (!thin_fetch_ || thin_fetch_->peer != peer_identifier)
            return;
        auto&      fetch = *thin_fetch_;
        const auto file  = fetch.epoch == 0 ? HistoryFile::ThinOrigin : HistoryFile::ThinRecord;
        if (chunk.epoch != fetch.epoch || chunk.file != std::to_underlying(file)
            || chunk.offset != fetch.download.next_offset())
            return;
        if (chunk.protocol_version != ProtocolVersion || chunk.network_id != fetch.document.network_id
            || chunk.start_document_hash != fetch.hash) {
            refuse_thin_peer("a file of another network", true);
            return;
        }
        if (chunk.size == 0) {
            refuse_thin_peer("it does not have the file", false);
            return;
        }
        // The state before the first record has no epoch, and a download is never of epoch zero
        chunk.epoch = std::max<std::uint64_t>(chunk.epoch, 1);
        if (!fetch.download.add(chunk)) {
            refuse_thin_peer("a part that does not continue the file", true);
            return;
        }
        if (!fetch.download.complete()) {
            ask_thin_file();
            return;
        }
        auto bytes = fetch.download.take();
        if (!bytes.has_value()) {
            refuse_thin_peer("bytes that do not have the hash it named", true);
            return;
        }
        // No answer is late while the file is checked
        fetch.asked = std::chrono::steady_clock::now() + std::chrono::hours(1);
        node_.post_storage([this, file_bytes = std::move(bytes.value())]() mutable {
            take_thin_file(std::move(file_bytes));
        });
    }

    // On the storage worker
    void ConsensusService::take_thin_file(std::string bytes) {
        std::lock_guard lock(thin_fetch_mutex_);
        if (!thin_fetch_ || thin_fetch_->peer.empty())
            return;
        auto& fetch = *thin_fetch_;
        if (fetch.epoch == 0) {
            if (!take_thin_origin(bytes)) {
                refuse_thin_peer("a state that cannot be read", true);
                return;
            }
            fetch.origin      = std::move(bytes);
            fetch.origin_peer = fetch.peer;
            fetch.download    = {};
            ask_thin_file();
            return;
        }
        const auto followed = follow_thin_file(bytes);
        if (!followed.has_value()) {
            // The first record proves the state before it: when they do not fit, either can be the false one
            if (fetch.epoch == 1) {
                fetch.refused.insert(fetch.origin_peer);
                fetch.epoch = 0;
                fetch.origin.clear();
                refuse_thin_peer("the first record and the state before it do not fit", false);
                return;
            }
            refuse_thin_peer(fmt::format("a record that its signed end does not confirm (error {})",
                                         std::to_underlying(followed.error())),
                             true);
            return;
        }
        // The first record proved the state before it
        if ((fetch.epoch == 1 && !fetch.origin.empty()
             && !FileIo::write_atomic(thin_folder() / ThinOriginName, fetch.origin).has_value())
            || !FileIo::write_atomic(thin_folder() / thin_record_name(fetch.epoch), bytes).has_value()) {
            fetch.peer.clear();
            fetch.timer->schedule_after(ThinRetryAfter);
            return;
        }
        ++fetch.taken;
        ++fetch.epoch;
        fetch.refused.clear();
        fetch.download = {};
        if (fetch.epoch < fetch.until) {
            ask_thin_file();
            return;
        }
        finish_thin_fetch();
    }

    bool ConsensusService::take_thin_origin(const std::string& bytes) {
        auto&      fetch = *thin_fetch_;
        const auto accounts =
            unpack_balances(std::vector<std::uint8_t>(bytes.begin(), bytes.end()), MaximumBaseStateAccounts);
        const auto first = epoch_start(*fetch.epochs, 1);
        if (!accounts.has_value() || !first.has_value())
            return false;
        fetch.state = ThinState { .section  = first.value().bootstrap.first_dag_section - 1,
                                  .balances = accounts.value().first,
                                  .nonces   = accounts.value().second };
        fetch.epoch = 1;
        return true;
    }

    std::expected<void, ConsensusError> ConsensusService::follow_thin_file(const std::string& bytes) {
        auto&      fetch = *thin_fetch_;
        const auto plain = Compression::decompress(bytes);
        const auto record =
            plain.has_value() ? decode_thin_epoch(plain.value()) : std::unexpected(ConsensusError::DataTooLarge);
        const auto starts = thin_epoch_starts(
            [&](std::uint64_t epoch) {
                return epoch_start(*fetch.epochs, epoch);
            },
            fetch.epoch);
        if (!record.has_value() || !starts.has_value())
            return std::unexpected(record.has_value() ? ConsensusError::DataUnavailable : record.error());
        return follow_thin_epoch(fetch.state, record.value(), fetch.document, starts.value(), fetch.verifier);
    }

    void ConsensusService::finish_thin_fetch() {
        const auto& fetch = *thin_fetch_;
        eInfo(
            "[Shadow] The thinned history of {} epochs holds from the start of the network: {} requests, {} "
            "summed "
            "up, {} proofs checked, {} files taken, {} ms",
            fetch.until - 1,
            fetch.state.transactions,
            fetch.state.summed,
            fetch.state.samples,
            fetch.taken,
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - fetch.began)
                .count());
        fetch.timer->cancel();
        // The own records began before this state was known and count the periods from their first epoch on. Their
        // blocks are still here, so the next epoch makes them again from this state
        if (SectionId(fetch.state.section) == node_.dag()->history_floor())
            store_thin_state(fetch.until - 1, fetch.state);
        thin_complete_   = true;
        const auto until = fetch.until;
        const bool taken = fetch.taken != 0;
        thin_fetch_.reset();
        if (taken)
            index_thin_records(1, until);
        node_.dag()->set_history_complete(true);
    }

    void ConsensusService::stop_thin_fetch() {
        std::lock_guard lock(thin_fetch_mutex_);
        if (thin_fetch_)
            thin_fetch_->timer->cancel();
        thin_fetch_.reset();
    }

    // Reads old requests from the records. The storage of the blocks holds it, also after this service is gone
    class ConsensusService::ThinReader {
    public:
        struct Sections {
            std::uint64_t                              first = 0;
            std::uint64_t                              last  = 0;
            std::map<SectionId, std::set<Transaction>> transactions;
        };

        explicit ThinReader(std::filesystem::path folder)
            : folder_(std::move(folder)) {
        }

        void follow(const EpochHistory& epochs) {
            auto            sections = epochs.first_sections();
            std::lock_guard lock(mutex_);
            first_sections_ = std::move(sections);
        }

        std::shared_ptr<const Sections> epoch(std::uint64_t epoch) {
            constexpr std::size_t KeptInMemory = 8;
            std::lock_guard       lock(mutex_);
            if (const auto known = kept_.find(epoch); known != kept_.end())
                return known->second;
            const auto file   = FileIo::read_all(folder_ / thin_record_name(epoch));
            const auto plain  = file.has_value() ? Compression::decompress(file.value())
                                                 : std::unexpected(Compression::Error::InvalidInput);
            const auto record = plain.has_value() ? decode_thin_epoch(plain.value())
                                                  : std::unexpected(ConsensusError::DataUnavailable);
            if (!record.has_value())
                return nullptr;
            auto sections   = std::make_shared<Sections>();
            sections->first = record.value().first_section;
            sections->last  = record.value().last_section;
            for (const auto& transaction : record.value().transactions)
                sections->transactions[transaction.section()].insert(transaction);
            if (kept_.size() >= KeptInMemory)
                kept_.erase(kept_.begin());
            kept_.emplace(epoch, sections);
            return sections;
        }

        std::optional<std::set<Transaction>> section(const SectionId& id) {
            const auto    number = static_cast<std::uint64_t>(std::max<std::int64_t>(0, id.to_int().value_or(0)));
            std::uint64_t at     = 0;
            {
                std::lock_guard lock(mutex_);
                at = static_cast<std::uint64_t>(std::ranges::upper_bound(first_sections_, number)
                                                - first_sections_.begin());
            }
            const auto sections = at == 0 ? nullptr : epoch(at);
            if (sections == nullptr || number < sections->first || number > sections->last)
                return std::nullopt;
            const auto found = sections->transactions.find(id);
            return found == sections->transactions.end() ? std::set<Transaction> {} : found->second;
        }

    private:
        std::filesystem::path                                    folder_;
        std::mutex                                               mutex_;
        std::vector<std::uint64_t>                               first_sections_;
        std::map<std::uint64_t, std::shared_ptr<const Sections>> kept_;
    };

    // The history that users see comes from the records once the blocks are gone
    void ConsensusService::read_history_from_records() {
        if (!thin_reader_) {
            thin_reader_ = std::make_shared<ThinReader>(thin_folder());
            node_.dag()->set_history_reader([reader = thin_reader_](const SectionId& section) {
                return reader->section(section);
            });
        }
        thin_reader_->follow(*consensus_->epochs());
    }

    // On the storage worker. The rows of the storage proofs go from the index of operations, the transfers stay
    bool ConsensusService::index_thin_records(std::uint64_t                 first,
                                              std::uint64_t                 until,
                                              std::optional<std::uint64_t> prune_through) {
        auto*                       index = node_.dag()->chain_index();
        std::shared_ptr<ThinReader> reader;
        std::vector<std::uint64_t>  first_sections;
        std::string                start_hash;
        ActorId                    network;
        {
            std::lock_guard lock(mutex_);
            if (index == nullptr || !consensus_)
                return false;
            read_history_from_records();
            reader = thin_reader_;
            if (prune_through.has_value()) {
                first_sections = consensus_->epochs()->first_sections();
                start_hash     = hash_start_document(consensus_->start());
                network        = consensus_->start().network_id;
            }
        }
        if (prune_through.has_value()
            && (!index->derived_index_ready() || first == 0 || first >= until || until > first_sections.size()
                || first_sections[until - 1] == 0 || first_sections[until - 1] - 1 != prune_through.value()))
            return false;

        for (auto epoch = first; epoch < until; ++epoch) {
            std::shared_ptr<const ThinReader::Sections> sections;
            if (prune_through.has_value()) {
                // Pruning may outlive this process, so its replacement records must be readable from disk now.
                const auto bytes = FileIo::read_all(thin_folder() / thin_record_name(epoch));
                const auto raw   = bytes.has_value() ? Compression::decompress(bytes.value())
                                                      : std::unexpected(Compression::Error::InvalidInput);
                auto record = raw.has_value() ? decode_thin_epoch(raw.value())
                                              : std::unexpected(ConsensusError::DataUnavailable);
                if (!record.has_value() || record.value().epoch != epoch || record.value().network_id != network
                    || record.value().start_document_hash != start_hash
                    || record.value().first_section != first_sections[epoch - 1]
                    || first_sections[epoch] == 0 || record.value().last_section != first_sections[epoch] - 1)
                    return false;
                auto stored   = std::make_shared<ThinReader::Sections>();
                stored->first = record.value().first_section;
                stored->last  = record.value().last_section;
                for (auto& transaction : record.value().transactions) {
                    const auto id = transaction.section();
                    if (id < SectionId(stored->first) || id > SectionId(stored->last))
                        return false;
                    stored->transactions[id].insert(std::move(transaction));
                }
                sections = std::move(stored);
            } else {
                sections = reader->epoch(epoch);
                if (sections == nullptr)
                    continue;
            }

            std::vector<Section> kept;
            for (const auto& [id, transactions] : sections->transactions)
                kept.push_back(Section { .id = id, .transactions = transactions, .control = std::nullopt });
            if (!index->keep_only(SectionId(sections->first), SectionId(sections->last), kept)) {
                eWarning("[Shadow] The operations of epoch {} could not be indexed", epoch);
                if (prune_through.has_value())
                    return false;
            }
        }
        return !prune_through.has_value() || index->make_durable();
    }

    void ConsensusService::serve_history_file(const BaseStateRequest& request, BaseStateChunk& answer) {
        const auto name =
            request.file == std::to_underlying(HistoryFile::ThinRecord)   ? thin_record_name(request.epoch)
            : request.file == std::to_underlying(HistoryFile::ThinOrigin) ? std::string(ThinOriginName)
                                                                          : std::string();
        if (name.empty() || request.offset % BaseStateChunkBytes != 0)
            return;
        std::lock_guard lock(served_states_mutex_);
        auto            known = served_records_.find(name);
        if (known == served_records_.end()) {
            const auto bytes = FileIo::read_all(thin_folder() / name);
            if (!bytes.has_value() || bytes.value().empty())
                return;
            // The hash of a file is asked with its first part and again with each next one
            if (served_records_.size() >= 256)
                served_records_.clear();
            known = served_records_
                        .emplace(name,
                                 ServedState { .size = bytes.value().size(),
                                               .hash = Utils::calculate_hash(bytes.value()) })
                        .first;
        }
        if (request.offset >= known->second.size)
            return;
        std::ifstream file(thin_folder() / name, std::ios::binary);
        std::string   bytes(static_cast<std::size_t>(
                              std::min(BaseStateChunkBytes, known->second.size - request.offset)),
                          '\0');
        file.seekg(static_cast<std::streamoff>(request.offset));
        if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
            return;
        answer.size  = known->second.size;
        answer.hash  = known->second.hash;
        answer.bytes = std::move(bytes);
    }
} // namespace ExtraChain::Consensus
