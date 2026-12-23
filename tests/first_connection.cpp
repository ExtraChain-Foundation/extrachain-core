#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <boost/asio.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>

using namespace std::chrono_literals;

// The first attempt to connect waited for a timer: 5 s after the launch, and another 30 s when that turn came
// before the login
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-first-connection-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);

    boost::asio::io_context        context;
    boost::asio::ip::tcp::acceptor acceptor(context, { boost::asio::ip::make_address("127.0.0.1"), 0 });
    auto                           settings = Utils::read_settings();
    settings.seeds = std::vector<std::string> { "127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) };
    TEST_REQUIRE(Utils::write_settings(settings));

    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    bool                         accepted = false;
    boost::asio::ip::tcp::socket socket(context);
    acceptor.async_accept(socket, [&](const boost::system::error_code& error) {
        accepted = !error;
    });
    const auto login = std::chrono::steady_clock::now();
    node->account_controller()->create_profile("first-connection", ActorType::User);
    node->start();
    context.run_for(20s);
    const auto waited =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - login);
    TEST_REQUIRE(accepted);
    std::printf("the first connection came %lld ms after the login\n", static_cast<long long>(waited.count()));
    TEST_REQUIRE(waited < 3s);

    boost::system::error_code error;
    socket.close(error);
    acceptor.close(error);
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
