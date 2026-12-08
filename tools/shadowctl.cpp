/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

#include "consensus/consensus_protocol.h"
#include "consensus/shadow_consensus.h"
#include "consensus/validator_set.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

// Checks of the open consensus documents. A network has no committee keys: the start document names the
// first participants, and the stake state names the later ones.
namespace {
    using namespace ExtraChain::Consensus;

    int fail(std::string_view message) {
        std::fprintf(stderr, "shadowctl: %.*s\n", static_cast<int>(message.size()), message.data());
        return 1;
    }

    void usage(const char* executable) {
        std::printf("usage:\n"
                    "  %s verify-start <start.msgpack>\n"
                    "  %s verify-config <consensus-directory> <network-id>\n",
                    executable,
                    executable);
    }

    void print_start(const StartDocumentV1& start) {
        std::printf("start_document_hash=%s network=%s participants=%zu activation_section=%llu "
                    "start_time_ms=%llu epoch_ms=%llu expected_seats=%llu quorum_seats=%llu mining=%s\n",
                    hash_start_document(start).c_str(),
                    start.network_id.to_string().c_str(),
                    start.participants.size(),
                    static_cast<unsigned long long>(start.activation_dag_section),
                    static_cast<unsigned long long>(start.start_time_ms),
                    static_cast<unsigned long long>(start.stake.epoch_duration_ms),
                    static_cast<unsigned long long>(start.sortition.expected_seats),
                    static_cast<unsigned long long>(start.sortition.quorum_seats),
                    start.mining_policy.has_value() ? "yes" : "no");
    }
} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        usage(argv[0]);
        return 64;
    }
    const std::string_view command = argv[1];

    if (command == "verify-start" && argc == 3) {
        const auto bytes = FileIo::read_all(argv[2]);
        if (!bytes.has_value()) {
            return fail("cannot read the start document");
        }
        const auto start = MessagePack::deserialize<StartDocumentV1>(bytes.value());
        if (!start.has_value() || !verify_start_document(start.value())
            || !start_validator_sets(start.value()).has_value()) {
            return fail("the start document is invalid");
        }
        print_start(start.value());
        return 0;
    }

    if (command == "verify-config" && argc == 4) {
        const auto network_id = ActorId::create(argv[3]);
        if (!network_id.has_value() || network_id.value().is_zero()) {
            return fail("network ID is invalid");
        }
        const auto consensus = ShadowConsensus::load(argv[2], network_id.value());
        if (!consensus.has_value()) {
            return fail("Shadow configuration verification failed");
        }
        const auto& node = *consensus.value();
        print_start(node.start());
        std::printf("valid mode=%s epoch=%llu participants=%zu next_epoch=%llu finalized_height=%llu\n",
                    node.configuration().mode == ShadowMode::Finality ? "finality" : "observe",
                    static_cast<unsigned long long>(node.engine().validators().document().epoch),
                    node.engine().validators().active().size(),
                    static_cast<unsigned long long>(node.next_validators().epoch),
                    static_cast<unsigned long long>(node.engine().safety_state().finalized_height));
        return 0;
    }

    usage(argv[0]);
    return 64;
}
