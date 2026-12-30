#include "consensus/epoch_history.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"
#include "utils/hash.h"
#include "utils/serialization.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace ExtraChain::Consensus;

namespace {
    EpochStartV1 start_of(std::uint64_t epoch, std::size_t length = 0) {
        EpochStartV1 start;
        start.validators.epoch            = epoch;
        start.validators.seed             = std::string(length == 0 ? epoch % 400 : length, 's');
        start.next_validators.epoch       = epoch + 1;
        start.bootstrap.epoch             = epoch;
        start.bootstrap.first_dag_section = epoch * 1000;
        return start;
    }

    std::vector<std::uint64_t> epochs_of(const std::vector<EpochStartV1>& starts) {
        std::vector<std::uint64_t> result;
        for (const auto& start : starts)
            result.push_back(start.validators.epoch);
        return result;
    }
} // namespace

// The starts of the epochs stay on the disk, in the file that nodes had before: with all of them in memory a node
// took 80 KB more each hour for good
int main() {
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-epoch-history-" + Utils::generate_random_hex(8));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    const auto path = directory / "epoch-history.msgpack";
    using Epochs    = std::vector<std::uint64_t>;

    // Only the start document: no file yet
    EpochHistory              history(path, start_of(1));
    std::vector<EpochStartV1> whole { start_of(1) };
    TEST_REQUIRE(!std::filesystem::exists(path) && history.size() == 1);
    TEST_REQUIRE_EQ(history.hash(), Utils::calculate_hash(MessagePack::serialize(whole)));
    TEST_REQUIRE(epochs_of(history.after(0, 5).value()) == Epochs { 1 });
    TEST_REQUIRE(history.after(1, 5).value().empty() && history.after(0, 0).value().empty());
    TEST_REQUIRE(history.epoch_at_section(999) == 0 && history.epoch_at_section(1000) == 1);

    // The array header grows at 16 entries
    for (std::uint64_t epoch = 2; epoch <= 40; ++epoch) {
        whole.push_back(start_of(epoch));
        TEST_REQUIRE(history.append(start_of(epoch)).has_value());
        const auto bytes = FileIo::read_all(path);
        TEST_REQUIRE(bytes.has_value() && bytes.value() == MessagePack::serialize(whole));
        TEST_REQUIRE_EQ(history.hash(), Utils::calculate_hash(bytes.value()));
        TEST_REQUIRE_EQ(history.current().validators.epoch, epoch);
        TEST_REQUIRE_EQ(history.after(0, 100).value().size(), std::size_t(epoch));
    }
    TEST_REQUIRE(epochs_of(history.after(10, 3).value()) == (Epochs { 11, 12, 13 }));
    TEST_REQUIRE(epochs_of(history.after(37, 9).value()) == (Epochs { 38, 39, 40 }));
    TEST_REQUIRE(epochs_of(history.after(39, 1).value()) == Epochs { 40 });
    TEST_REQUIRE(history.after(40, 1).value().empty());
    TEST_REQUIRE_EQ(history.after(20, 1).value().front().validators.seed, start_of(21).validators.seed);
    TEST_REQUIRE(history.epoch_at_section(20999) == 20 && history.epoch_at_section(UINT64_MAX) == 40);

    // After a restart, and with a walk over all of them
    auto loaded = EpochHistory::load(path);
    TEST_REQUIRE(loaded.has_value() && loaded->size() == 40 && loaded->hash() == history.hash());
    TEST_REQUIRE_EQ(loaded->current().validators.epoch, std::uint64_t(40));
    TEST_REQUIRE_EQ(EpochHistory::first_of(path).value().validators.epoch, std::uint64_t(1));
    std::uint64_t last  = 0;
    const auto    count = [&](const EpochStartV1* previous, const EpochStartV1& start) {
        TEST_REQUIRE((previous == nullptr) == (last == 0) && start.validators.epoch == last + 1);
        TEST_REQUIRE(previous == nullptr || previous->validators.epoch == last);
        last = start.validators.epoch;
        return std::expected<void, ConsensusError> {};
    };
    TEST_REQUIRE(loaded->visit(count).has_value() && last == 40);
    const auto stop = [](const EpochStartV1*, const EpochStartV1& start) -> std::expected<void, ConsensusError> {
        if (start.validators.epoch == 7)
            return std::unexpected(ConsensusError::InvalidEpoch);
        return {};
    };
    TEST_REQUIRE(loaded->visit(stop).error() == ConsensusError::InvalidEpoch);

    // Another start of the current epoch; the one before it stays
    TEST_REQUIRE(loaded->replace_current(start_of(40, 9)).has_value());
    TEST_REQUIRE_EQ(loaded->size(), std::size_t(40));
    TEST_REQUIRE_EQ(loaded->current().validators.seed, std::string(9, 's'));
    whole.back() = start_of(40, 9);
    TEST_REQUIRE_EQ(FileIo::read_all(path).value(), MessagePack::serialize(whole));

    // `history` does not know that the file changed: it adds nothing to a file of somebody else
    TEST_REQUIRE(!history.append(start_of(41)).has_value() && history.size() == 40);
    TEST_REQUIRE_EQ(FileIo::read_all(path).value(), MessagePack::serialize(whole));

    // A cut file, a file with more after the array, an empty array
    const auto bytes = MessagePack::serialize(whole);
    TEST_REQUIRE(FileIo::write_atomic(path, std::string_view(bytes).substr(0, bytes.size() - 1)).has_value());
    TEST_REQUIRE(!EpochHistory::load(path).has_value());
    TEST_REQUIRE(FileIo::write_atomic(path, bytes + 'x').has_value());
    TEST_REQUIRE(!EpochHistory::load(path).has_value());
    TEST_REQUIRE(FileIo::write_atomic(path, std::string(1, '\x90')).has_value());
    TEST_REQUIRE(!EpochHistory::load(path).has_value() && !EpochHistory::first_of(path).has_value());
    std::filesystem::remove(path);
    TEST_REQUIRE(!EpochHistory::load(path).has_value() && !loaded->after(3, 1).has_value());

    // Seven and a half years of hours: the header grows once more
    std::vector<EpochStartV1> long_history;
    for (std::uint64_t epoch = 1; epoch <= 65535; ++epoch)
        long_history.push_back(start_of(epoch, 1));
    TEST_REQUIRE(FileIo::write_atomic(path, MessagePack::serialize(long_history)).has_value());
    auto years = EpochHistory::load(path);
    TEST_REQUIRE(years.has_value() && years->append(start_of(65536, 1)).has_value());
    long_history.push_back(start_of(65536, 1));
    TEST_REQUIRE(FileIo::read_all(path).value() == MessagePack::serialize(long_history));
    TEST_REQUIRE(epochs_of(years->after(65000, 2).value()) == (Epochs { 65001, 65002 }));
    TEST_REQUIRE_EQ(EpochHistory::load(path).value().size(), std::size_t(65536));

    std::filesystem::remove_all(directory);
    std::printf("EPOCH HISTORY: pass\n");
    return 0;
}
