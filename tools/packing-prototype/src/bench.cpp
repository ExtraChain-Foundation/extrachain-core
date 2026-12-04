#include "packing/packing.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace ExtraChain::Packing;

namespace {
    using Clock = std::chrono::steady_clock;

    double since(Clock::time_point start) {
        return std::chrono::duration<double>(Clock::now() - start).count();
    }

    constexpr double GiB = 1024.0 * 1024.0 * 1024.0;

    constexpr std::string_view AddressA = "a7f3c0de11223344556677889900aabbccddeeff";
    constexpr std::string_view AddressB = "b7f3c0de11223344556677889900aabbccddeeff";

    struct Options {
        std::map<std::string, std::string> values;

        std::string text(const std::string& name, const std::string& fallback) const {
            const auto it = values.find(name);
            return it == values.end() ? fallback : it->second;
        }
        std::uint64_t number(const std::string& name, std::uint64_t fallback) const {
            const auto it = values.find(name);
            return it == values.end() ? fallback : std::strtoull(it->second.c_str(), nullptr, 10);
        }
        double real(const std::string& name, double fallback) const {
            const auto it = values.find(name);
            return it == values.end() ? fallback : std::strtod(it->second.c_str(), nullptr);
        }
    };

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

    const char* arch() {
#if defined(__x86_64__)
        return "x86_64";
#elif defined(__aarch64__)
        return "aarch64";
#else
        return "other";
#endif
    }

    std::unique_ptr<Engine> engine_from(const Options& options) {
        EngineOptions engine_options;
        engine_options.mode = options.text("mode", "light") == "fast" ? Mode::Fast : Mode::Light;
        engine_options.jit  = options.number("jit", 1) != 0;
        engine_options.init_threads =
            static_cast<std::uint32_t>(options.number("init-threads", std::thread::hardware_concurrency()));
        auto engine = Engine::create(engine_options);
        if (!engine.has_value()) {
            std::fprintf(stderr, "engine: %s\n", engine.error().c_str());
            std::exit(2);
        }
        std::fprintf(stderr,
                     "# arch %s, mode %s, jit %d, cache %.3f s, dataset %.3f s\n",
                     arch(),
                     engine_options.mode == Mode::Fast ? "fast" : "light",
                     engine.value()->jit() ? 1 : 0,
                     engine.value()->cache_seconds(),
                     engine.value()->dataset_seconds());
        return std::move(engine.value());
    }

    Parameters parameters_from(const Options& options) {
        return { .lanes    = static_cast<std::uint32_t>(options.number("lanes", 1)),
                 .programs = static_cast<std::uint32_t>(options.number("programs", 256)) };
    }

    std::uint32_t threads_from(const Options& options) {
        return static_cast<std::uint32_t>(options.number("threads", std::thread::hardware_concurrency()));
    }

    template <class T>
    T must(std::expected<T, std::string> value, const char* what) {
        if (!value.has_value()) {
            std::fprintf(stderr, "%s: %s\n", what, value.error().c_str());
            std::exit(3);
        }
        return std::move(value.value());
    }

    void must(std::expected<void, std::string> value, const char* what) {
        if (!value.has_value()) {
            std::fprintf(stderr, "%s: %s\n", what, value.error().c_str());
            std::exit(3);
        }
    }

    Bytes serialize(const Proof& proof) {
        Bytes result;
        for (const auto& answer : proof.answers) {
            for (std::size_t index = 0; index < 8; ++index)
                result.push_back(static_cast<std::uint8_t>(answer.index >> (8 * index)));
            result.insert(result.end(), answer.packed.begin(), answer.packed.end());
            for (const auto& value : answer.path)
                result.insert(result.end(), value.begin(), value.end());
        }
        return result;
    }

    BlockReader memory_reader(std::span<const std::uint8_t> data) {
        return [data](std::uint64_t index) -> std::expected<Bytes, std::string> {
            const auto begin = index * BlockBytes;
            const auto end   = std::min<std::uint64_t>(begin + BlockBytes, data.size());
            return Bytes(data.begin() + begin, data.begin() + end);
        };
    }

    // Lines that must be equal on each platform. The engine line goes to stderr.
    int vectors(const Options& options) {
        const auto engine = engine_from(options);
        const struct {
            Parameters       parameters;
            std::string_view address;
            std::string_view root;
            std::uint64_t    unit;
        } cases[] = {
            { { 1, 1 }, AddressA, "root", 0 },   { { 1, 64 }, AddressA, "root", 0 },
            { { 2, 64 }, AddressA, "root", 1 },  { { 2, 64 }, AddressB, "root", 1 },
            { { 4, 256 }, AddressA, "root", 7 },
        };
        for (const auto& item : cases) {
            const auto entropy =
                must(engine->entropy(item.parameters, item.address, item.root, item.unit), "entropy");
            std::printf("entropy lanes=%u programs=%u address=%c unit=%llu %s\n",
                        item.parameters.lanes,
                        item.parameters.programs,
                        item.address.front(),
                        static_cast<unsigned long long>(item.unit),
                        hex(blake3(entropy)).c_str());
        }
        const Parameters parameters { .lanes = 2, .programs = 64 };
        const auto       raw        = sample(parameters.unit_bytes() * 2 + 5000, 11);
        const auto       commitment = commit(raw);
        auto             packed     = raw;
        must(transform(*engine, parameters, AddressA, commitment.root, packed, threads_from(options)), "pack");
        const Bytes random(32, 0x42);
        const auto  indices = challenge(random, AddressA, commitment.root, raw.size(), 16);
        const auto  proof   = must(prove(commitment, indices, memory_reader(packed)), "prove");
        must(verify(*engine,
                    parameters,
                    AddressA,
                    commitment.root,
                    raw.size(),
                    random,
                    16,
                    proof,
                    threads_from(options)),
             "verify");
        std::printf("root %s\n", commitment.root.c_str());
        std::printf("packed %s\n", hex(blake3(packed)).c_str());
        std::string list;
        for (const auto index : indices)
            list += (list.empty() ? "" : ",") + std::to_string(index);
        std::printf("challenge %s\n", list.c_str());
        std::printf("proof %s\n", hex(blake3(serialize(proof))).c_str());
        return 0;
    }

    int program_time(const Options& options) {
        const auto engine   = engine_from(options);
        const auto programs = static_cast<std::uint32_t>(options.number("programs", 2048));
        must(engine->entropy({ 1, 16 }, AddressA, "warm", 0), "warm");
        const auto start = Clock::now();
        must(engine->entropy({ 1, programs }, AddressA, "time", 0), "entropy");
        const auto seconds = since(start);
        std::printf("programs %u seconds %.4f per_program_ms %.4f per_hash_equivalent_ms %.4f\n",
                    programs,
                    seconds,
                    seconds * 1000 / programs,
                    seconds * 8000 / programs);
        return 0;
    }

    int coverage(const Options& options) {
        const auto        engine = engine_from(options);
        const auto        lanes  = static_cast<std::uint32_t>(options.number("lanes", 1));
        std::stringstream list(options.text("per-lane", "1,2,4,8,16,32,64,96,128,160,192,256"));
        for (std::string item; std::getline(list, item, ',');) {
            const auto   per_lane = static_cast<std::uint32_t>(std::stoul(item));
            EntropyStats stats;
            must(engine->entropy({ lanes, lanes * per_lane }, AddressA, "coverage", 0, &stats), "entropy");
            std::printf("programs_per_lane %u unchanged_lines %llu of %llu fraction %.3e\n",
                        per_lane,
                        static_cast<unsigned long long>(stats.unchanged_lines),
                        static_cast<unsigned long long>(stats.lines),
                        double(stats.unchanged_lines) / double(stats.lines));
        }
        return 0;
    }

    int pack(const Options& options) {
        const auto engine     = engine_from(options);
        const auto parameters = parameters_from(options);
        const auto threads    = threads_from(options);
        const auto units      = options.number("units", threads);
        const auto unit_bytes = parameters.unit_bytes();

        const auto start_one = Clock::now();
        const auto entropy   = must(engine->entropy(parameters, AddressA, "pack", 0), "entropy");
        const auto unit_s    = since(start_one);

        auto raw    = sample(units * unit_bytes, 5);
        auto packed = raw;
        auto start  = Clock::now();
        must(transform(*engine, parameters, AddressA, "pack", packed, threads), "pack");
        const auto pack_s = since(start);
        start             = Clock::now();
        must(transform(*engine, parameters, AddressA, "pack", packed, threads), "unpack");
        const auto unpack_s = since(start);
        if (packed != raw) {
            std::fprintf(stderr, "unpacked data differs\n");
            return 4;
        }
        start = Clock::now();
        for (std::uint64_t unit = 0; unit < units; ++unit)
            xor_into(std::span(packed).subspan(unit * unit_bytes, unit_bytes), entropy);
        const auto xor_s     = since(start);
        const auto bytes     = double(units * unit_bytes);
        const auto units_gib = GiB / double(unit_bytes);
        std::printf("lanes %u programs %u unit_mib %.0f threads %u units %llu\n",
                    parameters.lanes,
                    parameters.programs,
                    double(unit_bytes) / 1048576.0,
                    threads,
                    static_cast<unsigned long long>(units));
        std::printf("unit_seconds_one_thread %.4f per_program_ms %.4f\n",
                    unit_s,
                    unit_s * 1000 / parameters.programs);
        std::printf("core_seconds_per_gib %.1f core_us_per_block %.2f\n",
                    unit_s * units_gib,
                    unit_s * 1e6 / double(parameters.unit_blocks()));
        std::printf("pack_seconds %.3f pack_seconds_per_gib %.2f pack_mib_per_s %.2f\n",
                    pack_s,
                    pack_s * GiB / bytes,
                    bytes / pack_s / 1048576.0);
        std::printf("unpack_seconds %.3f unpack_seconds_per_gib %.2f\n", unpack_s, unpack_s * GiB / bytes);
        std::printf("xor_one_thread_gib_per_s %.2f\n", bytes / xor_s / GiB);
        return 0;
    }

    int proof(const Options& options) {
        const auto engine     = engine_from(options);
        const auto parameters = parameters_from(options);
        const auto threads    = threads_from(options);
        const auto units      = options.number("units", 4);
        const auto count      = static_cast<std::uint32_t>(options.number("count", 16));
        const auto raw        = sample(units * parameters.unit_bytes() - 300, 9);

        auto       start      = Clock::now();
        const auto commitment = commit(raw);
        const auto commit_s   = since(start);
        auto       packed     = raw;
        start                 = Clock::now();
        must(transform(*engine, parameters, AddressA, commitment.root, packed, threads), "pack");
        const auto  pack_s = since(start);
        const Bytes random(32, 0x17);
        start              = Clock::now();
        const auto indices = challenge(random, AddressA, commitment.root, raw.size(), count);
        const auto built   = must(prove(commitment, indices, memory_reader(packed)), "prove");
        const auto prove_s = since(start);
        start              = Clock::now();
        must(verify(*engine, parameters, AddressA, commitment.root, raw.size(), random, count, built, threads),
             "verify");
        const auto verify_s = since(start);
        start               = Clock::now();
        must(verify(*engine, parameters, AddressA, commitment.root, raw.size(), random, count, built, 1),
             "verify");
        const auto verify_one_s = since(start);
        // The packed copy of A, used to answer the challenge of B for the same data.
        const auto copied = must(prove(commitment,
                                       challenge(random, AddressB, commitment.root, raw.size(), count),
                                       memory_reader(packed)),
                                 "prove");
        start             = Clock::now();
        const auto wrong =
            verify(*engine, parameters, AddressB, commitment.root, raw.size(), random, count, copied, threads);
        const auto                   wrong_s = since(start);
        std::map<std::uint64_t, int> distinct;
        for (const auto index : indices)
            ++distinct[index / parameters.unit_blocks()];
        std::printf("lanes %u programs %u units %llu count %u distinct_units %zu threads %u\n",
                    parameters.lanes,
                    parameters.programs,
                    static_cast<unsigned long long>(units),
                    count,
                    distinct.size(),
                    threads);
        std::printf("commit_seconds %.3f pack_seconds %.3f\n", commit_s, pack_s);
        std::printf("prove_ms_from_memory %.3f proof_bytes %zu\n", prove_s * 1000, serialize(built).size());
        std::printf("verify_seconds %.3f verify_seconds_one_thread %.3f\n", verify_s, verify_one_s);
        std::printf("other_address_rejected %d seconds %.3f reason \"%s\"\n",
                    wrong.has_value() ? 0 : 1,
                    wrong_s,
                    wrong.has_value() ? "" : wrong.error().c_str());
        return wrong.has_value() ? 5 : 0;
    }

    // Time of an honest answer: read the challenged packed blocks from a file whose pages are not in the
    // cache, and build the paths from the stored tree levels.
    int answer_time(const Options& options) {
        const auto path   = options.text("file", "packing-answer.bin");
        const auto mib    = options.number("mib", 1024);
        const auto count  = static_cast<std::uint32_t>(options.number("count", 16));
        const auto repeat = options.number("repeat", 20);
        const auto bytes  = mib * 1024 * 1024;
        Bytes      content;
        {
            const auto start = Clock::now();
            content          = sample(bytes, 21);
            const int fd     = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
            // One write() call stops near 2 GiB on Linux.
            for (std::size_t done = 0; fd >= 0 && done < content.size();) {
                const auto wrote =
                    ::write(fd, content.data() + done, std::min<std::size_t>(content.size() - done, 1 << 30));
                if (wrote <= 0) {
                    std::fprintf(stderr, "cannot write %s\n", path.c_str());
                    return 6;
                }
                done += static_cast<std::size_t>(wrote);
            }
            if (fd < 0)
                return 6;
            ::fdatasync(fd);
            ::close(fd);
            std::fprintf(stderr,
                         "# wrote %llu MiB in %.2f s\n",
                         static_cast<unsigned long long>(mib),
                         since(start));
        }
        const auto commitment = commit(content);
        content.clear();
        content.shrink_to_fit();
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0)
            return 6;
        const BlockReader reader = [fd, bytes](std::uint64_t index) -> std::expected<Bytes, std::string> {
            Bytes      block(std::min<std::uint64_t>(BlockBytes, bytes - index * BlockBytes));
            const auto read = ::pread(fd, block.data(), block.size(), static_cast<off_t>(index * BlockBytes));
            if (read != static_cast<ssize_t>(block.size()))
                return std::unexpected("short read");
            return block;
        };
        std::vector<double> cold;
        std::vector<double> warm;
        for (std::uint64_t round = 0; round < repeat; ++round) {
            const Bytes random(32, static_cast<std::uint8_t>(round));
            ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
            auto start   = Clock::now();
            auto indices = challenge(random, AddressA, commitment.root, bytes, count);
            must(prove(commitment, indices, reader), "prove");
            cold.push_back(since(start));
            start = Clock::now();
            must(prove(commitment, indices, reader), "prove");
            warm.push_back(since(start));
        }
        ::close(fd);
        std::remove(path.c_str());
        std::sort(cold.begin(), cold.end());
        std::sort(warm.begin(), warm.end());
        const auto at = [](const std::vector<double>& values, double share) {
            return values[std::min<std::size_t>(values.size() - 1, std::size_t(share * double(values.size())))]
                   * 1000;
        };
        std::printf("file_mib %llu count %u repeat %llu\n",
                    static_cast<unsigned long long>(mib),
                    count,
                    static_cast<unsigned long long>(repeat));
        std::printf("cold_ms median %.3f p90 %.3f max %.3f\n", at(cold, 0.5), at(cold, 0.9), cold.back() * 1000);
        std::printf("warm_ms median %.3f max %.3f\n", at(warm, 0.5), warm.back() * 1000);
        return 0;
    }

    bool send_all(int fd, const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        while (size > 0) {
            const auto sent = ::send(fd, bytes, size, 0);
            if (sent <= 0)
                return false;
            bytes += sent;
            size -= static_cast<std::size_t>(sent);
        }
        return true;
    }

    bool receive_all(int fd, void* data, std::size_t size) {
        auto* bytes = static_cast<std::uint8_t*>(data);
        while (size > 0) {
            const auto got = ::recv(fd, bytes, size, 0);
            if (got <= 0)
                return false;
            bytes += got;
            size -= static_cast<std::size_t>(got);
        }
        return true;
    }

    // A node that keeps raw data and sends a raw block and a path of `depth` values for each index.
    void serve_one(int client, std::uint64_t depth) {
        std::uint32_t count = 0;
        if (!receive_all(client, &count, sizeof(count)))
            return;
        std::vector<std::uint64_t> indices(count);
        if (!receive_all(client, indices.data(), count * sizeof(std::uint64_t)))
            return;
        Bytes reply;
        for (const auto index : indices) {
            const auto block = sample(BlockBytes, index);
            reply.insert(reply.end(), block.begin(), block.end());
            reply.resize(reply.size() + depth * 32, 0);
        }
        send_all(client, reply.data(), reply.size());
    }

    int listen_on(std::uint16_t port) {
        const int server = ::socket(AF_INET, SOCK_STREAM, 0);
        int       yes    = 1;
        ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in address {};
        address.sin_family      = AF_INET;
        address.sin_port        = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0
            || ::listen(server, 16) != 0)
            return -1;
        return server;
    }

    int serve(const Options& options) {
        const auto port   = static_cast<std::uint16_t>(options.number("port", 39071));
        const auto depth  = options.number("depth", 30);
        const int  server = listen_on(port);
        if (server < 0)
            return 7;
        std::fprintf(stderr, "# serving raw blocks on 127.0.0.1:%u\n", port);
        for (;;) {
            const int client = ::accept(server, nullptr, nullptr);
            if (client < 0)
                continue;
            int yes = 1;
            ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
            serve_one(client, depth);
            ::close(client);
        }
    }

    // A node without its own packed copy: it gets the raw blocks from another node, makes the entropy of
    // each challenged unit again, and packs the blocks. Each block is in its own unit, which is the usual
    // case for a large dataset.
    int attack(const Options& options) {
        const auto engine     = engine_from(options);
        const auto parameters = parameters_from(options);
        const auto threads    = threads_from(options);
        const auto count      = static_cast<std::uint32_t>(options.number("count", 16));
        const auto depth      = options.number("depth", 30);
        const auto port       = static_cast<std::uint16_t>(options.number("port", 39071));
        const auto host       = options.text("host", "");
        const auto rounds     = options.number("repeat", 3);

        std::thread local;
        if (host.empty()) {
            const int server = listen_on(port);
            if (server < 0)
                return 7;
            local = std::thread([server, depth, rounds] {
                for (std::uint64_t round = 0; round < rounds; ++round) {
                    const int client = ::accept(server, nullptr, nullptr);
                    int       yes    = 1;
                    ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
                    serve_one(client, depth);
                    ::close(client);
                }
                ::close(server);
            });
        }
        std::printf("lanes %u programs %u unit_mib %.0f count %u threads %u\n",
                    parameters.lanes,
                    parameters.programs,
                    double(parameters.unit_bytes()) / 1048576.0,
                    count,
                    threads);
        for (std::uint64_t round = 0; round < rounds; ++round) {
            std::vector<std::uint64_t> indices;
            for (std::uint32_t item = 0; item < count; ++item)
                indices.push_back((round * count + item) * parameters.unit_blocks()
                                  + (item * 7919) % parameters.unit_blocks());

            const auto start  = Clock::now();
            const int  client = ::socket(AF_INET, SOCK_STREAM, 0);
            int        yes    = 1;
            ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
            sockaddr_in address {};
            address.sin_family = AF_INET;
            address.sin_port   = htons(port);
            ::inet_pton(AF_INET, host.empty() ? "127.0.0.1" : host.c_str(), &address.sin_addr);
            if (::connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
                return 8;
            const std::uint32_t wire_count = count;
            send_all(client, &wire_count, sizeof(wire_count));
            send_all(client, indices.data(), indices.size() * sizeof(std::uint64_t));
            Bytes reply(count * (BlockBytes + depth * 32));
            if (!receive_all(client, reply.data(), reply.size()))
                return 9;
            ::close(client);
            const auto fetch_s = since(start);

            std::vector<Bytes>         entropy(count);
            std::vector<std::thread>   pool;
            std::atomic<std::uint32_t> next { 0 };
            const auto                 regenerate = Clock::now();
            for (std::uint32_t worker = 0; worker < std::min(threads, count); ++worker)
                pool.emplace_back([&] {
                    for (auto item = next++; item < count; item = next++)
                        entropy[item] = must(engine->entropy(parameters,
                                                             AddressB,
                                                             "attack",
                                                             indices[item] / parameters.unit_blocks()),
                                             "entropy");
                });
            for (auto& thread : pool)
                thread.join();
            const auto regenerate_s = since(regenerate);
            for (std::uint32_t item = 0; item < count; ++item) {
                const auto offset = (indices[item] % parameters.unit_blocks()) * BlockBytes;
                xor_into(std::span(reply).subspan(item * (BlockBytes + depth * 32), BlockBytes),
                         std::span(entropy[item]).subspan(offset, BlockBytes));
            }
            std::printf("round %llu fetch_ms %.3f regenerate_s %.3f total_s %.3f\n",
                        static_cast<unsigned long long>(round),
                        fetch_s * 1000,
                        regenerate_s,
                        since(start));
        }
        if (local.joinable())
            local.join();
        return 0;
    }
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: packing-bench <vectors|program-time|coverage|pack|proof|answer|serve|attack> [--name "
                     "value]...\n");
        return 1;
    }
    Options options;
    for (int index = 2; index + 1 < argc; index += 2)
        if (std::strncmp(argv[index], "--", 2) == 0)
            options.values[argv[index] + 2] = argv[index + 1];
    const std::string command = argv[1];
    if (command == "vectors")
        return vectors(options);
    if (command == "program-time")
        return program_time(options);
    if (command == "coverage")
        return coverage(options);
    if (command == "pack")
        return pack(options);
    if (command == "proof")
        return proof(options);
    if (command == "answer")
        return answer_time(options);
    if (command == "serve")
        return serve(options);
    if (command == "attack")
        return attack(options);
    std::fprintf(stderr, "unknown command %s\n", command.c_str());
    return 1;
}
