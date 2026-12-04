#include "packing/packing.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace ExtraChain::Packing;

namespace {
    int failures = 0;

#define CHECK(condition)                                                                                          \
    do {                                                                                                          \
        if (!(condition)) {                                                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition);                    \
            ++failures;                                                                                           \
        }                                                                                                         \
    } while (false)

    constexpr std::string_view AddressA = "a7f3c0de11223344556677889900aabbccddeeff";
    constexpr std::string_view AddressB = "b7f3c0de11223344556677889900aabbccddeeff";
    constexpr Parameters       Small { .lanes = 2, .programs = 32 };
    constexpr std::string_view KNOWN_ENTROPY = "0fbb8ae1a0f05e1902abd48b647cfb5c9a19a639ef8fd921ff657e65c1ea447f";

    // The same bytes on each platform: a counter mix that needs no library.
    Bytes sample(std::size_t size, std::uint64_t salt) {
        Bytes         result(size);
        std::uint64_t state = 0x9E3779B97F4A7C15ULL ^ salt;
        for (auto& byte : result) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            byte = static_cast<std::uint8_t>(state);
        }
        return result;
    }

    Bytes random_value(std::uint8_t seed) {
        return Bytes(32, seed);
    }

    std::unique_ptr<Engine> make(Mode mode, bool jit) {
        auto engine = Engine::create({ .mode = mode, .jit = jit, .init_threads = 8 });
        if (!engine.has_value()) {
            std::fprintf(stderr, "engine: %s\n", engine.error().c_str());
            std::exit(2);
        }
        return std::move(engine.value());
    }

    Proof answer(const Commitment&             commitment,
                 std::span<const std::uint8_t> packed,
                 std::string_view              address,
                 std::span<const std::uint8_t> random,
                 std::uint32_t                 count) {
        const auto indices = challenge(random, address, commitment.root, commitment.bytes, count);
        auto proof = prove(commitment, indices, [&](std::uint64_t index) -> std::expected<Bytes, std::string> {
            const auto begin = index * BlockBytes;
            const auto end   = std::min<std::uint64_t>(begin + BlockBytes, packed.size());
            return Bytes(packed.begin() + begin, packed.begin() + end);
        });
        CHECK(proof.has_value());
        return proof.value_or(Proof {});
    }

    void entropy_rules(const Engine& engine) {
        const auto base = engine.entropy(Small, AddressA, "root", 0);
        CHECK(base.has_value());
        CHECK(base.value().size() == Small.unit_bytes());
        CHECK(engine.entropy(Small, AddressA, "root", 0).value() == base.value());
        CHECK(engine.entropy(Small, AddressB, "root", 0).value() != base.value());
        CHECK(engine.entropy(Small, AddressA, "other", 0).value() != base.value());
        CHECK(engine.entropy(Small, AddressA, "root", 1).value() != base.value());
        CHECK(engine.entropy({ .lanes = 2, .programs = 33 }, AddressA, "root", 0).value() != base.value());
        CHECK(!engine.entropy({ .lanes = 0, .programs = 1 }, AddressA, "root", 0).has_value());
        CHECK(!engine.entropy({ .lanes = 1, .programs = 0 }, AddressA, "root", 0).has_value());

        // Every lane must differ from the fast AES fill of its seed; else that part costs nothing.
        EntropyStats stats;
        CHECK(engine.entropy({ .lanes = 1, .programs = 256 }, AddressA, "root", 0, &stats).has_value());
        CHECK(stats.lines == LaneBytes / LineBytes);
        CHECK(stats.unchanged_lines == 0);
        EntropyStats few;
        CHECK(engine.entropy({ .lanes = 1, .programs = 1 }, AddressA, "root", 0, &few).has_value());
        CHECK(few.unchanged_lines > few.lines / 2);
    }

    void round_trip(const Engine& engine) {
        const auto raw    = sample(Small.unit_bytes() * 2 + 3 * BlockBytes + 333, 1);
        const auto root   = commit(raw).root;
        auto       packed = raw;
        CHECK(transform(engine, Small, AddressA, root, packed, 4).has_value());
        CHECK(packed != raw);
        const auto entropy = engine.entropy(Small, AddressA, root, 2).value();
        for (std::size_t index = 0; index < 3 * BlockBytes + 333; ++index)
            CHECK((packed[2 * Small.unit_bytes() + index] ^ entropy[index])
                  == raw[2 * Small.unit_bytes() + index]);
        auto unpacked = packed;
        CHECK(transform(engine, Small, AddressA, root, unpacked, 3).has_value());
        CHECK(unpacked == raw);
        auto other = raw;
        CHECK(transform(engine, Small, AddressB, root, other, 4).has_value());
        CHECK(other != packed);
    }

    void proofs(const Engine& engine) {
        const auto raw        = sample(Small.unit_bytes() * 3 + 777, 2);
        const auto commitment = commit(raw);
        auto       packed_a   = raw;
        auto       packed_b   = raw;
        CHECK(transform(engine, Small, AddressA, commitment.root, packed_a, 4).has_value());
        CHECK(transform(engine, Small, AddressB, commitment.root, packed_b, 4).has_value());
        const auto random = random_value(7);
        const auto proof  = answer(commitment, packed_a, AddressA, random, 16);
        CHECK(proof.answers.size() == 16);
        CHECK(verify(engine, Small, AddressA, commitment.root, raw.size(), random, 16, proof, 4).has_value());

        // The copy of A cannot answer for B, even for the same blocks.
        const auto for_b = answer(commitment, packed_a, AddressB, random, 16);
        CHECK(!verify(engine, Small, AddressB, commitment.root, raw.size(), random, 16, for_b, 4).has_value());
        const auto own_b = answer(commitment, packed_b, AddressB, random, 16);
        CHECK(verify(engine, Small, AddressB, commitment.root, raw.size(), random, 16, own_b, 4).has_value());

        // Raw data is not a packed copy.
        const auto raw_proof = answer(commitment, raw, AddressA, random, 16);
        CHECK(!verify(engine, Small, AddressA, commitment.root, raw.size(), random, 16, raw_proof, 4).has_value());

        // An answer for an earlier challenge does not answer a new one.
        CHECK(!verify(engine, Small, AddressA, commitment.root, raw.size(), random_value(8), 16, proof, 4)
                   .has_value());

        auto changed = proof;
        changed.answers[5].packed[100] ^= 1;
        CHECK(!verify(engine, Small, AddressA, commitment.root, raw.size(), random, 16, changed, 4).has_value());
        auto moved = proof;
        std::swap(moved.answers[0], moved.answers[1]);
        if (proof.answers[0].index != proof.answers[1].index)
            CHECK(!verify(engine, Small, AddressA, commitment.root, raw.size(), random, 16, moved, 4).has_value());
        auto short_proof = proof;
        short_proof.answers.pop_back();
        CHECK(
            !verify(engine, Small, AddressA, commitment.root, raw.size(), random, 16, short_proof, 4).has_value());
        auto bad_path = proof;
        bad_path.answers[3].path.front()[0] ^= 1;
        CHECK(!verify(engine, Small, AddressA, commitment.root, raw.size(), random, 16, bad_path, 4).has_value());
        CHECK(!verify(engine,
                      { .lanes = 2, .programs = 31 },
                      AddressA,
                      commitment.root,
                      raw.size(),
                      random,
                      16,
                      proof,
                      4)
                   .has_value());

        // The last block is shorter than 1 KiB; it must still be in the challenges and verify.
        const auto last = raw.size() / BlockBytes;
        Proof      tail;
        for (std::uint8_t seed = 0; seed < 255 && tail.answers.empty(); ++seed) {
            const auto value   = random_value(seed);
            const auto indices = challenge(value, AddressA, commitment.root, raw.size(), 64);
            if (std::find(indices.begin(), indices.end(), last) == indices.end())
                continue;
            tail = answer(commitment, packed_a, AddressA, value, 64);
            CHECK(verify(engine, Small, AddressA, commitment.root, raw.size(), value, 64, tail, 4).has_value());
        }
        CHECK(!tail.answers.empty());
    }

    void filler(const Engine& engine) {
        const Bytes zeros(Small.unit_bytes());
        const auto  commitment = commit(zeros);
        auto        packed     = zeros;
        CHECK(transform(engine, Small, AddressA, commitment.root, packed, 2).has_value());
        CHECK(packed == engine.entropy(Small, AddressA, commitment.root, 0).value());
        const auto random = random_value(9);
        const auto proof  = answer(commitment, packed, AddressA, random, 16);
        CHECK(verify(engine, Small, AddressA, commitment.root, zeros.size(), random, 16, proof, 2).has_value());
    }

    void tree_matches_library() {
        for (const std::uint64_t bytes : { 1ULL, 1024ULL, 1025ULL, 5000ULL, 65536ULL + 17ULL }) {
            const auto raw        = sample(bytes, bytes);
            const auto commitment = commit(raw);
            const auto proof      = prove(commitment,
                                     std::vector<std::uint64_t> { 0, (bytes - 1) / BlockBytes },
                                     [&](std::uint64_t index) -> std::expected<Bytes, std::string> {
                                         const auto begin = index * BlockBytes;
                                         const auto end   = std::min<std::uint64_t>(begin + BlockBytes, bytes);
                                         return Bytes(raw.begin() + begin, raw.begin() + end);
                                     });
            CHECK(proof.has_value());
            for (const auto& item : proof.value().answers) {
                const std::string_view text(reinterpret_cast<const char*>(item.packed.data()), item.packed.size());
                CHECK(Utils::Blake3Tree::verify_chunk(text, item.index, bytes, item.path, commitment.root));
            }
        }
    }

    // Values from the x86 build. Another platform must give the same values.
    void known_answers(const Engine& engine) {
        const auto entropy = engine.entropy(Small, AddressA, "known answer", 5);
        CHECK(entropy.has_value());
        const auto digest = hex(blake3(entropy.value()));
        std::printf("known entropy %s\n", digest.c_str());
        CHECK(digest == KNOWN_ENTROPY);
    }
} // namespace

int main(int argc, char** argv) {
    const bool fast = argc > 1 && std::strcmp(argv[1], "--fast") == 0;
    tree_matches_library();
    const auto light = make(Mode::Light, true);
    std::printf("light mode, jit %d\n", light->jit() ? 1 : 0);
    entropy_rules(*light);
    round_trip(*light);
    proofs(*light);
    filler(*light);
    known_answers(*light);

    const auto interpreted = make(Mode::Light, false);
    CHECK(!interpreted->jit());
    known_answers(*interpreted);
    CHECK(interpreted->entropy(Small, AddressB, "root", 3).value()
          == light->entropy(Small, AddressB, "root", 3).value());

    if (fast) {
        const auto full = make(Mode::Fast, true);
        known_answers(*full);
        CHECK(full->entropy({ .lanes = 3, .programs = 40 }, AddressA, "root", 9).value()
              == light->entropy({ .lanes = 3, .programs = 40 }, AddressA, "root", 9).value());
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d checks failed\n", failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
