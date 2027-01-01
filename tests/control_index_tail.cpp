#include "chain/control_index.h"
#include "chain/hot_section_store.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "network/wire_format.h"
#include "test_support.h"

#include <cstdlib>
#include <future>
#include <thread>

// Each phase is one process. control_index_tail.py changes the index between the phases
// and checks its rows and its position after them.
namespace {
    using namespace std::chrono_literals;

    constexpr long long PackSize = static_cast<long long>(Pack::SECTIONS_PER_PACK);
    constexpr long long HotFirst = 3 * PackSize;

    // Three packs and a short hot tail. `gap` is a packed section without a control, or
    // without readable data.
    void write_history(std::optional<long long> gap, bool readable) {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        const auto        payload = [&](long long id) -> std::optional<std::string> {
            Section section { .id = SectionId(id) };
            if (id == gap)
                return readable ? Json::serialize(section) : "unreadable";
            if (id % CONTROL_INTERVAL_MOD == 0)
                section.control = std::to_string(id);
            return Json::serialize(section);
        };
        std::filesystem::create_directories(ChainConst::DAG_PACKS_FOLDER);
        for (long long pack = 0; pack < HotFirst / PackSize; ++pack) {
            const auto path =
                std::filesystem::path(ChainConst::DAG_PACKS_FOLDER) / (std::to_string(pack) + ".pack");
            TEST_REQUIRE(Pack::write(path,
                                     pack,
                                     SectionId(pack * PackSize),
                                     SectionId((pack + 1) * PackSize - 1),
                                     [&](const SectionId& id) {
                                         return payload(*id.to_int());
                                     })
                             .has_value());
        }
        std::map<SectionId, std::string> hot;
        for (long long id = HotFirst; id <= HotFirst + 50; ++id)
            hot.emplace(SectionId(id), payload(id).value());
        HotSectionStore store(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "HotSections.db");
        TEST_REQUIRE(store.commit_batch(hot, std::pair { SectionId(0), hot.rbegin()->first }));
    }

    // Hot sections that the packer can seal, with valid control hashes.
    void store_sealable_history(Dag& dag) {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        std::string       previous;
        std::string       hashes;
        for (long long id = 0; id <= PackSize + HOT_PACK_LAG; ++id) {
            Section section { .id = SectionId(id) };
            hashes += Utils::calculate_hash(section.id.to_string());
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
        dag.set_current_section(SectionId(PackSize + HOT_PACK_LAG));
    }

    template <typename Condition>
    bool wait_for(Condition&& condition) {
        const auto deadline = std::chrono::steady_clock::now() + 60s;
        while (!condition() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        return condition();
    }

    void store_control(Dag& dag, long long id, const std::string& control) {
        Section section { .id = SectionId(id) };
        section.control = control;
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, section));
    }
} // namespace

int main(int argc, char* argv[]) {
    TEST_REQUIRE_EQ(argc, 3);
    std::filesystem::create_directories(argv[2]);
    std::filesystem::current_path(argv[2]);
    const std::string_view phase(argv[1]);
    if (phase == "history" || phase == "history-no-control" || phase == "history-unreadable") {
        write_history(phase == "history" ? std::nullopt : std::optional<long long>(100),
                      phase == "history-no-control");
        return 0;
    }

    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    auto& dag   = *node->dag();
    auto& index = DagAdmissionTestFixture::control_index(dag);

    if (phase == "pack") {
        store_sealable_history(dag);
        index.put(SectionId(40), "wrong");
        DagAdmissionTestFixture::schedule_packing(dag);
        TEST_REQUIRE(wait_for([&] {
            return dag.packed_through() == SectionId(PackSize - 1)
                   && !DagAdmissionTestFixture::packing_scheduled(dag);
        }));
        std::_Exit(0);
    }

    // No background work can change the index after this.
    dag.stop();
    TEST_REQUIRE(!index.rebuild_required());
    if (phase == "run") {
        node->cleanUp();
        return 0;
    }
    if (phase == "seal-all") {
        index.index_sealed(dag);
        node->cleanUp();
        return 0;
    }
    if (phase == "drop" || phase == "drop-interrupted" || phase == "drop-tail" || phase == "drop-while-packing") {
        // The first pack is older than the consensus and stays. Seed loose copies after opening the DAG.
        const auto      floor = phase == "drop-tail" ? HotFirst + 20 : 2 * PackSize + 200;
        const SectionId section(floor);
        const SectionId legacy(PackSize - 1);
        const SectionId old(PackSize + 1);
        const SectionId before(floor - 1);
        const SectionId after(floor + 1);
        HotSectionStore hot(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "HotSections.db");
        TEST_REQUIRE(hot.is_open());
        for (const auto& id : { legacy, old, before, after })
            TEST_REQUIRE(hot.put(id, Json::serialize(Section { .id = id })));
        dag.set_mode(DagMode::Full);
        const auto drop = [&] {
            return dag.drop_history_before({ .section  = static_cast<std::uint64_t>(floor),
                                             .control  = section.to_string(),
                                             .accounts = {} },
                                           SectionId(PackSize));
        };
        bool wrote   = true;
        auto dropped = std::expected<std::size_t, std::string>(0);
        if (phase == "drop-while-packing") {
            auto packing = DagAdmissionTestFixture::hold_packing(dag);
            auto removal = std::async(std::launch::async, drop);
            std::this_thread::sleep_for(200ms);
            auto write = std::async(std::launch::async, [&] {
                return DagAdmissionTestFixture::write_control(dag,
                                                              SectionId(HotFirst + 40),
                                                              std::to_string(HotFirst + 40));
            });
            wrote      = write.wait_for(5s) == std::future_status::ready;
            TEST_REQUIRE(removal.wait_for(0s) == std::future_status::timeout);
            packing.unlock();
            TEST_REQUIRE(write.get());
            dropped = removal.get();
        } else {
            dropped = drop();
        }
        TEST_REQUIRE(wrote);
        TEST_REQUIRE_EQ(dag.history_floor(), section);
        TEST_REQUIRE(hot.contains(SectionId(0)) && hot.contains(legacy) && hot.contains(section)
                     && hot.contains(after));
        TEST_REQUIRE_EQ(dag.read_control(section).value().control, section.to_string());
        if (phase == "drop-interrupted") {
            TEST_REQUIRE(!dropped.has_value());
            TEST_REQUIRE(hot.contains(old) && hot.contains(before));
            TEST_REQUIRE(dag.has_pack(old));
            std::_Exit(0);
        }
        TEST_REQUIRE(dropped.has_value());
        TEST_REQUIRE_EQ(dropped.value(), std::size_t(1));
        TEST_REQUIRE(!hot.contains(old) && !hot.contains(before));
        dag.forget_controls_before(section);
        TEST_REQUIRE(dag.read_section(SectionId(40)).has_value());
        TEST_REQUIRE(!dag.read_section(old).has_value());
        if (phase == "drop-tail") {
            TEST_REQUIRE_EQ(dag.packed_through(), section);
            TEST_REQUIRE_EQ(dag.last_packed_section(), SectionId(4 * PackSize - 1));
            TEST_REQUIRE(!dag.has_pack(before));
        } else {
            TEST_REQUIRE_EQ(dag.packed_through(), SectionId(3 * PackSize - 1));
        }
        std::_Exit(0);
    }
    if (phase == "full") {
        TEST_REQUIRE_EQ(index.get(SectionId(20)).value(), std::string("kept"));
        index.rebuild_from_dag();
        TEST_REQUIRE_EQ(index.get(SectionId(20)).value(), std::string("20"));
        node->cleanUp();
        return 0;
    }

    if (phase == "crash") {
        // The sections reach the hot store, but their rows do not reach the index.
        store_control(dag, 60, "60");
        store_control(dag, HotFirst + 60, std::to_string(HotFirst + 60));
    } else if (phase == "crash-sealed") {
        store_control(dag, 40, "changed");
    } else if (phase == "put") {
        // The row stays, but the changed section is lost.
        index.put(SectionId(40), "changed");
    } else if (phase == "erase") {
        index.erase(SectionId(40));
    } else if (phase == "write-without-hot") {
        TEST_REQUIRE(DagAdmissionTestFixture::write_without_hot_store(dag, Section { .id = SectionId(41) }));
    } else if (phase == "clear") {
        index.unseal(SectionId(PackSize));
        index.clear();
        index.index_sealed(dag);
        TEST_REQUIRE_EQ(index.row_count(), std::uint64_t(0));
    } else if (phase == "seal" || phase == "seal-stopped") {
        index.unseal(SectionId(0));
        index.put(SectionId(40), "wrong");
        std::stop_source stop;
        if (phase == "seal-stopped")
            stop.request_stop();
        index.index_sealed(dag, stop.get_token());
    } else if (phase == "seal-race") {
        index.unseal(SectionId(0));
        std::thread sealing([&] {
            index.index_sealed(dag);
        });
        std::this_thread::sleep_for(3ms);
        store_control(dag, 40, "changed");
        index.put(SectionId(40), "changed");
        sealing.join();
        TEST_REQUIRE_EQ(index.get(SectionId(40)).value(), std::string("changed"));
    } else {
        TEST_REQUIRE_EQ(phase, std::string_view("stop"));
    }
    std::_Exit(0);
}
