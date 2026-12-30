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

using namespace ExtraChain::Consensus;
using namespace std::chrono_literals;

namespace {
    // A connected peer that keeps what the node sends to it
    class PeerSocket final : public SocketService {
    public:
        PeerSocket(PeerContext& context, std::string identifier, bool reads_offers)
            : SocketService(context) {
            identifier_ = std::move(identifier);
            peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
            peer_meta_.capabilities.insert(std::string(SHADOW_RELAY_CAPABILITY));
            peer_meta_.dag_version = CURRENT_DAG_VERSION;
            if (reads_offers) {
                peer_meta_.capabilities.insert(std::string(SHADOW_RELAY_OFFER_CAPABILITY));
            }
            set_keeps_chain(true);
            activated_.store(true);
            mode_ = SocketMode::Full;
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "relay-offers-test";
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
} // namespace

// A block of 20 KB went whole from every node to every peer, about ten copies to each. Now its identifier goes,
// and a peer that lacks the block asks one that has it
int main() {
    constexpr std::uint64_t ActivationSection = 2 * ShadowSectionInterval;
    const auto              original          = std::filesystem::current_path();
    const auto              directory =
        std::filesystem::temp_directory_path() / ("extrachain-relay-offers-" + Utils::generate_random_hex(12));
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
    node->account_controller()->create_profile("relay-offers", ActorType::User, actor);
    for (std::uint64_t section = 0; section <= ShadowSectionInterval + 5; ++section) {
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
    auto start = OpenConsensus::make_start(network.id(), participants, ActivationSection, std::string(64, 'a'));
#ifdef EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION
    for (auto& member : start.participants)
        member.weight *= NativeCoinUnits;
#endif
    OpenConsensus::install(directory / "consensus", start);
    node->actor_index()->set_network_id(network.id());
    node->activate_consensus();
    TEST_REQUIRE(service.active());

    auto                                  first  = std::make_shared<PeerSocket>(*node->network(), "peer-0", true);
    auto                                  second = std::make_shared<PeerSocket>(*node->network(), "peer-1", true);
    auto                                  old    = std::make_shared<PeerSocket>(*node->network(), "peer-2", false);
    const std::vector<SocketService::Ptr> all { first, second, old };
    {
        auto connections = *node->network()->connections();
        connections->insert(all.begin(), all.end());
    }
    const auto deliver = [&](MessageType type, MessageStatus status, const auto& value, const std::string& from) {
        Responder responder(node->network());
        responder.add_identifier(from);
        service.receive_network_message(type, status, MessagePack::serialize(value), responder, from);
    };
    using Ids       = std::vector<std::string>;
    const auto sets = start_validator_sets(start);
    TEST_REQUIRE(sets.has_value());
    const auto view = ValidatorSetView::create(sets.value().first);
    TEST_REQUIRE(view.has_value());
    const auto envelope_of = [&](MessageType type, std::size_t bytes) {
        const auto envelope = RelayTransport::create(view.value(),
                                                     participants[3].identity(),
                                                     type,
                                                     MessageStatus::NoStatus,
                                                     std::string(bytes, 'x'),
                                                     {},
                                                     {},
                                                     static_cast<std::uint64_t>(Utils::current_date_ms()));
        TEST_REQUIRE(envelope.has_value());
        return envelope.value();
    };
    const auto offers_of = [](const std::shared_ptr<PeerSocket>& peer) {
        Ids ids;
        for (const auto& data : peer->take(MessageType::ConsensusRelayOffer)) {
            ids.push_back(MessagePack::deserialize<RelayOffer>(data).value().id);
        }
        return ids;
    };
    const auto requests_of = [](const std::shared_ptr<PeerSocket>& peer) {
        Ids ids;
        for (const auto& data : peer->take(MessageType::ConsensusRelayRequest)) {
            const auto decoded = MessagePack::deserialize<Ids>(data);
            TEST_REQUIRE(decoded.has_value());
            for (const auto& id : decoded.value()) {
                ids.push_back(id);
            }
        }
        return ids;
    };

    // A large block from one peer: its identifier to the peer that reads offers, all of it to the old one
    const auto block    = envelope_of(MessageType::ConsensusProposal, 20'000);
    const auto block_id = RelayTransport::identifier(block);
    deliver(MessageType::ConsensusRelay, MessageStatus::NoStatus, block, "peer-0");
    TEST_REQUIRE_EQ(offers_of(second), Ids { block_id });
    TEST_REQUIRE(second->take(MessageType::ConsensusRelay).empty());
    TEST_REQUIRE_EQ(old->take(MessageType::ConsensusRelay).size(), 1U);
    TEST_REQUIRE(offers_of(old).empty() && offers_of(first).empty());

    // Whoever lacks it gets it, once
    deliver(MessageType::ConsensusRelayRequest, MessageStatus::Request, Ids { block_id }, "peer-1");
    const auto served = second->take(MessageType::ConsensusRelay);
    TEST_REQUIRE_EQ(served.size(), 1U);
    const auto copy = MessagePack::deserialize<RelayEnvelope>(served.front()).value();
    TEST_REQUIRE(copy.payload == block.payload && copy.hops == block.hops + 1);
    TEST_REQUIRE(RelayTransport::valid(copy, view.value(), static_cast<std::uint64_t>(Utils::current_date_ms())));
    deliver(MessageType::ConsensusRelayRequest, MessageStatus::Request, Ids { block_id }, "peer-1");
    deliver(MessageType::ConsensusRelayRequest,
            MessageStatus::Request,
            Ids { std::string(64, 'b'), "zz" },
            "peer-1");
    deliver(MessageType::ConsensusRelayRequest, MessageStatus::Request, Ids(65, block_id), "peer-0");
    TEST_REQUIRE(second->take(MessageType::ConsensusRelay).empty());
    TEST_REQUIRE(first->take(MessageType::ConsensusRelay).empty());

    // Small ones and timeout certificates go whole
    deliver(MessageType::ConsensusRelay,
            MessageStatus::NoStatus,
            envelope_of(MessageType::ConsensusVote, 500),
            "peer-0");
    deliver(MessageType::ConsensusRelay,
            MessageStatus::NoStatus,
            envelope_of(MessageType::ConsensusTimeoutCertificate, 5'000),
            "peer-0");
    TEST_REQUIRE_EQ(second->take(MessageType::ConsensusRelay).size(), 2U);
    TEST_REQUIRE(offers_of(second).empty());

    // Two peers offer one block: only the first is asked. It stays silent: the second one is asked
    const auto missing = envelope_of(MessageType::ConsensusCertificate, 3'000);
    const auto id      = RelayTransport::identifier(missing);
    deliver(MessageType::ConsensusRelayOffer,
            MessageStatus::NoStatus,
            RelayOffer { id, missing.origin },
            "peer-0");
    deliver(MessageType::ConsensusRelayOffer,
            MessageStatus::NoStatus,
            RelayOffer { id, missing.origin },
            "peer-1");
    TEST_REQUIRE_EQ(requests_of(first), Ids { id });
    TEST_REQUIRE(requests_of(second).empty());
    Ids        again;
    const auto until = std::chrono::steady_clock::now() + 10s;
    while (again.empty() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(20ms);
        again = requests_of(second);
    }
    TEST_REQUIRE_EQ(again, Ids { id });

    // It is not offered to those that offered it, and nobody is asked for it any more
    static_cast<void>(old->take(MessageType::ConsensusRelay));
    deliver(MessageType::ConsensusRelay, MessageStatus::NoStatus, missing, "peer-1");
    TEST_REQUIRE(offers_of(first).empty() && offers_of(second).empty());
    TEST_REQUIRE_EQ(old->take(MessageType::ConsensusRelay).size(), 1U);
    deliver(MessageType::ConsensusRelayOffer,
            MessageStatus::NoStatus,
            RelayOffer { id, missing.origin },
            "peer-0");
    deliver(MessageType::ConsensusRelayOffer,
            MessageStatus::NoStatus,
            RelayOffer { "zz", missing.origin },
            "peer-0");
    std::this_thread::sleep_for(600ms);
    TEST_REQUIRE(requests_of(first).empty() && requests_of(second).empty());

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
    std::printf("RELAY OFFERS: pass\n");
    return 0;
}
