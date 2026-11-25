"""Compile actual Responder/setup/Custom code with DB and decoding observers."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class CustomReputationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which(os.environ.get('RACCOON_TEST_CXX', 'c++'))
        if not compiler:
            raise unittest.SkipTest('a C++20 compiler is required')
        root = Path(os.environ.get('RACCOON_TEST_SOURCE_ROOT', Path(__file__).resolve().parents[1]))
        source = (root / 'sources/network/network_manager.cpp').read_text(encoding='utf-8')
        header = (root / 'headers/network/network_manager.h').read_text(encoding='utf-8')
        start = source.index('void NetworkManager::message_received(')
        pipelined = 'void NetworkManager::resume_received(' in source
        pending = ''
        if pipelined:
            pending = source[source.index('struct NetworkManager::PendingReceive {'):start]
            setup_start = source.index('    auto pending = std::make_shared<PendingReceive>', start)
            resume_start = source.index('void NetworkManager::resume_received(', setup_start)
            dispatch_start = source.index('void NetworkManager::dispatch_received(', resume_start)
            custom_start = source.index('    case MessageType::Custom:', dispatch_start)
            setup = source[setup_start:resume_start]
            resume = source[resume_start:dispatch_start]
            dispatch = source[dispatch_start:custom_start]
            implementation = setup + resume + dispatch
        else:
            setup_start = source.index('    Responder responder(this);', start)
            setup = source[setup_start:source.index('#ifdef QT_DEBUG', setup_start)]
            increment_start = source.index('    if (send_type == SendMode::Broadcast', setup_start)
            increment = source[increment_start:source.index('    // try {', increment_start)]
            custom_start = source.index('    case MessageType::Custom:', increment_start)
            implementation = setup + increment + '\n    switch (type) {\n'
        custom = source[custom_start:source.index('    case MessageType::ShareConnections:', custom_start)]
        responder_start = header.index('class Responder {')
        responder = header[responder_start:header.index('\n};', responder_start) + 3]
        cls.temporary = tempfile.TemporaryDirectory(prefix='custom-reputation-regression-')
        cls.addClassCleanup(cls.temporary.cleanup)
        folder = Path(cls.temporary.name)
        cpp = folder / 'fixture.cpp'
        cls.binary = folder / ('fixture.exe' if os.name == 'nt' else 'fixture')
        cpp.write_text(r'''
#include <optional>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <map>
#include <unordered_set>
#include <vector>
#define emit
enum class MessageType { Custom, ShareConnections, NewActor, Actor, Actors, ActorsHash,
                         RequestDfsSize, ResponseDfsSize };
enum class SendMode { Broadcast, Focused };
enum class MessageStatus { NoStatus, Request, Response };
struct NodeId { int actor_id; std::string node_identifier; };
struct CustomMessage { std::string body; std::string app; std::string data; };
inline constexpr std::size_t MaxTaggedCustomBytes = 16 * 1024;
struct MessageBody {
    MessageType message_type;
    SendMode send_type;
    MessageStatus status;
    std::string data, message_id;
};
struct NetworkPackageStorage {
    const MessageBody msg_body;
    const std::string prev_identifier, sign;
    NetworkPackageStorage(const MessageBody& body, const std::string& id, const std::string& signature)
        : msg_body(body), prev_identifier(id), sign(signature) {}
};
class NetworkManager;
std::string generate_message_id() { return "unused-synthetic-id"; }
std::string g_custom_app;
std::size_t g_custom_data_size = 0;
namespace MessagePack {
template<class T> std::string serialize(const T&) { return {}; }
template<class T> std::optional<T> deserialize(const std::string& body) {
    if (body == "invalid") { return std::nullopt; }
    T value{body};
    if constexpr (requires { value.app; }) { value.app = g_custom_app; value.data.assign(g_custom_data_size, 'x'); }
    return value;
}
}
int warnings = 0;
// Timing is independently tested; this observer tests DB and responder semantics only.
struct ReceiveStageTimer { explicit ReceiveStageTimer(const char*, int = -1) {} };
std::atomic<bool> node_enabled{true};
template<class... T> void eWarning(const char*, T&&...) { ++warnings; }
void require(bool ok) { if (!ok) { throw std::runtime_error("dispatch contract"); } }
''' + responder + r'''
struct ReputationObserver {
    int value = 7, reads = 0, writes = 0;
    bool unavailable = false;
    std::optional<int> cached;
    std::optional<int> cached_luminance(const NodeId&) { return cached; }
    std::vector<std::string> order;
    int read_luminance(const NodeId&) {
        ++reads;
        order.push_back("read");
        if (unavailable) { throw std::runtime_error("unexpected database access"); }
        return value;
    }
    void increment(const NodeId&) {
        ++writes;
        order.push_back("increment");
        if (unavailable) { throw std::runtime_error("unexpected database access"); }
        ++value;
    }
};
struct Node {
    bool is_custom_app_ = true;
    ReputationObserver reputation;
    ReputationObserver* luminance_manager() { return &reputation; }
};
struct QueueObserver {
    using Task = std::pair<std::function<void()>, std::function<void()>>;
    std::deque<Task> pending;
    int errors = 0;
    template<class W, class C> void defer(W work, C continuation) { pending.emplace_back(work, continuation); }
    void one() {
        require(!pending.empty());
        auto task = std::move(pending.front());
        pending.pop_front();
        try { task.first(); task.second(); } catch (...) { ++errors; }
    }
    void drain() {
        for (int limit = 0; !pending.empty() && limit < 32; ++limit) { one(); }
        require(pending.empty());
    }
};
struct TrafficObserver { void add_bytes_received(const std::string&, std::size_t) {} };
class NetworkManager {
public:
    struct PendingReceive;
    Node* node;
    QueueObserver queue;
    QueueObserver* receive_queue_ = &queue;
    TrafficObserver traffic;
    TrafficObserver* calculate_traffic_ = &traffic;
    std::string first_node_ = "synthetic-bootstrap";
    int emitted = 0, forwarded = 0;
    std::map<std::string, bool> claims;
    std::optional<bool> custom_app_claim(const std::string& app) const {
        const auto it = claims.find(app);
        if (it == claims.end()) { return std::nullopt; }
        return it->second;
    }
    std::optional<Responder> non_custom;
    explicit NetworkManager(Node* value) : node(value) {}
    void customMessageReceived(const NetworkPackageStorage& package, const CustomMessage& custom) {
        require(package.msg_body.message_id == "synthetic-id" && package.prev_identifier == "synthetic-connection");
        require(custom.body == "payload");
        ++emitted;
    }
    void send_broadcast_message_further(const NetworkPackageStorage& package) {
        require(package.msg_body.message_id == "synthetic-id" && package.prev_identifier == "synthetic-connection");
        ++forwarded;
    }
    void dispatch(MessageType, SendMode, bool, bool, MessageStatus = MessageStatus::NoStatus);
    void resume_received(const std::shared_ptr<PendingReceive>&);
    void dispatch_received(const PendingReceive&);
};
''' + pending + r'''
void NetworkManager::dispatch(MessageType type, SendMode send_type, bool is_luminance, bool valid, MessageStatus status) {
    const std::string message_id = "synthetic-id", identifier = "synthetic-connection", ip = "synthetic-peer";
    const NodeId node_id{11, "synthetic-node"};
    const std::string serialized = valid ? "payload" : "invalid";
    const std::string sign(64, 's');
    const std::string message = serialized + sign;
    const MessageBody message_body{type, send_type, status, serialized, message_id};
    const NetworkPackageStorage package_data{message_body, identifier, sign};
''' + implementation + custom + r'''
    default: non_custom = responder; break;
    }
}
int main(int argc, char** argv) {
    if (argc != 2) { return 3; }
    try {
        const std::string mode = argv[1];
        if (mode == "custom-local" || mode == "custom-forward" || mode == "custom-invalid") {
            for (bool root : {false, true}) {
                for (auto send : {SendMode::Broadcast, SendMode::Focused}) {
                    for (bool app : {false, true}) {
                        Node node;
                        node.is_custom_app_ = mode == "custom-invalid" ? app : mode == "custom-local";
                        node.reputation.unavailable = true;
                        NetworkManager manager(&node);
                        warnings = 0;
                        manager.dispatch(MessageType::Custom, send, root, mode != "custom-invalid");
                        manager.queue.drain();
                        require(node.reputation.reads == 0 && node.reputation.writes == 0);
                        require(!manager.non_custom.has_value());
                        require(manager.emitted == (mode == "custom-local" ? 1 : 0));
                        require(manager.forwarded == (mode == "custom-forward" ? 1 : 0));
                        require(warnings == (mode == "custom-invalid" ? 1 : 0));
                    }
                }
            }
        } else if (mode == "custom-tagged-oversize") {
            for (auto send : {SendMode::Broadcast, SendMode::Focused}) {
                for (bool claimed : {false, true}) {
                    Node node;
                    node.reputation.unavailable = true;
                    NetworkManager manager(&node);
                    g_custom_app       = "secret-chat/1";
                    g_custom_data_size = MaxTaggedCustomBytes + 1;
                    if (claimed) { manager.claims["secret-chat/1"] = true; }
                    warnings = 0;
                    manager.dispatch(MessageType::Custom, send, false, true);
                    manager.queue.drain();
                    g_custom_app.clear();
                    g_custom_data_size = 0;
                    require(manager.emitted == 0 && manager.forwarded == 0 && warnings == 1);
                }
            }
        } else if (mode == "custom-tagged-relay" || mode == "custom-tagged-quiet"
                   || mode == "custom-tagged-unclaimed") {
            for (bool root : {false, true}) {
                for (auto send : {SendMode::Broadcast, SendMode::Focused}) {
                    for (bool app : {false, true}) {
                        Node node;
                        node.is_custom_app_ = app;
                        node.reputation.unavailable = true;
                        NetworkManager manager(&node);
                        g_custom_app = "secret-chat/1";
                        if (mode == "custom-tagged-relay") { manager.claims["secret-chat/1"] = true; }
                        if (mode == "custom-tagged-quiet") { manager.claims["secret-chat/1"] = false; }
                        if (mode == "custom-tagged-unclaimed") { manager.claims["other/1"] = true; }
                        manager.dispatch(MessageType::Custom, send, root, true);
                        manager.queue.drain();
                        g_custom_app.clear();
                        const bool claimed = mode != "custom-tagged-unclaimed";
                        require(manager.emitted == (claimed ? 1 : 0));
                        require(manager.forwarded == (mode == "custom-tagged-quiet" ? 0 : 1));
                        require(!manager.non_custom.has_value());
                    }
                }
            }
        } else if (mode == "unused-focused" || mode == "unused-broadcast"
                   || mode == "unused-write-failure" || mode == "unused-shutdown") {
            for (auto type : {MessageType::NewActor, MessageType::Actor, MessageType::Actors,
                              MessageType::ActorsHash, MessageType::RequestDfsSize, MessageType::ResponseDfsSize}) {
                for (auto status : {MessageStatus::NoStatus, MessageStatus::Request, MessageStatus::Response}) {
                    for (bool root : {false, true}) {
                        Node node;
                        const bool focused = mode == "unused-focused";
                        const bool failure = mode == "unused-write-failure";
                        const bool shutdown = mode == "unused-shutdown";
                        node_enabled = !shutdown;
                        node.reputation.unavailable = focused || failure;
                        NetworkManager manager(&node);
                        manager.dispatch(type, focused ? SendMode::Focused : SendMode::Broadcast, root, true, status);
                        if (!focused) { require(!manager.non_custom); }
                        require(node.reputation.reads == 0 && node.reputation.writes == 0);
                        manager.queue.drain();
                        require(node.reputation.reads == 0);
                        require(node.reputation.writes == (!focused && !shutdown ? 1 : 0));
                        require(manager.queue.errors == (failure ? 1 : 0));
                        require(manager.non_custom.has_value() == (!failure && !shutdown));
                        require(manager.emitted == 0 && manager.forwarded == 0);
                        if (manager.non_custom) {
                            require(manager.non_custom->message_id() == "synthetic-id");
                            require(manager.non_custom->identifiers() == std::unordered_set<std::string>{"synthetic-connection"});
                        }
                    }
                }
            }
        } else if (mode == "non-custom-focused" || mode == "non-custom-broadcast") {
            for (int value : {-1, 0, 1, 7}) {
                for (bool root : {false, true}) {
                    Node node;
                    node.reputation.value = value;
                    NetworkManager manager(&node);
                    const bool broadcast = mode == "non-custom-broadcast";
                    manager.dispatch(MessageType::ShareConnections,
                                     broadcast ? SendMode::Broadcast : SendMode::Focused, root, true);
                    manager.queue.drain();
                    require(manager.non_custom.has_value());
                    const auto& responder = *manager.non_custom;
                    require(responder.luminance() == (value == -1 ? 1 : value) * (root ? 10 : 1));
                    require(responder.node_id().actor_id == 11 && responder.node_id().node_identifier == "synthetic-node");
                    require(responder.message_id() == "synthetic-id" && responder.ip() == "synthetic-peer");
                    require(responder.identifiers() == std::unordered_set<std::string>{"synthetic-connection"});
                    const std::vector<std::string> expected = broadcast ? std::vector<std::string>{"read", "increment"}
                                                                        : std::vector<std::string>{"read"};
                    require(node.reputation.order == expected && node.reputation.reads == 1);
                    require(node.reputation.writes == (broadcast ? 1 : 0));
                    require(manager.emitted == 0 && manager.forwarded == 0);
                }
            }
        } else if (mode == "cached-focused" || mode == "cached-broadcast" || mode == "cached-shutdown") {
            for (int value : {-1, 0, 1, 7}) {
                for (bool root : {false, true}) {
                    Node node;
                    node.reputation.value = value;
                    node.reputation.cached = value;
                    const bool broadcast = mode == "cached-broadcast";
                    node.reputation.unavailable = !broadcast;
                    node_enabled = mode != "cached-shutdown";
                    NetworkManager manager(&node);
                    manager.dispatch(MessageType::ShareConnections,
                                     broadcast ? SendMode::Broadcast : SendMode::Focused, root, true);
                    require(node.reputation.reads == 0 && node.reputation.writes == 0);
                    if (broadcast) { require(!manager.non_custom); }
                    manager.queue.drain();
                    require(manager.queue.errors == 0);
                    require(node.reputation.writes == (broadcast ? 1 : 0));
                    if (node_enabled) {
                        require(manager.non_custom.has_value());
                        require(manager.non_custom->luminance() == (value == -1 ? 1 : value) * (root ? 10 : 1));
                    } else {
                        require(!manager.non_custom);
                    }
                }
            }
        } else if (mode == "interleaved") {
            Node node;
            NetworkManager manager(&node);
            manager.dispatch(MessageType::ShareConnections, SendMode::Broadcast, true, true);
            manager.queue.drain();
            require(manager.non_custom->luminance() == 70);
            const auto order = node.reputation.order;
            manager.dispatch(MessageType::Custom, SendMode::Broadcast, true, true);
            manager.queue.drain();
            node.is_custom_app_ = false;
            manager.dispatch(MessageType::Custom, SendMode::Focused, false, true);
            manager.queue.drain();
            require(node.reputation.order == order && node.reputation.reads == 1 && node.reputation.writes == 1);
            require(manager.emitted == 1 && manager.forwarded == 1);
        } else if (mode == "deferred" || mode == "shutdown-after-read" || mode == "shutdown-after-write") {
            Node node;
            NetworkManager manager(&node);
            manager.dispatch(MessageType::ShareConnections, SendMode::Broadcast, false, true);
            require(node.reputation.reads == 0 && node.reputation.writes == 0 && !manager.non_custom);
            if (mode == "shutdown-after-read") { node_enabled = false; }
            manager.queue.one();
            require(node.reputation.reads == 1 && node.reputation.writes == 0 && !manager.non_custom);
            if (mode == "shutdown-after-write") { node_enabled = false; }
            manager.queue.drain();
            if (mode == "shutdown-after-read") {
                require(node.reputation.writes == 0 && !manager.non_custom);
            } else if (mode == "shutdown-after-write") {
                require(node.reputation.writes == 1 && !manager.non_custom);
            } else {
                require(node.reputation.writes == 1 && manager.non_custom->luminance() == 7);
            }
        } else if (mode == "read-failure") {
            Node node;
            node.reputation.unavailable = true;
            NetworkManager manager(&node);
            manager.dispatch(MessageType::ShareConnections, SendMode::Broadcast, false, true);
            manager.queue.drain();
            require(manager.queue.errors == 1 && node.reputation.writes == 0 && !manager.non_custom);
            node.reputation.unavailable = false;
            manager.dispatch(MessageType::ShareConnections, SendMode::Broadcast, false, true);
            manager.queue.drain();
            require(manager.queue.errors == 1 && node.reputation.writes == 1 && manager.non_custom->luminance() == 7);
        } else { return 3; }
        return 0;
    } catch (...) { return 2; }
}
''', encoding='utf-8')
        if Path(compiler).name.lower() in ('cl', 'cl.exe'):
            command = [compiler, '/nologo', '/std:c++20', '/EHsc', '/O2', str(cpp), '/Fe:' + str(cls.binary)]
        else:
            command = [compiler, '-std=c++20', '-O2', str(cpp), '-o', str(cls.binary)]
        result = subprocess.run(command, cwd=folder, capture_output=True, text=True, timeout=60)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def test_custom_and_non_custom_dispatch(self):
        for mode in ('custom-local', 'custom-forward', 'custom-invalid', 'custom-tagged-relay',
                     'custom-tagged-quiet', 'custom-tagged-unclaimed', 'custom-tagged-oversize', 'non-custom-focused',
                     'non-custom-broadcast', 'interleaved', 'deferred', 'shutdown-after-read',
                     'shutdown-after-write', 'read-failure', 'cached-focused', 'cached-broadcast',
                     'cached-shutdown', 'unused-focused', 'unused-broadcast',
                     'unused-write-failure', 'unused-shutdown'):
            with self.subTest(mode=mode):
                result = subprocess.run([str(self.binary), mode], capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, mode + ': ' + result.stderr)


if __name__ == '__main__':
    unittest.main()
