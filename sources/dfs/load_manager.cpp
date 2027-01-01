/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include "dfs/load_manager.h"
#include "dfs/vector_sync.h"

#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "dfs/dfs_service.h"
#include "utils/exc_logs.h"
#include "dfs/dfs_utils.h"
#include "dfs/legacy_catalog.h"
#include "utils/file_io.h"

#include "runtime/deadline_task.h"

#include <boost/asio/dispatch.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/post.hpp>
#include <algorithm>
#include <fstream>
#include <optional>

static constexpr std::size_t DFS_QUEUE_HIGH_WATER = 4 * 1024 * 1024;
static constexpr std::size_t DFS_QUEUE_LOW_WATER  = 2 * 1024 * 1024;
// A file whose sources all failed twice waits 30 s, then twice as long each time up to 32 min: content that no
// peer has kept every node asking its neighbours every few seconds. A peer that gets it says so and ends the wait
static constexpr int EXHAUSTED_REFRESH_CYCLES      = 1;
static constexpr int EXHAUSTED_COOLDOWN_ROUNDS     = 7;
// Background content up to 8.5 hours, as a vector no peer has: 2538 such files of one node at 128 min still made
// 21 000 refusals in a burst. A peer that gets the file says so and ends the wait
static constexpr int BACKGROUND_COOLDOWN_ROUNDS    = 11;
static constexpr int NO_CONNECTION_COOLDOWN_ROUNDS = 2;

std::chrono::seconds LoadManager::exhausted_wait(int& rounds, bool forced, std::size_t spread)
{
    rounds          = std::min(rounds + 1, forced ? EXHAUSTED_COOLDOWN_ROUNDS : BACKGROUND_COOLDOWN_ROUNDS);
    const auto wait = std::chrono::seconds(30LL << (rounds - 1));
    if (forced) {
        return wait;
    }
    // Up to a quarter longer, by file: files queued together no longer come back together
    return wait + wait * static_cast<long long>(spread % 256) / 1024;
}

// A wrong file or a refused write: 30 s, then twice as long each time, up to 8.5 hours
static std::chrono::seconds failure_wait(int& failures) {
    failures = std::min(failures + 1, BACKGROUND_COOLDOWN_ROUNDS);
    return std::chrono::seconds(30LL << (failures - 1));
}

// Waits of content that no peer had outlive a restart: each restart asked the peers for 2538 such files of one node
// again from 30 s up, 117 000 refusals in the first hour. Waits from the fifth on are kept
static constexpr int         SAVED_COOLDOWN_ROUNDS   = 5;
static constexpr auto        COOLDOWNS_SAVE_PERIOD   = std::chrono::minutes(10);
static constexpr std::size_t MAXIMUM_SAVED_COOLDOWNS = 100'000;

static std::filesystem::path cooldowns_path()
{
    return std::filesystem::path(Dfs::Basic::DFS_FOLDER) / "load-cooldowns.txt";
}

std::unordered_map<Dfs::FileLink, LoadManager::SavedCooldown> LoadManager::read_cooldowns(
    const std::filesystem::path& path)
{
    std::unordered_map<Dfs::FileLink, SavedCooldown> result;
    std::ifstream                                    file(path);
    std::string                                      owner;
    std::string                                      file_id;
    SavedCooldown                                    saved;
    while (result.size() < MAXIMUM_SAVED_COOLDOWNS && file >> owner >> file_id >> saved.rounds >> saved.until_ms) {
        const auto actor = ActorId::create(owner);
        if (!actor.has_value() || file_id.size() > 128 || saved.rounds < 1
            || saved.rounds > BACKGROUND_COOLDOWN_ROUNDS) {
            continue;
        }
        result.insert_or_assign(Dfs::FileLink { .owner_id = actor.value(), .file_id = file_id }, saved);
    }
    return result;
}

bool LoadManager::write_cooldowns(const std::filesystem::path&                            path,
                                  const std::unordered_map<Dfs::FileLink, SavedCooldown>& cooldowns)
{
    auto temporary = path;
    temporary += ".new";
    {
        std::ofstream file(temporary, std::ios::trunc);
        for (const auto& [link, saved] : cooldowns) {
            file << link.owner_id.to_string() << ' ' << link.file_id << ' ' << saved.rounds << ' ' << saved.until_ms
                 << '\n';
        }
        if (!file.flush()) {
            return false;
        }
    }
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    return !error;
}

std::chrono::system_clock::time_point LoadManager::restored_until(const SavedCooldown&                  saved,
                                                                  std::size_t                           spread,
                                                                  std::chrono::system_clock::time_point now)
{
    const auto until  = std::chrono::system_clock::time_point(std::chrono::milliseconds(saved.until_ms));
    const auto rounds = std::clamp(saved.rounds, 1, BACKGROUND_COOLDOWN_ROUNDS);
    const std::chrono::system_clock::duration span =
        std::min<std::chrono::seconds>(std::chrono::seconds(30LL << (rounds - 1)), std::chrono::minutes(30));
    return std::max(until, now + span * static_cast<std::chrono::system_clock::rep>(spread % 256) / 256);
}

std::optional<LoadManager::SavedCooldown> LoadManager::take_saved_cooldown(const Dfs::FileLink& file_link)
{
    std::lock_guard lock(saved_cooldowns_mutex_);
    if (!saved_cooldowns_.has_value()) {
        saved_cooldowns_ = read_cooldowns(cooldowns_path());
        if (!saved_cooldowns_.value().empty()) {
            eLog("[Load] {} waits of content that no peer had are restored", saved_cooldowns_.value().size());
        }
    }
    const auto found = saved_cooldowns_.value().find(file_link);
    if (found == saved_cooldowns_.value().end()) {
        return std::nullopt;
    }
    const auto saved = found->second;
    saved_cooldowns_.value().erase(found);
    return saved;
}

void LoadManager::save_cooldowns()
{
    const auto steady = std::chrono::steady_clock::now();
    if (cooldowns_saved_.time_since_epoch().count() != 0 && steady - cooldowns_saved_ < COOLDOWNS_SAVE_PERIOD) {
        return;
    }
    cooldowns_saved_ = steady;
    std::unordered_map<Dfs::FileLink, SavedCooldown> cooldowns;
    {
        std::lock_guard lock(saved_cooldowns_mutex_);
        if (!saved_cooldowns_.has_value()) {
            saved_cooldowns_ = read_cooldowns(cooldowns_path());
        }
        cooldowns = saved_cooldowns_.value();
    }
    const auto now = std::chrono::system_clock::now();
    for (auto* pool : { &m_active_downloads_priority, &m_active_downloads }) {
        auto locked = **pool;
        for (const auto& [link, info] : *locked) {
            if (!info.forced && info.cooldown_rounds >= SAVED_COOLDOWN_ROUNDS && info.cooldown_until > now) {
                const auto until = std::chrono::duration_cast<std::chrono::milliseconds>(
                    info.cooldown_until.time_since_epoch());
                cooldowns.insert_or_assign(link,
                                           SavedCooldown { .rounds = info.cooldown_rounds, .until_ms = until.count() });
            }
        }
    }
    if (cooldowns.empty() && !std::filesystem::exists(cooldowns_path())) {
        return;
    }
    if (!write_cooldowns(cooldowns_path(), cooldowns)) {
        eWarning("[Load] The waits of {} files could not be written down", cooldowns.size());
    }
}

LoadManager::LoadManager(ExtraChain::Core::ExtraChainNode* node)
    : node(node) {
    watchdog_            = ExtraChain::Core::DeadlineTask::create(node->serial_executor(), [this]() {
        if (stopping_.load(std::memory_order_acquire)) {
            return;
        }
        timer_runner();
        schedule_watchdog();
    });
    activity_connection_ = node->runtime_activity_event().subscribe([this](RuntimeActivity activity) {
        boost::asio::dispatch(this->node->serial_executor(), [this, activity] {
            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }
            if (activity == RuntimeActivity::Background) {
                watchdog_->cancel();
                return;
            }
            timer_runner();
            schedule_watchdog();
        });
    });
}

LoadManager::~LoadManager() {
    stop();
}

void LoadManager::stop() {
    if (stopping_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    upload_budget_.stop();
    activity_connection_.disconnect();
    // Keep the timer alive while queued scheduler callbacks drain.
    boost::asio::dispatch(node->serial_executor(), [watchdog = watchdog_] {
        watchdog->cancel();
    });
}

std::chrono::steady_clock::duration LoadManager::fragment_timeout(const std::string& peer) {
    constexpr std::chrono::steady_clock::duration Shortest = std::chrono::seconds(4);
    constexpr std::chrono::steady_clock::duration Longest  = std::chrono::seconds(30);
    const auto                                    paces    = *m_peer_pace;
    const auto                                    found    = paces->find(peer);
    return found == paces->end() ? Shortest : std::clamp(found->second.interval * 2, Shortest, Longest);
}

void LoadManager::note_fragment(const std::string&                  peer,
                                std::chrono::steady_clock::duration response,
                                std::size_t                         outstanding) {
    const auto now   = std::chrono::steady_clock::now();
    auto       paces = *m_peer_pace;
    if (paces->size() > 1024) {
        paces->clear();
    }
    auto&      pace    = (*paces)[peer];
    const auto elapsed = now - pace.last;
    // A pause between two files says nothing about the connection
    if (pace.last.time_since_epoch().count() != 0 && elapsed < std::chrono::seconds(30)) {
        pace.interval = (pace.interval * 3 + elapsed) / 4;
    }
    pace.last = now;
    pace.window.arrived(response, outstanding, now);
}

std::size_t LoadManager::outstanding_of(const std::string& peer) {
    auto pending = *m_amount_file_fragments_requests;
    return static_cast<std::size_t>(std::ranges::count_if(*pending, [&](const auto& entry) {
        return entry.second.fragment && entry.second.peer == peer;
    }));
}

std::size_t LoadManager::room_of(const std::string& peer) {
    const auto outstanding = outstanding_of(peer);
    const auto paces       = *m_peer_pace;
    const auto found       = paces->find(peer);
    const auto window      = found == paces->end() ? Dfs::PeerWindow().size() : found->second.window.size();
    return window > outstanding ? window - outstanding : 0;
}

bool LoadManager::room_for(std::uint64_t size) {
    constexpr std::uint64_t MaximumReserve = 2ULL * 1024 * 1024 * 1024;
    const auto              now            = std::chrono::steady_clock::now();
    if (room_checked_.time_since_epoch().count() == 0 || now - room_checked_ > std::chrono::seconds(10)) {
        room_checked_ = now;
        std::error_code error;
        const auto      space   = std::filesystem::space(Dfs::Basic::DFS_FOLDER, error);
        const auto      reserve = std::min<std::uint64_t>(space.capacity / 20, MaximumReserve);
        const auto      before  = std::exchange(room_,
                                          error ? std::numeric_limits<std::uint64_t>::max()
                                                : space.available > reserve ? space.available - reserve
                                                                            : 0);
        if (room_ == 0 && before != 0) {
            eWarning("[Load] The disk is almost full: files wait, only what the user asks for is loaded");
        }
    }
    return size <= room_;
}

std::size_t LoadManager::max_concurrent_downloads() const {
    return node->runtime_limits().dfs_downloads;
}

std::size_t LoadManager::max_forced_downloads() const {
    const auto limit = max_concurrent_downloads();
    return limit == 0 ? 0 : std::max<std::size_t>(1, limit / 2);
}

bool LoadManager::downloads_empty() const {
    // SafePtr temporaries retain their locks until the full expression ends.
    // Keep these reads in separate expressions to avoid nesting the pool locks.
    if (!m_active_downloads->empty()) {
        return false;
    }
    return m_active_downloads_priority->empty();
}

void LoadManager::schedule_watchdog() {
    boost::asio::dispatch(node->serial_executor(), [this] {
        if (stopping_.load(std::memory_order_acquire))
            return;
        if (node->runtime_activity() == RuntimeActivity::Background || max_concurrent_downloads() == 0
            || downloads_empty()) {
            watchdog_->cancel();
            return;
        }

        if (!watchdog_->active()) {
            watchdog_->schedule_after(std::chrono::seconds(5));
        }
    });
}

void LoadManager::kick(const Dfs::FileLink& file_link_to_proceed) {
    if (stopping_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard lock(pending_kicks_mutex_);
        if (file_link_to_proceed.file_id.empty()) {
            full_kick_pending_ = true;
            pending_file_kicks_.clear();
        } else if (!full_kick_pending_) {
            pending_file_kicks_.insert(file_link_to_proceed);
        }
    }

    if (kick_pending_.exchange(true)) {
        return;
    }
    boost::asio::post(node->serial_executor(), [this] {
        if (stopping_.load(std::memory_order_acquire)) {
            kick_pending_.store(false, std::memory_order_release);
            return;
        }
        bool                         run_full = false;
        std::optional<Dfs::FileLink> targeted;
        {
            std::lock_guard lock(pending_kicks_mutex_);
            run_full = full_kick_pending_ || pending_file_kicks_.size() != 1;
            if (!run_full) {
                targeted = *pending_file_kicks_.begin();
            }
            full_kick_pending_ = false;
            pending_file_kicks_.clear();
        }
        kick_pending_.store(false);
        if (!watchdog_->active()) {
            watchdog_->schedule_after(std::chrono::seconds(5));
        }
        if (run_full) {
            timer_runner();
        } else {
            timer_runner(*targeted);
        }

        // A producer can enqueue work after the pending set was drained
        // but before kick_pending_ became false. Recheck after the pass so
        // that this narrow race cannot leave a refill without a scheduler event.
        bool rerun = false;
        {
            std::lock_guard lock(pending_kicks_mutex_);
            rerun = full_kick_pending_ || !pending_file_kicks_.empty();
        }
        if (rerun && !kick_pending_.load()) {
            kick();
        }
    });
}

bool LoadManager::compute_vectors_waiting() {
    const auto now = std::chrono::system_clock::now();
    // Copy under a short lock. Holding m_completed_once over the pool locks can deadlock.
    std::set<Dfs::FileLink> completed_once;
    {
        auto locked    = *m_completed_once;
        completed_once = *locked;
    }
    auto has_fresh = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& pool) {
        auto locked = *pool;
        for (const auto& [link, info] : *locked) {
            if (node->dfs()->download_rank(link.owner_id, info.dir_row) > DfsService::RANK_OTHER_VECTORS) {
                continue;
            }
            // A repeated vector download does not hold the gate. This prevents file starvation.
            if (completed_once.contains(link)) {
                continue;
            }
            // Nor one that no peer has: after each start the files waited a minute for vectors that wait for hours
            if (info.cooldown_until > now) {
                continue;
            }
            if (now - info.queued < std::chrono::seconds(60)
                || now - info.last_fragment_received < std::chrono::seconds(15)) {
                return true;
            }
        }
        return false;
    };
    return has_fresh(m_active_downloads_priority) || has_fresh(m_active_downloads);
}

void LoadManager::timer_runner(const Dfs::FileLink file_link_to_proceed) {
    // Keep scheduling on the Core serial executor. Network and DFS workers
    // request refills here so queue selection and request accounting stay serial.
    // The queued calls preserve targeted refills without blocking the worker
    // that stored a fragment.
    // kick() also merges a burst of requests into one queued scheduler pass.
    const auto download_limit = max_concurrent_downloads();
    if (download_limit == 0 || node->runtime_activity() == RuntimeActivity::Background) {
        return;
    }
    save_cooldowns();
    {
        auto amount_file_fragments_requests_locked = *m_amount_file_fragments_requests;
        auto now                                   = std::chrono::steady_clock::now();
        for (auto it = amount_file_fragments_requests_locked->begin();
             it != amount_file_fragments_requests_locked->end();) {
            auto duration = now - it->second.sent;
            // 4s (was 10s): a dead request held the slot, and with slots full the
            // scheduler stalled entirely — one dead peer used to cost 10s.
            if (duration > fragment_timeout(it->second.peer))
                it = amount_file_fragments_requests_locked->erase(it);
            else
                ++it;
        }
    }

    // Inspect the gate before locking either pool. A targeted fragment refill
    // needs only two lookups unless an ordinary, unforced file needs the gate.
    const auto needs_vector_gate = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& pool) {
        auto       locked     = *pool;
        const auto needs_gate = [&](const auto& entry) {
            return !entry.second.forced
                   && node->dfs()->download_rank(entry.first.owner_id, entry.second.dir_row)
                          > DfsService::RANK_OTHER_VECTORS;
        };
        if (!file_link_to_proceed.file_id.empty()) {
            const auto item = locked->find(file_link_to_proceed);
            return item != locked->end() && needs_gate(*item);
        }
        return std::any_of(locked->begin(), locked->end(), needs_gate);
    };
    bool vectors_waiting = false;
    if (needs_vector_gate(m_active_downloads_priority) || needs_vector_gate(m_active_downloads)) {
        vectors_waiting = compute_vectors_waiting();
        const int state = vectors_waiting ? 1 : 0;
        if (vector_gate_state_.exchange(state) != state) {
            eLog("[Load] {}", vectors_waiting ? "files PAUSED (vectors downloading)" : "files RESUMED");
        }
    }

    // Files whose cooldown ended in this pass. They are probed again after the pass:
    // request_file reaches add_to_queue, which takes the file write lock, and writers
    // take that lock before the pool, so asking under the pool lock deadlocks.
    std::vector<Dfs::FileLink> reprobe;
    std::vector<Dfs::FileLink> again;

    auto process_func = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& active_downloads) -> bool {
        if (!active_downloads->empty()) {
            auto                       active_downloads_locked = *active_downloads;
            std::vector<Dfs::FileLink> download_order;

            // Targeted per-fragment call: touch only the file that just received a
            // fragment. The full sorted pass over every transfer (plus the gate
            // scan) runs on the periodic timer — not once per arriving fragment.
            if (!file_link_to_proceed.file_id.empty()) {
                if (active_downloads_locked->contains(file_link_to_proceed)) {
                    download_order.emplace_back(file_link_to_proceed);
                }
                // fall through with a possibly empty order — nothing else to do here
            } else {
                // Order: network vectors, application files, account vectors, other vectors, files.
                // Forced downloads come first within one rank. The rank is asked once per file, not per
                // comparison: some thousand files wait, and each finished one starts a pass
                std::vector<std::tuple<int, bool, Dfs::FileLink>> ranked;
                ranked.reserve(active_downloads_locked->size());
                for (const auto& [link, info] : *active_downloads_locked) {
                    ranked.emplace_back(node->dfs()->download_rank(link.owner_id, info.dir_row),
                                        !info.forced,
                                        link);
                }
                std::ranges::stable_sort(ranked, {}, [](const auto& entry) {
                    return std::pair { std::get<0>(entry), std::get<1>(entry) };
                });
                download_order.reserve(ranked.size());
                for (auto& entry : ranked) {
                    download_order.push_back(std::move(std::get<2>(entry)));
                }
            }

            for (const auto& file_link : download_order) {
                auto it = active_downloads_locked->find(file_link);
                if (it == active_downloads_locked->end()) {
                    continue;
                }

                auto& load_info = it->second;
                if (load_info.cooldown_until > std::chrono::system_clock::now()) {
                    continue;
                }
                if (load_info.cooldown_until.time_since_epoch().count() != 0) {
                    // Cooldown just elapsed: drop the stale source list so the block
                    // below repopulates it from the CURRENT connections. Otherwise a
                    // list of dead identifiers keeps failing and the file loops in
                    // cooldown forever even though live peers are available.
                    load_info.cooldown_until = {};
                    load_info.identifier_list.clear();
                    load_info.identifier_storage_checker.clear();
                    // Re-probe the network for the content: a peer that only knew the
                    // row (state=Known) when we first asked may have become Ready since.
                    // request_file re-broadcasts DfsFileState (throttled to 30s/file).
                    reprobe.push_back(file_link);
                }

                // Files stay paused while vectors are downloading. Forced files (explicit
                // user request_file, e.g. tapping media) are not paused.
                if (!load_info.forced
                    && node->dfs()->download_rank(file_link.owner_id, load_info.dir_row)
                           > DfsService::RANK_OTHER_VECTORS
                    && vectors_waiting) {
                    continue;
                }
                if (!load_info.forced && load_info.dir_row.type == Dfs::FileType::File
                    && !room_for(load_info.dir_row.size)) {
                    continue;
                }
                bool         ignore_timeout = file_link_to_proceed == file_link;
                bool         is_requested   = false;
                const size_t active_request_limit =
                    load_info.forced ? download_limit + max_forced_downloads() : download_limit;

                // A full request budget must not abort the whole pass. Returning here
                // starved every transfer sorted after this point: they got no requests,
                // but ALSO no bookkeeping — no disconnect cleanup, no cooldown exit, no
                // source refresh. Measured: a 9-fragment file stalled at 6 fragments for
                // 16 minutes with the pool alive, because the pass kept ending before
                // reaching it. Keep walking; only the send below is gated.
                const bool budget_full = m_amount_file_fragments_requests->size() >= active_request_limit;

                // Remove disconnected identifiers from the list
                load_info.identifier_list.erase(std::remove_if(load_info.identifier_list.begin(),
                                                               load_info.identifier_list.end(),
                                                               [this](const auto& id_pair) {
                                                                   return !node->network()->is_connection_exists(
                                                                       id_pair.first);
                                                               }),
                                                load_info.identifier_list.end());

                // If no identifiers left, try to find new peers who have this file
                if (load_info.identifier_list.empty()) {
                    eLog("[LoadManager] No active identifiers for file {}, asking neighbours", file_link.file_id);
                    load_info.identifier_storage_checker.clear();

                    // Add all active connections as potential sources
                    auto connections_locked = *node->network()->connections();
                    for (const auto& socket : *connections_locked) {
                        if (!socket || !socket->is_active() || socket->peer_meta().update_required)
                            continue;
                        const auto& conn_id = socket->identifier();
                        if (conn_id.empty())
                            continue;
                        if (!load_info.identifier_storage_checker.contains(conn_id)) {
                            load_info.identifier_storage_checker.emplace(conn_id);
                            load_info.identifier_list.emplace_back(conn_id, LoadInfo::Attempts { .counter = 0 });
                        }
                    }

                    // Still no identifiers: cool down and retry instead of dropping the
                    // download forever (connections may be seconds away from returning).
                    if (load_info.identifier_list.empty()) {
                        load_info.cooldown_rounds =
                            std::min(load_info.cooldown_rounds + 1, NO_CONNECTION_COOLDOWN_ROUNDS);
                        load_info.cooldown_until  = std::chrono::system_clock::now()
                                                   + std::chrono::seconds(30LL << (load_info.cooldown_rounds - 1));
                        eLog("[Load] COOLDOWN {}/{} for {}s: no connections",
                             file_link.owner_id,
                             file_link.file_id,
                             30LL << (load_info.cooldown_rounds - 1));
                        continue;
                    }
                }

                bool       budget_hit  = false;
                bool       holder_busy = false;
                const bool fragments   = load_info.dir_row.type == Dfs::FileType::File;
                for (auto& identifier : load_info.identifier_list) {
                    // Budget gate belongs to the SEND, not the pass: stop trying to
                    // send for this file, but let the loop finish its bookkeeping and
                    // move on to the next transfer.
                    if (budget_full || m_amount_file_fragments_requests->size() >= active_request_limit) {
                        budget_hit = true;
                        break;
                    }

                    auto now      = std::chrono::system_clock::now();
                    auto duration = now - identifier.second.last_attempt;
                    if (!node->network()->is_connection_exists(identifier.first)) {
                        // eCritical(
                        //     "LoadManager::timer_runner, connection with identifier ({}) not exist for file_link:
                        //     {}.", identifier.first, it.first);
                        continue;
                    }

                    // A busy holder is worth the wait, a guess is not worth the question
                    if (identifier.second.counter >= 3 || (holder_busy && !identifier.second.holder))
                        continue;
                    // Retry to the same peer — 4s (was 10s), paired with the slot timeout.
                    else if (identifier.second.counter == 0
                             || (duration > std::chrono::seconds(4) || ignore_timeout)) {
                        const auto room = fragments ? room_of(identifier.first) : 1;
                        if (room == 0) {
                            holder_busy = true;
                            continue;
                        }
                        if (identifier.second.counter == 1 && load_info.identifier_list.size() == 1) {
                            this->node->network()->send_message(file_link,
                                                                MessageType::DfsFileRequestContinueUpload,
                                                                SendMode::Neighbours,
                                                                MessageStatus::Request);
                        }

                        Responder responder(nullptr);
                        responder.add_identifier(identifier.first);
                        responder = responder.with_new_message_id();
                        const FragmentRequest pending { std::chrono::steady_clock::now(),
                                                        identifier.first,
                                                        responder.message_id(),
                                                        fragments };

                        Dfs::FileLinkFragment output;
                        output.file_link = file_link;

                        bool is_setted     = false;
                        bool all_in_flight = false;

                        if (it->second.amount_fragments > 0) {
                            // True also covers the tail state where fragments_left is
                            // already empty: everything received, the pool is still
                            // writing/finalizing — nothing to request, but the transfer
                            // is alive and must not fall into the give-up path.
                            all_in_flight = true;
                            const auto& left = it->second.fragments_left;
                            for (auto fragment = boost::icl::elements_begin(left);
                                 fragment != boost::icl::elements_end(left);
                                 ++fragment) {
                                const auto number = *fragment;
                                if (m_amount_file_fragments_requests->size() >= active_request_limit
                                    || output.fragment_numbers.size() >= room)
                                    break;
                                // Slot bookkeeping is per single fragment. A cumulative key
                                // ({1},{1,2},{1,2,3}...) is only erased by the 4s purge, never
                                // by fragment arrival, so it pins a slot and stalls the pipeline.
                                Dfs::FileLinkFragment single;
                                single.file_link = file_link;
                                single.fragment_numbers.emplace(number);
                                if (!m_amount_file_fragments_requests->emplace(single, pending).second) {
                                    continue; // already in flight
                                }
                                output.fragment_numbers.emplace(number);
                                is_setted     = true;
                                all_in_flight = false;
                            }
                        } else {
                            output.fragment_numbers.emplace(1);
                            m_amount_file_fragments_requests->emplace(output, pending);
                            is_setted = true;
                        }

                        if (is_setted) {
                            // The attempt counter only moves when a request actually
                            // goes out — an idle pass (window full, tail finalizing)
                            // must not age the source towards the dead-peer limit.
                            identifier.second.counter++;
                            identifier.second.last_attempt = std::chrono::system_clock::now();
                            it->second.last_source         = identifier.first;
                            eDebug("[Load] REQUEST {}/{} fragments={} left={} from {} attempt={} inflight={}/{}",
                                   file_link.owner_id,
                                   file_link.file_id.substr(0, 12),
                                   output.fragment_numbers.size(),
                                   it->second.fragments_left.size(),
                                   identifier.first.substr(0, 8),
                                   identifier.second.counter,
                                   m_amount_file_fragments_requests->size(),
                                   active_request_limit);
                            if (load_info.dir_row.type == Dfs::FileType::Vector
                                || load_info.dir_row.type == Dfs::FileType::Dictionary) {
                                node->dfs()->vector_sync().request(file_link, identifier.first);
                            } else {
                                {
                                    const auto outstanding = outstanding_of(identifier.first);
                                    const auto asked_at    = std::chrono::steady_clock::now();
                                    auto       asked       = *m_asked_fragments;
                                    std::erase_if(*asked, [&](const auto& entry) {
                                        return asked_at - entry.second.sent > std::chrono::minutes(2);
                                    });
                                    asked->insert_or_assign(responder.message_id(),
                                                            AskedFragments { .sent        = asked_at,
                                                                             .peer        = identifier.first,
                                                                             .fragments   = output,
                                                                             .outstanding = outstanding });
                                }
                                node->network()->send_message(output,
                                                              MessageType::DfsFileRequest,
                                                              SendMode::Focused,
                                                              MessageStatus::NoStatus,
                                                              responder);
                            }

                            // eLog("LoadManager::timer_runner, request source {}, attempt {}", identifier.first,
                            // identifier.second.counter);
                            is_requested = true;
                            break;
                        }
                        if (all_in_flight) {
                            // Everything left is already requested and waiting — the
                            // transfer is alive, don't burn a source-refresh cycle.
                            is_requested = true;
                            break;
                        }
                    } else if (load_info.forced) {
                        // An urgent transfer must not wait behind a cooling-down
                        // source while other confirmed sources are available.
                        continue;
                    } else {
                        is_requested = true;
                        break;
                    }
                }
                budget_hit                = budget_hit || (holder_busy && !is_requested);
                auto identifier_list_size = load_info.identifier_list.size();
                // A pass cut short by the request budget says nothing about the
                // sources — do not let it climb the refresh/cooldown counters.
                if (!is_requested && !budget_hit && identifier_list_size > 0) {
                    // Every source said it cannot serve the file: asking them all again at once only doubled the
                    // requests for content no peer has (some 40 000 an hour on one node)
                    const bool all_refused = std::ranges::all_of(load_info.identifier_list, [](const auto& entry) {
                        return entry.second.refused;
                    });
                    // The peer that brought the row is asked first, and often it has only the row: the file waited
                    // half a minute with its holder connected
                    bool untried = false;
                    for (auto& peer : node->network()->active_data_peer_identifiers()) {
                        if (load_info.identifier_storage_checker.insert(peer).second) {
                            load_info.identifier_list.emplace_back(std::move(peer),
                                                                   LoadInfo::Attempts { .counter = 0 });
                            untried = true;
                        }
                    }
                    if (untried) {
                        again.push_back(file_link);
                        continue;
                    }
                    if (all_refused || ++load_info.source_refresh_cycles > EXHAUSTED_REFRESH_CYCLES) {
                        // Sources exhausted, but this is rarely terminal (the hub may not
                        // have fetched the content yet): back off exponentially and retry.
                        load_info.source_refresh_cycles = 0;
                        const auto wait =
                            exhausted_wait(load_info.cooldown_rounds, load_info.forced, file_link.hash());
                        load_info.cooldown_until = std::chrono::system_clock::now() + wait;
                        eLog("[Load] COOLDOWN {}/{} for {}s after exhausted sources",
                             file_link.owner_id,
                             file_link.file_id,
                             wait.count());
                        continue;
                    }
                    eLog("[LoadManager] Exhausted identifiers for file {}, refreshing sources", file_link.file_id);
                    load_info.identifier_list.clear();
                    load_info.identifier_storage_checker.clear();
                }
            }
            return true;
        }
        return true;
    };

    if (process_func(m_active_downloads_priority))
        process_func(m_active_downloads);
    for (const auto& file_link : reprobe) {
        node->dfs()->probe_file(file_link.owner_id, file_link.file_id);
    }
    for (const auto& file_link : again) {
        kick(file_link);
    }

    // Idle: nothing queued in either pool — stop the periodic tick so an idle
    // messenger does not wake the CPU every 5 seconds (battery on phones).
    // kick() re-arms the timer when a download is queued again.
    if (file_link_to_proceed.file_id.empty() && downloads_empty()) {
        watchdog_->cancel();
    }
}

void LoadManager::remove_active_download(const Dfs::FileLinkFragment& file_link_fragment) {
    const auto&     file_link = file_link_fragment.file_link;
    std::lock_guard write_lock(m_write_file_mutexes[file_link.hash() % WRITE_STRIPES]);
    m_active_downloads_priority->erase(file_link_fragment.file_link);
    m_active_downloads->erase(file_link_fragment.file_link);
    {
        auto pending = *m_amount_file_fragments_requests;
        std::erase_if(*pending, [&](const auto& entry) {
            return entry.first.file_link == file_link;
        });
    }
    m_active_reads->erase(file_link);
    schedule_watchdog();
}

void LoadManager::prefer_source(const Dfs::FileLink& file_link, const std::string& identifier) {
    // The scheduler asks the first eligible source for the whole window and gives
    // it three silent attempts before moving on. Sources seeded from the connection
    // list are guesses; a peer that answered Ready is a confirmed holder, and it
    // arrived at the back of that list — behind up to five guesses at 4-5s each.
    // Measured on a 7-node loopback stand: a 1MB file took 1.5s when the guess was
    // right and up to 41s when it was not. Put the confirmed holder first.
    auto process_func = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& active_downloads) {
        auto locked = *active_downloads;
        auto it     = locked->find(file_link);
        if (it == locked->end()) {
            return false;
        }
        auto& list = it->second.identifier_list;
        auto  pos  = std::find_if(list.begin(), list.end(), [&](const auto& entry) {
            return entry.first == identifier;
        });
        if (pos == list.end()) {
            it->second.identifier_storage_checker.emplace(identifier);
            list.insert(list.begin(), { identifier, LoadInfo::Attempts { .counter = 0, .holder = true } });
        } else {
            pos->second = { .holder = true };
            if (pos != list.begin()) {
                std::rotate(list.begin(), pos, std::next(pos));
            }
        }
        if (it->second.content_refused) {
            return false;
        }
        it->second.cooldown_until        = {};
        it->second.cooldown_rounds       = 0;
        it->second.source_refresh_cycles = 0;
        return true;
    };
    if (process_func(m_active_downloads_priority) || process_func(m_active_downloads)) {
        kick(file_link);
    }
}

void LoadManager::content_refused(const Dfs::FileLink& file_link, std::chrono::system_clock::time_point until) {
    // Each peer answered Ready and served a package our catalog refuses: the source refresh
    // found them again at once, and the vector cycled through them every few seconds for good
    auto process_func = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& active_downloads) {
        auto locked = *active_downloads;
        auto it     = locked->find(file_link);
        if (it == locked->end()) {
            return false;
        }
        it->second.content_refused       = true;
        it->second.cooldown_until        = std::max(it->second.cooldown_until, until);
        it->second.source_refresh_cycles = 0;
        it->second.identifier_list.clear();
        it->second.identifier_storage_checker.clear();
        return true;
    };
    if (process_func(m_active_downloads_priority) || process_func(m_active_downloads)) {
        auto pending_locked = *m_amount_file_fragments_requests;
        std::erase_if(*pending_locked, [&](const auto& entry) {
            return entry.first.file_link == file_link;
        });
    }
}

void LoadManager::drop_source(const Dfs::FileLink& file_link, const std::string& identifier) {
    // Keep a refused peer exhausted until the normal source refresh. Erasing it
    // lets the immediate refill rediscover the same peer with zero attempts.
    bool waiting_on_it = false;
    auto process_func  = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& active_downloads) {
        auto locked = *active_downloads;
        auto it     = locked->find(file_link);
        if (it == locked->end()) {
            return false;
        }
        auto& list   = it->second.identifier_list;
        auto  source = std::find_if(list.begin(), list.end(), [&](const auto& entry) {
            return entry.first == identifier;
        });
        if (source == list.end() || source->second.refused) {
            return false;
        }
        source->second.refused      = true;
        source->second.counter      = 3;
        source->second.last_attempt = std::chrono::system_clock::now();
        // Only the peer we are actually waiting on holds the window. Refusals
        // from the other probed peers must not release it: the targeted refill
        // skips the retry timer, so it would re-ask the pending source at once
        // and burn its three attempts before its answer had a chance to arrive.
        waiting_on_it = it->second.last_source == identifier;
        return true;
    };
    const bool dropped = process_func(m_active_downloads_priority) || process_func(m_active_downloads);
    if (!dropped) {
        return;
    }
    eDebug("[Load] DROP source {} for {}/{}: it cannot serve the file{}",
           identifier.substr(0, 8),
           file_link.owner_id,
           file_link.file_id.substr(0, 12),
           waiting_on_it ? " (window released)" : "");
    if (!waiting_on_it) {
        return;
    }
    {
        auto pending_locked = *m_amount_file_fragments_requests;
        std::erase_if(*pending_locked, [&](const auto& entry) {
            return entry.first.file_link == file_link;
        });
    }
    kick(file_link);
}

std::filesystem::path LoadManager::parts_path(const Dfs::FileLink& file_link) {
    auto path = std::filesystem::path(Dfs::Path::filePath(file_link.owner_id, file_link.file_id));
    path += ".parts";
    return path;
}

LoadInfo::FragmentSet LoadManager::read_parts(const Dfs::FileLink& file_link, const Dfs::DirRow& dir_row) {
    LoadInfo::FragmentSet result;
    std::ifstream         file(parts_path(file_link));
    std::string           hash;
    std::uint64_t         size = 0;
    if (!file || !(file >> hash >> size)) {
        return result;
    }
    // The hash of the whole file decides in the end
    if (hash != dir_row.hash || size != dir_row.size) {
        file.close();
        forget_parts(file_link);
        return result;
    }
    const std::size_t count = size == 0 ? 1 : 1 + (size - 1) / Dfs::Basic::FRAGMENT_SIZE;
    std::size_t       first = 0;
    std::size_t       last  = 0;
    while (file >> first >> last) {
        if (first == 0 || last < first || last > count) {
            return {};
        }
        result.add(LoadInfo::FragmentSet::interval_type::closed(first, last));
    }
    return result;
}

void LoadManager::write_parts(const Dfs::FileLink& file_link,
                              const Dfs::DirRow&   dir_row,
                              const ReadStorage&   storage) {
    auto text = fmt::format("{} {}\n", dir_row.hash, dir_row.size);
    for (const auto& interval : storage.fragments_achieved) {
        text += fmt::format("{} {}\n", boost::icl::first(interval), boost::icl::last(interval));
    }
    static_cast<void>(FileIo::write_unsynced(parts_path(file_link), text));
}

void LoadManager::forget_parts(const Dfs::FileLink& file_link) {
    std::error_code error;
    std::filesystem::remove(parts_path(file_link), error);
}

void LoadManager::remember_holder(const Dfs::FileLink& file_link, const std::string& identifier) {
    const auto now     = std::chrono::steady_clock::now();
    auto       holders = *m_early_holders;
    std::erase_if(*holders, [now](const auto& entry) {
        return now - entry.second.second > std::chrono::minutes(2);
    });
    if (holders->size() < 4096) {
        holders->insert_or_assign(file_link, std::pair { identifier, now });
    }
}

std::string LoadManager::take_holder(const Dfs::FileLink& file_link) {
    auto       holders = *m_early_holders;
    const auto found   = holders->find(file_link);
    if (found == holders->end()) {
        return {};
    }
    auto identifier = std::move(found->second.first);
    holders->erase(found);
    return identifier;
}

bool LoadManager::add_node_identifier(const Dfs::FileLink& file_link, std::string identifier) {
    auto process_func = [&file_link,
                         &identifier](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& active_downloads,
                                      bool                                                  is_priority) {
        auto active_downloads_locked = *active_downloads;
        auto it                      = active_downloads_locked->find(file_link);
        if (it != active_downloads_locked->end()) {
            auto identifier_storage_checker_it = it->second.identifier_storage_checker.emplace(identifier);
            if (identifier_storage_checker_it.second) {
                it->second.identifier_list.emplace_back(identifier, LoadInfo::Attempts { .counter = 0 });
                eLog("m_active_downloads{} update list: {} || {}",
                     is_priority ? "_priority" : "",
                     file_link.hash(),
                     identifier);
                return true;
            }
        }
        return false;
    };

    if (process_func(m_active_downloads_priority, true)) {
        return true;
    }
    return process_func(m_active_downloads, false);
}

void LoadManager::add_to_queue(const ActorId&     owner_id,
                               const Dfs::DirRow& dir_row,
                               const std::string& identifier,
                               const bool         notify_neighbours) {
    if (dir_row.state == Dfs::FileState::Removed || stopping_.load(std::memory_order_acquire))
        return;
    if (dir_row.type == Dfs::FileType::Collection) {
        node->dfs()->request_collection({ owner_id, dir_row.file_id }, identifier);
        return;
    }

    auto file_link = Dfs::FileLink { .owner_id = owner_id, .file_id = dir_row.file_id };
    std::lock_guard write_lock(m_write_file_mutexes[file_link.hash() % WRITE_STRIPES]);
    bool is_forced = node->dfs()->is_forced_file(file_link);

    bool is_priority = node->dfs()->is_priority(file_link) || is_forced;

    if (!node_enabled.load()) {
        return;
    }

    if (dir_row.type == Dfs::FileType::Folder) {
        return;
    }

    bool is_full = node->dfs()->mode() == DfsMode::Full;

    auto update_existing = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& active_downloads) {
        auto active_downloads_locked = *active_downloads;
        auto existing                = active_downloads_locked->find(file_link);
        if (existing == active_downloads_locked->end()) {
            return false;
        }

        if (is_forced) {
            existing->second.forced = true;
        }
        // Metadata can queue the file before a peer requests a completion notice.
        existing->second.notify_neighbours = existing->second.notify_neighbours || notify_neighbours;
        if (!identifier.empty() && existing->second.identifier_storage_checker.emplace(identifier).second) {
            existing->second.identifier_list.emplace_back(identifier, LoadInfo::Attempts { .counter = 0 });
        }
        return true;
    };

    // A repeated forced request must promote the existing transfer instead of
    // discarding its source selection, retry counters and partial progress.
    if (update_existing(m_active_downloads_priority) || update_existing(m_active_downloads)) {
        if (is_forced) {
            node->dfs()->consume_forced_file(file_link);
            kick(file_link);
        }
        return;
    }

    if (is_forced) {
        node->dfs()->consume_forced_file(file_link);
    }

    bool need_load = is_full || node->dfs()->is_priority(file_link) || is_forced;

    if (/*dir_row.type == Dfs::FileType::File && (dir_row.state != Dfs::FileState::Ready ||*/ !need_load /*)*/) {
        return;
    }

    auto row =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->get_db_instance(), owner_id, dir_row.file_id);
    if (row.has_value() && row.value().state == Dfs::FileState::Removed)
        return;

    // Vector unreadable on disk (missing DB or .vector template companion) while .dirs says
    // Ready with the correct hash — state left by an interrupted write (kill during sync).
    // All early-returns below used to permanently block re-download. Don't skip: the
    // content-package will restore both files.
    bool vector_broken_on_disk = false;
    // A Known vector was never here: 569 of them on one node said REPAIR at every start
    if (row.has_value() && row->type == Dfs::FileType::Vector
        && (row->state == Dfs::FileState::Ready || row->state == Dfs::FileState::Partial)) {
        const auto main_path = std::filesystem::path(Dfs::Path::filePath(owner_id, dir_row.file_id));
        vector_broken_on_disk =
            !std::filesystem::exists(main_path) || !std::filesystem::exists(main_path.string() + ".vector");
        if (vector_broken_on_disk) {
            eWarning("[Load] REPAIR {}/{}: vector unreadable on disk (db or .vector missing)",
                     owner_id,
                     dir_row.file_id);
        }
    }

    if (row.has_value() && !vector_broken_on_disk) {
        if (row->state == Dfs::FileState::Ready || row->state == Dfs::FileState::Partial) {
            auto file_path = Dfs::Path::file_path(owner_id, dir_row.file_id);
            if (!file_path.has_value()) {
                return;
            }

            if (row->type == Dfs::FileType::File && file_path->exists()) {
                if (row->last_modified > dir_row.last_modified) {
                    return;
                }
            }

            if (row->type != Dfs::FileType::File && file_path->exists()) {
                // return; // TODO: vectorupdate
            }

            if ((row->type == Dfs::FileType::Vector || row->type == Dfs::FileType::Dictionary)
                && file_path->exists() && row->hash == dir_row.hash) {
                auto res = node->dfs()->make_vector(owner_id,
                                                    dir_row.file_id,
                                                    false,
                                                    node->account_controller()->system_actor().id());
                if (res.has_value()) {
                    auto& [dir_row, dfs_vector] = res.value();
                    if (row.has_value()) {
                        auto hash_size = dfs_vector.data_hash_size();
                        // A row of the old network carries the hash of the template its owner signed, not of the rows
                        if (hash_size.has_value()
                            && (dir_row.hash == hash_size.value().first || Dfs::legacy_catalog_row(dir_row))) {
                            return;
                        }
                    }
                }
            }
        }
    }

    // check duplicate
    if (!vector_broken_on_disk
        && node->dfs()->is_file_already_downloaded(owner_id, dir_row.file_id, dir_row.hash)) {
        // A crash can leave complete content on disk before its Ready state commits.
        if (row.has_value() && row.value().type == Dfs::FileType::File && row.value().hash == dir_row.hash
            && (row.value().state == Dfs::FileState::Known || row.value().state == Dfs::FileState::Partial)) {
            node->dfs()->completeDownloadedFile(owner_id, row.value());
        }
        return;
    }

    // eLog("Adding file to download queue: {} / {}", owner_id, dir_row);

    // No directory here: queuing a download is not storing anything. It is created when
    // the first fragment lands (file_fragment_achieved), so a download that never
    // completes leaves nothing on disk. See docs/TODO.md 0.46.

    auto load_info   = LoadInfo { .dir_row = dir_row };
    load_info.queued = std::chrono::system_clock::now();
    // Content that no peer had before a restart waits on
    if (!is_forced) {
        if (const auto saved = take_saved_cooldown(file_link); saved.has_value()) {
            load_info.cooldown_rounds = saved.value().rounds;
            load_info.cooldown_until  = restored_until(saved.value(), file_link.hash(), load_info.queued);
        }
    }
    // LoadInfo::Attempts attempts { .counter = 1, .last_attempt = std::chrono::system_clock::now()};
    LoadInfo::Attempts attempts { .counter = 0 };
    if (!identifier.empty()) {
        load_info.identifier_storage_checker.emplace(identifier);
        load_info.identifier_list.emplace_back(identifier, attempts);
    }

    if (const auto holder = take_holder(file_link); !holder.empty()) {
        load_info.identifier_storage_checker.insert(holder);
        std::erase_if(load_info.identifier_list, [&holder](const auto& source) {
            return source.first == holder;
        });
        load_info.identifier_list.insert(load_info.identifier_list.begin(), { holder, attempts });
        load_info.cooldown_until = {};
    }

    if (is_forced) {
        auto connections_locked = *node->network()->connections();
        for (const auto& socket : *connections_locked) {
            // An outdated peer only reads: a request to it reached no connected target
            if (!socket || !socket->is_active() || socket->peer_meta().update_required) {
                continue;
            }

            const auto& conn_id = socket->identifier();
            if (conn_id.empty() || load_info.identifier_storage_checker.contains(conn_id)) {
                continue;
            }

            load_info.identifier_storage_checker.emplace(conn_id);
            load_info.identifier_list.emplace_back(conn_id, attempts);
        }
    }

    // The stored size is known from the dir row, so the fragment map can be
    // seeded upfront: the first scheduler pass fills the whole request window
    // instead of fetching fragment 1 alone and waiting a round-trip to learn
    // the count.
    if (dir_row.type == Dfs::FileType::File) {
        load_info.amount_fragments = dir_row.size == 0 ? 1 : 1 + (dir_row.size - 1) / Dfs::Basic::FRAGMENT_SIZE;
        load_info.fragments_left.add(LoadInfo::FragmentSet::interval_type::closed(1, load_info.amount_fragments));
        load_info.resumed = read_parts(file_link, dir_row);
        if (boost::icl::contains(load_info.resumed, load_info.fragments_left)) {
            // The last fragment starts the check of the whole file
            load_info.resumed.subtract(load_info.amount_fragments);
        }
        load_info.fragments_left -= load_info.resumed;
        if (!load_info.resumed.empty()) {
            eLog("[Load] RESUME {}/{}: {} of {} fragments are here",
                 owner_id,
                 dir_row.file_id,
                 load_info.resumed.size(),
                 load_info.amount_fragments);
        }
    }

    load_info.dir_row.state = Dfs::FileState::Known;

    load_info.notify_neighbours = notify_neighbours;
    load_info.forced            = is_forced;

    std::pair<std::unordered_map<Dfs::FileLink, LoadInfo>::iterator, bool> res;
    if (is_priority)
        res = m_active_downloads_priority->emplace(file_link, load_info);
    else
        res = m_active_downloads->emplace(file_link, load_info);
    if (res.second) {
        eLog("[Load] QUEUE rank={} {} {}/{} size={} hash={} lm={}{}{}",
             node->dfs()->download_rank(owner_id, dir_row),
             dir_row.folder.value_or("-"),
             owner_id,
             dir_row.file_id,
             dir_row.size,
             dir_row.hash.substr(0, 8),
             dir_row.last_modified,
             is_forced ? " forced" : "",
             is_priority ? " prio-pool" : "");
        kick();
        // Responder responder(nullptr);
        // responder.add_identifier(identifier);
        // this->node->network()->send_message(file_link,
        //         MessageType::DfsFileRequest,
        //         SendMode::Focused,
        //         MessageStatus::NoStatus,
        //         responder);
        eLog("m_active_downloads{}->emplace: {}", is_priority ? "_priority" : "", file_link);
        if (load_info.forced) {
            kick(file_link);
        }
        schedule_watchdog();
    } else {
        // eWarning("LoadManager::add_to_queue, file_link exist: {}. Adding identifier to the list...", file_link);
        add_node_identifier(file_link, identifier);
    }
}

void LoadManager::add_to_queue(const ActorId&                  owner_id,
                               const std::vector<Dfs::DirRow>& dir_rows,
                               const std::string&              identifier) {
    if (dir_rows.empty()) {
        return;
    }

    bool is_full = node->dfs()->mode() == DfsMode::Full;

    for (const auto& dir_row : dir_rows) {
        if (dir_row.state == Dfs::FileState::Removed) {
            continue;
        }

        auto file_link = Dfs::FileLink { .owner_id = owner_id, .file_id = dir_row.file_id };
        // forces_files_: request_file could arrive BEFORE this actor's dirs synced (file
        // from another user after a from-scratch import) — the newly arrived dir_row is
        // itself the signal it's now downloadable. Otherwise the file would wait for
        // another request_file (30s throttle plus another UI request).
        bool need_load = is_full || node->dfs()->is_priority(file_link) || node->dfs()->is_forced_file(file_link);
        if (/* dir_row.type == Dfs::FileType::File && */ !need_load) {
            continue;
        }

        add_to_queue(owner_id, dir_row, identifier);
    }
}

void LoadManager::share_stored_file(const Dfs::FileLinkFragment& file_link_fragment, const Responder& responder) {
    if (responder.identifiers().size() != 1 || file_link_fragment.fragment_numbers.empty()
        || file_link_fragment.fragment_numbers.size() > 256) {
        return;
    }
    auto path = Dfs::Path::file_path(file_link_fragment.file_link.owner_id, file_link_fragment.file_link.file_id);
    if (!path.has_value()) {
        // eCritical("LoadManager::share_stored_file, no path. file_id: {}", file_link_fragment.file_link.file_id);
        return;
    }

    auto dir_row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->get_db_instance(),
                                                                  file_link_fragment.file_link.owner_id,
                                                                  file_link_fragment.file_link.file_id);
    // A request we cannot serve gets a negative FileState back. Silence here used
    // to cost the requester three 4s attempts before it tried the next peer.
    const auto decline = [&](Dfs::FileState state) {
        responder.send_response(Dfs::Packets::FileState { .owner_id = file_link_fragment.file_link.owner_id,
                                                          .file_id  = file_link_fragment.file_link.file_id,
                                                          .state    = state },
                                MessageType::DfsFileState,
                                SendMode::Focused,
                                MessageStatus::Response);
    };
    if (!dir_row.has_value()) {
        decline(Dfs::FileState::Unknown);
        return;
    }

    // Never serve a file we haven't fully assembled ourselves. During replication
    // fan-out every peer asks every connection, including nodes still mid-download;
    // those used to read their own partially-written file and served ZEROES from
    // the unwritten holes as valid fragments — the requester assembled a full-size
    // corrupted copy (the "Ooops"/stuck-partial family). A Known-state row answers
    // Known, so the requester drops us as a source instead of timing out on us.
    if (dir_row->state != Dfs::FileState::Ready) {
        decline(Dfs::FileState::Known);
        return;
    }

    auto size = path->file_size();
    if (!size.has_value()) {
        // eCritical("LoadManager::share_stored_file, no size. file_id: {}", file_link_fragment.file_link.file_id);
        return;
    }
    const uint64_t total_size = size.value();
    // Belt and braces: a Ready row with a shorter file on disk is corrupt/partial.
    // Plain files only: a vector's catalog size is the hashed content, not the
    // sqlite file, and with recent rows still in the WAL the main file is smaller —
    // that refused to serve complete vectors and left partial copies unrepaired.
    if (dir_row->type == Dfs::FileType::File && dir_row->size > 0
        && total_size < static_cast<uint64_t>(dir_row->size)) {
        eWarning("[Dfs] share_stored_file: refusing to serve partial file {} ({}/{} bytes)",
                 file_link_fragment.file_link.file_id,
                 total_size,
                 dir_row->size);
        decline(Dfs::FileState::Known);
        return;
    }

    if (dir_row->type != Dfs::FileType::File) {
        if (dir_row->type == Dfs::FileType::Folder) {
            return;
        }
        if (dir_row->type == Dfs::FileType::Collection) {
            node->dfs()->network_request_collection(file_link_fragment.file_link.owner_id,
                                                    file_link_fragment.file_link.file_id,
                                                    responder);
            // eCritical("LoadManager::share_stored_file, its a collection. Another thlow. file_id: {}",
            // file_link_fragment.file_link.file_id);
        }
        if (dir_row->type == Dfs::FileType::Vector || dir_row->type == Dfs::FileType::Dictionary) {
            node->dfs()->network_request_vector(file_link_fragment.file_link.owner_id,
                                                file_link_fragment.file_link.file_id,
                                                responder);
            // eCritical("LoadManager::share_stored_file, its a vector. Another thlow. file_id: {}",
            // file_link_fragment.file_link.file_id);
        }
        return;
    }

    static auto calculate_max_offsets = [](size_t total_size, size_t buffer_size) -> size_t {
        return total_size == 0 ? 1 : 1 + (total_size - 1) / buffer_size;
    };

    auto max_offsets = calculate_max_offsets(total_size, Dfs::Basic::FRAGMENT_SIZE);

    std::string identifier = *responder.identifiers().begin();
    eDebug("[Load] SERVE {}/{} fragments={} to {}",
           file_link_fragment.file_link.owner_id,
           file_link_fragment.file_link.file_id.substr(0, 12),
           file_link_fragment.fragment_numbers.size(),
           identifier.substr(0, 8));
    // Each request reads up to 64 MB, and a peer could start thousands of them
    auto reservation = upload_budget_.reserve(identifier, 1);
    if (!reservation) {
        return;
    }
    boost::asio::co_spawn(
        node->storage_executor(),
        [this,
         reservation = std::move(reservation),
         identifier,
         message_id = responder.message_id(),
         max_offsets,
         total_size,
         file_link_fragment,
         path = path.value(),
         dir_row]() -> boost::asio::awaitable<void> {
            boost::asio::steady_timer backpressure(node->runtime_executor());
            uint64_t                  offset = 0;

            for (const auto& fragment_number : file_link_fragment.fragment_numbers) {
                if (stopping_.load(std::memory_order_acquire) || !node_enabled.load()) {
                    co_return;
                }
                if (fragment_number == 0 || fragment_number > max_offsets) {
                    continue;
                }
                offset     = Dfs::Basic::FRAGMENT_SIZE * (fragment_number - 1);
                auto chunk = Utils::read_file_chunk(path, offset, Dfs::Basic::FRAGMENT_SIZE);
                if (!chunk.has_value()) {
                    // eCritical("[Dfs] LoadManager::share_stored_file, empy file chunk. owner_id: {}, file_id: {},
                    // fragment number: {}", file_link_fragment.file_link.owner_id,
                    // file_link_fragment.file_link.file_id, fragment_number);
                    co_return;
                }
                auto chunk_size = chunk->size();

                Dfs::Packets::FragmentData file_fragment;
                file_fragment.owner_id              = file_link_fragment.file_link.owner_id;
                file_fragment.file_id               = file_link_fragment.file_link.file_id;
                file_fragment.data                  = std::move(*chunk);
                file_fragment.offset                = offset;
                file_fragment.current_size          = chunk_size;
                file_fragment.fragment_number       = fragment_number;
                file_fragment.full_amount_fragments = max_offsets;
                if (!this->node->network()->is_active_connection_exists()) {
                    // eCritical("[Dfs] LoadManager::share_stored_file, no active connections. Cannot share file.
                    // owner_id: {}, file_id: {}, offset: {}", file_link_fragment.file_link.owner_id,
                    // file_link_fragment.file_link.file_id, offset);
                    co_return;
                }

                Responder responder(nullptr);
                responder.add_identifier(identifier);
                responder.set_message_id(message_id);

                // A batch shares one request ID; NoStatus dedup would discard every later fragment.
                auto sent_message_id = this->node->network()->send_message(file_fragment,
                                                                           MessageType::DfsFileFragment,
                                                                           SendMode::Focused,
                                                                           MessageStatus::Response,
                                                                           responder);
                // eLog("[Dfs] LoadManager::share_stored_file, file fragment sended (message_id: {}). owner_id: {},
                // file_id: {}, offset: {}", message_id, file_link_fragment.file_link.owner_id,
                // file_link_fragment.file_link.file_id, offset);

                // offset += Dfs::Basic::FRAGMENT_SIZE;

                int progress = static_cast<int>((fragment_number * 100) / max_offsets);
                node->dfs()->notify_upload_progress(file_link_fragment.file_link.owner_id,
                                                    file_link_fragment.file_link.file_id,
                                                    progress);
                if (node->network()->connection_pending_bytes(identifier) > DFS_QUEUE_HIGH_WATER) {
                    while (!stopping_.load(std::memory_order_acquire) && node_enabled.load()
                           && node->network()->is_connection_exists(identifier)
                           && node->network()->connection_pending_bytes(identifier) > DFS_QUEUE_LOW_WATER) {
                        backpressure.expires_after(std::chrono::milliseconds(2));
                        boost::system::error_code error;
                        co_await backpressure.async_wait(
                            boost::asio::redirect_error(boost::asio::use_awaitable, error));
                        if (error)
                            co_return;
                    }
                }
            }

            node->dfs()->notify_upload_progress(file_link_fragment.file_link.owner_id,
                                                file_link_fragment.file_link.file_id,
                                                100);
        },
        [](std::exception_ptr error) {
            if (!error)
                return;
            try {
                std::rethrow_exception(error);
            } catch (const std::exception& exception) {
                eWarning("[Load] Fragment upload failed: {}", exception.what());
            } catch (...) {
                eWarning("[Load] Fragment upload failed");
            }
        });
    // eLog("[Dfs] LoadManager::share_stored_file, file pushed to waiting send queue. owner_id: {}, file_id: {}",
    // file_link_fragment.file_link.owner_id, file_link_fragment.file_link.file_id);
}

void LoadManager::broadcast_file_exist(const ActorId& owner_id, const std::string& file_id) {
    auto path = Dfs::Path::file_path(owner_id, file_id);
    if (!path.has_value()) {
        return;
    }

    auto dir_row =
        Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->get_db_instance(), owner_id, file_id);
    if (!dir_row.has_value()) {
        return;
    }

    // auto size = path->file_size();
    // if (!size.has_value()) {
    //     return;
    // }
    // const uint64_t total_size = size.value();

    if (dir_row->type != Dfs::FileType::File) {
        if (dir_row->type == Dfs::FileType::Folder) {
            return;
        }
        if (dir_row->type == Dfs::FileType::Collection) {
            node->dfs()->network_request_collection(owner_id, file_id, {});
        }
        if (dir_row->type == Dfs::FileType::Vector || dir_row->type == Dfs::FileType::Dictionary) {
            node->dfs()->network_request_vector(owner_id, file_id, {});
        }
        return;
    }

    // static auto calculate_max_offsets = [](size_t total_size, size_t buffer_size) -> size_t {
    //     return total_size == 0 ? 1 : 1 + (total_size - 1) / buffer_size;
    // };

    // auto max_offsets = calculate_max_offsets(total_size, Dfs::Basic::FRAGMENT_SIZE);

    Dfs::Packets::FileState file_state;
    file_state.file_id           = file_id;
    file_state.owner_id          = owner_id;
    file_state.state             = dir_row->state;
    file_state.hash              = dir_row->hash;
    file_state.notify_neighbours = true;

    auto message_id = this->node->network()->send_message(file_state,
                                                          MessageType::DfsFileExistNotification,
                                                          SendMode::Neighbours,
                                                          MessageStatus::NoStatus);
    // eLog("[Dfs] LoadManager::brodcast_file_exist, file fragment sended (message_id: {}). owner_id: {}, file_id:
    // {}", message_id, owner_id, file_id);
}

void LoadManager::file_fragment_achieved(const Dfs::Packets::FragmentData& file_content,
                                         const std::string&                identifier,
                                         const std::string&                message_id) {
    if (identifier.empty() || message_id.empty() || file_content.data.size() > Dfs::Basic::FRAGMENT_SIZE) {
        return;
    }
    Dfs::FileLinkFragment file_link_fragment;
    file_link_fragment.file_link =
        Dfs::FileLink { .owner_id = file_content.owner_id, .file_id = file_content.file_id };
    file_link_fragment.fragment_numbers.emplace(file_content.fragment_number);
    std::chrono::system_clock::time_point         download_started;
    LoadInfo::FragmentSet                         resumed;
    std::shared_ptr<std::counting_semaphore<128>> write_slot;

    // Mark the fragment as received synchronously: the disk write runs on a
    // single-thread pool, and while it lags a scheduler refill would re-request
    // fragments that are already here — every duplicate is a re-sent 250KB.
    {
        auto mark_received = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& active_downloads) {
            auto locked = *active_downloads;
            auto res    = locked->find(file_link_fragment.file_link);
            if (res == locked->end()) {
                return false;
            }
            const auto& row   = res->second.dir_row;
            const auto  count = row.size == 0 ? 1 : 1 + (row.size - 1) / Dfs::Basic::FRAGMENT_SIZE;
            if (row.type != Dfs::FileType::File || file_content.fragment_number == 0
                || file_content.fragment_number > count || file_content.full_amount_fragments != count
                || !boost::icl::contains(res->second.fragments_left, file_content.fragment_number)) {
                return false;
            }
            const auto offset = (file_content.fragment_number - 1) * Dfs::Basic::FRAGMENT_SIZE;
            const auto length = std::min<std::uint64_t>(Dfs::Basic::FRAGMENT_SIZE, row.size - offset);
            if (file_content.offset != offset || file_content.current_size != length
                || file_content.data.size() != length) {
                return false;
            }
            std::chrono::steady_clock::duration response {};
            std::size_t                         outstanding = 0;
            {
                // Only what this peer was asked for. On a slow connection the fragments of one request take longer
                // than their places in the window are held: each late one was thrown away and asked for again, and
                // the new ones came later still
                auto       asked = *m_asked_fragments;
                const auto found = asked->find(message_id);
                if (found == asked->end() || found->second.peer != identifier
                    || found->second.fragments.file_link != file_link_fragment.file_link
                    || !found->second.fragments.fragment_numbers.contains(file_content.fragment_number)) {
                    return false;
                }
                response    = std::chrono::steady_clock::now() - found->second.sent;
                outstanding = found->second.outstanding;
            }
            {
                auto pending = *m_amount_file_fragments_requests;
                if (!fragment_write_slots_.try_acquire()) {
                    return false;
                }
                write_slot =
                    std::shared_ptr<std::counting_semaphore<128>>(&fragment_write_slots_, [](auto* slots) {
                        slots->release();
                    });
                pending->erase(file_link_fragment);
            }
            note_fragment(identifier, response, outstanding);
            res->second.contributors.insert(identifier);
            res->second.cooldown_until = {};
            download_started           = res->second.queued;
            resumed                    = res->second.resumed;
            res->second.fragments_left.subtract(file_content.fragment_number);
            res->second.last_fragment_received = std::chrono::system_clock::now();
            eDebug("[Load] GOT {}/{} fragment {}/{} from {} left={}",
                   file_content.owner_id,
                   file_content.file_id.substr(0, 12),
                   file_content.fragment_number,
                   file_content.full_amount_fragments,
                   identifier.substr(0, 8),
                   res->second.fragments_left.size());
            // Real progress: reset the exhaustion backoff so a transfer that stalls
            // again starts from the short cooldown, not from the grown-out interval.
            res->second.cooldown_rounds = 0;
            // Attempt bookkeeping lives here too: if it lagged behind on the
            // pool, the retry counter would climb over its limit and gate the
            // refills sent below.
            for (auto& id_pair : res->second.identifier_list) {
                if (id_pair.first == identifier) {
                    id_pair.second.refused = false;
                    id_pair.second.holder  = true;
                    // Clamp at zero: one request carries a whole window of
                    // fragments, so per-fragment decrements would drive the
                    // counter negative and fail the `counter == 0` send gate —
                    // a forced file then falls through to GIVE UP at the tail.
                    if (id_pair.second.counter > 0) {
                        id_pair.second.counter--;
                    }
                    break;
                }
            }
            return true;
        };
        if (mark_received(m_active_downloads_priority) || mark_received(m_active_downloads)) {
            // Refill the request window right away: the dfs pool that runs the
            // disk write below can be busy with vector handling for seconds,
            // and by then the retry timeout has already stalled the transfer.
            kick(file_link_fragment.file_link);
        } else {
            return;
        }
    }

    node->post_storage([this,
                        file_content,
                        identifier,
                        download_started,
                        resumed    = std::move(resumed),
                        write_slot = std::move(write_slot)]() {
        const auto file_link =
            Dfs::FileLink { .owner_id = file_content.owner_id, .file_id = file_content.file_id };
        std::lock_guard write_lock(m_write_file_mutexes[file_link.hash() % WRITE_STRIPES]);
        const auto      current_download = [&](const auto& downloads) {
            auto       locked = *downloads;
            const auto item   = locked->find(file_link);
            return item != locked->end() && item->second.queued == download_started;
        };
        if (stopping_.load()
            || (!current_download(m_active_downloads_priority) && !current_download(m_active_downloads))) {
            return;
        }
        const auto row = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node->dfs()->get_db_instance(),
                                                                        file_link.owner_id,
                                                                        file_link.file_id);
        if (!row.has_value() || row.value().state == Dfs::FileState::Removed) {
            return;
        }

        {
            auto active_reads_locked = *m_active_reads;
            auto item                = active_reads_locked->find(file_link);
            if (item != active_reads_locked->end()) {
                if (boost::icl::contains(item->second.fragments_achieved, file_content.fragment_number)) {
                    // eCritical("[Dfs] LoadManager::file_fragment_achieved, offset already exist. file_link: {},
                    // offset: {}, fragment_number: {}", file_link, file_content.offset,
                    // file_content.fragment_number);
                    return;
                }
            } else {
                ReadStorage read_storage { .amount_fragments   = file_content.full_amount_fragments,
                                           .fragments_achieved = resumed };
                // read_storage.offsets_read_progress.emplace(file_content.offset, false);
                active_reads_locked->emplace(file_link, read_storage);
            }
        }

        const auto path = Dfs::Path::file_path(file_link.owner_id, file_link.file_id);
        if (!path.has_value()) {
            kick(file_link);
            return;
        }

        // Create the owner directory here, at the first byte that actually arrives,
        // rather than when the file was queued. A queued download that never completes —
        // peer gone, file withdrawn, node restarted — used to leave an empty directory
        // behind, and an empty folder should mean nothing is stored for that actor.
        if (auto parent = path->native().parent_path(); !parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
        }

        {
            auto result = Utils::write_file_chunk(path.value(), file_content.data, file_content.offset);
            if (!result.has_value()) {
                // Disk write failed: the fragment was already erased from
                // fragments_left on receipt, so without re-adding it here it would
                // never be re-requested and the file stayed incomplete forever.
                for (auto* pool : { &m_active_downloads_priority, &m_active_downloads }) {
                    auto locked = **pool;
                    auto it     = locked->find(file_link);
                    if (it != locked->end()) {
                        it->second.fragments_left.add(file_content.fragment_number);
                        if (it->second.cooldown_until > std::chrono::system_clock::now()) {
                            continue;
                        }
                        // Asked for again at once, the same fragment came and was refused as fast as the network
                        // goes
                        const auto wait            = failure_wait(it->second.write_failures);
                        it->second.cooldown_until  = std::chrono::system_clock::now() + wait;
                        it->second.content_refused = true;
                        eWarning("[Load] The disk took no part of {} / {}: next try in {} s",
                                 file_link.owner_id,
                                 file_link.file_id,
                                 wait.count());
                    }
                }
                return;
            }

            auto active_reads_locked = *m_active_reads;
            auto item                = active_reads_locked->find(file_link);
            if (item != active_reads_locked->end()) {
                item->second.fragments_achieved.add(file_content.fragment_number);
                // Four megabytes at most come again after a restart
                if (++item->second.unsaved >= 16) {
                    item->second.unsaved = 0;
                    write_parts(file_link, row.value(), item->second);
                }
            }
        }

        bool download_complete = false;
        {
            auto active_reads_locked = *m_active_reads;
            auto item                = active_reads_locked->find(file_link);
            if (item == active_reads_locked->end()) {
                return;
            }
            download_complete = item->second.fragments_achieved.size() == item->second.amount_fragments;
        }

        Dfs::DirRow completed_row;
        bool        notify_neighbours = false;
        const auto  update_download   = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& downloads) {
            auto locked = *downloads;
            auto item   = locked->find(file_link);
            if (item == locked->end()) {
                return false;
            }

            item->second.last_fragment_received = std::chrono::system_clock::now();
            if (item->second.amount_fragments == 0) {
                item->second.amount_fragments = file_content.full_amount_fragments;
                item->second.fragments_left.add(
                    LoadInfo::FragmentSet::interval_type::closed(1, item->second.amount_fragments));
                item->second.fragments_left.subtract(file_content.fragment_number);
            }
            if (download_complete) {
                completed_row     = item->second.dir_row;
                notify_neighbours = item->second.notify_neighbours;
            }
            return true;
        };

        const bool found_download =
            update_download(m_active_downloads_priority) || update_download(m_active_downloads);
        if (!found_download) {
            return;
        }

        if (!download_complete) {
            kick(file_link);
            return;
        }

        std::error_code resize_error;
        std::filesystem::resize_file(path.value().native(), completed_row.size, resize_error);
        // The row says Ready for good, so the content is on the disk before it: after a power loss a file of the
        // right size and full of zeros was served to everyone
        if (resize_error
            || !node->dfs()->is_file_already_downloaded(file_link.owner_id, file_link.file_id, completed_row.hash)
            || !FileIo::sync(path.value().native()).has_value()) {
            eWarning("[Fragment] File validation failed, retrying all fragments: {}", file_link);
            forget_parts(file_link);
            {
                auto reads_locked = *m_active_reads;
                auto item         = reads_locked->find(file_link);
                if (item != reads_locked->end()) {
                    item->second.fragments_achieved.clear();
                }
            }

            const auto reset_download = [&](SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& downloads) {
                auto locked = *downloads;
                auto item   = locked->find(file_link);
                if (item == locked->end()) {
                    return false;
                }
                item->second.queued = std::chrono::system_clock::now();
                item->second.resumed.clear();
                item->second.fragments_left.clear();
                item->second.fragments_left.add(
                    LoadInfo::FragmentSet::interval_type::closed(1, item->second.amount_fragments));
                // The same peer gave the same file again and again, and no other was asked
                bool other = false;
                for (auto& [source, attempts] : item->second.identifier_list) {
                    attempts = {};
                    if (item->second.contributors.contains(source)) {
                        attempts.counter      = 3;
                        attempts.refused      = true;
                        attempts.last_attempt = std::chrono::system_clock::now();
                    } else {
                        other = true;
                    }
                }
                item->second.contributors.clear();
                if (!other) {
                    item->second.cooldown_until =
                        std::chrono::system_clock::now() + failure_wait(item->second.validation_failures);
                    item->second.content_refused = true;
                }
                return true;
            };
            if (!reset_download(m_active_downloads_priority)) {
                reset_download(m_active_downloads);
            }
            {
                auto pending_locked = *m_amount_file_fragments_requests;
                std::erase_if(*pending_locked, [&](const auto& entry) {
                    return entry.first.file_link == file_link;
                });
            }
            kick(file_link);
            return;
        }

        {
            auto reads_locked = *m_active_reads;
            reads_locked->erase(file_link);
        }
        forget_parts(file_link);
        m_active_downloads_priority->erase(file_link);
        m_active_downloads->erase(file_link);
        finish_him(file_link.owner_id, completed_row);
        if (completed_row.type == Dfs::FileType::File || notify_neighbours) {
            broadcast_file_exist(file_link.owner_id, file_link.file_id);
        }
        kick();
    });
}

std::unique_lock<std::mutex> LoadManager::lock_file(const Dfs::FileLink& link) {
    return std::unique_lock(m_write_file_mutexes[link.hash() % WRITE_STRIPES]);
}

void LoadManager::cancel_download(const Dfs::FileLink& link) {
    m_active_downloads_priority->erase(link);
    m_active_downloads->erase(link);
    m_active_reads->erase(link);
    m_completed_once->erase(link);
    auto pending = *m_amount_file_fragments_requests;
    std::erase_if(*pending, [&](const auto& entry) {
        return entry.first.file_link == link;
    });
}

void LoadManager::finish_him(const ActorId& owner_id, const Dfs::DirRow& dir_row) {
    if (!node->dfs()->completeDownloadedFile(owner_id, dir_row))
        return;
    {
        auto completed_locked = *m_completed_once;
        if (completed_locked->size() >= 4096) {
            completed_locked->clear();
        }
        completed_locked->insert(Dfs::FileLink { .owner_id = owner_id, .file_id = dir_row.file_id });
    }
    eLog("[Load] DONE rank={} {} {}/{} size={}",
         node->dfs()->download_rank(owner_id, dir_row),
         dir_row.folder.value_or("-"),
         owner_id,
         dir_row.file_id,
         dir_row.size);

    node->dfs()->notify_added(owner_id, dir_row);
    node->dfs()->notify_downloaded(owner_id, dir_row);

    // A finished transfer frees window slots; hand them to the next queued
    // download now instead of on the next periodic tick. Coalesced, so a burst
    // of small completed vectors costs one full pass.
    kick();
}

bool LoadManager::is_cooling_down(const Dfs::FileLink& file_link) const {
    const auto now     = std::chrono::system_clock::now();
    const auto waiting = [&](const SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& downloads) {
        auto locked = *downloads;
        auto it     = locked->find(file_link);
        return it != locked->end() && it->second.cooldown_until > now;
    };
    return waiting(m_active_downloads_priority) || waiting(m_active_downloads);
}

bool LoadManager::is_downloading(const Dfs::FileLink& file_link) const {
    constexpr auto ACTIVITY_TIMEOUT = std::chrono::seconds(60);
    auto           now              = std::chrono::system_clock::now();

    auto check_active = [&](const SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>>& downloads) -> bool {
        auto locked = *downloads;
        auto it     = locked->find(file_link);
        if (it == locked->end()) {
            return false;
        }

        // Check if fragment was received within last minute
        if (it->second.last_fragment_received.time_since_epoch().count() > 0) {
            auto elapsed = now - it->second.last_fragment_received;
            if (elapsed < ACTIVITY_TIMEOUT) {
                return true;
            }
        }

        return false;
    };

    if (check_active(m_active_downloads_priority)) {
        return true;
    }

    return check_active(m_active_downloads);
}
