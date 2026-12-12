/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

// The start document of a stand or a test network, one node home per first participant. The
// generated participant keys live only in this process unless EXC_SHADOW_KEYS_DIR names a new
// directory to keep them in. The start document of a production network is part of Core, and each
// participant makes its own keys.

#include <boost/json.hpp>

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

    std::expected<std::string, std::string> read_node_identifier(const std::filesystem::path& home) {
        const auto content = FileIo::read_all(home / ".settings");
        if (!content.has_value()) {
            return std::unexpected("settings file is unavailable: " + (home / ".settings").string());
        }
        boost::system::error_code error;
        const auto                parsed = boost::json::parse(content.value(), error);
        if (error || !parsed.is_object()) {
            return std::unexpected("settings file is invalid: " + (home / ".settings").string());
        }
        const auto* value = parsed.as_object().if_contains("node_identifier");
        if (value == nullptr || !value->is_string() || value->as_string().empty()) {
            return std::unexpected("node identifier is absent: " + (home / ".settings").string());
        }
        return std::string(value->as_string());
    }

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

    bool write_private(const std::filesystem::path& path, const std::string& bytes) {
        if (!FileIo::write_atomic(path, bytes).has_value()) {
            return false;
        }
        std::error_code error;
        std::filesystem::permissions(path,
                                     std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace,
                                     error);
        return !error;
    }

    // The keys of the participants, for a stand that must sign as one of them later.
    bool save_participant_keys(const std::filesystem::path&          directory,
                               const StartDocumentV1&                start,
                               const std::vector<Actor<KeyPrivate>>& actors,
                               const std::vector<KeyPrivate>&        consensus_keys,
                               const std::vector<Vrf::KeyPair>&      vrf_keys) {
        std::error_code error;
        if (std::filesystem::exists(directory, error) || !std::filesystem::create_directories(directory, error)) {
            std::fprintf(stderr, "[shadow-bundle] keys directory must be new: %s\n", directory.string().c_str());
            return false;
        }
        std::filesystem::permissions(directory,
                                     std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace,
                                     error);
        if (error) {
            return false;
        }
        boost::json::array participants;
        for (std::size_t index = 0; index < start.participants.size(); ++index) {
            const auto  name   = "participant-" + std::to_string(index);
            const auto& record = start.participants[index];
            if (!write_private(directory / (name + "-actor.msgpack"), MessagePack::serialize(actors[index]))
                || !write_private(directory / (name + "-consensus.msgpack"),
                                  MessagePack::serialize(consensus_keys[index]))
                || !write_private(directory / (name + "-vrf.msgpack"), MessagePack::serialize(vrf_keys[index].seed))) {
                return false;
            }
            participants.push_back(boost::json::object {
                { "index", index },
                { "node_identifier", record.node_identifier },
                { "validator_id", record.validator_id },
                { "actor_id", record.actor_id.to_string() },
                { "weight", record.weight },
            });
        }
        const boost::json::object description {
            { "network_id", start.network_id.to_string() },
            { "activation_dag_section", start.activation_dag_section },
            { "start_document_hash", hash_start_document(start) },
            { "participants", participants },
        };
        return write_private(directory / "participants.json", boost::json::serialize(description) + "\n");
    }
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
        const auto login_hash = role == "seed"     ? stand_seed_login_hash()
                                : role == "joiner" ? Utils::calculate_hash(std::filesystem::current_path().string()
                                                                           + ":joiner")
                                                   : std::string(role);
        const auto login      = node->login(login_hash);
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
            "%s --continue <node-home> <previous-start.msgpack> <final-state.msgpack> <output.msgpack> "
            "<actor-id>... | %s <seed-home> <node-home-0> ... <node-home-n> (%zu to %zu validators)\n",
            argv[0],
            argv[0],
            argv[0],
            argv[0],
            MinimumCommitteeSize,
            MaximumCommitteeSize);
        return 64;
    }

    std::vector<std::filesystem::path> homes;
    homes.reserve(node_count);
    std::vector<std::string> node_identifiers;
    node_identifiers.reserve(node_count);
    std::set<std::string> unique_identifiers;
    for (std::size_t index = 0; index < node_count; ++index) {
        const auto home       = std::filesystem::absolute(argv[index + 2]).lexically_normal();
        const auto identifier = read_node_identifier(home);
        if (!identifier.has_value()) {
            std::fprintf(stderr, "[shadow-bundle] %s\n", identifier.error().c_str());
            return 65;
        }
        if (!unique_identifiers.insert(identifier.value()).second) {
            std::fprintf(stderr, "[shadow-bundle] duplicate node identifier\n");
            return 65;
        }
        const auto consensus_directory = home / "consensus";
        if (std::filesystem::exists(consensus_directory) && !std::filesystem::is_empty(consensus_directory)) {
            std::fprintf(stderr,
                         "[shadow-bundle] consensus directory is not empty: %s\n",
                         consensus_directory.string().c_str());
            return 73;
        }
        homes.push_back(home);
        node_identifiers.push_back(identifier.value());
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
    if (mining_test) {
        // Explicit fixtures: 32 ExC, or 1,000 ExC across the long test. Neither is a production schedule.
        const MiningEmissionSegment segment = long_test_flag == nullptr
                                                  ? MiningEmissionSegment { 32, NativeCoinUnits }
                                                  : MiningEmissionSegment { 100'000, NativeCoinUnits / 100 };
        // Policy epochs are periods of block time; the schedule starts with the current one.
        start.mining_policy = MiningEmissionPolicy { now_ms / DefaultMiningEpochMs, { segment } };
    }

    std::vector<Actor<KeyPrivate>> actors(node_count);
    std::vector<KeyPrivate>        consensus_keys(node_count);
    std::vector<Vrf::KeyPair>      vrf_keys(node_count);
    for (std::size_t index = 0; index < node_count; ++index) {
        actors[index].create(ActorType::Service);
        consensus_keys[index].generate_random();
        vrf_keys[index] = Vrf::generate_key();
        auto record     = make_validator_record(network_id,
                                            actors[index],
                                            consensus_keys[index],
                                            vrf_keys[index].public_key,
                                            node_identifiers[index]);
        if (!record.has_value()) {
            std::fprintf(stderr, "[shadow-bundle] participant record creation failed\n");
            return 3;
        }
        record.value().weight = weights[index] * StandWeightUnits;
        start.participants.push_back(std::move(record.value()));
    }
    if (!start_validator_sets(start).has_value()) {
        std::fprintf(stderr, "[shadow-bundle] the start document is invalid\n");
        return 3;
    }

    if (const char* keys_directory = std::getenv("EXC_SHADOW_KEYS_DIR");
        keys_directory != nullptr
        && !save_participant_keys(std::filesystem::absolute(keys_directory).lexically_normal(),
                                  start,
                                  actors,
                                  consensus_keys,
                                  vrf_keys)) {
        std::fprintf(stderr, "[shadow-bundle] participant keys were not saved\n");
        return 3;
    }

    bool written = true;
    for (std::size_t index = 0; index < node_count; ++index) {
        const auto directory = homes[index] / "consensus";
        written              = ShadowConsensus::write_start_document(directory, start).has_value()
                  && ShadowConsensus::write_identity(directory,
                                                     IdentityDocument {
                                                         .validator_id = start.participants[index].validator_id,
                                                         .key          = consensus_keys[index],
                                                         .vrf_seed     = vrf_keys[index].seed,
                                                     })
                         .has_value()
                  && written;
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

    std::printf("[shadow-bundle] verified %zu-node bundle network=%s activation_section=%llu start=%s\n",
                node_count,
                network_id.to_string().c_str(),
                static_cast<unsigned long long>(start.activation_dag_section),
                hash_start_document(start).c_str());
    return 0;
}
