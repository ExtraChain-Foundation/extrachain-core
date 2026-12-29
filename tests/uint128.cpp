#include "test_support.h"
#include "utils/uint128.h"

#include <boost/multiprecision/cpp_int.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>

namespace {
    // The calculations of the consensus with both types: penalty, scaled quorum, stake bound, comparison of shares
    template <typename Wide>
    std::array<std::uint64_t, 4> results(std::uint64_t left, std::uint64_t right, std::uint64_t total) {
        const auto penalty = static_cast<std::uint64_t>(static_cast<Wide>(left) * (right % 10'001) / 10'000);
        const auto seats   = std::max<std::uint64_t>(total >> 32, 1);
        const auto scaled  = (static_cast<Wide>(left % seats) * (right % seats) + seats - 1) / seats;
        const auto product = static_cast<Wide>(left) * right;
        const auto bound   = static_cast<std::uint64_t>(std::min<Wide>(total, product));
        Wide       sum     = 0;
        sum += left;
        sum += right;
        const bool share = sum != 0 && sum * 10'000 >= static_cast<Wide>(total) * 6'667;
        return { penalty, static_cast<std::uint64_t>(scaled), bound, share ? 1ULL : 0ULL };
    }
} // namespace

int main() {
    std::mt19937_64 random(20'261'230);
    for (int round = 0; round < 200'000; ++round) {
        const auto value = [&] {
            // Small numbers, large ones and the limits
            const auto bits = random() % 65;
            return bits == 0 ? 0 : random() >> (64 - bits);
        };
        const auto left = value(), right = value(), total = value();
        TEST_REQUIRE(results<UInt128>(left, right, total)
                     == results<boost::multiprecision::uint128_t>(left, right, total));
    }
    const auto limit = std::numeric_limits<std::uint64_t>::max();
    TEST_REQUIRE(results<UInt128>(limit, limit, limit)
                 == results<boost::multiprecision::uint128_t>(limit, limit, limit));
    std::printf("UINT128: pass\n");
    return 0;
}
