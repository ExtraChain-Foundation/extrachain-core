#include "consensus/consensus_protocol.h"
#include "consensus/state_checkpoint.h"
#include "test_support.h"

using namespace ExtraChain::Consensus;

int main() {
    EpochStartV1 next;
    next.validators.epoch                  = 8;
    auto& header                           = next.previous_end.emplace().finalized_proposal.header;
    header.epoch                           = 7;
    header.height                          = 90;
    header.last_height                     = 90;
    const auto                 header_hash = hash_header(header);
    const StateStartCheckpoint pin { .start_document_hash   = "network-start",
                                     .epoch                 = 7,
                                     .finalized_header_hash = header_hash };

    const auto refused = [&](std::string_view start_hash, const EpochStartV1& entry, ConsensusError error) {
        const auto result = verify_state_checkpoint(pin, start_hash, entry);
        TEST_REQUIRE(!result.has_value());
        TEST_REQUIRE_EQ(result.error(), error);
    };

    TEST_REQUIRE(verify_state_checkpoint(pin, "network-start", next).has_value());
    refused("other-start", next, ConsensusError::InvalidNetwork);

    auto incomplete             = next;
    incomplete.validators.epoch = 7;
    refused("network-start", incomplete, ConsensusError::InvalidEpoch);
    incomplete = next;
    incomplete.previous_end.reset();
    refused("network-start", incomplete, ConsensusError::InvalidEpoch);

    auto wrong_header = next;
    ++wrong_header.previous_end.value().finalized_proposal.header.height;
    refused("network-start", wrong_header, ConsensusError::InvalidEpoch);
    ++wrong_header.previous_end.value().finalized_proposal.header.last_height;
    refused("network-start", wrong_header, ConsensusError::InvalidRoot);
    --wrong_header.previous_end.value().finalized_proposal.header.epoch;
    refused("network-start", wrong_header, ConsensusError::InvalidEpoch);
}
