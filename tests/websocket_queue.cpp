#include "network/websocket_service.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include <boost/asio/post.hpp>
#include "network/network_runtime.h"
#include "network/peer_identity.h"
#include "utils/exc_utils.h"
#include "test_support.h"

#include <algorithm>
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#include <zstd.h>

using namespace std::chrono_literals;
namespace asio = boost::asio;
using ExtraChain::Core::NetworkRuntime;

namespace {
    class Context final : public PeerContext {
    public:
        Context() {
            actor.create(ActorType::User);
            nonce = Utils::generate_random_hex(64);
        }
        Actor<KeyPrivate> actor;
        std::string       nonce;
        ActorId           network;
        unsigned          activations      = 0;
        unsigned          duplicate_checks = 0;
        ActorId           local_network_id() const override {
            return network;
        }
        void adopt_network_id(const ActorId& value) override {
            network = value;
        }
        std::string local_node_identifier() const override {
            return Network::peer_identifier(actor.key().public_key(), nonce).value();
        }
        std::string local_node_nonce() const override {
            return nonce;
        }
        std::optional<Actor<KeyPublic>> local_system_actor() const override {
            return actor.to_public();
        }
        std::expected<Signature, Cryptography::CryptoError> sign_handshake(const Bytes& bytes) const override {
            return actor.key().sign(bytes);
        }
        DfsMode local_dfs_mode() const override {
            return DfsMode::Full;
        }
        bool has_active_duplicate(std::string_view, const SocketService*) override {
            ++duplicate_checks;
            return false;
        }
        int active_peer_count() const override {
            return 0;
        }
        int peer_limit() const override {
            return 10;
        }
        std::set<PeerConnection> shareable_peers(std::string_view) const override {
            return {};
        }
        void peer_authenticated(std::string_view, std::string_view) override {
            ++activations;
        }
        std::uint16_t local_server_port() const override {
            return 0;
        }
        bool peer_processing_enabled() const override {
            return true;
        }
    };

    void check_queue(bool byte_limit, bool drain = false, bool incompressible = false) {
        std::string payload(incompressible ? 262144 : 65536, 'x');
        if (incompressible) {
            std::mt19937 random(42);
            for (auto& value : payload)
                value = static_cast<char>(random());
        }
        Context        alice, bob;
        NetworkRuntime runtime({ .io_threads = 2, .storage_threads = 1, .compute_threads = 1 });
        std::promise<WebSocketService::Service> accepted_promise, connected_promise;
        std::promise<void>                      checked;
        auto                                    accepted_future  = accepted_promise.get_future();
        auto                                    connected_future = connected_promise.get_future();
        auto                                    checked_future   = checked.get_future();
        std::size_t                             received         = 0;
        auto listen = runtime.listen({ .bind_address = "127.0.0.1", .port = 0 }, [&](auto socket) {
            auto service = WebSocketService::from_accepted(runtime, std::move(socket), alice);
            if (drain) {
                service->on_message = [&](SocketService::Ptr,
                                          SocketService::ReceivedMessage& message,
                                          std::string,
                                          std::string) {
                    if (message.data != payload) {
                        if (received < 32)
                            checked.set_exception(std::make_exception_ptr(std::runtime_error("Changed payload")));
                        received = 33;
                    } else if (++received == 32) {
                        checked.set_value();
                    }
                    return true;
                };
            }
            accepted_promise.set_value(service);
            runtime.spawn(service->run(true));
        });
        TEST_REQUIRE(listen.has_value());
        auto connect = [&]() -> asio::awaitable<void> {
            auto result = co_await WebSocketService::connect(runtime, "127.0.0.1", listen.value(), bob);
            TEST_REQUIRE(result.has_value());
            auto service          = result.value();
            service->on_activated = [&](SocketService::Ptr socket) {
                try {
                    if (drain && incompressible) {
                        asio::post(runtime.storage_executor(), [&, socket] {
                            try {
                                const SocketService::Data data(payload.begin(), payload.end());
                                const auto                deadline = std::chrono::steady_clock::now() + 5s;
                                for (unsigned index = 0; index < 32; ++index) {
                                    socket->send_message(data, SocketService::Priority::Low);
                                    if (socket->pending_bytes() > 4 * 1024 * 1024) {
                                        while (socket->is_active() && socket->pending_bytes() > 2 * 1024 * 1024) {
                                            if (std::chrono::steady_clock::now() > deadline)
                                                throw std::runtime_error("Bulk queue did not drain");
                                            std::this_thread::sleep_for(1ms);
                                        }
                                    }
                                }
                            } catch (...) {
                                checked.set_exception(std::current_exception());
                            }
                        });
                        return;
                    }
                    if (drain) {
                        const SocketService::Data data(payload.begin(), payload.end());
                        for (unsigned i = 0; i < 32; ++i)
                            socket->send_message(data, static_cast<SocketService::Priority>(i % 3));
                        TEST_REQUIRE_EQ(socket->pending_bytes(), std::int64_t(32 * 65536));
                        return;
                    }
                    const std::size_t         size = byte_limit ? 1024 * 1024 : 1;
                    const SocketService::Data data(size, 1);
                    // The callback occupies the strand, so no queue drain can hide admission errors.
                    if (byte_limit) {
                        for (unsigned i = 0; i < 100; ++i)
                            socket->send_message(data, SocketService::Priority::Low);
                    } else {
                        std::vector<std::thread> senders;
                        for (unsigned i = 0; i < 8; ++i)
                            senders.emplace_back([&] {
                                for (unsigned j = 0; j < 300; ++j)
                                    socket->send_message(data, SocketService::Priority::Normal);
                            });
                        for (auto& sender : senders)
                            sender.join();
                    }
                    const auto bulk_limit = byte_limit ? WebSocketService::MaxBulkPendingBytes
                                                       : WebSocketService::MaxBulkPendingMessages;
                    TEST_REQUIRE_EQ(socket->pending_bytes(), static_cast<std::int64_t>(bulk_limit));
                    TEST_REQUIRE(socket->is_active());
                    const auto limit =
                        byte_limit ? WebSocketService::MaxPendingBytes : WebSocketService::MaxPendingMessages;
                    for (std::size_t remaining = limit - bulk_limit; remaining > 0; remaining -= size)
                        socket->send_message(data, SocketService::Priority::High);
                    TEST_REQUIRE_EQ(socket->pending_bytes(), static_cast<std::int64_t>(limit));
                    TEST_REQUIRE(socket->is_active());
                    socket->send_message(data, SocketService::Priority::High);
                    TEST_REQUIRE(socket->is_closed());
                    TEST_REQUIRE_EQ(socket->pending_bytes(), std::int64_t(0));
                    socket->send_message(data, SocketService::Priority::Low);
                    TEST_REQUIRE_EQ(socket->pending_bytes(), std::int64_t(0));
                    checked.set_value();
                } catch (...) {
                    checked.set_exception(std::current_exception());
                }
            };
            connected_promise.set_value(service);
            co_await service->run(false);
        };
        runtime.spawn(connect());
        TEST_REQUIRE(accepted_future.wait_for(5s) == std::future_status::ready);
        TEST_REQUIRE(connected_future.wait_for(5s) == std::future_status::ready);
        auto       accepted  = accepted_future.get();
        auto       connected = connected_future.get();
        const auto status    = checked_future.wait_for(10s);
        if (drain && status == std::future_status::ready) {
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (connected->pending_bytes() != 0 && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
        }
        const auto pending = connected->pending_bytes();
        accepted->close_connection();
        connected->close_connection();
        TEST_REQUIRE(accepted->wait_closed(5s));
        TEST_REQUIRE(connected->wait_closed(5s));
        runtime.stop();
        TEST_REQUIRE(status == std::future_status::ready);
        checked_future.get();
        TEST_REQUIRE_EQ(pending, std::int64_t(0));
    }

    asio::awaitable<void> connect_once(NetworkRuntime&                                          runtime,
                                       std::uint16_t                                            port,
                                       Context&                                                 context,
                                       std::shared_ptr<std::promise<WebSocketService::Service>> promise) {
        auto result  = co_await WebSocketService::connect(runtime, "127.0.0.1", port, context);
        auto service = result.has_value() ? result.value() : nullptr;
        promise->set_value(service);
        if (service != nullptr)
            co_await service->run(false);
    }

    // The signal of a closed connection could pass between the check and the wait: the wait then took its whole
    // time
    void check_close_signal() {
        Context        alice, bob;
        NetworkRuntime runtime({ .io_threads = 2, .storage_threads = 1, .compute_threads = 1 });
        std::mutex     mutex;
        std::vector<WebSocketService::Service> accepted;
        auto listen = runtime.listen({ .bind_address = "127.0.0.1", .port = 0 }, [&](auto socket) {
            auto service = WebSocketService::from_accepted(runtime, std::move(socket), alice);
            {
                std::scoped_lock lock(mutex);
                accepted.push_back(service);
            }
            runtime.spawn(service->run(true));
        });
        TEST_REQUIRE(listen.has_value());
        std::vector<std::chrono::nanoseconds> took;
        std::chrono::nanoseconds              usual {};
        for (int round = 0; round < 8000; ++round) {
            auto promise = std::make_shared<std::promise<WebSocketService::Service>>();
            auto future  = promise->get_future();
            runtime.spawn(connect_once(runtime, listen.value(), bob, promise));
            TEST_REQUIRE(future.wait_for(5s) == std::future_status::ready);
            const auto connected = future.get();
            TEST_REQUIRE(connected != nullptr);
            connected->close_connection();
            const auto begun = std::chrono::steady_clock::now();
            // The first ones show when a connection is usually closed; the other waits begin about that moment
            if (round < 201) {
                while (!connected->wait_closed(0ms))
                    ;
                took.push_back(std::chrono::steady_clock::now() - begun);
                std::ranges::nth_element(took, took.begin() + static_cast<std::ptrdiff_t>(took.size() / 2));
                usual = took[took.size() / 2];
                continue;
            }
            const auto wait_from = usual + std::chrono::nanoseconds(round % 400 * 50 - 10000);
            while (std::chrono::steady_clock::now() - begun < wait_from) {
            }
            TEST_REQUIRE(connected->wait_closed(4s));
            TEST_REQUIRE(std::chrono::steady_clock::now() - begun < 3s);
        }
        {
            std::scoped_lock lock(mutex);
            for (const auto& service : accepted)
                service->close_connection();
        }
        runtime.stop();
    }

    void check_read_backpressure(bool stop_while_waiting) {
        Context        alice, bob;
        NetworkRuntime runtime({ .io_threads = 2, .storage_threads = 1, .compute_threads = 1 });
        std::promise<WebSocketService::Service> accepted_promise, connected_promise;
        auto                                    accepted_future  = accepted_promise.get_future();
        auto                                    connected_future = connected_promise.get_future();
        std::promise<void>                      delivered;
        auto                                    delivered_future = delivered.get_future();
        std::atomic_bool                        ready { false }, valid_payload { true };
        std::atomic_uint                        attempts { 0 };
        const std::string                       payload(65536, 'b');
        auto listen = runtime.listen({ .bind_address = "127.0.0.1", .port = 0 }, [&](auto socket) {
            auto service = WebSocketService::from_accepted(runtime, std::move(socket), alice);
            service->on_message =
                [&](SocketService::Ptr, SocketService::ReceivedMessage& message, std::string, std::string) {
                    if (message.data != payload)
                        valid_payload.store(false);
                    ++attempts;
                    if (!ready.load())
                        return false;
                    delivered.set_value();
                    return true;
                };
            accepted_promise.set_value(service);
            runtime.spawn(service->run(true));
        });
        TEST_REQUIRE(listen.has_value());
        auto connect = [&]() -> asio::awaitable<void> {
            auto result = co_await WebSocketService::connect(runtime, "127.0.0.1", listen.value(), bob);
            TEST_REQUIRE(result.has_value());
            auto service          = result.value();
            service->on_activated = [&](SocketService::Ptr socket) {
                socket->send_message(std::span(reinterpret_cast<const std::uint8_t*>(payload.data()),
                                               payload.size()),
                                     SocketService::Priority::Normal);
            };
            connected_promise.set_value(service);
            co_await service->run(false);
        };
        runtime.spawn(connect());
        TEST_REQUIRE(accepted_future.wait_for(5s) == std::future_status::ready);
        TEST_REQUIRE(connected_future.wait_for(5s) == std::future_status::ready);
        auto       accepted  = accepted_future.get();
        auto       connected = connected_future.get();
        const auto deadline  = std::chrono::steady_clock::now() + 3s;
        while (attempts.load() < 2 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        const bool paused   = attempts.load() >= 2 && accepted->is_active() && connected->is_active();
        const bool withheld = delivered_future.wait_for(0ms) != std::future_status::ready;
        bool       resumed  = false;
        if (!stop_while_waiting) {
            ready.store(true);
            resumed = delivered_future.wait_for(5s) == std::future_status::ready;
        }
        accepted->close_connection();
        connected->close_connection();
        const bool accepted_closed  = accepted->wait_closed(5s);
        const bool connected_closed = connected->wait_closed(5s);
        runtime.stop();
        TEST_REQUIRE(paused);
        TEST_REQUIRE(withheld);
        TEST_REQUIRE(valid_payload.load());
        TEST_REQUIRE(stop_while_waiting || resumed);
        TEST_REQUIRE(accepted_closed && connected_closed);
    }

    // Shadow sync and relay messages reach 32 MiB. The reader must not keep a buffer of that
    // size for the rest of the connection's life.
    void check_read_buffer_release() {
        Context        alice, bob;
        NetworkRuntime runtime({ .io_threads = 2, .storage_threads = 1, .compute_threads = 1 });
        std::promise<WebSocketService::Service> accepted_promise, connected_promise;
        auto                                    accepted_future  = accepted_promise.get_future();
        auto                                    connected_future = connected_promise.get_future();
        std::promise<void>                      delivered;
        auto                                    delivered_future = delivered.get_future();
        const std::string                       payload(8 * 1024 * 1024, 'r');
        auto listen = runtime.listen({ .bind_address = "127.0.0.1", .port = 0 }, [&](auto socket) {
            auto service = WebSocketService::from_accepted(runtime, std::move(socket), alice);
            service->on_message =
                [&](SocketService::Ptr, SocketService::ReceivedMessage& message, std::string, std::string) {
                    if (message.data == payload)
                        delivered.set_value();
                    return true;
                };
            accepted_promise.set_value(service);
            runtime.spawn(service->run(true));
        });
        TEST_REQUIRE(listen.has_value());
        auto connect = [&]() -> asio::awaitable<void> {
            auto result = co_await WebSocketService::connect(runtime, "127.0.0.1", listen.value(), bob);
            TEST_REQUIRE(result.has_value());
            auto service          = result.value();
            service->on_activated = [&](SocketService::Ptr socket) {
                socket->send_message(std::span(reinterpret_cast<const std::uint8_t*>(payload.data()),
                                               payload.size()),
                                     SocketService::Priority::High);
            };
            connected_promise.set_value(service);
            co_await service->run(false);
        };
        runtime.spawn(connect());
        TEST_REQUIRE(accepted_future.wait_for(5s) == std::future_status::ready);
        TEST_REQUIRE(connected_future.wait_for(5s) == std::future_status::ready);
        auto       accepted  = accepted_future.get();
        auto       connected = connected_future.get();
        const bool received  = delivered_future.wait_for(10s) == std::future_status::ready;
        const auto deadline  = std::chrono::steady_clock::now() + 2s;
        while (accepted->read_buffer_bytes() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        const auto retained = accepted->read_buffer_bytes();
        accepted->close_connection();
        connected->close_connection();
        TEST_REQUIRE(accepted->wait_closed(5s));
        TEST_REQUIRE(connected->wait_closed(5s));
        runtime.stop();
        std::printf("read buffer kept %zu bytes after an 8 MiB message\n", retained);
        std::fflush(stdout);
        TEST_REQUIRE(received);
        TEST_REQUIRE(retained <= WebSocketService::RetainedReadBufferBytes);
    }

    // Messages that shrink and messages that do not go one after another over a real connection. Then a small
    // frame that asks for 72 MB closes it
    void check_packing() {
        Context        alice, bob;
        NetworkRuntime runtime({ .io_threads = 2, .storage_threads = 1, .compute_threads = 1 });
        std::promise<WebSocketService::Service> accepted_promise, connected_promise;
        auto                                    accepted_future  = accepted_promise.get_future();
        auto                                    connected_future = connected_promise.get_future();
        std::promise<void>                      delivered;
        auto                                    delivered_future = delivered.get_future();
        std::string                             text, encrypted(300 * 1024, '\0');
        for (unsigned index = 0; text.size() < 300 * 1024; ++index)
            text += Utils::generate_random_hex(40) + std::to_string(index);
        std::mt19937 random(42);
        for (auto& value : encrypted)
            value = static_cast<char>(random());
        const std::vector<std::string> payloads { text, encrypted, text.substr(0, 4096), "short", text };
        std::atomic_size_t             received { 0 };
        std::atomic_bool               same { true };
        auto listen = runtime.listen({ .bind_address = "127.0.0.1", .port = 0 }, [&](auto socket) {
            auto service = WebSocketService::from_accepted(runtime, std::move(socket), alice);
            service->on_message =
                [&](SocketService::Ptr, SocketService::ReceivedMessage& message, std::string, std::string) {
                    const auto index = received.fetch_add(1);
                    if (index >= payloads.size() || message.data != payloads[index])
                        same.store(false);
                    if (index + 1 == payloads.size())
                        delivered.set_value();
                    return true;
                };
            accepted_promise.set_value(service);
            runtime.spawn(service->run(true));
        });
        TEST_REQUIRE(listen.has_value());
        const auto bytes_of = [](const auto& value) {
            return std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
        };
        auto connect = [&]() -> asio::awaitable<void> {
            auto result = co_await WebSocketService::connect(runtime, "127.0.0.1", listen.value(), bob);
            TEST_REQUIRE(result.has_value());
            auto service          = result.value();
            service->on_activated = [&](SocketService::Ptr socket) {
                for (const auto& payload : payloads)
                    socket->send_packable_message(bytes_of(payload), SocketService::Priority::Normal);
            };
            connected_promise.set_value(service);
            co_await service->run(false);
        };
        runtime.spawn(connect());
        TEST_REQUIRE(accepted_future.wait_for(5s) == std::future_status::ready);
        TEST_REQUIRE(connected_future.wait_for(5s) == std::future_status::ready);
        auto       accepted  = accepted_future.get();
        auto       connected = connected_future.get();
        const bool arrived   = delivered_future.wait_for(10s) == std::future_status::ready;
        const auto saved     = connected->bytes_compressed();
        const auto sent      = connected->bytes_outgoing();
        const bool alive     = accepted->is_active() && connected->is_active();

        const std::string zeros(72 * 1024 * 1024, '\0');
        std::string       bomb(ZSTD_compressBound(zeros.size()), '\0');
        bomb.resize(ZSTD_compress(bomb.data(), bomb.size(), zeros.data(), zeros.size(), 3));
        connected->send_message(bytes_of(bomb), SocketService::Priority::High);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (accepted->is_active() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        const bool refused = !accepted->is_active() && received.load() == payloads.size();
        accepted->close_connection();
        connected->close_connection();
        TEST_REQUIRE(accepted->wait_closed(5s));
        TEST_REQUIRE(connected->wait_closed(5s));
        runtime.stop();
        std::printf("packing kept %lld bytes off the wire, %lld went\n",
                    static_cast<long long>(saved),
                    static_cast<long long>(sent));
        std::fflush(stdout);
        TEST_REQUIRE(arrived && same.load() && alive);
        TEST_REQUIRE(saved > static_cast<std::int64_t>(text.size() / 2));
        TEST_REQUIRE(refused);
    }

    void check_ingress() {
        const auto original  = std::filesystem::current_path();
        const auto directory = std::filesystem::temp_directory_path()
                               / ("extrachain-network-ingress-" + Utils::generate_random_hex(8));
        std::filesystem::create_directories(directory);
        std::filesystem::current_path(directory);
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        Actor<KeyPrivate> owner;
        owner.create(ActorType::User);
        node->account_controller()->create_profile("network-ingress", ActorType::User, owner);
        const auto listening_deadline = std::chrono::steady_clock::now() + 5s;
        while (!node->network_runtime().listening() && std::chrono::steady_clock::now() < listening_deadline)
            std::this_thread::sleep_for(10ms);
        TEST_REQUIRE(node->network_runtime().listening());
        const auto     port = node->network_runtime().listen({}, {}).value();
        Context        peer;
        NetworkRuntime remote({ .io_threads = 2, .storage_threads = 1, .compute_threads = 1 });
        std::promise<WebSocketService::Service> connection;
        auto                                    connection_future = connection.get_future();
        std::promise<void>                      activated;
        auto                                    activated_future = activated.get_future();
        auto                                    connect          = [&]() -> asio::awaitable<void> {
            auto result = co_await WebSocketService::connect(remote, "127.0.0.1", port, peer);
            TEST_REQUIRE(result.has_value());
            auto service          = result.value();
            service->on_activated = [&](SocketService::Ptr) {
                activated.set_value();
            };
            connection.set_value(service);
            co_await service->run(false);
        };
        remote.spawn(connect());
        TEST_REQUIRE(connection_future.wait_for(5s) == std::future_status::ready);
        auto service = connection_future.get();
        TEST_REQUIRE(activated_future.wait_for(5s) == std::future_status::ready);
        std::promise<void> frozen, resume;
        auto               frozen_future = frozen.get_future();
        asio::post(node->serial_executor(), [signal = resume.get_future().share(), &frozen] {
            frozen.set_value();
            signal.wait();
        });
        TEST_REQUIRE(frozen_future.wait_for(5s) == std::future_status::ready);
        const SocketService::Data payload(128, 'x');
        for (unsigned batch = 0; batch < 128 && service->is_active(); ++batch) {
            for (unsigned i = 0; i < 16; ++i)
                service->send_message(payload, SocketService::Priority::Normal);
            const auto deadline = std::chrono::steady_clock::now() + 1s;
            while (service->pending_bytes() != 0 && service->is_active()
                   && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
        }
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (service->is_active() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(10ms);
        const bool overflow_closed = !service->is_active();
        resume.set_value();
        service->close_connection();
        TEST_REQUIRE(service->wait_closed(5s));
        remote.stop();
        node.reset();
        std::filesystem::current_path(original);
        std::filesystem::remove_all(directory);
        TEST_REQUIRE(!overflow_closed);
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    TestSupport::Runner runner;
    runner.run("queued bytes before strand dispatch", [] {
        check_queue(true);
    });
    runner.run("concurrent queue admission", [] {
        check_queue(false);
    });
    runner.run("queue drain and byte accounting", [] {
        check_queue(false, true);
    });
    runner.run("incompressible bulk data drains under producer backpressure", [] {
        check_queue(false, true, true);
    });
    runner.run("retained frame resumes after backpressure", [] {
        check_read_backpressure(false);
    });
    runner.run("close cancels a reader waiting for capacity", [] {
        check_read_backpressure(true);
    });
    runner.run("a wait for the end of a connection does not miss its signal", [] {
        check_close_signal();
    });
    runner.run("read buffer returns a large message's memory", [] {
        check_read_buffer_release();
    });
    runner.run("packed and plain messages arrive the same, a bomb closes the link", [] {
        check_packing();
    });
    runner.run("bounded inbound dispatch while the consumer is stalled", [] {
        check_ingress();
    });
    return runner.result();
}
