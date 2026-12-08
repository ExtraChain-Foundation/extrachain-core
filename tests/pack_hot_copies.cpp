#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "network/network_runtime.h"
#include "test_support.h"

namespace {
    std::unique_ptr<ExtraChain::Core::ExtraChainNode> start() {
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->network_runtime().stop();
        node->process();
        node->dag()->set_mode(DagMode::Full);
        return node;
    }

    void write_pack(const std::filesystem::path       &path,
                    Pack::PackId                        id,
                    const std::map<SectionId, Section> &sections) {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        const SectionId   first(id * Pack::SECTIONS_PER_PACK);
        TEST_REQUIRE(Pack::write(path,
                                 id,
                                 first,
                                 first + Pack::SECTIONS_PER_PACK - 1,
                                 [&](const SectionId &section) -> std::optional<std::string> {
                                     return Json::serialize(sections.at(section));
                                 })
                         .has_value());
    }
} // namespace

// A refused pack sent the sync on section by section, and those rows came without controls. Read before the pack
// they hid it, so the next pack found no control to chain from: a node stood at 27 300 of 380 400 sections for good
int main() {
    const auto original = std::filesystem::current_path();
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-pack-hot-copies-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);

    // Two packs of empty sections with chained controls on every 20th one, as peers pack them
    std::map<SectionId, Section> sections;
    {
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        std::string       previous;
        for (std::size_t id = 0; id < 2 * Pack::SECTIONS_PER_PACK; ++id) {
            Section section { .id = SectionId(static_cast<long long>(id)) };
            if (id % 20 == 0) {
                std::string hashes;
                for (std::size_t member = id == 0 ? 0 : id - 19; member <= id; ++member) {
                    hashes += Utils::calculate_hash(SectionId(static_cast<long long>(member)).to_string());
                }
                auto control = Utils::calculate_hash(hashes);
                if (id != 0) {
                    control = Utils::calculate_hash(previous + control);
                }
                previous        = control;
                section.control = control;
            }
            sections.emplace(section.id, section);
        }
    }

    const auto received_path = home / "received-1.pack";
    write_pack(received_path, 1, sections);
    const auto received = Pack::Reader::open(received_path);
    TEST_REQUIRE(received.has_value());

    const SectionId repaired(500);
    {
        auto  node = start();
        auto *dag  = node->dag();
        write_pack(std::filesystem::path(ChainConst::DAG_PACKS_FOLDER) / "0.pack", 0, sections);
        DagAdmissionTestFixture::refresh_packs(*dag);

        // The section sync's copies of the end of pack 0, without their controls
        WireFormat::Scope scope(WireFormat::Mode::Canonical);
        for (long long id = 9940; id < 10000; ++id) {
            auto copy = sections.at(SectionId(id));
            copy.control.reset();
            TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, copy));
        }
        // A row with another control or other transactions than its pack may be a repair
        auto controlled    = sections.at(SectionId(9000));
        controlled.control = std::string(64, 'b');
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, controlled));
        Transaction transaction;
        transaction.set_section(repaired);
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(
            *dag, Section { .id = repaired, .transactions = { transaction } }));

        TEST_REQUIRE(!DagAdmissionTestFixture::pack(*dag, 1, received.value()));
        node->cleanUp();
    }
    {
        // Back from a restart the copies are gone, the repair stays and pack 1 chains from pack 0
        auto  node = start();
        auto *dag  = node->dag();
        TEST_REQUIRE(!DagAdmissionTestFixture::hot_payload(*dag, SectionId(9980)).has_value());
        TEST_REQUIRE(DagAdmissionTestFixture::hot_payload(*dag, repaired).has_value());
        TEST_REQUIRE(DagAdmissionTestFixture::hot_payload(*dag, SectionId(9000)).has_value());
        TEST_REQUIRE(DagAdmissionTestFixture::pack(*dag, 1, received.value()));

        // An installed pack drops the copies of its own range the same way
        {
            WireFormat::Scope scope(WireFormat::Mode::Canonical);
            auto              copy = sections.at(SectionId(4000));
            copy.control.reset();
            TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(*dag, copy));
        }
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::drop_hot_copies(*dag, 0), std::size_t(1));
        TEST_REQUIRE(!DagAdmissionTestFixture::hot_payload(*dag, SectionId(4000)).has_value());
        node->cleanUp();
    }

    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
    return 0;
}
