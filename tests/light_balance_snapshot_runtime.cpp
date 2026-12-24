#include "chain/actor_index.h"
#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "test_support.h"
#include "consensus/balance_snapshot.h"
#include "consensus/consensus_service.h"
#include "consensus/shadow_consensus.h"
#include "utils/file_io.h"
#include <atomic>
#include <future>
#include <chrono>
#include <thread>

namespace {
    class Peer final : public SocketService {
    public:
        explicit Peer(PeerContext &context)
            : SocketService(context) {
            identifier_ = std::string(64, 'a');
            activated_  = true;
            peer_meta_  = PeerMeta { };
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "test";
        }
        Network::Protocol protocol() const override {
            return Network::Protocol::WebSocket;
        }
        std::uint16_t port() const override {
            return 0;
        }
        std::uint16_t server_port() const override {
            return 0;
        }
        void flush() override {
        }
        void send_message(std::span<const std::uint8_t> bytes, Priority) override {
            if (bytes.size() <= crypto_sign_BYTES)
                return;
            const auto body = MessagePack::deserialize<MessageBody>(
                std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size() - crypto_sign_BYTES));
            if (body.has_value() && body.value().message_type == MessageType::DagLightData) {
                std::lock_guard lock(mutex_);
                last_request_ = body.value().message_id;
                last_light_ =
                    MessagePack::deserialize<ExtraChain::Consensus::LightSnapshotRequestV1>(body.value().data)
                        .value_or(ExtraChain::Consensus::LightSnapshotRequestV1 {});
            }
            if (body.has_value() && body.value().message_type == MessageType::ConsensusBootstrapRequest) {
                const auto request =
                    MessagePack::deserialize<ExtraChain::Consensus::ShadowBootstrapRequest>(body.value().data);
                std::lock_guard lock(mutex_);
                if (request.has_value())
                    asked_epochs_.push_back(request.value().after_epoch);
            }
        }
        void keep_chain() {
            peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
        }
        std::vector<std::uint64_t> asked_epochs() {
            std::lock_guard lock(mutex_);
            return asked_epochs_;
        }
        ExtraChain::Consensus::LightSnapshotRequestV1 last_light() {
            std::lock_guard lock(mutex_);
            return last_light_;
        }
        std::string last_request() {
            std::lock_guard lock(mutex_);
            return last_request_;
        }

    private:
        std::mutex                 mutex_;
        std::string                last_request_;
        ExtraChain::Consensus::LightSnapshotRequestV1 last_light_;
        std::vector<std::uint64_t> asked_epochs_;
    };
} // namespace

// A new phone takes the history of the epochs page by page. The next page was asked for with the next balance
// request only, half a minute later: after a year of epochs the first balance would come after an hour. One peer
// is enough
bool test_light_history_runtime(const ExtraChain::Consensus::BalanceSnapshotV2      &snapshot,
                                const ExtraChain::Consensus::BootstrapHistoryPageV1 &first_page,
                                const ExtraChain::Consensus::StartDocumentV1        &start) {
    using namespace ExtraChain::Consensus;
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-light-history-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    bool passed = false;
    try {
        Actor<KeyPrivate> account;
        account.create(ActorType::User);
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        node->account_controller()->create_profile("light-history", ActorType::User, account);
        node->actor_index()->set_network_id(start.network_id);
        TEST_REQUIRE(ShadowConsensus::write_start_document("consensus", start).has_value());
        node->dag()->set_mode(DagMode::Light);
        auto peer = std::make_shared<Peer>(*node->network());
        peer->keep_chain();
        node->network()->connections()->insert(peer);
        const auto asked = [&](std::size_t count) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (peer->asked_epochs().size() < count && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return peer->asked_epochs();
        };
        auto later                                  = snapshot;
        later.proof.finalized_proposal.header.epoch = 3;
        TEST_REQUIRE(!node->consensus()->accept_balance_snapshot(later));
        TEST_REQUIRE((asked(1) == std::vector<std::uint64_t> { 1 }));
        auto page             = first_page;
        page.next_after_epoch = page.entries.back().validators.epoch;
        ShadowBootstrapResponse response {
            .network_id   = start.network_id,
            .page         = page,
            .latest_epoch = 3,
        };
        Responder responder(node->network());
        responder.add_identifier(peer->identifier());
        WireFormat::Scope wire(WireFormat::wire());
        node->consensus()->receive_network_message(MessageType::ConsensusBootstrapResponse,
                                                   MessageStatus::Response,
                                                   MessagePack::serialize(response),
                                                   responder,
                                                   peer->identifier());
        TEST_REQUIRE((asked(2) == std::vector<std::uint64_t> { 1, 2 }));
        node->cleanUp();
        peer.reset();
        node.reset();
        passed = true;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "Light history runtime: %s\n", error.what());
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return passed;
}

bool test_balance_snapshot_runtime(const ExtraChain::Consensus::BalanceSnapshotV2 &snapshot,
                                   const ExtraChain::Consensus::BalanceSnapshotV2 &newer,
                                   const ExtraChain::Consensus::StartDocumentV1   &start) {
    using namespace ExtraChain::Consensus;
    struct Home {
        std::filesystem::path original  = std::filesystem::current_path();
        std::filesystem::path directory = std::filesystem::temp_directory_path()
                                          / ("extrachain-light-snapshot-" + Utils::generate_random_hex(8));
        Home() {
            std::filesystem::create_directories(directory);
            std::filesystem::current_path(directory);
        }
        ~Home() {
            std::filesystem::current_path(original);
            std::filesystem::remove_all(directory);
        }
    } home;
    try {
        Actor<KeyPrivate> account;
        account.create(ActorType::User);
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        node->account_controller()->create_profile("light-snapshot", ActorType::User, account);
        node->actor_index()->set_network_id(start.network_id);
        TEST_REQUIRE(ShadowConsensus::write_start_document("consensus", start).has_value());
        auto &dag = *node->dag();
        dag.set_mode(DagMode::Full);
        const Balances initial { { { account.id(), ActorId { } }, BigNumberFloat(7) } };
        TEST_REQUIRE(dag.cache().write_cached_balances(initial, SectionId(20)));
        dag.set_current_section(SectionId(20));
        dag.set_status(DagStatus::Ready);
        auto peer = std::make_shared<Peer>(*node->network());
        node->network()->connections()->insert(peer);
        Responder response(node->network());
        response.add_identifier(peer->identifier());
        response = response.with_new_message_id();
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        const auto        payload   = MessagePack::serialize(snapshot);
        const auto        unchanged = [&] {
            return dag.cache().section() == SectionId(20)
                   && dag.cache().read_cached_balance(account.id(), ActorId { }) == BigNumberFloat(7);
        };
        dag.network_response_light(payload, response);
        TEST_REQUIRE(unchanged());
        dag.set_mode(DagMode::Light);
        TEST_REQUIRE(!dag.state_projection_ready());
        dag.network_response_light(payload, response);
        TEST_REQUIRE(unchanged());
        dag.request_light(response);
        const auto request_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (peer->last_request().empty() && std::chrono::steady_clock::now() < request_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        TEST_REQUIRE(!peer->last_request().empty());
        response.set_message_id(peer->last_request());
        dag.network_response_light(payload, response.with_new_message_id());
        Responder foreign = response;
        foreign.remove_identifier(peer->identifier());
        foreign.add_identifier(std::string(64, 'b'));
        dag.network_response_light(payload, foreign);
        TEST_REQUIRE(unchanged());
        dag.network_response_light("invalid", response);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        TEST_REQUIRE(unchanged());
        auto forged = snapshot;
        forged.balances.begin()->second += BigNumberFloat(1);
        dag.network_response_light(MessagePack::serialize(forged), response);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        TEST_REQUIRE(unchanged() && !dag.state_projection_ready());
        std::promise<void> release_finished;
        const auto         released            = release_finished.get_future().share();
        auto               finished_entered    = std::make_shared<std::atomic_bool>(false);
        auto               finished_connection = dag.sync_finish_event().subscribe([finished_entered, released] {
            if (!finished_entered->exchange(true))
                released.wait_for(std::chrono::seconds(5));
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!dag.state_projection_ready() && std::chrono::steady_clock::now() < deadline) {
            dag.network_response_light(payload, response);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        TEST_REQUIRE(dag.state_projection_ready());
        TEST_REQUIRE(dag.cache().section() == SectionId(snapshot.proof.finalized_proposal.header.dag_section));
        TEST_REQUIRE(dag.cache().read_cached_balances().second == snapshot.balances);
        TEST_REQUIRE(node->network_id() == start.network_id);
        TEST_REQUIRE(!dag.read_section(SectionId(0)).has_value());
        dag.network_response_light(MessagePack::serialize(forged), response);
        TEST_REQUIRE(dag.cache().read_cached_balances().second == snapshot.balances);
        const auto request_again = [&] {
            const auto previous = peer->last_request();
            dag.request_light(response);
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (peer->last_request() == previous && std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            TEST_REQUIRE(peer->last_request() != previous);
            response.set_message_id(peer->last_request());
            return true;
        };
        const auto finished_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!finished_entered->load() && std::chrono::steady_clock::now() < finished_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        TEST_REQUIRE(finished_entered->load());
        TEST_REQUIRE(request_again());
        // The request names the height held here, and none of the wallets
        const auto held = snapshot.proof.finalized_proposal.header.height;
        TEST_REQUIRE(peer->last_light().format == 1 && peer->last_light().base_height == held
                     && peer->last_light().owners.empty());
        release_finished.set_value();
        // Changes that do not give the root: the whole list is asked for at once
        const auto changes = [&](std::uint64_t base, const Balances &rows) {
            auto answer     = newer;
            answer.balances = rows;
            return encode_light_answer(answer, base);
        };
        const auto wrong_request = peer->last_request();
        dag.network_response_light(changes(held, { { { account.id(), ActorId {} }, BigNumberFloat(3) } }),
                                   response);
        const auto wrong_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (peer->last_request() == wrong_request && std::chrono::steady_clock::now() < wrong_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        TEST_REQUIRE(peer->last_request() != wrong_request && peer->last_light().base_height == 0);
        TEST_REQUIRE(dag.cache().read_cached_balances().second == snapshot.balances);
        response.set_message_id(peer->last_request());
        // A row that is gone and nothing else
        dag.network_response_light(changes(held, { { { account.id(), ActorId {} }, BigNumberFloat(0) } }),
                                   response);
        const auto newer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const auto newer_section  = SectionId(newer.proof.finalized_proposal.header.dag_section);
        while (dag.cache().section() != newer_section && std::chrono::steady_clock::now() < newer_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        TEST_REQUIRE(dag.cache().section() == newer_section);
        TEST_REQUIRE(dag.cache().read_cached_balances().second == newer.balances);
        TEST_REQUIRE(request_again());
        TEST_REQUIRE(peer->last_light().base_height == newer.proof.finalized_proposal.header.height);
        // The wallets are named only while the user looks at the contracts
        node->consensus()->ask_light_contracts();
        TEST_REQUIRE(!node->consensus()->light_snapshot_request().owners.empty());
        dag.network_response_light(payload, response);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        TEST_REQUIRE(dag.cache().section() == newer_section);
        TEST_REQUIRE(dag.cache().read_cached_balances().second == newer.balances);
        const auto restored = LightClientVerifier::load("consensus/light-client.msgpack");
        TEST_REQUIRE(restored.has_value()
                     && restored.value().trusted_height() == newer.proof.finalized_proposal.header.height);
        node->cleanUp();
        peer.reset();
        node.reset();
        WireFormat::Scope legacy(WireFormat::Mode::Legacy);
        node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        TEST_REQUIRE(node->network_id().is_zero());
        TEST_REQUIRE(node->dag()->mode() == DagMode::Light && !node->dag()->state_projection_ready());
        const auto wrong_network = node->consensus()->activate(account.id());
        TEST_REQUIRE(!wrong_network.has_value() && wrong_network.error() == ConsensusError::InvalidNetwork);
        TEST_REQUIRE(node->network_id().is_zero());
        const auto activated = node->consensus()->activate(start.network_id);
        TEST_REQUIRE(activated.has_value() && !activated.value());
        TEST_REQUIRE(node->network_id() == start.network_id);
        TEST_REQUIRE(node->consensus()->requires_intent_v2());
        const TransactionIntentV2 transfer {
            .network_id = start.network_id,
            .sender     = account.id(),
            .receiver   = start.network_id,
            .token      = ActorId { },
            .amount     = "1",
            .operation  = IntentOperation::Transfer,
        };
        // The restored snapshot may be hours old, so its height cannot date a new request.
        const auto stale = node->consensus()->submit_local_intent(transfer, "", account);
        TEST_REQUIRE(!stale.has_value() && stale.error() == ConsensusError::NotReady);
        TEST_REQUIRE(!node->consensus()->accept_balance_snapshot(snapshot));
        TEST_REQUIRE(node->consensus()->accept_balance_snapshot(newer));
        const auto fresh = node->consensus()->submit_local_intent(transfer, "", account);
        TEST_REQUIRE(fresh.has_value() || fresh.error() != ConsensusError::NotReady);
        // Verifying a proof alone must not expose the cache before the atomic install.
        TEST_REQUIRE(!node->dag()->state_projection_ready());
        node->cleanUp();
        node.reset();
        // A light client upgraded across a protocol change restarts from the installed documents.
        {
            WireFormat::Scope stored_format(WireFormat::Mode::Canonical);
            auto              state = MessagePack::deserialize<LightClientStateV2>(
                             FileIo::read_all("consensus/light-client.msgpack").value())
                             .value();
            state.protocol_version = ProtocolVersion - 1;
            TEST_REQUIRE(
                FileIo::write_atomic("consensus/light-client.msgpack", MessagePack::serialize(state)).has_value());
        }
        node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        const auto upgraded = node->consensus()->activate(start.network_id);
        TEST_REQUIRE(upgraded.has_value() && !upgraded.value());
        TEST_REQUIRE(node->consensus()->accept_balance_snapshot(newer));
        node->cleanUp();
        node.reset();
        // A phone updated from protocol 8 kept a state of another layout and never activated
        TEST_REQUIRE(FileIo::write_atomic("consensus/light-client.msgpack",
                                          MessagePack::serialize(std::vector<std::string> { "protocol 8 state" }))
                         .has_value());
        node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        const auto unreadable = node->consensus()->activate(start.network_id);
        TEST_REQUIRE(unreadable.has_value() && !unreadable.value());
        TEST_REQUIRE(node->consensus()->accept_balance_snapshot(newer));
        node->cleanUp();
        node.reset();
        return true;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "Light snapshot runtime: %s\n", error.what());
        return false;
    }
}
