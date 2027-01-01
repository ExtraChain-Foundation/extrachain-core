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

#pragma once

#include <semaphore>

#include <array>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <unordered_set>
#include <unordered_map>
#include <boost/signals2/connection.hpp>
#include <boost/icl/interval_set.hpp>
#include "runtime/work_budget.h"
#include "dfs/dfs_utils.h"
#include "dfs/peer_window.h"
#include "chain/actor_id.h"
#include "utils/safeptr.h"

namespace ExtraChain::Core {
    class ExtraChainNode;
}
class Responder;

namespace ExtraChain::Core {
    class DeadlineTask;
}

enum class DownloadError {
    NoNeighbors,
    NetworkError,
    FileNotFound
};

struct LoadInfo {
    using FragmentSet = boost::icl::interval_set<std::size_t>;
    struct Attempts {
        int                                   counter { 0 };
        bool                                  refused { false };
        std::chrono::system_clock::time_point last_attempt {};
        // It said that it has the file, or gave a part of it
        bool holder { false };
    };

    Dfs::DirRow dir_row;

    std::size_t                           amount_fragments = 0;
    FragmentSet                           fragments_left;
    // Here from before a restart
    FragmentSet                           resumed;
    std::chrono::system_clock::time_point last_fragment_received {};
    std::chrono::system_clock::time_point queued {};

    bool notify_neighbours = false;
    bool forced { false };
    // Count of full source-exhaustion restarts: after two the download goes
    // into an exponential cooldown instead of being dropped — the only reachable
    // peer may simply not have the content yet (leaf asks hub before hub fetched it).
    int source_refresh_cycles { 0 };
    int cooldown_rounds { 0 };
    std::chrono::system_clock::time_point cooldown_until {};
    // Our catalog refused the content every peer serves: a peer that answers Ready ends no cooldown
    bool content_refused { false };

    std::set<std::string>                         identifier_storage_checker {};
    std::vector<std::pair<std::string, Attempts>> identifier_list {};
    // Who gave the fragments that are here: a file with a wrong hash is asked of the others
    std::set<std::string> contributors {};
    // Whole files with a wrong hash, and writes the disk refused
    int validation_failures { 0 };
    int write_failures { 0 };
    // The peer the last fragment request went to: only its refusal frees the window.
    std::string last_source {};
    // std::chrono::system_clock::time_point last_segment_time {}; // Time of last received segment
    // Dfs::FileState                        state { Dfs::FileState::Known };
    // std::unordered_set<std::string> tried_neighbors;

    // [[nodiscard]] std::chrono::milliseconds next_delay() const {
    //     return std::chrono::minutes(1) * (1 << attempt_count);
    // }

    // [[nodiscard]] bool can_retry() const {
    //     return std::chrono::system_clock::now() >= last_attempt + next_delay();
    // }

    // [[nodiscard]] bool is_stalled() const {
    //     // If last segment was received more than 30 seconds ago
    //     return std::chrono::system_clock::now() - last_segment_time > std::chrono::seconds(30);
    // }
};

class LoadManager {
public:
    explicit LoadManager(ExtraChain::Core::ExtraChainNode* node);
    ~LoadManager();

    void stop();
    std::unique_lock<std::mutex> lock_file(const Dfs::FileLink& link);
    void                         cancel_download(const Dfs::FileLink& link);

    bool add_node_identifier(const Dfs::FileLink& file_link, std::string identifier);
    /// A peer answered Ready for this file: ask it first, ahead of the guessed sources.
    void prefer_source(const Dfs::FileLink& file_link, const std::string& identifier);
    /// A peer has a file whose catalog row is still on its way: it is asked first once the row is here.
    void remember_holder(const Dfs::FileLink& file_link, const std::string& identifier);
    /// A peer cannot serve this file: exhaust its attempts and free its request window.
    void drop_source(const Dfs::FileLink& file_link, const std::string& identifier);
    /// Our catalog refuses what the peers serve for this vector: it waits until then.
    void content_refused(const Dfs::FileLink& file_link, std::chrono::system_clock::time_point until);
    void remove_active_download(const Dfs::FileLinkFragment& file_link_fragment);
    void add_to_queue(const ActorId&     owner_id,
                      const Dfs::DirRow& dir_row,
                      const std::string& identifier,
                      const bool         notify_neighbours = false);
    void add_to_queue(const ActorId&                  owner_id,
                      const std::vector<Dfs::DirRow>& dir_rows,
                      const std::string&              identifier);

    // void process_next();
    void check_stalled_downloads(); // Check "stalled" downloads

    void share_stored_file(const Dfs::FileLinkFragment& file_link_fragment, const Responder& responder);
    void broadcast_file_exist(const ActorId& owner_id, const std::string& file_id);

    void file_fragment_achieved(const Dfs::Packets::FragmentData& file_content,
                                const std::string&                identifier,
                                const std::string&                message_id);

    void finish_him(const ActorId& owner_id, const Dfs::DirRow& dir_row);

    bool is_downloading(const Dfs::FileLink& file_link) const;
    // Queued and waiting out a cooldown: no peer had it the last rounds
    bool is_cooling_down(const Dfs::FileLink& file_link) const;
    // The wait after a round in which every source failed: `rounds` counts the waits and grows up to the cap
    static std::chrono::seconds exhausted_wait(int& rounds, bool forced, std::size_t spread);
    // The wait of a file that no peer had, kept over a restart
    struct SavedCooldown {
        int          rounds { 0 };
        std::int64_t until_ms { 0 };
    };
    static std::unordered_map<Dfs::FileLink, SavedCooldown> read_cooldowns(const std::filesystem::path& path);
    static bool write_cooldowns(const std::filesystem::path&                            path,
                                const std::unordered_map<Dfs::FileLink, SavedCooldown>& cooldowns);
    // A restored wait that is already over comes back spread by file over up to half an hour
    static std::chrono::system_clock::time_point restored_until(const SavedCooldown&                  saved,
                                                                std::size_t                           spread,
                                                                std::chrono::system_clock::time_point now);

    size_t active_downloads_size() {
        const auto regular  = m_active_downloads->size();
        const auto priority = m_active_downloads_priority->size();
        return regular + priority;
    }

private:
    friend class LoadManagerTestAccess;

    void timer_runner(const Dfs::FileLink file_link_to_proceed = {});
    // "Vectors before files" gate state; a full scan of both pools, so callers cache it.
    bool downloads_empty() const;
    bool compute_vectors_waiting();
    // Instant (coalesced) scheduler wakeup — without it new queue items waited for the next
    // 5-second timer tick.
    void kick(const Dfs::FileLink& file_link_to_proceed = {});
    // Writes the long waits of the pools down every few minutes; the scheduler calls it
    void                         save_cooldowns();
    std::optional<SavedCooldown> take_saved_cooldown(const Dfs::FileLink& file_link);
    std::mutex                                                      saved_cooldowns_mutex_;
    std::optional<std::unordered_map<Dfs::FileLink, SavedCooldown>> saved_cooldowns_;
    std::chrono::steady_clock::time_point                           cooldowns_saved_ {};

    std::atomic_bool                 kick_pending_ { false };
    std::atomic_int                  vector_gate_state_ { -1 };
    std::mutex                       pending_kicks_mutex_;
    bool                             full_kick_pending_ { false };
    std::unordered_set<Dfs::FileLink> pending_file_kicks_;

    void        schedule_watchdog();
    std::size_t max_concurrent_downloads() const;
    std::size_t max_forced_downloads() const;

    ExtraChain::Core::ExtraChainNode* node;

    static constexpr int  MAX_ATTEMPTS  = 10;
    static constexpr auto STALL_TIMEOUT = std::chrono::seconds(30);

    SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>> m_active_downloads;
    SafePtr<std::unordered_map<Dfs::FileLink, LoadInfo>> m_active_downloads_priority;
    std::counting_semaphore<128>                         fragment_write_slots_ { 128 };

    struct FragmentRequest {
        std::chrono::steady_clock::time_point sent;
        std::string                           peer;
        std::string                           message_id;
        // The rows of a vector come in their own small steps
        bool fragment = true;
    };
    SafePtr<std::map<Dfs::FileLinkFragment, FragmentRequest>> m_amount_file_fragments_requests;

    // Every request of the last minutes by its id. A fragment of a slow peer comes after its place in the window
    // is free again, and it is as good as one in time
    struct AskedFragments {
        std::chrono::steady_clock::time_point sent;
        std::string                           peer;
        Dfs::FileLinkFragment                 fragments;
        // With the earlier ones from this peer
        std::size_t outstanding = 0;
    };
    SafePtr<std::map<std::string, AskedFragments>> m_asked_fragments;

    SafePtr<std::unordered_map<Dfs::FileLink, std::pair<std::string, std::chrono::steady_clock::time_point>>>
                m_early_holders;
    std::string take_holder(const Dfs::FileLink& file_link);

    // How a peer delivers: a place in the window is free again after twice the time between its fragments
    struct PeerPace {
        std::chrono::steady_clock::time_point last;
        std::chrono::steady_clock::duration   interval {};
        Dfs::PeerWindow                       window;
    };
    SafePtr<std::unordered_map<std::string, PeerPace>> m_peer_pace;
    std::chrono::steady_clock::duration                fragment_timeout(const std::string& peer);
    void                                               note_fragment(const std::string&                  peer,
                                                                     std::chrono::steady_clock::duration response,
                                                                     std::size_t                         outstanding);
    // Fragments on their way from this peer, and how many more may be asked of it now
    std::size_t outstanding_of(const std::string& peer);
    std::size_t room_of(const std::string& peer);
    // Leaves room for the history and the databases: a full disk stopped the whole node
    bool                                  room_for(std::uint64_t size);
    std::chrono::steady_clock::time_point room_checked_ {};
    std::uint64_t                         room_ = 0;
    ExtraChain::Core::WorkBudget          upload_budget_ { { 512, 512, 64, 64 } };

    struct ReadStorage {
        // uint64_t current_size;
        std::size_t           amount_fragments = 0;
        LoadInfo::FragmentSet fragments_achieved;
        // std::map<uint64_t, bool> offsets_read_progress;
        std::size_t unsaved = 0;
    };

    // Which fragments of an unfinished file are on the disk: a restart began a file of hundreds of megabytes again
    static std::filesystem::path parts_path(const Dfs::FileLink& file_link);
    static LoadInfo::FragmentSet read_parts(const Dfs::FileLink& file_link, const Dfs::DirRow& dir_row);
    static void                  write_parts(const Dfs::FileLink& file_link,
                                             const Dfs::DirRow&   dir_row,
                                             const ReadStorage&   storage);
    static void                  forget_parts(const Dfs::FileLink& file_link);

    SafePtr<std::unordered_map<Dfs::FileLink, ReadStorage>> m_active_reads;
    static constexpr std::size_t                            WRITE_STRIPES = 64;
    std::array<std::mutex, WRITE_STRIPES>                   m_write_file_mutexes;

    // Files that already finished downloading this session: their re-downloads (vector
    // hash-mismatch cycle) don't hold the "vectors before files" gate.
    SafePtr<std::set<Dfs::FileLink>> m_completed_once;

    std::shared_ptr<ExtraChain::Core::DeadlineTask> watchdog_;
    boost::signals2::scoped_connection              activity_connection_;
    std::atomic_bool                                stopping_ { false };
};
