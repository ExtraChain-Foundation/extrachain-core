#include "network/address_book.h"
#include "test_support.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

#include <filesystem>
#include <string>

using namespace Network;

namespace {
    constexpr std::uint16_t DefaultPort = 17593;
    const std::string       Identifier(64, 'a');

    PeerEndpoint endpoint(const std::string& host, std::uint16_t port = DefaultPort) {
        return PeerEndpoint { host, port };
    }

    std::filesystem::path temporary_file(const std::string& name) {
        const auto folder = std::filesystem::temp_directory_path() / "extrachain-address-book-test";
        std::filesystem::create_directories(folder);
        const auto path = folder / name;
        std::filesystem::remove(path);
        return path;
    }

    std::string host_in(int range, int index) {
        return "10." + std::to_string(range) + "." + std::to_string(index / 250) + "."
               + std::to_string(index % 250 + 1);
    }
} // namespace

int main() {
    TestSupport::Runner tests;

    tests.run("an endpoint is read with or without its port", [] {
        TEST_REQUIRE(parse_endpoint("1.2.3.4", DefaultPort) == endpoint("1.2.3.4"));
        TEST_REQUIRE(parse_endpoint("1.2.3.4:1500", DefaultPort) == endpoint("1.2.3.4", 1500));
        TEST_REQUIRE(parse_endpoint("[::1]:1500", DefaultPort) == endpoint("::1", 1500));
        TEST_REQUIRE(parse_endpoint("::1", DefaultPort) == endpoint("::1"));
        TEST_REQUIRE(parse_endpoint("::ffff:1.2.3.4", DefaultPort) == endpoint("1.2.3.4"));
        TEST_REQUIRE(parse_endpoint("node.example:80", DefaultPort) == endpoint("node.example", 80));
        for (const auto* invalid :
             { "", "1.2.3.4:0", "1.2.3.4:70000", "1.2.3.4:", "bad host", "[::1", "[::1]x", "a/b:10" })
            TEST_REQUIRE_MESSAGE(!parse_endpoint(invalid, DefaultPort).has_value(), invalid);
    });

    tests.run("the default port is left out, so older nodes read the host", [] {
        TEST_REQUIRE_EQ(format_endpoint(endpoint("1.2.3.4"), DefaultPort), std::string("1.2.3.4"));
        TEST_REQUIRE_EQ(format_endpoint(endpoint("1.2.3.4", 1500), DefaultPort), std::string("1.2.3.4:1500"));
        TEST_REQUIRE_EQ(format_endpoint(endpoint("::1", 1500), DefaultPort), std::string("[::1]:1500"));
        for (const auto& value : { endpoint("1.2.3.4", 1500), endpoint("::1", 1500), endpoint("node.example") })
            TEST_REQUIRE(parse_endpoint(format_endpoint(value, DefaultPort), DefaultPort) == value);
    });

    tests.run("ranges group addresses of one owner, and loopback has no range", [] {
        TEST_REQUIRE_EQ(address_range("1.2.3.4"), std::string("1.2"));
        TEST_REQUIRE_EQ(address_range("1.2.200.9"), std::string("1.2"));
        TEST_REQUIRE_EQ(address_range("2001:db8::1"), std::string("2001:0db8"));
        TEST_REQUIRE_EQ(address_range("Node.Example"), std::string("node.example"));
        TEST_REQUIRE(address_range("127.0.0.5").empty());
        TEST_REQUIRE(address_range("::1").empty());
    });

    tests.run("only a tried address that works is sent to other nodes", [] {
        AddressBook book;
        book.learned(endpoint("1.1.1.1"));
        book.succeeded(endpoint("2.2.2.2", 1500), Identifier, 10);
        book.succeeded(endpoint("3.3.3.3"), Identifier, 10);
        TEST_REQUIRE_EQ(book.new_count(), std::size_t(1));
        TEST_REQUIRE_EQ(book.tried_count(), std::size_t(2));
        TEST_REQUIRE_EQ(book.find(endpoint("2.2.2.2", 1500)).value().identifier, Identifier);

        const auto shared = book.shareable(8, "3.3.3.3");
        TEST_REQUIRE_EQ(shared.size(), std::size_t(1));
        TEST_REQUIRE_EQ(shared.front().host, std::string("2.2.2.2"));
        TEST_REQUIRE_EQ(shared.front().port, std::uint16_t(1500));

        book.attempted(endpoint("2.2.2.2", 1500), 20);
        TEST_REQUIRE(book.shareable(8, "").size() == 1);
        TEST_REQUIRE_EQ(book.shareable(8, "").front().host, std::string("3.3.3.3"));
    });

    tests.run("a loopback address goes only to a loopback peer", [] {
        AddressBook book;
        book.succeeded(endpoint("127.0.0.2", 1500), Identifier, 0);
        TEST_REQUIRE(book.shareable(8, "5.5.5.5").empty());
        TEST_REQUIRE_EQ(book.shareable(8, "127.0.0.3").size(), std::size_t(1));
        TEST_REQUIRE_EQ(book.shareable(8, "127.0.0.2").size(), std::size_t(1));
        TEST_REQUIRE(is_loopback("::1"));
        TEST_REQUIRE(!is_loopback("node.example"));
    });

    tests.run("an address waits longer after each failure and a new one that never works goes", [] {
        AddressBook book;
        book.learned(endpoint("1.1.1.1"));
        TEST_REQUIRE_EQ(book.due(8, 0).size(), std::size_t(1));
        book.attempted(endpoint("1.1.1.1"), 0);
        TEST_REQUIRE(book.due(8, 1000).empty());
        const auto first_wait = book.find(endpoint("1.1.1.1")).value().next_attempt_ms;
        TEST_REQUIRE_EQ(book.due(8, first_wait).size(), std::size_t(1));
        book.attempted(endpoint("1.1.1.1"), first_wait);
        TEST_REQUIRE(book.find(endpoint("1.1.1.1")).value().next_attempt_ms - first_wait > first_wait);
        for (std::uint32_t attempt = 2; attempt < AddressBook::MaximumFailures; ++attempt)
            book.attempted(endpoint("1.1.1.1"), 0);
        TEST_REQUIRE(!book.find(endpoint("1.1.1.1")).has_value());
    });

    tests.run("a tried address that stops working becomes new, and a success makes it tried again", [] {
        AddressBook book;
        book.succeeded(endpoint("1.1.1.1"), Identifier, 0);
        // A node may be off for days: it keeps its place and is asked every ten minutes
        std::int64_t now = 1'000'000;
        for (std::uint32_t attempt = 0; attempt < 5 * AddressBook::MaximumFailures; ++attempt) {
            book.attempted(endpoint("1.1.1.1"), now);
            TEST_REQUIRE_EQ(book.due(8, now + 600'000).size(), std::size_t(1));
            now += 600'000;
        }
        TEST_REQUIRE(book.find(endpoint("1.1.1.1")).value().tried);
        TEST_REQUIRE(book.shareable(8, "").empty());
        book.attempted(endpoint("1.1.1.1"), 1'000'000 + AddressBook::KeptWithoutAnswerMs);
        TEST_REQUIRE(!book.find(endpoint("1.1.1.1")).value().tried);
        book.succeeded(endpoint("1.1.1.1"), Identifier, 5);
        TEST_REQUIRE(book.find(endpoint("1.1.1.1")).value().tried);
        TEST_REQUIRE_EQ(book.find(endpoint("1.1.1.1")).value().failures, std::uint32_t(0));
    });

    tests.run("without a connection a tried address waits 20 seconds and keeps its place", [] {
        AddressBook book;
        book.succeeded(endpoint("1.1.1.1"), Identifier, 0);
        std::int64_t now = 0;
        for (std::uint32_t attempt = 0; attempt < 3 * AddressBook::MaximumFailures; ++attempt) {
            book.attempted(endpoint("1.1.1.1"), now, true);
            TEST_REQUIRE(book.due(8, now + 10'000).empty());
            now += 20'000;
            TEST_REQUIRE_EQ(book.due(8, now).size(), std::size_t(1));
        }
        TEST_REQUIRE(book.find(endpoint("1.1.1.1")).value().tried);
        TEST_REQUIRE_EQ(book.shareable(8, "").size(), std::size_t(1));

        // A new address that never worked still goes
        book.learned(endpoint("2.2.2.2"));
        for (std::uint32_t attempt = 0; attempt < AddressBook::MaximumFailures; ++attempt)
            book.attempted(endpoint("2.2.2.2"), 0, true);
        TEST_REQUIRE(!book.find(endpoint("2.2.2.2")).has_value());
    });

    tests.run("the waits of tried addresses can be forgotten", [] {
        AddressBook book;
        book.succeeded(endpoint("1.1.1.1"), Identifier, 0);
        book.learned(endpoint("2.2.2.2"));
        for (int attempt = 0; attempt < 5; ++attempt) {
            book.attempted(endpoint("1.1.1.1"), 0);
            book.attempted(endpoint("2.2.2.2"), 0);
        }
        TEST_REQUIRE(book.due(8, 60'000).empty());
        book.forget_waits();
        const auto due = book.due(8, 0);
        TEST_REQUIRE(due.size() == 1 && due.front().host == "1.1.1.1");
        TEST_REQUIRE_EQ(book.find(endpoint("2.2.2.2")).value().failures, std::uint32_t(5));
    });

    tests.run("tried addresses come first", [] {
        AddressBook book;
        for (int index = 0; index < 20; ++index)
            book.learned(endpoint(host_in(1, index)));
        book.succeeded(endpoint("2.2.2.2"), Identifier, 0);
        for (int round = 0; round < 10; ++round)
            TEST_REQUIRE_EQ(book.due(3, 0).front().host, std::string("2.2.2.2"));
    });

    tests.run("one range cannot fill the book, loopback can", [] {
        AddressBook book;
        for (int index = 0; index < 100; ++index)
            book.learned(endpoint(host_in(1, index)));
        TEST_REQUIRE_EQ(book.new_count(), AddressBook::NewPerRange);
        for (int index = 0; index < 100; ++index)
            book.succeeded(endpoint(host_in(2, index)), Identifier, 0);
        TEST_REQUIRE_EQ(book.tried_count(), AddressBook::TriedPerRange);

        AddressBook local;
        for (int index = 1; index <= 100; ++index)
            local.succeeded(endpoint("127.0.0." + std::to_string(index)), Identifier, 0);
        TEST_REQUIRE_EQ(local.tried_count(), std::size_t(100));
    });

    tests.run("a new address never removes a tried address that works", [] {
        AddressBook book;
        for (int range = 0; range < 8; ++range)
            for (std::size_t index = 0; index < AddressBook::TriedPerRange; ++index)
                book.succeeded(endpoint(host_in(range, static_cast<int>(index))), Identifier, 0);
        TEST_REQUIRE_EQ(book.tried_count(), AddressBook::MaximumTried);

        book.succeeded(endpoint("9.9.9.9"), Identifier, 0);
        TEST_REQUIRE_EQ(book.tried_count(), AddressBook::MaximumTried);
        TEST_REQUIRE(!book.find(endpoint("9.9.9.9")).value().tried);

        book.attempted(endpoint(host_in(3, 7)), 0);
        book.succeeded(endpoint("9.9.9.9"), Identifier, 1);
        TEST_REQUIRE(book.find(endpoint("9.9.9.9")).value().tried);
        TEST_REQUIRE(!book.find(endpoint(host_in(3, 7))).value().tried);
        TEST_REQUIRE_EQ(book.tried_count(), AddressBook::MaximumTried);

        for (int range = 20; range < 40; ++range)
            for (std::size_t index = 0; index < AddressBook::NewPerRange; ++index)
                book.learned(endpoint(host_in(range, static_cast<int>(index))));
        TEST_REQUIRE_EQ(book.new_count(), AddressBook::MaximumNew);
        TEST_REQUIRE_EQ(book.tried_count(), AddressBook::MaximumTried);
    });

    tests.run("a host of another network is forgotten", [] {
        AddressBook book;
        book.succeeded(endpoint("1.1.1.1", 1), Identifier, 0);
        book.learned(endpoint("1.1.1.1", 2));
        book.learned(endpoint("2.2.2.2"));
        book.forget_host("1.1.1.1");
        TEST_REQUIRE_EQ(book.tried_count() + book.new_count(), std::size_t(1));
    });

    tests.run("the book survives a restart, and a damaged file gives an empty book", [] {
        const auto path = temporary_file("book.msgpack");
        {
            AddressBook book(path);
            TEST_REQUIRE(!book.load());
            book.succeeded(endpoint("2.2.2.2", 1500), Identifier, 42);
            book.learned(endpoint("3.3.3.3"));
            book.attempted(endpoint("3.3.3.3"), 100);
            TEST_REQUIRE(book.save());
        }
        AddressBook restored(path);
        TEST_REQUIRE(restored.load());
        TEST_REQUIRE_EQ(restored.tried_count(), std::size_t(1));
        TEST_REQUIRE_EQ(restored.new_count(), std::size_t(1));
        const auto tried = restored.find(endpoint("2.2.2.2", 1500)).value();
        TEST_REQUIRE_EQ(tried.identifier, Identifier);
        TEST_REQUIRE_EQ(tried.last_success_ms, std::int64_t(42));
        TEST_REQUIRE_EQ(restored.find(endpoint("3.3.3.3")).value().failures, std::uint32_t(1));

        TEST_REQUIRE(FileIo::write_atomic(path, "not a book").has_value());
        AddressBook damaged(path);
        TEST_REQUIRE(!damaged.load());
        TEST_REQUIRE_EQ(damaged.tried_count() + damaged.new_count(), std::size_t(0));
    });

    tests.run("an edited file obeys the same limits", [] {
        const auto      path = temporary_file("edited.msgpack");
        AddressBookFile file;
        for (int index = 0; index < 100; ++index)
            file.entries.push_back(AddressEntry { .host       = host_in(5, index),
                                                  .port       = DefaultPort,
                                                  .identifier = Identifier,
                                                  .tried      = true });
        file.entries.push_back(AddressEntry { .host = "", .port = DefaultPort });
        file.entries.push_back(AddressEntry { .host = "4.4.4.4", .port = 0 });
        TEST_REQUIRE(FileIo::write_atomic(path, MessagePack::serialize(file)).has_value());
        AddressBook book(path);
        TEST_REQUIRE(book.load());
        TEST_REQUIRE_EQ(book.tried_count(), AddressBook::TriedPerRange);
        TEST_REQUIRE_EQ(book.new_count(), AddressBook::NewPerRange);
    });

    return tests.result();
}
