/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/storage_packing.h"

#if defined(EXTRACHAIN_STORAGE_PACKING)

#include <array>
#include <cfenv>
#include <cstring>
#include <thread>
#include <vector>

#include "blake2/blake2.h"
#include "blake3.h"
#include "configuration.h"
#include "randomx.h"
#include "virtual_machine.hpp"

namespace ExtraChain::Consensus::Packing {
    namespace {
        static_assert(LaneBytes == RANDOMX_SCRATCHPAD_L3);
        // The units of all nodes must match: extrachain-3rdparty keeps the compact sizes of the network
        static_assert(RANDOMX_ARGON_MEMORY == 32768 && RANDOMX_DATASET_BASE_SIZE == 268435456,
                      "extrachain-3rdparty RandomX must have the 32 MiB cache and the 256 MiB dataset");
        static_assert(LaneBytes % BlockBytes == 0);

        // One key for all networks; the network and the participant go into the program seeds.
        constexpr std::string_view RandomXKey  = "ExtraChain storage packing v1";
        constexpr const char*      SeedContext = "ExtraChain storage packing v1 entropy seeds";

        void absorb_u64(blake3_hasher& hasher, std::uint64_t value) {
            std::array<std::uint8_t, 8> bytes;
            for (std::size_t index = 0; index < bytes.size(); ++index)
                bytes[index] = static_cast<std::uint8_t>(value >> (8 * index));
            blake3_hasher_update(&hasher, bytes.data(), bytes.size());
        }

        void absorb_text(blake3_hasher& hasher, std::string_view text) {
            absorb_u64(hasher, text.size());
            blake3_hasher_update(&hasher, text.data(), text.size());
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
    } // namespace

    bool available() noexcept {
        return true;
    }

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

    Engine::Engine()
        : state_(std::make_unique<State>()) {
    }

    Engine::~Engine() = default;

    std::expected<std::unique_ptr<Engine>, std::string> Engine::create(Mode mode, std::uint32_t init_threads) {
        std::unique_ptr<Engine> engine(new Engine());
        auto                    flags = randomx_get_flags();
#if defined(__ANDROID__)
        flags |= RANDOMX_FLAG_SECURE;
#endif
        auto& state = *engine->state_;
        state.cache = randomx_alloc_cache(flags);
        if (state.cache == nullptr)
            return std::unexpected("RandomX cannot allocate its cache");
        randomx_init_cache(state.cache, RandomXKey.data(), RandomXKey.size());
        if (mode == Mode::Fast) {
            state.dataset = randomx_alloc_dataset(flags);
            if (state.dataset == nullptr)
                return std::unexpected("RandomX cannot allocate its dataset");
            const auto               items = randomx_dataset_item_count();
            const auto               parts = std::max<std::uint32_t>(1, init_threads);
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
            flags |= RANDOMX_FLAG_FULL_MEM;
        }
        state.flags = flags;
        return engine;
    }

    std::expected<std::string, std::string> Engine::unit(std::uint32_t           lanes,
                                                         std::uint32_t           programs,
                                                         std::string_view        network,
                                                         std::string_view        participant,
                                                         std::uint64_t           index,
                                                         const std::atomic_bool* stop) const {
        if (lanes == 0 || programs == 0)
            return std::unexpected("packing needs at least one lane and one program");

        // RandomX reads seeds with aligned 128-bit loads.
        struct alignas(16) Seed {
            std::uint64_t words[8];
        };
        std::vector<Seed> seeds(std::size_t(lanes) + 1);
        blake3_hasher     hasher;
        blake3_hasher_init_derive_key(&hasher, SeedContext);
        absorb_u64(hasher, lanes);
        absorb_u64(hasher, programs);
        absorb_text(hasher, network);
        absorb_text(hasher, participant);
        absorb_u64(hasher, index);
        blake3_hasher_finalize(&hasher,
                               reinterpret_cast<std::uint8_t*>(seeds.data()),
                               seeds.size() * sizeof(Seed));

        std::vector<Vm> vms;
        vms.reserve(lanes);
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            vms.emplace_back(randomx_create_vm(state_->flags, state_->cache, state_->dataset));
            if (vms.back() == nullptr)
                return std::unexpected("RandomX cannot create a virtual machine");
        }
        {
            FloatStateGuard guard;
            for (std::uint32_t lane = 0; lane < lanes; ++lane)
                vms[lane]->initScratchpad(seeds[lane].words);
            // As in randomx_calculate_hash: each program seed is the hash of the registers after the
            // previous program, so the chain cannot start in the middle without the full state.
            alignas(16) Seed seed = seeds.back();
            vms.front()->resetRoundingMode();
            for (std::uint32_t program = 0; program < programs; ++program) {
                if (stop != nullptr && stop->load(std::memory_order_relaxed))
                    return std::unexpected("stopped");
                auto& vm = vms[program % lanes];
                vm->run(seed.words);
                blake2b(seed.words,
                        sizeof(seed.words),
                        vm->getRegisterFile(),
                        sizeof(randomx::RegisterFile),
                        nullptr,
                        0);
            }
        }
        std::string result(std::size_t(lanes) * LaneBytes, '\0');
        for (std::uint32_t lane = 0; lane < lanes; ++lane)
            std::memcpy(result.data() + std::size_t(lane) * LaneBytes, vms[lane]->getScratchpad(), LaneBytes);
        return result;
    }
} // namespace ExtraChain::Consensus::Packing

#else

// A build without RandomX, as the mobile applications are, neither packs nor checks units
namespace ExtraChain::Consensus::Packing {
    bool available() noexcept {
        return false;
    }

    struct Engine::State { };

    Engine::Engine()
        : state_(std::make_unique<State>()) {
    }

    Engine::~Engine() = default;

    std::expected<std::unique_ptr<Engine>, std::string> Engine::create(Mode, std::uint32_t) {
        return std::unexpected("storage packing is not in this build");
    }

    std::expected<std::string, std::string> Engine::unit(std::uint32_t,
                                                         std::uint32_t,
                                                         std::string_view,
                                                         std::string_view,
                                                         std::uint64_t,
                                                         const std::atomic_bool*) const {
        return std::unexpected("storage packing is not in this build");
    }
} // namespace ExtraChain::Consensus::Packing

#endif
