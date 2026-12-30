/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

// The start document of a stand or a test network. Each first participant signs its own record with
// the system account of its node (--participant), so that the node can send its stake requests; this
// tool only collects the records. The start document of a production network is part of Core.

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "chain/dag.h"
#include "chain/actor_index.h"
#include "consensus/consensus_protocol.h"
#include "consensus/intent_store.h"
#include "consensus/mining_epoch.h"
#include "consensus/mining_replay.h"
#include "consensus/shadow_consensus.h"
#include "consensus/storage_checks.h"
#include "consensus/validator_set.h"
#include "consensus/vrf.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

namespace {
    using namespace ExtraChain::Consensus;

    std::expected<std::uint64_t, std::string> section_number(const SectionId& section) {
        const auto    text   = section.to_string();
        std::uint64_t value  = 0;
        const auto    parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc {} || parsed.ptr != text.data() + text.size()) {
            return std::unexpected("current DAG section is outside the stand range");
        }
        return value;
    }

    // A login hash is the hex hash of a profile's login and password, as the console computes it.
    bool valid_login_hash(std::string_view value) {
        return value.size() == 64 && std::ranges::all_of(value, [](unsigned char character) {
                   return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
               });
    }

    std::string stand_seed_login_hash() {
        return Utils::calculate_hash("gen-login"
                                     "gen-password");
    }

    // The login of a stand node: the seed profile, a joiner profile of this home, or a login hash.
    std::string stand_login_hash(std::string_view role) {
        return role == "seed"     ? stand_seed_login_hash()
               : role == "joiner" ? Utils::calculate_hash(std::filesystem::current_path().string() + ":joiner")
                                  : std::string(role);
    }

    constexpr std::string_view ParticipantFile = "participant.msgpack";
} // namespace

int main(int argc, char* argv[]) {
    using namespace ExtraChain::Consensus;

    if (argc == 2 && std::string_view(argv[1]) == "--login-hash") {
        // Reads the login and the password as two lines, so neither appears in the process list.
        std::string login;
        std::string password;
        if (!std::getline(std::cin, login) || !std::getline(std::cin, password) || login.empty()) {
            std::fprintf(stderr, "usage: printf '%%s\\n%%s\\n' <login> <password> | %s --login-hash\n", argv[0]);
            return 64;
        }
        std::printf("%s\n", Utils::calculate_hash(login + password).c_str());
        return 0;
    }

    if (argc == 4 && std::string_view(argv[1]) == "--prepare") {
        const auto             home = std::filesystem::absolute(argv[2]).lexically_normal();
        const std::string_view role = argv[3];
        if (role != "seed" && role != "joiner" && !valid_login_hash(role)) {
            std::fprintf(stderr, "usage: %s --prepare <node-home> <seed|joiner|login-hash>\n", argv[0]);
            return 64;
        }
        std::error_code directory_error;
        std::filesystem::current_path(home, directory_error);
        if (directory_error) {
            std::fprintf(stderr, "[shadow-bundle] cannot use node home: %s\n", directory_error.message().c_str());
            return 73;
        }
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->process();
        const auto login = node->login(stand_login_hash(role));
        if (!login.has_value()) {
            std::fprintf(stderr, "[shadow-bundle] node login failed: %d\n", static_cast<int>(login.error()));
            return 2;
        }
        node->dag()->set_mode(DagMode::Full);
        const auto current  = section_number(node->dag()->current_section());
        const auto prepared = node->dag()->prepare_shadow_activation();
        if (!prepared.has_value()) {
            std::fprintf(stderr,
                         "[shadow-bundle] transition preparation failed: %d\n",
                         static_cast<int>(prepared.error()));
            // Every legacy transaction opens the next section, so the network reaches a boundary
            // after this many more transactions; then stop every node and prepare again.
            if (current.has_value() && current.value() % ShadowSectionInterval != 0) {
                std::fprintf(stderr,
                             "[shadow-bundle] current section %llu is not a multiple of %llu: "
                             "about %llu more transactions reach the boundary\n",
                             static_cast<unsigned long long>(current.value()),
                             static_cast<unsigned long long>(ShadowSectionInterval),
                             static_cast<unsigned long long>(ShadowSectionInterval
                                                             - current.value() % ShadowSectionInterval));
            }
            node->cleanUp();
            return 2;
        }
        std::printf("[shadow-bundle] prepared network=%s boundary=%s\n",
                    node->network_id().to_string().c_str(),
                    prepared.value().to_string().c_str());
        node->cleanUp();
        return 0;
    }

    // The record of a first participant, signed by the system account of its node and by its vote key.
    // The node keeps its keys in consensus/identity.msgpack (an existing identity stays); only the record
    // goes to the operator that makes the start document.
    if (argc == 4 && std::string_view(argv[1]) == "--participant") {
        const auto             home = std::filesystem::absolute(argv[2]).lexically_normal();
        const std::string_view role = argv[3];
        if (role != "seed" && role != "joiner" && !valid_login_hash(role)) {
            std::fprintf(stderr, "usage: %s --participant <node-home> <seed|joiner|login-hash>\n", argv[0]);
            return 64;
        }
        std::error_code directory_error;
        std::filesystem::current_path(home, directory_error);
        if (directory_error) {
            std::fprintf(stderr, "[shadow-bundle] cannot use node home: %s\n", directory_error.message().c_str());
            return 73;
        }
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->process();
        if (const auto login = node->login(stand_login_hash(role)); !login.has_value()) {
            std::fprintf(stderr, "[shadow-bundle] node login failed: %d\n", static_cast<int>(login.error()));
            return 2;
        }
        const auto directory  = home / "consensus";
        const auto network_id = node->network_id();
        const auto account    = node->account_controller()->system_actor();
        const auto identifier = node->node_identifier();
        node->cleanUp();
        node.reset();
        if (network_id.is_zero() || account.empty() || identifier.empty()) {
            std::fprintf(stderr, "[shadow-bundle] the node has no network, system account, or node identifier\n");
            return 2;
        }
        // An existing identity stays: the stake records name its keys. Only an absent file gives new keys.
        const auto      identity_path = directory / "identity.msgpack";
        std::error_code file_error;
        const bool      exists = std::filesystem::exists(identity_path, file_error);
        if (file_error) {
            std::fprintf(stderr,
                         "[shadow-bundle] cannot check %s: %s\n",
                         identity_path.string().c_str(),
                         file_error.message().c_str());
            return 73;
        }
        IdentityDocument identity;
        if (exists) {
            const auto                      bytes = FileIo::read_all(identity_path);
            std::optional<IdentityDocument> existing;
            if (bytes.has_value())
                if (auto parsed = MessagePack::deserialize<IdentityDocument>(bytes.value()); parsed.has_value())
                    existing = std::move(parsed.value());
            if (!existing.has_value() || existing.value().protocol_version != ProtocolVersion) {
                std::fprintf(stderr,
                             "[shadow-bundle] %s is unreadable, invalid, or of another protocol\n",
                             identity_path.string().c_str());
                return 65;
            }
            identity = existing.value();
        } else {
            identity = ShadowConsensus::make_identity();
            if (!ShadowConsensus::write_identity(directory, identity).has_value()) {
                std::fprintf(stderr, "[shadow-bundle] cannot write %s\n", identity_path.string().c_str());
                return 73;
            }
        }
        const auto vrf = Vrf::key_from_seed(identity.vrf_seed);
        const auto record =
            vrf.has_value()
                ? make_validator_record(network_id, account, identity.key, vrf.value().public_key, identifier)
                : std::unexpected(vrf.error());
        if (!record.has_value() || record.value().validator_id != identity.validator_id) {
            std::fprintf(stderr,
                         "[shadow-bundle] the keys of %s do not give its validator identifier\n",
                         identity_path.string().c_str());
            return 65;
        }
        if (!FileIo::write_atomic(directory / ParticipantFile, MessagePack::serialize(record.value()))
                 .has_value()) {
            std::fprintf(stderr, "[shadow-bundle] cannot write consensus/%s\n", ParticipantFile.data());
            return 73;
        }
        std::printf("[shadow-bundle] participant network=%s actor=%s validator=%s\n",
                    network_id.to_string().c_str(),
                    account.id().to_string().c_str(),
                    identity.validator_id.c_str());
        return 0;
    }

    // A continuation start after a stop of the chain: the final state that a stopped participant wrote,
    // and the participants that are online. The DAG of the node home gives the new boundary.
    if (argc >= 7 && std::string_view(argv[1]) == "--continue") {
        const auto home        = std::filesystem::absolute(argv[2]).lexically_normal();
        const auto previous    = FileIo::read_all(argv[3]);
        const auto final_bytes = FileIo::read_all(argv[4]);
        const auto output      = std::filesystem::absolute(argv[5]).lexically_normal();
        if (!previous.has_value() || !final_bytes.has_value()) {
            std::fprintf(stderr, "[shadow-bundle] cannot read the start document or the final state\n");
            return 65;
        }
        const auto           start       = MessagePack::deserialize<StartDocumentV1>(previous.value());
        const auto           final_state = MessagePack::deserialize<ContinuationV1>(final_bytes.value());
        std::vector<ActorId> participants;
        for (int index = 6; index < argc; ++index) {
            const auto actor = ActorId::create(argv[index]);
            if (!actor.has_value()) {
                std::fprintf(stderr, "[shadow-bundle] invalid actor id: %s\n", argv[index]);
                return 64;
            }
            participants.push_back(actor.value());
        }
        if (!start.has_value() || !final_state.has_value()) {
            std::fprintf(stderr, "[shadow-bundle] the start document or the final state is invalid\n");
            return 65;
        }
        {
            const auto path = home / "consensus" / "intent-pool.sqlite";
            std::error_code error;
            IntentStore store(path);
            if (!std::filesystem::is_regular_file(path, error) || !store.open().has_value()) {
                std::fprintf(stderr, "[shadow-bundle] cannot open the stopped intent store\n");
                return 65;
            }
            const auto checkpoint = store.load_applied_checkpoint();
            const auto nonces     = store.load_committed_nonces();
            if (!checkpoint.has_value() || !checkpoint.value().has_value()
                || checkpoint.value().value().header_hash != final_state.value().previous_final_header_hash
                || !nonces.has_value() || nonces.value() != final_state.value().nonces) {
                std::fprintf(stderr, "[shadow-bundle] final header or account nonces differ from the stopped store\n");
                return 65;
            }
        }
        const char* login = std::getenv("EXC_SHADOW_SEED_LOGIN_HASH");
        if (login == nullptr || !valid_login_hash(login)) {
            std::fprintf(stderr,
                         "[shadow-bundle] EXC_SHADOW_SEED_LOGIN_HASH must be the login hash of the home\n");
            return 64;
        }
        std::error_code error;
        std::filesystem::current_path(home, error);
        if (error) {
            std::fprintf(stderr, "[shadow-bundle] cannot use the home: %s\n", error.message().c_str());
            return 73;
        }
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
        node->process();
        if (!node->login(std::string(login)).has_value()) {
            std::fprintf(stderr, "[shadow-bundle] login failed\n");
            return 2;
        }
        const auto current = section_number(node->dag()->current_section());
        if (!current.has_value() || current.value() < ShadowSectionInterval) {
            std::fprintf(stderr, "[shadow-bundle] the DAG of the home has no section\n");
            node->cleanUp();
            return 2;
        }
        const auto boundary = current.value() - current.value() % ShadowSectionInterval;
        const auto control  = node->dag()->read_control(SectionId(boundary));
        node->cleanUp();
        node.reset();
        if (!control.has_value() || control.value().control.empty()) {
            std::fprintf(stderr,
                         "[shadow-bundle] the DAG has no root of section %llu\n",
                         static_cast<unsigned long long>(boundary));
            return 2;
        }
        const auto now_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                           std::chrono::system_clock::now().time_since_epoch())
                                                           .count());
        const auto next   = make_continuation_start(start.value(),
                                                  final_state.value(),
                                                  participants,
                                                  boundary + ShadowSectionInterval,
                                                  control.value().control,
                                                  now_ms,
                                                  Utils::calculate_hash(start.value().network_id.to_string()
                                                                        + Utils::generate_random_hex(32)));
        if (!next.has_value()) {
            std::fprintf(stderr,
                         "[shadow-bundle] the continuation is invalid: %d (an online participant without an "
                         "active stake, another previous document, or a boundary before the final state)\n",
                         static_cast<int>(next.error()));
            return 3;
        }
        if (!FileIo::write_atomic(output, MessagePack::serialize(next.value())).has_value()) {
            std::fprintf(stderr, "[shadow-bundle] cannot write %s\n", output.string().c_str());
            return 3;
        }
        std::printf("[shadow-bundle] continuation network=%s participants=%zu activation_section=%llu start=%s\n",
                    next.value().network_id.to_string().c_str(),
                    next.value().participants.size(),
                    static_cast<unsigned long long>(next.value().activation_dag_section),
                    hash_start_document(next.value()).c_str());
        return 0;
    }

    const auto node_count = static_cast<std::size_t>(argc > 2 ? argc - 2 : 0);
    if (!valid_committee_size(node_count)) {
        std::printf(
            "usage: %s --login-hash | %s --prepare <node-home> <seed|joiner|login-hash> | "
            "%s --participant <node-home> <seed|joiner|login-hash> | %s --continue <node-home> "
            "<previous-start.msgpack> <final-state.msgpack> <output.msgpack> "
            "<actor-id>... | %s <seed-home> <node-home-0> ... <node-home-n> (%zu to %zu validators)\n",
            argv[0],
            argv[0],
            argv[0],
            argv[0],
            argv[0],
            MinimumCommitteeSize,
            MaximumCommitteeSize);
        return 64;
    }

    // Each home has the record of its participant (--participant) and no start document yet.
    std::vector<std::filesystem::path> homes;
    homes.reserve(node_count);
    std::vector<ValidatorRecord> records;
    records.reserve(node_count);
    for (std::size_t index = 0; index < node_count; ++index) {
        const auto home      = std::filesystem::absolute(argv[index + 2]).lexically_normal();
        const auto directory = home / "consensus";
        if (std::filesystem::exists(directory / "start.msgpack")) {
            std::fprintf(stderr, "[shadow-bundle] %s already has a start document\n", directory.string().c_str());
            return 73;
        }
        const auto                     bytes = FileIo::read_all(directory / ParticipantFile);
        std::optional<ValidatorRecord> record;
        if (bytes.has_value())
            if (auto parsed = MessagePack::deserialize<ValidatorRecord>(bytes.value()); parsed.has_value())
                record = std::move(parsed.value());
        if (!record.has_value()) {
            std::fprintf(stderr,
                         "[shadow-bundle] %s has no participant record: run --participant on that node\n",
                         directory.string().c_str());
            return 65;
        }
        homes.push_back(home);
        records.push_back(record.value());
    }

    const auto      seed_home = std::filesystem::absolute(argv[1]).lexically_normal();
    std::error_code directory_error;
    std::filesystem::current_path(seed_home, directory_error);
    if (directory_error) {
        std::fprintf(stderr, "[shadow-bundle] cannot use seed home: %s\n", directory_error.message().c_str());
        return 73;
    }

    // The seed profile owns the network actor; its DAG gives the boundary of the start document.
    const char* seed_login = std::getenv("EXC_SHADOW_SEED_LOGIN_HASH");
    if (seed_login != nullptr && !valid_login_hash(seed_login)) {
        std::fprintf(stderr, "[shadow-bundle] EXC_SHADOW_SEED_LOGIN_HASH must be a 64-digit hex hash\n");
        return 64;
    }
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    const auto login = node->login(seed_login != nullptr ? std::string(seed_login) : stand_seed_login_hash());
    if (!login.has_value()) {
        std::fprintf(stderr, "[shadow-bundle] seed login failed: %d\n", static_cast<int>(login.error()));
        return 2;
    }

    node->dag()->set_mode(DagMode::Full);
    const auto prepared      = node->dag()->prepare_shadow_activation();
    const auto network_id    = node->network_id();
    const auto network_actor = node->account_controller()->system_actor();
    const auto boundary      = prepared.has_value() ? node->dag()->read_control(prepared.value()) : std::nullopt;
    const auto current_section =
        prepared.has_value()
            ? section_number(prepared.value())
            : std::expected<std::uint64_t, std::string>(std::unexpected("transition preparation failed"));
    if (!prepared.has_value() || network_id.is_zero() || network_actor.id() != network_id
        || !current_section.has_value() || !boundary.has_value() || boundary.value().control.empty()) {
        std::fprintf(stderr, "[shadow-bundle] seed network state is invalid\n");
        node->cleanUp();
        return 2;
    }
    node->cleanUp();
    node.reset();

    // One unit of EXC_SHADOW_WEIGHTS is one ExC of stake of the first participant.
    constexpr std::uint64_t    StandWeightUnits = NativeCoinUnits;
    std::vector<std::uint64_t> weights(node_count, 1);
    if (const char* text = std::getenv("EXC_SHADOW_WEIGHTS"); text != nullptr) {
        std::istringstream input(text);
        weights.assign(std::istream_iterator<std::uint64_t>(input), {});
        if (!input.eof() || weights.size() != node_count
            || std::ranges::any_of(weights, [](auto weight) { return weight == 0 || weight > 1'000; })) {
            std::fprintf(stderr,
                         "[shadow-bundle] EXC_SHADOW_WEIGHTS must have one weight from 1 to 1000 for each of %zu "
                         "nodes\n",
                         node_count);
            return 64;
        }
    }

    const char* mining_test_flag = std::getenv("EXC_SHADOW_MINING_TEST");
    if (mining_test_flag != nullptr && std::string_view(mining_test_flag) != "1") {
        std::fprintf(stderr, "[shadow-bundle] EXC_SHADOW_MINING_TEST must be 1 when set\n");
        return 64;
    }
    const bool  mining_test    = mining_test_flag != nullptr;
    const char* long_test_flag = std::getenv("EXC_SHADOW_MINING_LONG_TEST");
    if (long_test_flag != nullptr && (!mining_test || std::string_view(long_test_flag) != "1"))
        return 64;

    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
    // The test values of the owner: 7,500 expected seats, a quorum of 5,049, epochs of one hour,
    // 21 epochs of evidence, and a penalty of 5 %.
    StartDocumentV1 start {
        .network_id             = network_id,
        .activation_height      = 1,
        .activation_dag_section = current_section.value() + ShadowSectionInterval,
        .boundary_section_root  = boundary.value().control,
        .start_time_ms          = now_ms,
        .proposal_timeout_ms    = 2'000,
        .maximum_timeout_ms     = 16'000,
        .maximum_batch_bytes    = (mining_test ? 16ULL : 4ULL) * 1024ULL * 1024ULL,
        .sortition              = { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 },
        .seed                   = Utils::calculate_hash(network_id.to_string() + Utils::generate_random_hex(32)),
    };
    start.stake.minimum_stake_units = StandWeightUnits;
    start.stake.checker_seats       = RecommendedCheckerSeats;
    // The first participants need time to pack and prove storage: until then the weight is the stake.
    start.stake.bootstrap_epochs = 24;
    if (const char* text = std::getenv("EXC_SHADOW_BOOTSTRAP_EPOCHS"); text != nullptr) {
        const auto epochs = std::strtoull(text, nullptr, 10);
        if (epochs == 0 || epochs > 10'000) {
            std::fprintf(stderr, "[shadow-bundle] EXC_SHADOW_BOOTSTRAP_EPOCHS must be from 1 to 10000\n");
            return 64;
        }
        start.stake.bootstrap_epochs = epochs;
    }
    // Shorter epochs let one stand run pass many epoch changes: with 10 s epochs a day of a stand is about a
    // year of one-hour epochs
    if (const char* text = std::getenv("EXC_SHADOW_EPOCH_MS"); text != nullptr) {
        const auto epoch_ms = std::strtoull(text, nullptr, 10);
        if (epoch_ms < 10'000 || epoch_ms > 24ULL * 60ULL * 60ULL * 1'000ULL) {
            std::fprintf(stderr, "[shadow-bundle] EXC_SHADOW_EPOCH_MS must be from 10000 to 86400000\n");
            return 64;
        }
        start.stake.epoch_duration_ms = epoch_ms;
    }
    // A storage check round follows the epoch: half of it, at least a minute, at most 30 minutes. A round shorter
    // than the bootstrap epochs lets the participants prove their units before the weight needs them
    start.stake.check_round_ms = std::clamp<std::uint64_t>(start.stake.epoch_duration_ms / 2, 60'000, 30ULL * 60'000);
    if (const char* text = std::getenv("EXC_SHADOW_CHECK_ROUND_MS"); text != nullptr) {
        const auto round_ms = std::strtoull(text, nullptr, 10);
        if (round_ms < 10'000 || round_ms > 24ULL * 60ULL * 60ULL * 1'000ULL) {
            std::fprintf(stderr, "[shadow-bundle] EXC_SHADOW_CHECK_ROUND_MS must be from 10000 to 86400000\n");
            return 64;
        }
        start.stake.check_round_ms = round_ms;
    }
    if (mining_test) {
        // Explicit fixtures: 32 ExC, or 1,000 ExC across the long test. Neither is a production schedule.
        MiningEmissionSegment segment = long_test_flag == nullptr
                                            ? MiningEmissionSegment { 32, NativeCoinUnits }
                                            : MiningEmissionSegment { 100'000, NativeCoinUnits / 100 };
        // Proofs are most of the chain. Longer epochs with as much more in each pay the same with fewer proofs
        auto epoch_ms = DefaultMiningEpochMs;
        if (const char* text = std::getenv("EXC_SHADOW_MINING_EPOCH_MS"); text != nullptr) {
            epoch_ms = std::strtoull(text, nullptr, 10);
            if (epoch_ms < DefaultMiningEpochMs || epoch_ms > MaximumMiningPeriodMs) {
                std::fprintf(stderr,
                             "[shadow-bundle] EXC_SHADOW_MINING_EPOCH_MS must be from 30000 to 86400000\n");
                return 64;
            }
            segment.units_per_epoch = segment.units_per_epoch * epoch_ms / DefaultMiningEpochMs;
        }
        // Policy epochs are periods of block time; the schedule starts with the current one.
        start.mining_policy = MiningEmissionPolicy { now_ms / epoch_ms, { segment }, epoch_ms };
    }

    // The records must be of this network, signed by their keys, and of different accounts, keys, and nodes.
    std::set<std::string> accounts;
    std::set<std::string> validators;
    std::set<std::string> nodes;
    for (std::size_t index = 0; index < node_count; ++index) {
        auto              record = records[index];
        const std::string home_text = homes[index].string();
        const auto*       home      = home_text.c_str();
        if (!verify_validator_record(record, network_id)) {
            // Name what differs: an account made before the keys gave the account its identifier is not one
            const auto key     = ByteArray::fromBase64(record.actor_public_key);
            const auto derived = key.has_value()
                                     ? Utils::calculate_hash(key.value().toString(), Utils::HashAlgorithm::Blake3)
                                           .substr(0, ActorId::SIZE)
                                     : std::string("no key");
            std::fprintf(stderr,
                         "[shadow-bundle] the participant record of %s is of another network or has a bad "
                         "signature: network %s (ours %s), account %s, account of its key %s, protocol %u\n",
                         home,
                         record.network_id.to_string().c_str(),
                         network_id.to_string().c_str(),
                         record.actor_id.to_string().c_str(),
                         derived.c_str(),
                         static_cast<unsigned>(record.protocol_version));
            return 3;
        }
        const char* repeated = !accounts.insert(record.actor_id.to_string()).second ? "system account"
                               : !validators.insert(record.validator_id).second     ? "validator identifier"
                               : !nodes.insert(record.node_identifier).second       ? "node identifier"
                                                                                    : nullptr;
        if (repeated != nullptr) {
            std::fprintf(stderr,
                         "[shadow-bundle] the participant record of %s repeats the %s of another one\n",
                         home,
                         repeated);
            return 3;
        }
        record.weight = weights[index] * StandWeightUnits;
        start.participants.push_back(std::move(record));
    }
    if (!start_validator_sets(start).has_value()) {
        std::fprintf(stderr, "[shadow-bundle] the start document is invalid\n");
        return 3;
    }

    bool written = true;
    for (std::size_t index = 0; index < node_count; ++index) {
        const auto directory = homes[index] / "consensus";
        written              = ShadowConsensus::write_start_document(directory, start).has_value() && written;
    }
    if (!written) {
        std::fprintf(stderr, "[shadow-bundle] bundle write failed\n");
        return 3;
    }

    for (const auto& home : homes) {
        const auto loaded = ShadowConsensus::load(home / "consensus", network_id);
        if (!loaded.has_value()) {
            std::fprintf(stderr,
                         "[shadow-bundle] generated node configuration failed verification: %d\n",
                         static_cast<int>(loaded.error()));
            return 4;
        }
    }

    std::printf("[shadow-bundle] verified %zu-node bundle network=%s activation_section=%llu start=%s "
                "start_time_ms=%llu epoch_ms=%llu\n",
                node_count,
                network_id.to_string().c_str(),
                static_cast<unsigned long long>(start.activation_dag_section),
                hash_start_document(start).c_str(),
                static_cast<unsigned long long>(start.start_time_ms),
                static_cast<unsigned long long>(start.stake.epoch_duration_ms));
    return 0;
}
