#include "packing/packing.h"

#include "blake2/blake2.h"
#include "blake3.h"
#include "configuration.h"
#include "randomx.h"
#include "virtual_machine.hpp"

#include <algorithm>
#include <atomic>
#include <cfenv>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

namespace ExtraChain::Packing {
    namespace {
        static_assert(LaneBytes == RANDOMX_SCRATCHPAD_L3);
        static_assert(LaneBytes % BlockBytes == 0 && BlockBytes % LineBytes == 0);

        // One key for the whole network: a node prepares the RandomX cache and dataset one time. The
        // address and the data go into the program seeds, not into the key.
        constexpr std::string_view RandomXKey       = "ExtraChain storage packing v1";
        constexpr const char*      SeedContext      = "ExtraChain storage packing v1 entropy seeds";
        constexpr const char*      ChallengeContext = "ExtraChain storage packing v1 challenge";

        using Clock = std::chrono::steady_clock;

        double seconds_since(Clock::time_point start) {
            return std::chrono::duration<double>(Clock::now() - start).count();
        }

        void absorb_u64(blake3_hasher& hasher, std::uint64_t value) {
            std::array<std::uint8_t, 8> bytes;
            for (std::size_t index = 0; index < bytes.size(); ++index)
                bytes[index] = static_cast<std::uint8_t>(value >> (8 * index));
            blake3_hasher_update(&hasher, bytes.data(), bytes.size());
        }

        void absorb_bytes(blake3_hasher& hasher, std::span<const std::uint8_t> bytes) {
            absorb_u64(hasher, bytes.size());
            blake3_hasher_update(&hasher, bytes.data(), bytes.size());
        }

        void absorb_text(blake3_hasher& hasher, std::string_view text) {
            absorb_bytes(hasher, { reinterpret_cast<const std::uint8_t*>(text.data()), text.size() });
        }

        struct VmDeleter {
            void operator()(randomx_vm* vm) const {
                randomx_destroy_vm(vm);
            }
        };
        using Vm = std::unique_ptr<randomx_vm, VmDeleter>;

        // The floating point state is per thread, and RandomX programs change the rounding mode.
        class FloatStateGuard {
        public:
            FloatStateGuard() {
                std::fegetenv(&state_);
            }
            ~FloatStateGuard() {
                std::fesetenv(&state_);
            }

        private:
            std::fenv_t state_;
        };

        std::uint64_t chunk_bytes(std::uint64_t bytes, std::uint64_t index) {
            const auto count = Utils::Blake3Tree::chunk_count(bytes);
            return index + 1 < count ? BlockBytes : bytes - (count - 1) * BlockBytes;
        }

        template <class Work>
        std::expected<void, std::string> run_parallel(std::size_t jobs, std::uint32_t threads, Work work) {
            std::atomic<std::size_t> next { 0 };
            std::mutex               mutex;
            std::string              failure;
            const auto               body = [&] {
                for (auto job = next++; job < jobs; job = next++) {
                    auto result = work(job);
                    if (!result.has_value()) {
                        std::lock_guard lock(mutex);
                        if (failure.empty())
                            failure = result.error();
                        next = jobs;
                    }
                }
            };
            std::vector<std::thread> pool;
            const auto               count = std::max<std::size_t>(1, std::min<std::size_t>(threads, jobs));
            for (std::size_t index = 1; index < count; ++index)
                pool.emplace_back(body);
            body();
            for (auto& thread : pool)
                thread.join();
            if (!failure.empty())
                return std::unexpected(failure);
            return {};
        }
    } // namespace

    struct Engine::State {
        randomx_flags    flags   = RANDOMX_FLAG_DEFAULT;
        randomx_cache*   cache   = nullptr;
        randomx_dataset* dataset = nullptr;

        ~State() {
            if (dataset != nullptr)
                randomx_release_dataset(dataset);
            if (cache != nullptr)
                randomx_release_cache(cache);
        }
    };

    Engine::Engine(const EngineOptions& options)
        : options_(options)
        , state_(std::make_unique<State>()) {
    }

    Engine::~Engine() = default;

    bool Engine::jit() const {
        return (state_->flags & RANDOMX_FLAG_JIT) != 0;
    }

    std::expected<std::unique_ptr<Engine>, std::string> Engine::create(const EngineOptions& options) {
        std::unique_ptr<Engine> engine(new Engine(options));
        auto                    flags = randomx_get_flags();
        if (!options.jit)
            flags = static_cast<randomx_flags>(flags & ~RANDOMX_FLAG_JIT);
#if defined(__ANDROID__)
        if (options.jit)
            flags |= RANDOMX_FLAG_SECURE;
#endif
        auto& state = *engine->state_;
        state.cache = randomx_alloc_cache(flags);
        if (state.cache == nullptr)
            return std::unexpected("RandomX cannot allocate its cache");
        auto start = Clock::now();
        randomx_init_cache(state.cache, RandomXKey.data(), RandomXKey.size());
        engine->cache_seconds_ = seconds_since(start);

        if (options.mode == Mode::Fast) {
            state.dataset = randomx_alloc_dataset(flags);
            if (state.dataset == nullptr)
                return std::unexpected("RandomX cannot allocate its dataset");
            const auto items = randomx_dataset_item_count();
            const auto parts = std::max<std::uint32_t>(1, options.init_threads);
            start            = Clock::now();
            std::vector<std::thread> pool;
            for (std::uint32_t part = 0; part < parts; ++part) {
                const auto first = items * part / parts;
                const auto last  = items * (part + 1) / parts;
                pool.emplace_back([&state, first, last] {
                    randomx_init_dataset(state.dataset, state.cache, first, last - first);
                });
            }
            for (auto& thread : pool)
                thread.join();
            engine->dataset_seconds_ = seconds_since(start);
            flags |= RANDOMX_FLAG_FULL_MEM;
        }
        state.flags = flags;
        return engine;
    }

    std::expected<Bytes, std::string> Engine::entropy(const Parameters& parameters,
                                                      std::string_view  address,
                                                      std::string_view  root,
                                                      std::uint64_t     unit,
                                                      EntropyStats*     stats) const {
        if (parameters.lanes == 0 || parameters.programs == 0)
            return std::unexpected("packing needs at least one lane and one program");

        // RandomX reads seeds with aligned 128-bit loads.
        struct alignas(16) Seed {
            std::uint64_t words[8];
        };
        std::vector<Seed> seeds(parameters.lanes + 1);
        blake3_hasher     hasher;
        blake3_hasher_init_derive_key(&hasher, SeedContext);
        absorb_u64(hasher, parameters.lanes);
        absorb_u64(hasher, parameters.programs);
        absorb_text(hasher, address);
        absorb_text(hasher, root);
        absorb_u64(hasher, unit);
        blake3_hasher_finalize(&hasher,
                               reinterpret_cast<std::uint8_t*>(seeds.data()),
                               seeds.size() * sizeof(Seed));

        std::vector<Vm> vms;
        vms.reserve(parameters.lanes);
        for (std::uint32_t lane = 0; lane < parameters.lanes; ++lane) {
            vms.emplace_back(randomx_create_vm(state_->flags, state_->cache, state_->dataset));
            if (vms.back() == nullptr)
                return std::unexpected("RandomX cannot create a virtual machine");
        }

        Bytes initial;
        {
            FloatStateGuard guard;
            for (std::uint32_t lane = 0; lane < parameters.lanes; ++lane)
                vms[lane]->initScratchpad(seeds[lane].words);
            if (stats != nullptr) {
                initial.resize(parameters.unit_bytes());
                for (std::uint32_t lane = 0; lane < parameters.lanes; ++lane)
                    std::memcpy(initial.data() + lane * LaneBytes, vms[lane]->getScratchpad(), LaneBytes);
            }
            // As in randomx_calculate_hash: each program seed is the hash of the registers after the
            // previous program, so the chain cannot start in the middle without the full state.
            alignas(16) Seed seed = seeds.back();
            vms.front()->resetRoundingMode();
            for (std::uint32_t program = 0; program < parameters.programs; ++program) {
                auto& vm = vms[program % parameters.lanes];
                vm->run(seed.words);
                blake2b(seed.words,
                        sizeof(seed.words),
                        vm->getRegisterFile(),
                        sizeof(randomx::RegisterFile),
                        nullptr,
                        0);
            }
        }

        Bytes result(parameters.unit_bytes());
        for (std::uint32_t lane = 0; lane < parameters.lanes; ++lane)
            std::memcpy(result.data() + lane * LaneBytes, vms[lane]->getScratchpad(), LaneBytes);
        if (stats != nullptr) {
            stats->lines           = result.size() / LineBytes;
            stats->unchanged_lines = 0;
            for (std::size_t offset = 0; offset < result.size(); offset += LineBytes)
                stats->unchanged_lines +=
                    std::memcmp(result.data() + offset, initial.data() + offset, LineBytes) == 0;
        }
        return result;
    }

    std::string hex(std::span<const std::uint8_t> bytes) {
        static constexpr char Digits[] = "0123456789abcdef";
        std::string           result;
        result.reserve(bytes.size() * 2);
        for (const auto byte : bytes) {
            result.push_back(Digits[byte >> 4]);
            result.push_back(Digits[byte & 15]);
        }
        return result;
    }

    Hash blake3(std::span<const std::uint8_t> bytes) {
        blake3_hasher hasher;
        blake3_hasher_init(&hasher);
        blake3_hasher_update(&hasher, bytes.data(), bytes.size());
        Hash result;
        blake3_hasher_finalize(&hasher, result.data(), result.size());
        return result;
    }

    void xor_into(std::span<std::uint8_t> data, std::span<const std::uint8_t> entropy) {
        const auto size = std::min(data.size(), entropy.size());
        for (std::size_t index = 0; index < size; ++index)
            data[index] ^= entropy[index];
    }

    std::expected<void, std::string> transform(const Engine&           engine,
                                               const Parameters&       parameters,
                                               std::string_view        address,
                                               std::string_view        root,
                                               std::span<std::uint8_t> data,
                                               std::uint32_t           threads) {
        const auto unit_bytes = parameters.unit_bytes();
        const auto units      = (data.size() + unit_bytes - 1) / unit_bytes;
        return run_parallel(units, threads, [&](std::size_t unit) -> std::expected<void, std::string> {
            auto entropy = engine.entropy(parameters, address, root, unit);
            if (!entropy.has_value())
                return std::unexpected(entropy.error());
            xor_into(data.subspan(unit * unit_bytes), entropy.value());
            return {};
        });
    }

    Commitment commit(std::span<const std::uint8_t> raw) {
        Commitment result;
        result.bytes                     = raw.size();
        result.root                      = hex(blake3(raw));
        const auto                 count = Utils::Blake3Tree::chunk_count(raw.size());
        std::vector<ChainingValue> values;
        values.reserve(count);
        const std::string_view text(reinterpret_cast<const char*>(raw.data()), raw.size());
        for (std::uint64_t index = 0; index < count; ++index)
            values.push_back(Utils::Blake3Tree::chunk_value(text.substr(index * BlockBytes, BlockBytes), index));
        result.levels = Utils::Blake3Tree::full_levels(values);
        return result;
    }

    std::vector<std::uint64_t> challenge(std::span<const std::uint8_t> random,
                                         std::string_view              address,
                                         std::string_view              root,
                                         std::uint64_t                 bytes,
                                         std::uint32_t                 count) {
        blake3_hasher hasher;
        blake3_hasher_init_derive_key(&hasher, ChallengeContext);
        absorb_bytes(hasher, random);
        absorb_text(hasher, address);
        absorb_text(hasher, root);
        absorb_u64(hasher, bytes);
        std::vector<std::uint8_t> stream(std::size_t(count) * 8);
        blake3_hasher_finalize(&hasher, stream.data(), stream.size());
        const auto                 chunks = Utils::Blake3Tree::chunk_count(bytes);
        std::vector<std::uint64_t> result;
        result.reserve(count);
        for (std::uint32_t item = 0; item < count; ++item) {
            std::uint64_t value = 0;
            for (std::size_t index = 0; index < 8; ++index)
                value |= std::uint64_t(stream[item * 8 + index]) << (8 * index);
            result.push_back(value % chunks);
        }
        return result;
    }

    std::expected<Proof, std::string> prove(const Commitment&              commitment,
                                            std::span<const std::uint64_t> indices,
                                            const BlockReader&             read_packed) {
        const auto count  = Utils::Blake3Tree::chunk_count(commitment.bytes);
        const auto reader = [&](std::uint32_t level, std::uint64_t block) -> std::optional<ChainingValue> {
            if (level >= commitment.levels.size() || block >= commitment.levels[level].size())
                return std::nullopt;
            return commitment.levels[level][block];
        };
        Proof proof;
        for (const auto index : indices) {
            auto packed = read_packed(index);
            if (!packed.has_value())
                return std::unexpected(packed.error());
            if (packed.value().size() != chunk_bytes(commitment.bytes, index))
                return std::unexpected("the stored block " + std::to_string(index) + " has a wrong size");
            Answer answer;
            answer.index  = index;
            answer.packed = std::move(packed.value());
            if (count > 1) {
                auto path = Utils::Blake3Tree::chunk_path(count, index, reader);
                if (!path.has_value())
                    return std::unexpected("no BLAKE3 path for block " + std::to_string(index));
                answer.path = std::move(path.value());
            }
            proof.answers.push_back(std::move(answer));
        }
        return proof;
    }

    std::expected<void, std::string> verify(const Engine&                 engine,
                                            const Parameters&             parameters,
                                            std::string_view              address,
                                            std::string_view              root,
                                            std::uint64_t                 bytes,
                                            std::span<const std::uint8_t> random,
                                            std::uint32_t                 count,
                                            const Proof&                  proof,
                                            std::uint32_t                 threads) {
        const auto expected = challenge(random, address, root, bytes, count);
        if (proof.answers.size() != expected.size())
            return std::unexpected("the proof has " + std::to_string(proof.answers.size()) + " answers, not "
                                   + std::to_string(expected.size()));
        std::map<std::uint64_t, Bytes> entropy;
        for (std::size_t item = 0; item < expected.size(); ++item) {
            if (proof.answers[item].index != expected[item])
                return std::unexpected("answer " + std::to_string(item) + " is not for the challenged block");
            entropy.try_emplace(expected[item] / parameters.unit_blocks());
        }
        std::vector<std::map<std::uint64_t, Bytes>::iterator> units;
        for (auto it = entropy.begin(); it != entropy.end(); ++it)
            units.push_back(it);
        auto made = run_parallel(units.size(), threads, [&](std::size_t job) -> std::expected<void, std::string> {
            auto value = engine.entropy(parameters, address, root, units[job]->first);
            if (!value.has_value())
                return std::unexpected(value.error());
            units[job]->second = std::move(value.value());
            return {};
        });
        if (!made.has_value())
            return made;
        for (const auto& answer : proof.answers) {
            if (answer.packed.size() != chunk_bytes(bytes, answer.index))
                return std::unexpected("block " + std::to_string(answer.index) + " has a wrong size");
            const auto& unit   = entropy.at(answer.index / parameters.unit_blocks());
            const auto  offset = (answer.index % parameters.unit_blocks()) * BlockBytes;
            auto        raw    = answer.packed;
            xor_into(raw, std::span(unit).subspan(offset, raw.size()));
            const std::string_view text(reinterpret_cast<const char*>(raw.data()), raw.size());
            if (!Utils::Blake3Tree::verify_chunk(text, answer.index, bytes, answer.path, root))
                return std::unexpected("block " + std::to_string(answer.index) + " does not reach the root");
        }
        return {};
    }
} // namespace ExtraChain::Packing
