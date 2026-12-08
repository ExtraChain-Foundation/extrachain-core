#include "open_consensus_support.h"
#include "test_support.h"

#include <sodium.h>

using namespace OpenConsensus;

namespace {
    // The test network values of the start document
    constexpr SortitionParameters TestNetwork { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 };

    struct Committee {
        std::vector<Participant> participants;
        ValidatorSetView         view;
    };

    Committee committee(const ActorId& network, const std::vector<std::uint64_t>& weights) {
        std::vector<Participant> participants;
        for (std::size_t index = 0; index < weights.size(); ++index) {
            participants.push_back(random_participant(network, "node-" + std::to_string(index), weights[index]));
        }
        auto set = make_validator_set(
            network, 3, records_of(participants), Utils::calculate_hash("quorum-seed"), TestNetwork, 3'600'000);
        return Committee { std::move(participants), ValidatorSetView::create(std::move(set)).value() };
    }

    // The vote seats of the first `count` participants in one view
    std::uint64_t seats_of(const Committee& committee, std::size_t count, std::uint64_t view) {
        std::uint64_t seats = 0;
        for (std::size_t index = 0; index < count; ++index) {
            const auto& participant = committee.participants[index];
            const auto  ticket      = draw_seats(committee.view,
                                           *committee.view.find(participant.validator_id()),
                                           participant.vrf,
                                           view,
                                           Sortition::Step::Vote);
            seats += ticket.has_value() ? ticket.value().seats : 0;
        }
        return seats;
    }
} // namespace

// From epoch 3 the weight is the stake in whole ExC: four participants of 1 ExC had 4 seats in all against a quorum
// of 5,049, and the test network stopped for good two hours after its start
int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    const auto network = owner.id();

    // Each unit of weight is a seat: three of four participants decide, two do not
    for (const std::uint64_t weight : { 1ULL, 1'000ULL }) {
        const auto small = committee(network, { weight, weight, weight, weight });
        for (std::uint64_t view = 1; view <= 20; ++view) {
            TEST_REQUIRE_EQ(seats_of(small, 4, view), 4 * weight);
            TEST_REQUIRE(small.view.has_quorum(seats_of(small, 3, view)));
            TEST_REQUIRE(!small.view.has_quorum(seats_of(small, 2, view)));
        }
    }

    // The share of the quorum stays above two thirds of the weight
    const auto uneven = committee(network, { 5, 4, 4, 3, 2, 2 });
    TEST_REQUIRE(uneven.view.has_quorum(14));
    TEST_REQUIRE(!uneven.view.has_quorum(13));

    // At the expected seats and above the quorum is the one of the start document
    const auto exact = committee(network, { 1'875, 1'875, 1'875, 1'875 });
    TEST_REQUIRE(exact.view.has_quorum(5'049));
    TEST_REQUIRE(!exact.view.has_quorum(5'048));
    const auto large = committee(network, { NativeCoinUnits, NativeCoinUnits, NativeCoinUnits, NativeCoinUnits });
    TEST_REQUIRE(large.view.has_quorum(5'049));
    TEST_REQUIRE(!large.view.has_quorum(5'048));
    for (std::uint64_t view = 1; view <= 20; ++view) {
        TEST_REQUIRE(large.view.has_quorum(seats_of(large, 4, view)));
    }
    return 0;
}
