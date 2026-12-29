#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/address_book.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <thread>

using namespace std::chrono_literals;

// A phone closed its tunnel and dialed its peers at once: the attempts failed while the routes changed, and each
// address waited 20 seconds. Whoever pressed the button in that time waited with it
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-network-redial-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);

    // A peer that worked before and drops each link now
    boost::asio::io_context        context;
    boost::asio::ip::tcp::acceptor acceptor(context, { boost::asio::ip::make_address("127.0.0.1"), 0 });
    const auto                     port = acceptor.local_endpoint().port();
    std::atomic<int>               dialed { 0 };
    std::function<void()>          accept = [&] {
        acceptor.async_accept([&](const boost::system::error_code& error, boost::asio::ip::tcp::socket) {
            if (!error) {
                ++dialed;
                accept();
            }
        });
    };
    accept();
    std::thread server([&] {
        context.run();
    });
    {
        Network::AddressBook book(".address_book");
        book.succeeded({ .host = "127.0.0.1", .port = port }, std::string(64, 'a'), Utils::current_date_ms());
        TEST_REQUIRE(book.save());
    }

    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0, RuntimeProfile::MobileLight);
    node->process();
    Actor<KeyPrivate> actor;
    actor.create(ActorType::User);
    node->account_controller()->create_profile("network-redial", ActorType::User, actor);
    const auto reached = [&](int count, std::chrono::milliseconds limit) {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (dialed.load() < count && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(10ms);
        }
        return dialed.load() >= count;
    };

    node->network()->reconnect_now();
    TEST_REQUIRE(reached(1, 10s));
    std::this_thread::sleep_for(500ms);
    const auto before = dialed.load();
    // The redial by the timer keeps the pause of the address
    TEST_REQUIRE(!reached(before + 1, 3s));
    node->network()->reconnect_now();
    TEST_REQUIRE(reached(before + 1, 2s));

    node->cleanUp();
    node.reset();
    context.stop();
    server.join();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("NETWORK REDIAL: pass\n");
    return 0;
}
