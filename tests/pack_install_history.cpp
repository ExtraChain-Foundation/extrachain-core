#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "network/network_runtime.h"
#include "test_support.h"
#include "utils/file_io.h"

// Installing a received pack replays the whole history into the balance cache. A node that
// rejoins after its peers sealed a range already holds those sections; the replay is needed
// only when the pack disagrees with them below the local tip.
int main() {
    const auto original = std::filesystem::current_path();
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-pack-install-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->network_runtime().stop();
    node->process();
    auto* dag = node->dag();
    dag->set_mode(DagMode::Full);

    // Empty sections with valid control hashes on every 20th one, as a peer would pack them.
    std::map<SectionId, Section> sections;
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        std::string       previous;
        for (std::size_t id = 0; id < Pack::SECTIONS_PER_PACK; ++id) {
            Section section { .id = SectionId(static_cast<long long>(id)) };
            if (id % 20 == 0) {
                std::string hashes;
                for (std::size_t member = id == 0 ? 0 : id - 19; member <= id; ++member)
                    hashes += Utils::calculate_hash(SectionId(static_cast<long long>(member)).to_string());
                auto control = Utils::calculate_hash(hashes);
                if (id != 0)
                    control = Utils::calculate_hash(previous + control);
                previous        = control;
                section.control = control;
            }
            sections.emplace(section.id, section);
        }
    }
    const auto received_path = home / "received.pack";
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        TEST_REQUIRE(Pack::write(received_path,
                                 0,
                                 SectionId(0),
                                 SectionId(static_cast<long long>(Pack::SECTIONS_PER_PACK - 1)),
                                 [&](const SectionId& id) -> std::optional<std::string> {
                                     return Json::serialize(sections.at(id));
                                 })
                         .has_value());
    }
    const auto received = Pack::Reader::open(received_path);
    TEST_REQUIRE(received.has_value());

    // The node holds the same sections; sync left the empty ones out.
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        for (const auto& [id, section] : sections) {
            if (section.control.has_value())
                TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, section));
        }
    }
    DagAdmissionTestFixture::set_tip(*dag, SectionId(static_cast<long long>(Pack::SECTIONS_PER_PACK - 1)));
    TEST_REQUIRE(DagAdmissionTestFixture::accept_received_pack(*dag, 0, received.value()));
    TEST_REQUIRE(!DagAdmissionTestFixture::pack_history_dirty(*dag));

    // A local section that disagrees with the pack makes the replay necessary.
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        auto              stale = sections.at(SectionId(4320));
        stale.control           = std::string(64, 'a');
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, stale));
    }
    TEST_REQUIRE(DagAdmissionTestFixture::accept_received_pack(*dag, 0, received.value()));
    TEST_REQUIRE(DagAdmissionTestFixture::pack_history_dirty(*dag));
    TEST_REQUIRE(!DagAdmissionTestFixture::pack_history_extends(*dag));
    TEST_REQUIRE(FileIo::read_all(ChainConst::PACK_REPLAY_REQUIRED).value_or("") == "rewrites 4320");
    TEST_REQUIRE(DagAdmissionTestFixture::history_sync_needs_replay(*dag));
    // Only a cache summed again lets that marker go
    TEST_REQUIRE(dag->cache().write_cached_balances({ }, SectionId(6000)));
    DagAdmissionTestFixture::clear_pack_history(*dag);
    TEST_REQUIRE(DagAdmissionTestFixture::pack_history_dirty(*dag));
    TEST_REQUIRE(dag->cache().reset_db());
    DagAdmissionTestFixture::clear_pack_history(*dag);
    TEST_REQUIRE(!DagAdmissionTestFixture::pack_history_dirty(*dag));
    TEST_REQUIRE(!std::filesystem::exists(ChainConst::PACK_REPLAY_REQUIRED));

    // A node that rejoins behind its peers holds only the start of the pack: the pack adds sections past its tip
    // and leaves the balances summed so far as they were, however far the cache goes on afterwards
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, sections.at(SectionId(4320))));
        for (const auto& [id, section] : sections) {
            if (SectionId(5000) <= id && section.control.has_value())
                TEST_REQUIRE(DagAdmissionTestFixture::erase_hot_section(*dag, id));
        }
    }
    DagAdmissionTestFixture::set_tip(*dag, SectionId(4999));
    {
        // A pack handler runs in the hex wire format; the marker stays decimal for the start
        WireFormat::Scope scope(WireFormat::Mode::Legacy);
        TEST_REQUIRE(DagAdmissionTestFixture::accept_received_pack(*dag, 0, received.value()));
    }
    TEST_REQUIRE(DagAdmissionTestFixture::pack_history_dirty(*dag));
    TEST_REQUIRE(DagAdmissionTestFixture::pack_history_extends(*dag));
    TEST_REQUIRE(FileIo::read_all(ChainConst::PACK_REPLAY_REQUIRED).value_or("") == "extends 5000");
    TEST_REQUIRE(!DagAdmissionTestFixture::history_sync_needs_replay(*dag));
    TEST_REQUIRE(dag->cache().write_cached_balances({ }, SectionId(9000)));
    DagAdmissionTestFixture::clear_pack_history(*dag);
    TEST_REQUIRE(!DagAdmissionTestFixture::pack_history_dirty(*dag));

    // A later pack that rewrites a local section takes that back
    TEST_REQUIRE(DagAdmissionTestFixture::accept_received_pack(*dag, 0, received.value()));
    TEST_REQUIRE(DagAdmissionTestFixture::pack_history_extends(*dag));
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        auto              stale = sections.at(SectionId(4320));
        stale.control           = std::string(64, 'a');
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, stale));
    }
    TEST_REQUIRE(DagAdmissionTestFixture::accept_received_pack(*dag, 0, received.value()));
    TEST_REQUIRE(!DagAdmissionTestFixture::pack_history_extends(*dag));
    TEST_REQUIRE(FileIo::read_all(ChainConst::PACK_REPLAY_REQUIRED).value_or("") == "rewrites 4320");
    TEST_REQUIRE(DagAdmissionTestFixture::history_sync_needs_replay(*dag));

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
}
