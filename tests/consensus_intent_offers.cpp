#include "chain/actor_index.h"
#include "chain/dag.h"
#include "consensus/consensus_service.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void snapshot_received(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            service.light_snapshot_received_ = std::chrono::steady_clock::now();
        }
    };
} // namespace ExtraChain::Consensus

class DagAdmissionTestFixture {
public:
    static void forget_light_request(Dag& dag) {
        std::lock_guard lock(dag.light_response_mutex_);
        dag.pending_light_response_.reset();
    }
};

using namespace ExtraChain::Consensus;
using namespace std::chrono_literals;

namespace {
    // A connected peer that keeps what the node sends to it
    class PeerSocket final : public SocketService {
    public:
        PeerSocket(PeerContext& context, std::string identifier, bool reads_offers, bool light = false)
            : SocketService(context) {
            identifier_ = std::move(identifier);
            peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
            peer_meta_.capabilities.insert(std::string(SHADOW_RELAY_CAPABILITY));
            peer_meta_.dag_version = CURRENT_DAG_VERSION;
            if (reads_offers) {
                peer_meta_.capabilities.insert(std::string(SHADOW_INTENT_OFFER_CAPABILITY));
                peer_meta_.capabilities.insert(std::string(CHAIN_MODE_CAPABILITY));
            }
            set_keeps_chain(!light);
            activated_.store(true);
            mode_ = SocketMode::Full;
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "intent-offers-test";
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
            TEST_REQUIRE(bytes.size() >= crypto_sign_BYTES);
            const auto body = MessagePack::deserialize<MessageBody>(
                std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size() - crypto_sign_BYTES));
            TEST_REQUIRE(body.has_value());
            std::lock_guard lock(received_mutex_);
            received_[body.value().message_type].push_back(body.value().data);
        }
        std::vector<std::string> take(MessageType type) {
            std::lock_guard lock(received_mutex_);
            return std::exchange(received_[type], {});
        }

    private:
        std::mutex                                      received_mutex_;
        std::map<MessageType, std::vector<std::string>> received_;
    };

    IntentEnvelope proof_sized(const ActorId&           network,
                               const Actor<KeyPrivate>& sender,
                               std::uint64_t            nonce,
                               std::size_t              bytes) {
        const std::string metadata(bytes, 'x');
        const auto        intent = make_intent(TransactionIntentV2 { .network_id    = network,
                                                                     .sender        = sender.id(),
                                                                     .receiver      = network,
                                                                     .token         = sender.id(),
                                                                     .amount        = "1",
                                                                     .operation     = IntentOperation::Transfer,
                                                                     .account_nonce = nonce,
                                                                     .expires_after_height = 1'000 },
                                        metadata,
                                        sender);
        TEST_REQUIRE(intent.has_value());
        return IntentEnvelope { intent.value(), metadata };
    }
} // namespace

// A storage proof of 50 KB went whole from every node to every peer, about ten copies to each, and to the light
// clients, which cannot use it. Now its hash goes, and a peer that lacks the intent asks one that has it
int main() {
    constexpr std::uint64_t ActivationSection = 2 * ShadowSectionInterval;
    constexpr std::uint64_t Boundary          = ShadowSectionInterval;
    const auto              original          = std::filesystem::current_path();
    const auto              directory =
        std::filesystem::temp_directory_path() / ("extrachain-intent-offers-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    auto& dag     = *node->dag();
    auto& service = *node->consensus();
    dag.set_mode(DagMode::Full);
    Actor<KeyPrivate> actor, network;
    actor.create(ActorType::User);
    network.create(ActorType::Service);
    node->account_controller()->create_profile("intent-offers", ActorType::User, actor);
    for (std::uint64_t section = 0; section <= Boundary + 5; ++section) {
        Transaction reward;
        reward.set_sender(actor.id());
        reward.set_receiver(actor.id());
        reward.set_token(actor.id());
        reward.set_type(TransactionType::Reward);
        reward.set_amount(BigNumberFloat("1"));
        reward.set_section(SectionId(section));
        reward.set_timestamp(section + 1);
        TEST_REQUIRE(reward.sign(actor));
        TEST_REQUIRE(dag.save_transaction(reward));
    }
    dag.flush_admission();
    dag.set_status(DagStatus::Ready);
    std::vector<OpenConsensus::Participant> participants;
    for (std::size_t index = 0; index < 4; ++index) {
        participants.push_back(OpenConsensus::random_participant(network.id(), "peer-" + std::to_string(index)));
    }
    OpenConsensus::install(directory / "consensus",
                           OpenConsensus::make_start(network.id(),
                                                     participants,
                                                     ActivationSection,
                                                     std::string(64, 'a')));
    node->actor_index()->set_network_id(network.id());
    node->activate_consensus();
    TEST_REQUIRE(service.active());

    auto first  = std::make_shared<PeerSocket>(*node->network(), "peer-0", true);
    auto second = std::make_shared<PeerSocket>(*node->network(), "peer-1", true);
    auto old    = std::make_shared<PeerSocket>(*node->network(), "peer-2", false);
    auto light  = std::make_shared<PeerSocket>(*node->network(), "phone", true, true);
    const std::vector<SocketService::Ptr> all { first, second, old, light };
    {
        auto connections = *node->network()->connections();
        connections->insert(all.begin(), all.end());
    }
    const auto deliver = [&](MessageType type, MessageStatus status, const auto& value, const std::string& from) {
        Responder responder(node->network());
        responder.add_identifier(from);
        service.receive_network_message(type, status, MessagePack::serialize(value), responder, from);
    };
    using Hashes = std::vector<std::string>;

    // A light client is no peer of the chain
    const auto full = node->network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY);
    TEST_REQUIRE_EQ(full.size(), 3U);
    TEST_REQUIRE(std::ranges::find(full, "phone") == full.end());

    // An own large intent: its hash to the peers that read offers, all of it to an old one, nothing to the phone
    const auto own      = proof_sized(network.id(), actor, 1, 50'000);
    const auto own_hash = hash_intent(own.intent);
    TEST_REQUIRE(service.submit_intent(own).has_value());
    for (const auto& peer : { first, second }) {
        TEST_REQUIRE(peer->take(MessageType::ConsensusIntent).empty());
        const auto offers = peer->take(MessageType::ConsensusIntentOffer);
        TEST_REQUIRE_EQ(offers.size(), 1U);
        TEST_REQUIRE_EQ(MessagePack::deserialize<Hashes>(offers.front()).value(), Hashes { own_hash });
    }
    TEST_REQUIRE_EQ(old->take(MessageType::ConsensusIntent).size(), 1U);
    TEST_REQUIRE(old->take(MessageType::ConsensusIntentOffer).empty());
    TEST_REQUIRE(light->take(MessageType::ConsensusIntent).empty());
    TEST_REQUIRE(light->take(MessageType::ConsensusIntentOffer).empty());

    // Whoever lacks it gets it
    deliver(MessageType::ConsensusIntentRequest, MessageStatus::Request, Hashes { own_hash }, "peer-1");
    const auto answered = second->take(MessageType::ConsensusIntent);
    TEST_REQUIRE_EQ(answered.size(), 1U);
    TEST_REQUIRE_EQ(hash_intent(MessagePack::deserialize<IntentEnvelope>(answered.front()).value().intent),
                    own_hash);
    TEST_REQUIRE(first->take(MessageType::ConsensusIntent).empty());
    deliver(MessageType::ConsensusIntentRequest,
            MessageStatus::Request,
            Hashes { std::string(64, 'b') },
            "peer-1");
    TEST_REQUIRE(second->take(MessageType::ConsensusIntent).empty());

    // A small one goes whole, but not to the phone
    const auto small = proof_sized(network.id(), actor, 2, 100);
    TEST_REQUIRE(service.submit_intent(small).has_value());
    TEST_REQUIRE_EQ(first->take(MessageType::ConsensusIntent).size(), 1U);
    TEST_REQUIRE(first->take(MessageType::ConsensusIntentOffer).empty());
    TEST_REQUIRE(light->take(MessageType::ConsensusIntent).empty());

    // Two peers offer one intent: only the first is asked
    const auto foreign      = proof_sized(network.id(), actor, 3, 50'000);
    const auto foreign_hash = hash_intent(foreign.intent);
    deliver(MessageType::ConsensusIntentOffer,
            MessageStatus::NoStatus,
            Hashes { foreign_hash, own_hash },
            "peer-0");
    deliver(MessageType::ConsensusIntentOffer, MessageStatus::NoStatus, Hashes { foreign_hash }, "peer-1");
    const auto asked = first->take(MessageType::ConsensusIntentRequest);
    TEST_REQUIRE_EQ(asked.size(), 1U);
    TEST_REQUIRE_EQ(MessagePack::deserialize<Hashes>(asked.front()).value(), Hashes { foreign_hash });
    TEST_REQUIRE(second->take(MessageType::ConsensusIntentRequest).empty());

    // It stays silent: the second one is asked
    Hashes     again;
    const auto until = std::chrono::steady_clock::now() + 10s;
    while (again.empty() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(20ms);
        again = second->take(MessageType::ConsensusIntentRequest);
    }
    TEST_REQUIRE_EQ(again.size(), 1U);
    TEST_REQUIRE_EQ(MessagePack::deserialize<Hashes>(again.front()).value(), Hashes { foreign_hash });

    // The intent that came is offered further, and not back to its source
    deliver(MessageType::ConsensusIntent, MessageStatus::NoStatus, foreign, "peer-1");
    TEST_REQUIRE_EQ(first->take(MessageType::ConsensusIntentOffer).size(), 1U);
    TEST_REQUIRE(second->take(MessageType::ConsensusIntentOffer).empty());
    TEST_REQUIRE_EQ(old->take(MessageType::ConsensusIntent).size(), 2U); // The small one and this one
    deliver(MessageType::ConsensusIntent, MessageStatus::NoStatus, foreign, "peer-0");
    TEST_REQUIRE(second->take(MessageType::ConsensusIntentOffer).empty());
    deliver(MessageType::ConsensusIntentOffer, MessageStatus::NoStatus, Hashes { foreign_hash }, "peer-0");
    TEST_REQUIRE(first->take(MessageType::ConsensusIntentRequest).empty());

    // Hashes that are none ask for nothing
    deliver(MessageType::ConsensusIntentOffer, MessageStatus::NoStatus, Hashes { "zz" }, "peer-0");
    deliver(MessageType::ConsensusIntentOffer,
            MessageStatus::NoStatus,
            Hashes(65, std::string(64, 'c')),
            "peer-0");
    TEST_REQUIRE(first->take(MessageType::ConsensusIntentRequest).empty());

    // A node that turns light tells it once to each peer that reads it
    TEST_REQUIRE(first->take(MessageType::ChainMode).empty());
    dag.set_mode(DagMode::Light);
    dag.set_mode(DagMode::Light);
    const auto told = first->take(MessageType::ChainMode);
    TEST_REQUIRE_EQ(told.size(), 1U);
    TEST_REQUIRE(!MessagePack::deserialize<bool>(told.front()).value());
    TEST_REQUIRE(old->take(MessageType::ChainMode).empty());

    // Its snapshot of all balances is asked of three peers, and of one while they come one after another
    const auto asked_for_snapshot = [&] {
        DagAdmissionTestFixture::forget_light_request(dag);
        dag.start_check();
        std::vector<std::string> peers;
        for (const auto& peer : { first, second, old, light }) {
            if (!peer->take(MessageType::DagLightData).empty()) {
                peers.push_back(peer->identifier());
            }
        }
        return peers;
    };
    TEST_REQUIRE_EQ(asked_for_snapshot().size(), 3U);
    ConsensusStateTestFixture::snapshot_received(service);
    const auto one     = asked_for_snapshot();
    const auto another = asked_for_snapshot();
    TEST_REQUIRE(one.size() == 1 && another.size() == 1 && one != another);

    dag.set_mode(DagMode::Full);
    TEST_REQUIRE_EQ(first->take(MessageType::ChainMode).size(), 1U);

    {
        auto connections = *node->network()->connections();
        for (const auto& peer : all) {
            connections->erase(peer);
        }
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("INTENT OFFERS: pass\n");
    return 0;
}
