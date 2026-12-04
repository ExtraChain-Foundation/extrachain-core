#pragma once

#include "utils/blake3_tree.h"

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Storage packing as in Arweave: a participant stores raw ^ entropy, and the entropy follows from its
// address, the dataset root, and the unit index. The entropy of one unit is the set of RandomX
// scratchpads after one sequential chain of RandomX programs that visits the lanes in turn. Its state
// is the full unit, so a shorter stored value does not let a node make the copy again faster than the
// chain.
namespace ExtraChain::Packing {
    inline constexpr std::size_t BlockBytes = Utils::Blake3Tree::ChunkBytes;
    inline constexpr std::size_t LaneBytes  = 2 * 1024 * 1024;
    inline constexpr std::size_t LineBytes  = 64;

    using Bytes         = std::vector<std::uint8_t>;
    using Hash          = std::array<std::uint8_t, 32>;
    using ChainingValue = Utils::Blake3Tree::ChainingValue;

    struct Parameters {
        std::uint32_t lanes    = 1;
        std::uint32_t programs = 256;

        std::size_t unit_bytes() const {
            return std::size_t(lanes) * LaneBytes;
        }
        std::uint64_t unit_blocks() const {
            return unit_bytes() / BlockBytes;
        }
    };

    enum class Mode {
        Fast,
        Light
    };

    struct EngineOptions {
        Mode          mode         = Mode::Light;
        bool          jit          = true;
        std::uint32_t init_threads = 1;
    };

    struct EntropyStats {
        std::uint64_t lines           = 0;
        std::uint64_t unchanged_lines = 0;
    };

    // Owns the RandomX cache and, in the fast mode, the dataset. The key is fixed for the network, so a
    // node prepares it one time. entropy() can run on many threads at the same time.
    class Engine {
    public:
        static std::expected<std::unique_ptr<Engine>, std::string> create(const EngineOptions& options);
        ~Engine();

        Engine(const Engine&)            = delete;
        Engine& operator=(const Engine&) = delete;

        std::expected<Bytes, std::string> entropy(const Parameters& parameters,
                                                  std::string_view  address,
                                                  std::string_view  root,
                                                  std::uint64_t     unit,
                                                  EntropyStats*     stats = nullptr) const;

        const EngineOptions& options() const {
            return options_;
        }
        bool   jit() const;
        double cache_seconds() const {
            return cache_seconds_;
        }
        double dataset_seconds() const {
            return dataset_seconds_;
        }

    private:
        struct State;
        explicit Engine(const EngineOptions& options);

        EngineOptions          options_;
        std::unique_ptr<State> state_;
        double                 cache_seconds_   = 0;
        double                 dataset_seconds_ = 0;
    };

    std::string hex(std::span<const std::uint8_t> bytes);
    Hash        blake3(std::span<const std::uint8_t> bytes);

    void xor_into(std::span<std::uint8_t> data, std::span<const std::uint8_t> entropy);

    // Packs or unpacks all units of a dataset in place; both are the same operation.
    std::expected<void, std::string> transform(const Engine&           engine,
                                               const Parameters&       parameters,
                                               std::string_view        address,
                                               std::string_view        root,
                                               std::span<std::uint8_t> data,
                                               std::uint32_t           threads);

    // What a node keeps about the raw data to answer checks: the DFS root and the full levels of the
    // BLAKE3 tree (32 bytes for each 1 KiB, about 3%).
    struct Commitment {
        std::uint64_t                           bytes = 0;
        std::string                             root;
        std::vector<std::vector<ChainingValue>> levels;
    };

    Commitment commit(std::span<const std::uint8_t> raw);

    std::vector<std::uint64_t> challenge(std::span<const std::uint8_t> random,
                                         std::string_view              address,
                                         std::string_view              root,
                                         std::uint64_t                 bytes,
                                         std::uint32_t                 count);

    struct Answer {
        std::uint64_t              index = 0;
        Bytes                      packed;
        std::vector<ChainingValue> path;
    };

    struct Proof {
        std::vector<Answer> answers;
    };

    using BlockReader = std::function<std::expected<Bytes, std::string>(std::uint64_t index)>;

    std::expected<Proof, std::string> prove(const Commitment&              commitment,
                                            std::span<const std::uint64_t> indices,
                                            const BlockReader&             read_packed);

    // A verifier makes the entropy of each unit in the proof again, unpacks the block, and checks its
    // BLAKE3 path to the DFS root. The packed block of another address fails here.
    std::expected<void, std::string> verify(const Engine&                 engine,
                                            const Parameters&             parameters,
                                            std::string_view              address,
                                            std::string_view              root,
                                            std::uint64_t                 bytes,
                                            std::span<const std::uint8_t> random,
                                            std::uint32_t                 count,
                                            const Proof&                  proof,
                                            std::uint32_t                 threads);
} // namespace ExtraChain::Packing
