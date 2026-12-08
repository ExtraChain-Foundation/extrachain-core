#include "consensus/sortition.h"
#include "consensus/vrf.h"
#include "test_support.h"

#include <cmath>

#include <sodium.h>

using namespace ExtraChain;
using namespace ExtraChain::Consensus;

namespace {
    std::string output_of(std::uint64_t index) {
        std::string seed(32, '\0');
        std::memcpy(seed.data(), &index, sizeof index);
        const auto key   = Vrf::key_from_seed(seed).value();
        const auto proof = Vrf::prove(key, "sortition test").value();
        return Vrf::proof_to_hash(proof).value();
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    const auto network = ActorId("0123456789abcdef0123456789abcdef01234567");

    // Each field changes the input.
    const auto base = Sortition::input(network, 1, "seed", 5, Sortition::Step::Vote);
    TEST_REQUIRE(base != Sortition::input(network, 2, "seed", 5, Sortition::Step::Vote));
    TEST_REQUIRE(base != Sortition::input(network, 1, "seeD", 5, Sortition::Step::Vote));
    TEST_REQUIRE(base != Sortition::input(network, 1, "seed", 6, Sortition::Step::Vote));
    TEST_REQUIRE(base != Sortition::input(network, 1, "seed", 5, Sortition::Step::Proposal));
    TEST_REQUIRE(base == Sortition::input(network, 1, "seed", 5, Sortition::Step::Vote));

    // Limits: no weight gives no seat, and a weight with all expected seats keeps all its units.
    const auto output = output_of(1);
    TEST_REQUIRE_EQ(Sortition::seats(output, 0, 1'000, 10), std::uint64_t(0));
    TEST_REQUIRE_EQ(Sortition::seats(output, 7, 10, 10), std::uint64_t(7));
    TEST_REQUIRE_EQ(Sortition::seats(output, 11, 10, 5), std::uint64_t(0));
    TEST_REQUIRE_EQ(Sortition::seats(std::string(64, '\0'), 1'000, 1'000'000, 100), std::uint64_t(0));
    TEST_REQUIRE_EQ(Sortition::seats(std::string(64, '\xff'), 1'000, 1'000'000, 100) > 0, true);

    // The mean and the spread follow Binomial(weight, expected / total). 400 participants with equal
    // weight and 7,500 expected seats: each has a mean of 18.75 seats and a variance of about 18.75.
    constexpr std::uint64_t participants = 400;
    constexpr std::uint64_t unit         = 250'000'000;
    constexpr std::uint64_t total        = participants * unit;
    double                  sum          = 0;
    double                  squares      = 0;
    std::uint64_t           committee    = 0;
    for (std::uint64_t index = 0; index < participants; ++index) {
        const auto count = Sortition::seats(output_of(index), unit, total, 7'500);
        TEST_REQUIRE_EQ(count, Sortition::seats(output_of(index), unit, total, 7'500));
        sum += static_cast<double>(count);
        squares += static_cast<double>(count) * static_cast<double>(count);
        committee += count;
    }
    const double mean     = sum / participants;
    const double variance = squares / participants - mean * mean;
    TEST_REQUIRE_MESSAGE(std::abs(mean - 18.75) < 1.0, fmt::format("mean {}", mean));
    TEST_REQUIRE_MESSAGE(variance > 12.0 && variance < 26.0, fmt::format("variance {}", variance));
    // The committee size: 7,500 expected with a standard deviation of about 87.
    TEST_REQUIRE_MESSAGE(committee > 7'100 && committee < 7'900, fmt::format("committee {}", committee));

    // A split of one weight into two halves keeps the expected seats.
    double whole = 0;
    double split = 0;
    for (std::uint64_t index = 0; index < 2'000; ++index) {
        whole += static_cast<double>(Sortition::seats(output_of(index), 2 * unit, total, 7'500));
        split += static_cast<double>(Sortition::seats(output_of(index + 10'000), unit, total, 7'500))
                 + static_cast<double>(Sortition::seats(output_of(index + 20'000), unit, total, 7'500));
    }
    TEST_REQUIRE_MESSAGE(std::abs(whole - split) / whole < 0.03, fmt::format("whole {} split {}", whole, split));

    // The rank of a proposal: lower with more seats, and empty without a seat.
    TEST_REQUIRE(Sortition::priority(output, 0).empty());
    TEST_REQUIRE(Sortition::priority(output, 3) <= Sortition::priority(output, 2));
    TEST_REQUIRE(Sortition::priority(output, 2) <= Sortition::priority(output, 1));
    TEST_REQUIRE_EQ(Sortition::priority(output, 1).size(), std::size_t(32));
    return 0;
}
