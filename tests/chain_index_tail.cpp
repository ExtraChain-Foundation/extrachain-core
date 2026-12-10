#include "chain/chain_index.h"
#include "chain/hot_section_store.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "network/wire_format.h"
#include "test_support.h"

#include <atomic>
#include <cstdlib>
#include <thread>

// Each phase is one process. chain_index_tail.py changes the index between the phases
// and checks its rows after them.
namespace {
    using namespace std::chrono_literals;

    constexpr long long PackLast = static_cast<long long>(Pack::SECTIONS_PER_PACK) - 1;

    Section transfers(long long id, std::initializer_list<int> amounts) {
        static const ActorId actor = [] {
            Actor<KeyPrivate> owner;
            owner.create(ActorType::User);
            return owner.id();
        }();
        Section section { .id = SectionId(id) };
        for (const int amount : amounts) {
            Transaction transaction;
            transaction.set_sender(actor);
            transaction.set_receiver(actor);
            transaction.set_token(actor);
            transaction.set_type(TransactionType::Regular);
            transaction.set_section(section.id);
            transaction.set_amount(BigNumberFloat(std::to_string(amount)));
            section.transactions.insert(transaction);
        }
        return section;
    }

    Section history_section(long long id) {
        return id == 5 || id == 7 || id == PackLast ? transfers(id, { 1 }) : transfers(id, {});
    }

    // One pack and a short hot tail. The unreadable section is a gap in the history.
    void write_history(std::optional<long long> unreadable) {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        std::filesystem::create_directories(ChainConst::DAG_PACKS_FOLDER);
        const auto pack = std::filesystem::path(ChainConst::DAG_PACKS_FOLDER) / "0.pack";
        TEST_REQUIRE(Pack::write(pack, 0, SectionId(0), SectionId(PackLast), [&](const SectionId& id) {
                         const auto value = *id.to_int();
                         return std::optional(value == unreadable ? "unreadable"
                                                                  : Json::serialize(history_section(value)));
                     }).has_value());
        std::map<SectionId, std::string> hot;
        for (long long id = PackLast + 1; id <= PackLast + 41; ++id) {
            const bool used = id == PackLast + 11 || id == PackLast + 21 || id == PackLast + 31;
            hot.emplace(SectionId(id), Json::serialize(used ? transfers(id, { 1 }) : transfers(id, {})));
        }
        HotSectionStore store(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "HotSections.db");
        TEST_REQUIRE(store.commit_batch(hot, std::pair { SectionId(0), SectionId(PackLast + 41) }));
    }

    // The packer passes the first range but does not pack it, because it is incomplete.
    void write_late_history() {
        WireFormat::Scope                scope(WireFormat::Mode::Canonical);
        std::map<SectionId, std::string> hot;
        for (long long id = 20; id <= PackLast + HOT_PACK_LAG + 1; ++id)
            hot.emplace(SectionId(id), Json::serialize(history_section(id)));
        HotSectionStore store(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "HotSections.db");
        TEST_REQUIRE(store.commit_batch(hot, std::pair { hot.begin()->first, hot.rbegin()->first }));
    }

    // Hot sections that the packer can seal, with valid control hashes.
    void store_sealable_history(Dag& dag) {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        std::string       previous;
        std::string       hashes;
        for (long long id = 0; id <= PackLast + HOT_PACK_LAG + 1; ++id) {
            auto section = history_section(id);
            hashes += Utils::calculate_hash(section.id.to_string()
                                            + (section.transactions.empty() ? "" : section.calculate_hash()));
            if (id % CONTROL_INTERVAL_MOD == 0) {
                auto control = Utils::calculate_hash(hashes);
                if (id != 0)
                    control = Utils::calculate_hash(previous + control);
                previous        = control;
                section.control = control;
                hashes.clear();
            }
            TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, section));
        }
        DagAdmissionTestFixture::start_chain_at_genesis(dag);
        dag.set_current_section(SectionId(PackLast + HOT_PACK_LAG + 1));
    }

    template <typename Condition>
    bool wait_for(Condition&& condition) {
        const auto deadline = std::chrono::steady_clock::now() + 60s;
        while (!condition() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        return condition();
    }
} // namespace

int main(int argc, char* argv[]) {
    TEST_REQUIRE_EQ(argc, 3);
    std::filesystem::create_directories(argv[2]);
    std::filesystem::current_path(argv[2]);
    const std::string_view phase(argv[1]);
    if (phase == "history" || phase == "history-gap") {
        write_history(phase == "history" ? std::nullopt : std::optional<long long>(100));
        return 0;
    }

    if (phase == "history-late") {
        write_late_history();
        return 0;
    }

    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    auto& dag   = *node->dag();
    auto* index = dag.chain_index();
    TEST_REQUIRE(index != nullptr);
    TEST_REQUIRE(wait_for([&] {
        return index->derived_index_ready();
    }));
    const auto rows = index->row_count();

    if (phase == "crash") {
        // The sections reach the hot store, but their rows do not reach the index.
        dag.stop();
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, transfers(5, { 2, 3 })));
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, transfers(PackLast + 51, { 1 })));
        std::_Exit(0);
    }
    if (phase == "partial" || phase == "partial-low") {
        // A sync that changes sections from a known one keeps the rows below it, also over a hard stop
        dag.stop();
        TEST_REQUIRE(index->invalidate_derived_index_from(SectionId(phase == "partial" ? PackLast + 2 : 8)));
        TEST_REQUIRE(!index->derived_index_ready());
        std::_Exit(0);
    }
    if (phase == "clear-crash") {
        dag.stop();
        index->clear();
        std::_Exit(0);
    }
    if (phase == "seal-crash") {
        store_sealable_history(dag);
        // A Light index is not complete, so its position must not move.
        dag.set_mode(DagMode::Light);
        DagAdmissionTestFixture::schedule_packing(dag);
        TEST_REQUIRE(wait_for([&] {
            return dag.last_packed_section() == SectionId(PackLast)
                   && !DagAdmissionTestFixture::packing_scheduled(dag);
        }));
        TEST_REQUIRE_EQ(index->row_count(), std::uint64_t(0));
        dag.set_mode(DagMode::Full);
        DagAdmissionTestFixture::schedule_packing(dag);
        TEST_REQUIRE(wait_for([&] {
            return index->row_count() == 3;
        }));
        std::_Exit(0);
    }

    if (phase == "late") {
        TEST_REQUIRE(wait_for([&] {
            return dag.last_packed_section() == SectionId(PackLast);
        }));
        TEST_REQUIRE(!dag.has_pack(SectionId(20)));
    }

    dag.stop();
    const auto stale_row = [&] {
        const auto before = index->row_count();
        index->on_section_written(transfers(8, { 9 }));
        index->flush();
        TEST_REQUIRE_EQ(index->row_count(), before + 1);
    };
    if (phase == "full") {
        // A complete index and an invalidated index get a full rebuild.
        stale_row();
        index->rebuild_from_disk();
        TEST_REQUIRE_EQ(index->row_count(), rows);
        stale_row();
        TEST_REQUIRE(index->invalidate_derived_index());
        index->rebuild_from_disk();
        TEST_REQUIRE_EQ(index->row_count(), rows);

        TEST_REQUIRE(index->derived_index_ready());
        TEST_REQUIRE(DagAdmissionTestFixture::installed_pack(dag, dag.current_section()));
        TEST_REQUIRE(!index->derived_index_ready());

        index->rebuild_from_disk();
        TEST_REQUIRE(index->derived_index_ready());
        const auto changed = transfers(8, { 9 });
        TEST_REQUIRE(DagAdmissionTestFixture::write_without_hot_store(dag, changed));
        TEST_REQUIRE(!index->derived_index_ready());

        // The rebuild reads sections during these writes. The wrong lock order stops both threads.
        std::atomic<bool> rebuilt = false;
        std::thread       writer([&] {
            while (!rebuilt)
                TEST_REQUIRE(DagAdmissionTestFixture::write_without_hot_store(dag, changed));
        });
        for (int attempt = 0; attempt < 5; ++attempt)
            index->rebuild_from_disk();
        rebuilt = true;
        writer.join();
        // A write can come between its invalidation and its file, so no section can be sealed.
        index->rebuild_from_disk();
        TEST_REQUIRE(index->derived_index_ready());
    } else if (phase == "reseal") {
        // The hot copy is older than the rows of its last writer.
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, transfers(5, { 2 })));
        index->on_section_written(transfers(5, { 4 }));
        index->index_sealed();
    } else if (phase == "reseal-race") {
        std::thread sealing([&] {
            index->index_sealed();
        });
        std::this_thread::sleep_for(5ms);
        TEST_REQUIRE(index->invalidate_derived_index());
        sealing.join();
        stale_row();
        index->rebuild_from_disk();
        TEST_REQUIRE_EQ(index->row_count(), rows);
    } else if (phase == "late") {
        index->rebuild_from_disk();
        index->index_sealed();
    } else {
        TEST_REQUIRE_EQ(phase, std::string_view("run"));
    }
    node->cleanUp();
}
