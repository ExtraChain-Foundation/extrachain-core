#include "chain/transaction_cache.h"
#include "test_support.h"

using namespace std::chrono_literals;

// A new user got a first transfer: the row was in the list, and the balance stayed at zero for half an hour. Only
// an answer about rows newer than the last one asked for a new snapshot, and the first page of a wallet is not
// that
int main() {
    const auto  start = std::chrono::steady_clock::now();
    SnapshotLag lag;
    TEST_REQUIRE(!lag.due(100, start));
    lag.saw(SectionId(100));
    TEST_REQUIRE(!lag.due(100, start));
    lag.saw(SectionId(101));
    TEST_REQUIRE(!lag.due(std::nullopt, start));
    TEST_REQUIRE(lag.due(100, start));
    // Asked once in the interval, then again while the snapshot is still older than the row
    TEST_REQUIRE(!lag.due(100, start + 5s));
    TEST_REQUIRE(lag.due(100, start + 20s));
    TEST_REQUIRE(!lag.due(101, start + 60s));
    // An older page changes nothing
    lag.saw(SectionId(7));
    TEST_REQUIRE(!lag.due(101, start + 90s));
    lag.saw(SectionId(102));
    TEST_REQUIRE(lag.due(101, start + 90s));
    return 0;
}
