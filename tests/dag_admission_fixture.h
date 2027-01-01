#pragma once

#include "network/responder.h"
#include "chain/dag.h"

class DagAdmissionTestFixture {
public:
    static bool write_control(Dag& dag, const SectionId& section, const std::string& hash) {
        return dag.write_control(section, hash).has_value();
    }

    static bool remove_control(Dag& dag, const SectionId& section) {
        return dag.remove_control(section).has_value();
    }

    static void repair_control_chain(Dag& dag) {
        dag.repair_control_chain();
    }

    static void request_file_sections(Dag& dag, const SectionId& from, const SectionId& to,
                                      const Responder& responder) {
        dag.request_file_sections(from, to, responder);
    }

    static SectionId update_file_sync_target(Dag& dag, const SectionId& previous, const SectionId& peer_tip) {
        dag.sync_last_index_ = previous;
        dag.update_file_sync_target(peer_tip);
        return dag.sync_last_index_;
    }

    static bool expect_repair(Dag& dag, const Responder& responder, const SectionId& from, const SectionId& to) {
        return dag.track_pending_sync_response(responder, from, to, true, true, Dag::SyncRequestPriority::Repair);
    }

    static void refresh_packs(Dag& dag) {
        dag.pack_registry_->rescan();
    }

    static bool history(Dag& dag, const Transaction& transaction, bool repair) {
        const Section section { .id = transaction.section(), .transactions = { transaction } };
        const std::map<SectionId, std::string> sections { { section.id, Json::serialize(section) } };
        return repair ? dag.validated_repair_candidate(sections).has_value()
                      : dag.validated_sync_candidate(sections).has_value();
    }

    static bool pack(Dag& dag, Pack::PackId id, const Pack::Reader& reader) {
        return dag.validate_received_pack(id, reader);
    }

    static bool installed_pack(Dag& dag, const SectionId& target) {
        if (!dag.mark_pack_history_dirty())
            return false;
        std::lock_guard lock(dag.pack_sync_mutex_);
        dag.sync_last_index_ = target;
        return true;
    }

    static void limit_file_sync_response(Dag& dag, std::optional<std::size_t> bytes) {
        dag.file_sync_response_budget_ = bytes;
    }

    static int file_sync_batch(Dag& dag) {
        return dag.file_sync_batch();
    }

    static void fit_file_sync_batch(Dag& dag, std::size_t sections, std::size_t bytes) {
        dag.fit_file_sync_batch(sections, bytes);
    }

    static void time_out_section_sync(Dag& dag, const std::string& source) {
        dag.set_status(DagStatus::Sync);
        dag.sync_status_            = DagSyncStatus::Sections;
        dag.sync_source_identifier_ = source;
        dag.timer_tick();
    }

    // Writes a section the way sync installs it: no admission, no indexing.
    static bool store_raw_section(Dag& dag, const Section& section) {
        return dag.hot_section_store_->put(section.id, Json::serialize(section));
    }

    // A live chain starts at its genesis section; a restart resets the cache of one that does not.
    static void start_chain_at_genesis(Dag& dag) {
        dag.first_saved_section_ = SectionId(0);
    }

    static bool resolves_previous_sections(
        Dag&                                                                                dag,
        const std::map<SectionId, std::pair<std::set<std::string>, std::set<std::string>>>& links) {
        return dag.resolves_previous_sections(links);
    }

    // A Light node keeps the sections from its snapshot.
    static void set_first_saved_section(Dag& dag, const SectionId& section) {
        dag.first_saved_section_ = section;
    }

    static void pack_hot(Dag& dag) {
        dag.pack_hot_sections(SectionId(0), dag.first_saved_section_, dag.pack_hot_generation_.load());
    }

    // What a live write does after it stores a section.
    static void schedule_packing(Dag& dag) {
        dag.try_pack_hot();
    }

    static bool packing_scheduled(Dag& dag) {
        return dag.pack_hot_completion_->scheduled.load();
    }

    static bool write_without_hot_store(Dag& dag, const Section& section) {
        if (dag.hot_section_store_)
            dag.hot_section_store_.reset();
        return dag.write_section(section).has_value();
    }

    // What the sealing of a pack holds all the time
    static std::unique_lock<std::mutex> hold_packing(Dag& dag) {
        return std::unique_lock(dag.pack_mutex_);
    }

    static bool packing(Dag& dag) {
        if (!dag.pack_mutex_.try_lock())
            return true;
        dag.pack_mutex_.unlock();
        return false;
    }

    // What handle_sync_request does before it starts fetching sections.
    static void enter_sync(Dag& dag) {
        dag.pack_hot_generation_.fetch_add(1);
        std::lock_guard lock(dag.pack_mutex_);
        dag.status_ = DagStatus::Sync;
    }

    static void leave_sync(Dag& dag) {
        std::lock_guard lock(dag.pack_mutex_);
        dag.status_ = DagStatus::Ready;
    }

    static bool accept_received_pack(Dag& dag, Pack::PackId id, const Pack::Reader& reader) {
        return dag.accept_received_pack(id, reader);
    }

    static std::optional<std::string> hot_payload(Dag& dag, const SectionId& section) {
        return dag.hot_section_store_->get(section);
    }

    static std::size_t drop_hot_copies(Dag& dag, Pack::PackId id) {
        return dag.drop_hot_copies_under_pack(id);
    }

    static bool erase_hot_section(Dag& dag, const SectionId& section) {
        return dag.hot_section_store_->erase_range(section, section);
    }

    static ControlIndex& control_index(Dag& dag) {
        return *dag.control_index_;
    }

    static bool pack_history_dirty(Dag& dag) {
        std::lock_guard lock(dag.pack_sync_mutex_);
        return dag.pack_history_dirty_;
    }

    static bool pack_history_extends(Dag& dag) {
        std::lock_guard lock(dag.pack_sync_mutex_);
        return dag.pack_history_extends_;
    }

    static bool history_sync_needs_replay(Dag& dag) {
        return dag.history_sync_needs_replay();
    }

    static void set_tip(Dag& dag, const SectionId& section) {
        dag.current_section_ = section;
    }

    static void clear_pack_history(Dag& dag) {
        dag.clear_pack_history_dirty();
    }

    // The pack in flight, if any, and the packs after it
    // A pack list counts only as the answer to a request to that peer
    static void answer_packs(Dag& dag, const PackList& list, const Responder& peer) {
        {
            std::lock_guard lock(dag.pack_sync_mutex_);
            dag.pack_list_asked_ = *peer.identifiers().begin();
        }
        dag.network_pack_list_response(list, peer);
    }
    static std::pair<std::optional<Pack::PackId>, std::vector<Pack::PackId>> pack_queue(Dag& dag) {
        std::lock_guard lock(dag.pack_sync_mutex_);
        return { dag.pack_sync_in_flight_ ? std::optional(dag.pack_sync_current_id_) : std::nullopt,
                 dag.pack_sync_pending_ };
    }
};
