/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

// The node side of the storage checks (consensus/storage_checks.h): it packs the units of its stake
// account, answers challenges, checks other participants when the sortition selects it, and sends the
// results as StorageAttest requests.

#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <thread>

#if defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "consensus/consensus_service.h"
#include "consensus/storage_checks.h"
#include "consensus/storage_packing.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/message_body.h"
#include "network/network_service.h"
#include "network/responder.h"
#include "storage_check_schedule.h"
#include "storage_readiness.h"
#include "storage_request_schedule.h"
#include "utils/exc_utils.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr auto TickInterval = std::chrono::seconds(1);
        // A read of the mining state copies it, so the stake state is read less often than the tick.
        constexpr auto        StateInterval        = std::chrono::seconds(10);
        constexpr auto        DeclarationInterval  = std::chrono::minutes(5);
        constexpr std::size_t MaximumPendingChecks = 4096;
        constexpr std::size_t MaximumResults       = 4096;
        // The time of one unit until the node measured it (i9-13900KF: 6 s fast, 33 s light).
        constexpr std::uint64_t AssumedFastUnitMs  = 15'000;
        constexpr std::uint64_t AssumedLightUnitMs = 90'000;
        // The checks of a round take a minute of half an hour. Between them RandomX would hold 320 MB for nothing,
        // and the fast mode is ready again in 5-9 s
        constexpr auto EngineIdle = std::chrono::minutes(1);

        long long elapsed_ms(std::chrono::steady_clock::time_point from) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from)
                .count();
        }

        std::uint64_t now_ms() {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::system_clock::now().time_since_epoch())
                                                  .count());
        }

        // EXC_STORAGE_UNITS: the units to pack and declare. EXC_STORAGE_PACKING_MODE=light uses the RandomX
        // cache only.
        std::uint64_t configured_units() {
            const auto* value = std::getenv("EXC_STORAGE_UNITS");
            if (value == nullptr)
                return 0;
            const auto parsed = Utils::parse_number<std::uint64_t>(value);
            return parsed.has_value() ? std::min(parsed.value(), MaximumStorageUnits) : 0;
        }

        Packing::Mode configured_mode() {
            const auto* value = std::getenv("EXC_STORAGE_PACKING_MODE");
            return value != nullptr && std::string_view(value) == "light" ? Packing::Mode::Light
                                                                          : Packing::Mode::Fast;
        }

        // What makes a unit: the files of other values are not valid.
        struct PackingKey {
            std::string   network;
            std::string   participant;
            std::uint32_t lanes    = 0;
            std::uint32_t programs = 0;

            MSGPACK_DEFINE(network, participant, lanes, programs)
            bool operator==(const PackingKey&) const = default;
        };

        struct CheckResult {
            ActorId       participant;
            std::uint64_t round = 0;
            std::string   vrf_proof;
            bool          passed = false;
            // The first refusal while the state of a node that just started was not ready
            std::chrono::steady_clock::time_point unsent_since {};
        };
    } // namespace

    struct ConsensusService::StorageWork {
        std::filesystem::path directory;
        std::uint64_t         configured = configured_units();

        // Service side, under the service mutex.
        struct PendingCheck {
            ActorId                               participant;
            std::uint64_t                         round = 0;
            std::string                           vrf_proof;
            PackedTarget                          target;
            PackingKey                            key;
            std::chrono::steady_clock::time_point deadline;
            bool                                  answered = false;
        };
        std::uint64_t                                        checked_round = 0;
        std::chrono::steady_clock::time_point                next_state;
        std::map<std::string, PendingCheck>                  pending;
        StorageRequestSchedule                               declaration;
        bool                                                 unowned_logged = false;
        StorageRequestSchedule                               activity;
        StorageReadiness                                     readiness;
        std::optional<std::uint64_t>                         last_readiness_sent;

        // Shared with the worker, under `mutex`.
        std::mutex                        mutex;
        std::condition_variable           wake;
        std::deque<std::function<void()>> jobs;
        std::vector<CheckResult>          results;
        Packing::Mode                     mode = configured_mode();
        // The measured time of one unit; zero until the first one.
        std::uint64_t unit_ms = 0;
        // RandomX could not start (not in this build, or no memory): the node neither packs nor checks.
        bool                              unavailable = !Packing::available();
        std::optional<PackingKey>         packing_key;
        std::uint64_t                     packing_target = 0;
        std::uint64_t                     packed         = 0;
        bool                              packing        = false;
        bool                              stopping       = false;
        // Ends the unit in work: a check takes ten seconds, and the stop of a node waited for it
        std::atomic_bool                  stop_unit { false };
        std::unique_ptr<Packing::Engine>  engine;
        std::thread                       thread;

        explicit StorageWork(std::filesystem::path value)
            : directory(std::move(value)) {
        }

        ~StorageWork() {
            {
                std::lock_guard lock(mutex);
                stopping = true;
            }
            stop_unit.store(true, std::memory_order_relaxed);
            wake.notify_all();
            if (thread.joinable())
                thread.join();
        }

        // The thread starts with the first job: a node without stake has none. A check goes before the
        // packing: its result counts only in its round and the next one.
        void post(std::function<void()> job, bool first = false) {
            {
                std::lock_guard lock(mutex);
                if (first)
                    jobs.push_front(std::move(job));
                else
                    jobs.push_back(std::move(job));
                if (!thread.joinable())
                    thread = std::thread([this] {
                        run();
                    });
            }
            wake.notify_one();
        }

        bool stopped() {
            std::lock_guard lock(mutex);
            return stopping;
        }

        bool waiting_jobs() {
            std::lock_guard lock(mutex);
            return !jobs.empty();
        }

        bool can_pack() {
            std::lock_guard lock(mutex);
            return !unavailable;
        }

        void record_unit_time(long long elapsed) {
            const auto      value = static_cast<std::uint64_t>(std::max<long long>(elapsed, 1));
            std::lock_guard lock(mutex);
            unit_ms = unit_ms == 0 ? value : (3 * unit_ms + value) / 4;
        }

        // The checks that fit into the budget of one round.
        std::size_t check_budget(const StakeParameters& stake) {
            std::lock_guard lock(mutex);
            const auto      unit = unit_ms != 0                  ? unit_ms
                                   : mode == Packing::Mode::Fast ? AssumedFastUnitMs
                                                                 : AssumedLightUnitMs;
            return storage_check_budget(stake, unit);
        }

        void run() {
#if defined(__linux__)
            // A unit takes seconds of one core: votes and proposals go first
            setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
#endif
            while (true) {
                std::function<void()> job;
                {
                    std::unique_lock lock(mutex);
                    const auto       ready = [this] {
                        return stopping || !jobs.empty();
                    };
                    if (engine && !wake.wait_for(lock, EngineIdle, ready)) {
                        lock.unlock();
                        engine.reset();
                        eLog("[Storage] RandomX is released until the next check");
                        continue;
                    }
                    wake.wait(lock, ready);
                    if (stopping)
                        return;
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
                job();
            }
        }

        // Worker only. A node without the memory of the fast mode packs and checks in the light mode.
        Packing::Engine* prepare_engine() {
            if (engine)
                return engine.get();
            Packing::Mode selected;
            {
                std::lock_guard lock(mutex);
                if (unavailable)
                    return nullptr;
                selected = mode;
            }
            const auto cores   = std::thread::hardware_concurrency();
            const auto started = std::chrono::steady_clock::now();
            auto       created = Packing::Engine::create(selected, cores > 1 ? cores - 1 : 1);
            if (!created.has_value() && selected == Packing::Mode::Fast) {
                eWarning("[Storage] The fast mode is not available ({}): the light mode is used", created.error());
                selected = Packing::Mode::Light;
                created  = Packing::Engine::create(selected);
            }
            std::lock_guard lock(mutex);
            if (!created.has_value()) {
                // A check without the unit would fail an honest participant: the node does not check.
                unavailable = true;
                eWarning("[Storage] Packing and checks are not available: {}", created.error());
                return nullptr;
            }
            mode   = selected;
            engine = std::move(created.value());
            eLog("[Storage] RandomX is ready in the {} mode in {} ms",
                 mode == Packing::Mode::Fast ? "fast" : "light",
                 elapsed_ms(started));
            return engine.get();
        }

        std::filesystem::path unit_path(std::uint64_t index) const {
            return directory / fmt::format("unit-{}.bin", index);
        }

        // Worker only: makes the files match the key and the target, one unit at a time.
        void pack(const PackingKey& key, std::uint64_t target) {
            std::error_code error;
            std::filesystem::create_directories(directory, error);
            const auto manifest = directory / "units.msgpack";
            const auto stored   = [&]() -> std::optional<PackingKey> {
                std::ifstream     input(manifest, std::ios::binary);
                const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
                const auto        value = MessagePack::deserialize<PackingKey>(bytes);
                return value.has_value() ? std::optional(value.value()) : std::nullopt;
            }();
            const auto unit_bytes = std::uintmax_t(key.lanes) * Packing::LaneBytes;
            if (!stored.has_value() || stored.value() != key) {
                for (const auto& item : std::filesystem::directory_iterator(directory, error))
                    if (item.path().filename().string().starts_with("unit-"))
                        std::filesystem::remove(item.path(), error);
                std::ofstream output(manifest, std::ios::binary | std::ios::trunc);
                output << MessagePack::serialize(key);
            }
            std::uint64_t count = 0;
            while (std::filesystem::file_size(unit_path(count), error) == unit_bytes && !error)
                ++count;
            error.clear();
            for (auto index = target; std::filesystem::exists(unit_path(index), error); ++index)
                std::filesystem::remove(unit_path(index), error);
            count = std::min(count, target);
            set_packed(count);
            while (count < target && !stopped()) {
                auto* engine_ptr = prepare_engine();
                if (engine_ptr == nullptr)
                    break;
                const auto started = std::chrono::steady_clock::now();
                const auto unit =
                    engine_ptr->unit(key.lanes, key.programs, key.network, key.participant, count, &stop_unit);
                if (stopped())
                    return;
                if (!unit.has_value()) {
                    eWarning("[Storage] Unit {} was not packed: {}", count, unit.error());
                    break;
                }
                const auto    temporary = unit_path(count).string() + ".part";
                std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                output.write(unit.value().data(), static_cast<std::streamsize>(unit.value().size()));
                output.close();
                if (!output) {
                    eWarning("[Storage] Unit {} was not written", count);
                    break;
                }
                std::filesystem::rename(temporary, unit_path(count), error);
                if (error)
                    break;
                const auto elapsed = elapsed_ms(started);
                record_unit_time(elapsed);
                eLog("[Storage] Unit {} of {} is packed in {} ms", count + 1, target, elapsed);
                set_packed(++count);
                // Checks that came meanwhile go first; the packing goes on after them.
                if (count < target && waiting_jobs()) {
                    post([this, key, target] {
                        pack(key, target);
                    });
                    return;
                }
            }
            std::lock_guard lock(mutex);
            packing = false;
        }

        void set_packed(std::uint64_t count) {
            std::lock_guard lock(mutex);
            packed = count;
        }

        // Worker only: makes the unit again and compares the blocks of the answer. Without the unit there
        // is no result: a failure would count against an honest participant.
        void verify(const PendingCheck& check, std::vector<std::string> blocks) {
            auto* engine_ptr = prepare_engine();
            if (engine_ptr == nullptr)
                return;
            const auto started = std::chrono::steady_clock::now();
            const auto unit    = engine_ptr->unit(check.key.lanes,
                                               check.key.programs,
                                               check.key.network,
                                               check.key.participant,
                                               check.target.unit,
                                               &stop_unit);
            if (stopped())
                return;
            if (!unit.has_value()) {
                eWarning("[Storage] The check of {} in round {} has no result: {}",
                         check.participant.to_string(),
                         check.round,
                         unit.error());
                return;
            }
            record_unit_time(elapsed_ms(started));
            const auto expected = packed_blocks(unit.value(), check.target);
            const bool passed   = expected.has_value() && expected.value() == blocks;
            eLog("[Storage] The check of {} unit {} in round {} {} in {} ms",
                 check.participant.to_string(),
                 check.target.unit,
                 check.round,
                 passed ? "passed" : "failed",
                 elapsed_ms(started));
            add_result(check, passed);
        }

        void add_result(const PendingCheck& check, bool passed) {
            std::lock_guard lock(mutex);
            if (results.size() < MaximumResults)
                results.push_back(CheckResult { check.participant, check.round, check.vrf_proof, passed });
        }

        bool readable(const PackingKey& key, std::uint64_t units) {
            {
                std::lock_guard lock(mutex);
                if (units == 0 || !packing_key.has_value() || packing_key.value() != key || packed < units)
                    return false;
            }
            const auto unit_bytes = static_cast<std::uint64_t>(key.lanes) * Packing::LaneBytes;
            if (unit_bytes < Packing::BlockBytes)
                return false;
            const auto last_block = unit_bytes / Packing::BlockBytes - 1;
            return read_blocks(PackedTarget { 0, { last_block } }).has_value()
                   && (units == 1 || read_blocks(PackedTarget { units - 1, { last_block } }).has_value());
        }

        // Service side: reads the blocks of a challenge from the unit file.
        std::optional<std::vector<std::string>> read_blocks(const PackedTarget& target) {
            {
                std::lock_guard lock(mutex);
                if (target.unit >= packed)
                    return std::nullopt;
            }
            std::ifstream            input(unit_path(target.unit), std::ios::binary);
            std::vector<std::string> blocks;
            for (const auto block : target.blocks) {
                std::string bytes(Packing::BlockBytes, '\0');
                input.seekg(static_cast<std::streamoff>(block * Packing::BlockBytes));
                if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
                    return std::nullopt;
                blocks.push_back(std::move(bytes));
            }
            return blocks;
        }
    };

    void ConsensusService::start_storage_work() {
        storage_      = std::make_shared<StorageWork>(directory_ / "storage");
        storage_task_ = Core::DeadlineTask::create(node_.runtime_executor(), [this] {
            storage_tick();
        });
        storage_task_->schedule_after(TickInterval);
    }

    void ConsensusService::stop_storage_work() {
        if (storage_task_)
            storage_task_->stop();
        storage_task_.reset();
        storage_.reset();
    }

    std::optional<std::pair<ActorId, StakeEntry>> ConsensusService::own_stake(const MiningState& state) const {
        // The keys of the node, not of the epoch: a new participant declares and proves its storage
        // before an epoch has it as a participant.
        const auto& identity = consensus_->identity();
        if (!identity.has_value())
            return std::nullopt;
        const auto& actor = node_.account_controller()->system_actor();
        if (actor.empty())
            return std::nullopt;
        const auto entry = state.stakes.find(actor.id().to_string());
        if (entry == state.stakes.end() || entry->second.record.validator_id != identity.value().validator_id)
            return std::nullopt;
        return std::pair { actor.id(), entry->second };
    }

    std::expected<std::string, ConsensusError> ConsensusService::submit_stake_deposit(std::string amount) {
        // A node that cannot pack has weight only in the bootstrap epochs, and the ExC stay locked after them.
        // In those epochs a phone is a participant that sleeps: phones with more than 1/3 of the weight that
        // sleep at the same time stop the finality, and without final blocks no later set can leave them out.
        if (!Packing::available())
            return std::unexpected(ConsensusError::StoragePackingUnavailable);
        std::lock_guard lock(mutex_);
        const auto&     account = node_.account_controller()->system_actor();
        if (!consensus_ || account.empty())
            return std::unexpected(ConsensusError::NotReady);
        const auto work = mining_work_state();
        if (!work.has_value())
            return std::unexpected(work.error());
        if (!consensus_->identity().has_value()) {
            const auto adopted = consensus_->adopt_identity(ShadowConsensus::make_identity());
            if (!adopted.has_value())
                return std::unexpected(adopted.error());
        }
        const auto& identity = consensus_->identity().value();
        const auto  vrf      = Vrf::key_from_seed(identity.vrf_seed);
        if (!vrf.has_value())
            return std::unexpected(vrf.error());
        auto metadata = stake_deposit_metadata(work.value().network,
                                               account,
                                               identity.key,
                                               vrf.value().public_key,
                                               node_.node_identifier());
        if (!metadata.has_value())
            return std::unexpected(metadata.error());
        const TransactionIntentV2 intent { .network_id = work.value().network,
                                           .sender     = account.id(),
                                           .amount     = std::move(amount),
                                           .operation  = IntentOperation::StakeDeposit };
        // The rules of the state refuse a second record or a stake that is leaving before it is signed.
        auto       scratch = work.value();
        const auto valid   = apply_stake_deposit(scratch, IntentEnvelope { intent, metadata.value() }, now_ms());
        if (!valid.has_value())
            return std::unexpected(valid.error());
        return submit_local_intent(intent, std::move(metadata.value()), account);
    }

    std::expected<std::string, ConsensusError> ConsensusService::submit_stake_exit() {
        std::lock_guard lock(mutex_);
        const auto&     account = node_.account_controller()->system_actor();
        if (!consensus_ || account.empty())
            return std::unexpected(ConsensusError::NotReady);
        const auto work = mining_work_state();
        if (!work.has_value())
            return std::unexpected(work.error());
        const TransactionIntentV2 intent { .network_id = work.value().network,
                                           .sender     = account.id(),
                                           .receiver   = work.value().network,
                                           .amount     = "0",
                                           .operation  = IntentOperation::StakeExit };
        auto                      scratch = work.value();
        const auto                valid   = apply_stake_request(scratch, IntentEnvelope { intent, "" }, now_ms());
        if (!valid.has_value())
            return std::unexpected(valid.error());
        return submit_local_intent(intent, "", account);
    }

    std::optional<StakeStatus> ConsensusService::stake_status() const {
        const auto& account = node_.account_controller()->system_actor();
        const auto  state   = finalized_mining_state();
        if (account.empty() || !state.has_value())
            return std::nullopt;
        const auto entry = state.value().stakes.find(account.id().to_string());
        if (entry == state.value().stakes.end())
            return std::nullopt;
        std::uint64_t epoch = 0;
        {
            std::lock_guard lock(mutex_);
            if (!consensus_)
                return std::nullopt;
            // The final state gives the set after the next one (after_next_validators).
            epoch = consensus_->next_validators().epoch + 1;
        }
        return StakeStatus { .entry        = entry->second,
                             .coins        = active_stake_coins(state.value(), entry->second),
                             .proven_units = proven_storage_units(entry->second, state.value().stake),
                             .weight       = stake_weight(state.value(), entry->second, epoch, now_ms()),
                             .epoch        = epoch };
    }

    std::expected<std::string, ConsensusError> ConsensusService::submit_storage_request(IntentOperation operation,
                                                                                        std::string     metadata) {
        std::lock_guard lock(mutex_);
        const auto&     sender = node_.account_controller()->system_actor();
        const auto      work   = mining_work_state();
        if (!work.has_value())
            return std::unexpected(work.error());
        const auto nonce = next_local_nonce(sender.id());
        if (!nonce.has_value())
            return std::unexpected(nonce.error());
        const auto height = intent_height();
        if (height > UINT64_MAX - 64)
            return std::unexpected(ConsensusError::InvalidHeight);
        IntentEnvelope envelope { .intent   = TransactionIntentV2 { .network_id           = work.value().network,
                                                                    .sender               = sender.id(),
                                                                    .receiver             = work.value().network,
                                                                    .amount               = "0",
                                                                    .operation            = operation,
                                                                    .account_nonce        = nonce.value(),
                                                                    .valid_after_height   = height,
                                                                    .expires_after_height = height + 64 },
                                  .metadata = std::move(metadata) };
        const auto     intent = make_intent(std::move(envelope.intent), envelope.metadata, sender);
        if (!intent.has_value())
            return std::unexpected(intent.error());
        envelope.intent       = intent.value();
        auto       scratch    = work.value();
        const auto applicable = apply_stake_request(scratch, envelope, now_ms());
        if (!applicable.has_value())
            return std::unexpected(applicable.error());
        return accept_intent(envelope, true);
    }

    void ConsensusService::storage_tick() {
        std::lock_guard lock(mutex_);
        if (!storage_ || !consensus_)
            return;
        storage_task_->schedule_after(TickInterval);
        auto&      work   = *storage_;
        const auto steady = std::chrono::steady_clock::now();
        const auto periodic = steady >= work.next_state;
        const auto syncing  = catching_up();
        if (periodic)
            work.next_state = steady + StateInterval;
        if (periodic || work.activity.retry_due(steady, syncing) || work.declaration.retry_due(steady, syncing))
            plan_storage_work(steady, periodic, syncing);

        // A challenge without an answer in time fails.
        for (auto check = work.pending.begin(); check != work.pending.end();) {
            if (steady <= check->second.deadline) {
                ++check;
                continue;
            }
            if (!check->second.answered) {
                eLog("[Storage] The check of {} in round {} failed: no answer in time",
                     check->second.participant.to_string(),
                     check->second.round);
                work.add_result(check->second, false);
            }
            check = work.pending.erase(check);
        }

        std::vector<CheckResult> results;
        {
            std::lock_guard worker(work.mutex);
            results.swap(work.results);
        }
        std::vector<CheckResult> unsent;
        for (auto& result : results) {
            const PackedAttestation attestation { .participant = result.participant,
                                                  .round       = result.round,
                                                  .vrf_proof   = result.vrf_proof,
                                                  .passed      = result.passed };
            const auto              sent = submit_storage_request(IntentOperation::StorageAttest,
                                                     Utils::to_base64(MessagePack::serialize(attestation)));
            if (sent.has_value())
                continue;
            // A node that just started has no state for the request yet, and the own transfers of an account that
            // sends much fill its part of the pool: the result waits two minutes instead of being lost with a
            // warning
            if ((sent.error() == ConsensusError::DataUnavailable || sent.error() == ConsensusError::NotReady
                 || sent.error() == ConsensusError::PoolFull)
                && (result.unsent_since == std::chrono::steady_clock::time_point {}
                    || steady - result.unsent_since < std::chrono::minutes(2))) {
                if (result.unsent_since == std::chrono::steady_clock::time_point {})
                    result.unsent_since = steady;
                unsent.push_back(std::move(result));
                continue;
            }
            // This computer slept through the rounds that take the result, or it sent the same one before a crash
            if (sent.error() == ConsensusError::InvalidHeight || sent.error() == ConsensusError::InvalidIntent) {
                eLog("[Storage] The check of {} in round {} came too late or again: {}",
                     result.participant.to_string(),
                     result.round,
                     std::to_underlying(sent.error()));
                continue;
            }
            eWarning("[Storage] The check of {} in round {} was not sent: {}",
                     result.participant.to_string(),
                     result.round,
                     std::to_underlying(sent.error()));
        }
        if (!unsent.empty()) {
            std::lock_guard worker(work.mutex);
            work.results.insert(work.results.end(),
                                std::make_move_iterator(unsent.begin()),
                                std::make_move_iterator(unsent.end()));
        }
    }

    void ConsensusService::plan_storage_work(std::chrono::steady_clock::time_point steady,
                                             bool                                  periodic,
                                             bool                                  syncing) {
        auto&      work  = *storage_;
        const auto state = finalized_mining_state();
        if (!state.has_value()) {
            const auto unavailable = std::unexpected(ConsensusError::NotReady);
            if (work.activity.retry_due(steady, syncing))
                work.activity.record_attempt(steady, unavailable, syncing);
            if (work.declaration.retry_due(steady, syncing))
                work.declaration.record_attempt(steady, unavailable, syncing);
            return;
        }
        const auto own = own_stake(state.value());
        if (!own.has_value()) {
            work.activity.clear_retry();
            work.declaration.clear_retry();
            if (work.configured != 0 && !work.unowned_logged) {
                work.unowned_logged = true;
                const auto& account      = node_.account_controller()->system_actor();
                const auto  entry        = account.empty() ? state.value().stakes.end()
                                                           : state.value().stakes.find(account.id().to_string());
                eWarning("[Storage] {} units are configured, but nothing is packed: the system account {} {}",
                         work.configured,
                         account.empty() ? std::string("is not loaded") : account.id().to_string(),
                         entry == state.value().stakes.end() ? "has no stake"
                                                             : "has the stake of another validator identifier");
            }
            return;
        }
        const auto& stake          = state.value().stake;
        const auto& [actor, entry] = own.value();

        // A stake without a request for InactiveEpochs epochs has no weight: the node says each half epoch
        // that it is online. A node without RandomX sends it too.
        const auto half   = std::chrono::milliseconds(std::max<std::uint64_t>(stake.epoch_duration_ms / 2, 1));
        const auto active_due = entry.release_time == 0 && !entry.penalized
                                && now_ms() >= entry.active_time + static_cast<std::uint64_t>(half.count());
        if (!active_due)
            work.activity.clear_retry();
        else if (work.activity.ready(steady, half / 2, periodic, syncing)) {
            // It also says the highest consensus rules that this build knows; version 1 is the empty metadata
            const auto signal = RulesVersion > 1 ? std::to_string(RulesVersion) : std::string();
            const auto sent         = submit_storage_request(IntentOperation::StakeActive, signal);
            const auto was_deferred = work.activity.deferred();
            work.activity.record_attempt(steady, sent, syncing);
            if (sent.has_value() && was_deferred)
                eLog("[Stake] StakeActive was sent after a retry");
            else if (work.activity.deferred() && !was_deferred)
                eLog("[Stake] StakeActive was deferred: {}", std::to_underlying(sent.error()));
            else if (!sent.has_value() && !work.activity.deferred())
                eWarning("[Stake] StakeActive was not sent: {}", std::to_underlying(sent.error()));
        }

        // Packing and the declaration of the own units.
        const PackingKey key { state.value().network.to_string(),
                               actor.to_string(),
                               stake.packing_lanes,
                               stake.packing_programs };
        std::uint64_t    packed = 0;
        bool             repack = false;
        {
            std::lock_guard worker(work.mutex);
            packed = work.packed;
            if (periodic && !work.packing && !work.unavailable
                && (work.packing_key != key || work.packing_target != work.configured)) {
                work.packing        = true;
                work.packing_key    = key;
                work.packing_target = work.configured;
                repack              = true;
            }
        }
        if (repack)
            work.post([&work, key, target = work.configured] {
                work.pack(key, target);
            });
        if (packed != work.configured || entry.storage_units == work.configured)
            work.declaration.clear_retry();
        else if (work.declaration.ready(steady, DeclarationInterval, periodic, syncing)) {
            const auto sent = submit_storage_request(IntentOperation::StorageUnits, std::to_string(work.configured));
            const auto was_deferred = work.declaration.deferred();
            work.declaration.record_attempt(steady, sent, syncing);
            if (sent.has_value())
                eLog("[Storage] {} packed units are declared", work.configured);
            else if (work.declaration.deferred() && !was_deferred)
                eLog("[Storage] The declaration of {} units was deferred: {}",
                     work.configured,
                     std::to_underlying(sent.error()));
            else if (!work.declaration.deferred())
                eWarning("[Storage] The declaration of {} units was not sent: {}",
                         work.configured,
                         std::to_underlying(sent.error()));
        }

        if (!periodic)
            return;

        const auto time  = now_ms();
        const auto round = storage_round(stake, time);
        const auto epoch = consensus_->engine().validators().document().epoch;
        if (epoch > stake.bootstrap_epochs
            && (!work.last_readiness_sent.has_value() || round > work.last_readiness_sent.value())
            && active_stake_coins(state.value(), entry) != 0
            && storage_readiness_target(state.value(), entry, time) && work.readable(key, entry.storage_units)) {
            const auto connected =
                node_.network()->active_full_peers_with_capability(SHADOW_STORAGE_READY_CAPABILITY);
            Responder responder(node_.network());
            for (const auto& [other, participant] : state.value().stakes) {
                const auto& node = participant.record.node_identifier;
                if (other != actor.to_string() && std::ranges::binary_search(connected, node)
                    && active_stake_coins(state.value(), participant) != 0)
                    responder.add_identifier(node);
            }
            if (!responder.identifiers().empty()) {
                const PackedReadiness notice { state.value().network, actor, entry.storage_units, round };
                const auto            sent = node_.network()->send_message(notice,
                                                                MessageType::ConsensusStorageReady,
                                                                SendMode::Focused,
                                                                MessageStatus::NoStatus,
                                                                responder);
                if (!sent.empty()) {
                    work.last_readiness_sent = round;
                    eLog("[Storage] Sent readiness notice for {} in round {}", actor.to_string(), round);
                }
            }
        }

        // Checks of the other participants in a new round.
        if (round == work.checked_round || active_stake_coins(state.value(), entry) == 0)
            return;
        work.checked_round = round;
        if (!work.can_pack())
            return;
        const auto vrf = Vrf::key_from_seed(consensus_->identity().value().vrf_seed);
        if (!vrf.has_value())
            return;
        const auto limit = std::chrono::milliseconds(stake.check_answer_ms + stake.check_network_ms);
        std::vector<StorageCheckCandidate> candidates;
        // A participant this node attested in this round before a restart: it was checked again for 12 s, and
        // the second attestation was refused. The work state also has the attestations not final yet
        const auto  attested_state = mining_work_state();
        const auto& attested       = attested_state.has_value() ? attested_state.value() : state.value();
        std::size_t attested_here  = 0;
        for (const auto& [other, participant] : state.value().stakes) {
            if (other == actor.to_string() || participant.storage_units == 0
                || participant.record.node_identifier.empty()
                || active_stake_coins(state.value(), participant) == 0
                || work.pending.size() >= MaximumPendingChecks)
                continue;
            if (const auto known = attested.stakes.find(other); known != attested.stakes.end()) {
                const auto checks = known->second.storage_checks.find(round);
                if (checks != known->second.storage_checks.end()
                    && checks->second.checkers.contains(entry.record.validator_id)) {
                    ++attested_here;
                    continue;
                }
            }
            const auto participant_id = ActorId::create(other);
            if (!participant_id.has_value())
                continue;
            const auto proof =
                Vrf::prove(vrf.value(), storage_check_input(state.value().network, participant_id.value(), round));
            if (!proof.has_value())
                continue;
            const auto output = Vrf::proof_to_hash(proof.value());
            if (!output.has_value())
                continue;
            const auto seats = storage_checker_seats(state.value(), entry, output.value());
            if (seats == 0)
                continue;
            candidates.push_back(StorageCheckCandidate {
                .seats               = seats,
                .output              = output.value(),
                .participant         = participant_id.value(),
                .entry               = &participant,
                .proof               = proof.value(),
                .readiness_available = work.readiness.available(other, participant, round)
                                       && storage_readiness_target(state.value(), participant, time) });
        }
        if (attested_here != 0)
            eLog("[Storage] Round {}: {} participants are attested here already", round, attested_here);
        const auto budget = work.check_budget(stake);
        if (candidates.size() > budget) {
            eLog("[Storage] Round {}: {} of {} checks fit the budget", round, budget, candidates.size());
            const auto checks = limit_storage_checks(candidates,
                                                     state.value(),
                                                     budget,
                                                     epoch,
                                                     time,
                                                     round,
                                                     entry.record.validator_id,
                                                     StorageCheckPriority::Readiness,
                                                     actor.to_string());
            if (checks.promoted != 0)
                eLog("[Storage] Round {}: {} checks selected for weight recovery", round, checks.promoted);
            if (checks.spacing_blocked != 0 || checks.checker_blocked != 0)
                eLog("[Storage] Round {}: shared recovery blocked {} by spacing and {} by checker assignment",
                     round, checks.spacing_blocked, checks.checker_blocked);
            if (checks.readiness_probe.has_value()) {
                const auto& participant = checks.readiness_probe.value().to_string();
                work.readiness.used(participant, round);
                eLog("[Storage] Selected readiness probe for {} in round {}", participant, round);
            }
        }
        for (const auto& candidate : candidates) {
            PackedChallenge challenge {
                .request_id  = Utils::generate_random_hex(32),
                .participant = candidate.participant,
                .target      = packed_target(stake, candidate.output, candidate.entry->storage_units)
            };
            work.pending.emplace(challenge.request_id,
                                 StorageWork::PendingCheck { .participant = candidate.participant,
                                                             .round       = round,
                                                             .vrf_proof   = candidate.proof,
                                                             .target      = challenge.target,
                                                             .key         = PackingKey { key.network,
                                                                                 candidate.participant.to_string(),
                                                                                 key.lanes,
                                                                                 key.programs },
                                                             .deadline =
                                                                 std::chrono::steady_clock::now() + limit });
            send_to_peer(challenge,
                         MessageType::ConsensusStorageChallenge,
                         candidate.entry->record.node_identifier,
                         MessageStatus::Request);
        }
    }

    void ConsensusService::receive_storage_readiness(const PackedReadiness& notice,
                                                     const ActorId&         authenticated_origin,
                                                     std::string_view       peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!storage_ || !consensus_ || !finalized_mining_.has_value())
            return;
        const auto& state = finalized_mining_.value().state;
        if (consensus_->engine().validators().document().epoch <= state.stake.bootstrap_epochs)
            return;
        const auto time  = now_ms();
        const auto round = storage_round(state.stake, time);
        if (storage_->readiness.accept(state, notice, authenticated_origin, peer_identifier, time, round))
            eLog("[Storage] Accepted readiness notice for {} in round {} (notice round {})",
                 notice.participant.to_string(),
                 round,
                 notice.round);
    }

    void ConsensusService::receive_storage_challenge(const PackedChallenge& challenge,
                                                     const Responder&       responder) {
        std::lock_guard lock(mutex_);
        if (!storage_ || challenge.request_id.size() != 32 || challenge.target.blocks.size() > 64)
            return;
        const auto& actor = node_.account_controller()->system_actor();
        if (actor.empty() || challenge.participant != actor.id())
            return;
        auto blocks = storage_->read_blocks(challenge.target);
        if (!blocks.has_value())
            return;
        responder.send_response(PackedAnswer { .request_id = challenge.request_id,
                                               .blocks     = std::move(blocks.value()) },
                                MessageType::ConsensusStorageAnswer,
                                SendMode::Focused,
                                MessageStatus::Response);
    }

    void ConsensusService::receive_storage_answer(const PackedAnswer& answer) {
        std::lock_guard lock(mutex_);
        if (!storage_ || !consensus_)
            return;
        auto check = storage_->pending.find(answer.request_id);
        if (check == storage_->pending.end() || check->second.answered)
            return;
        check->second.answered = true;
        const bool on_time     = std::chrono::steady_clock::now() <= check->second.deadline;
        const bool complete    = answer.blocks.size() == check->second.target.blocks.size()
                              && std::ranges::all_of(answer.blocks, [](const auto& block) {
                                     return block.size() == Packing::BlockBytes;
                                 });
        // A late answer fails without the work to make the unit again.
        if (!on_time || !complete) {
            storage_->add_result(check->second, false);
            return;
        }
        storage_->post(
            [work = storage_.get(), pending = check->second, blocks = answer.blocks] {
                work->verify(pending, blocks);
            },
            true);
    }
} // namespace ExtraChain::Consensus
