// A full node for live messenger runs on a stand: the first start creates a network with the
// collections a messenger needs (Chat templates, usernames, channels, renames), every start serves it.
//
// usage: extrachain-chat-stand <home> [listen-port]

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "utils/exc_utils.h"

namespace {
    std::atomic_int stop_requested { 0 };

    void request_stop(int) {
        stop_requested = 1;
    }

    const std::string Login    = "chat-stand-login";
    const std::string Password = "chat-stand-password";
} // namespace

int main(int argc, char *argv[]) {
    if (std::getenv("EXC_DEBUG_LOG") != nullptr) {
        Logger::instance().set_debug(true);
    }
    if (argc < 2) {
        std::printf("usage: %s <home> [listen-port]\n", argv[0]);
        return 64;
    }
    const std::filesystem::path home        = argv[1];
    const auto                  listen_port = static_cast<std::uint16_t>(argc > 2 ? std::atoi(argv[2]) : 17593);
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);

    const bool fresh = AccountController::profiles_list().empty();
    auto       node  = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, listen_port);
    node->process();
    if (fresh) {
        if (!node->create_new_network(Login, Password)) {
            std::printf("[chat-stand] network creation failed\n");
            return 2;
        }
        const bool chat      = node->create_chat_templates();
        const bool usernames = node->create_usernames_vector();
        const auto channels  = node->create_channels_vector();
        const auto renames   = node->create_renames_vector();
        std::printf("[chat-stand] network %s created: chat templates %d, usernames %d, channels %d, renames %d\n",
                    node->network_id().to_string().c_str(),
                    chat,
                    usernames,
                    static_cast<int>(channels),
                    static_cast<int>(renames));
    }
    auto login = node->login(Utils::calculate_hash(Login + Password));
    if (!login.has_value()) {
        std::printf("[chat-stand] login failed (error %d)\n", static_cast<int>(login.error()));
        return 3;
    }
    node->dag()->set_mode(DagMode::Full);
    std::printf("[chat-stand] serving network %s on port %u (sections=%s)\n",
                node->network_id().to_string().c_str(),
                listen_port,
                node->dag()->current_section().to_string().c_str());
    std::fflush(stdout);

    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    while (stop_requested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    std::printf("[chat-stand] stopping\n");
    std::fflush(stdout);
    node->cleanUp();
    return 0;
}
