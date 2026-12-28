#include "consensus/consensus_service.h"
#include "consensus/relay_transport.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService& service, std::unique_ptr<ShadowConsensus> shadow) {
            std::lock_guard lock(service.mutex_);
            service.authenticator_ =
                std::make_unique<PeerAuthenticator>(shadow->engine().validators(), shadow->engine().identity());
            service.consensus_ = std::move(shadow);
        }
        static void request(ConsensusService& service, const Proposal& proposal, const std::string& peer) {
            std::lock_guard lock(service.mutex_);
            service.request_batch(proposal, peer);
        }
        // The window closed, and the block with the lowest rank is known without its batch
        static void lowest(ConsensusService& service, const Proposal& proposal) {
            std::lock_guard lock(service.mutex_);
            service.pending_proposals_.insert_or_assign(hash_header(proposal.header), proposal);
            service.lowest_seen_rank_ =
                ConsensusService::SeenRank { proposal.header.view, "00", proposal.proposer_id };
        }
        static void ask_again(ConsensusService& service, std::chrono::milliseconds elapsed) {
            std::lock_guard lock(service.mutex_);
            service.late_batch_.asked_at -= elapsed;
            service.ask_again_for_lowest_batch();
        }
        static void detach(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            service.consensus_.reset();
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

namespace {
    // Whom each batch request that left this node is for; every connected peer gets the same relayed one
    std::vector<std::string> asked;

    class PeerSocket final : public SocketService {
    public:
        PeerSocket(PeerContext& context, const std::string& identifier)
            : SocketService(context) {
            identifier_ = identifier;
            peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
            peer_meta_.capabilities.insert(std::string(SHADOW_RELAY_CAPABILITY));
            activated_.store(true);
            mode_ = SocketMode::Full;
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "late-batch-test";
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
            if (body.value().message_type != MessageType::ConsensusRelay)
                return;
            const auto envelope = MessagePack::deserialize<RelayEnvelope>(body.value().data);
            TEST_REQUIRE(envelope.has_value());
            if (envelope.value().type == MessageType::ConsensusBatchRequest
                && (asked.empty() || asked.back() != envelope.value().destination))
                asked.push_back(envelope.value().destination);
        }
    };
} // namespace

// Voters behind one node are connected to it alone. A new block's author got no request for its batch: it went to
// a connected validator, which often lacked the batch too, and nobody was asked again. The votes of the view split
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-late-batch-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->account_controller()->create_profile("late-batch", ActorType::User);
    Actor<KeyPrivate> network;
    network.create(ActorType::Service);
    std::vector<OpenConsensus::Participant> participants;
    participants.push_back(OpenConsensus::random_participant(network.id(), node->node_identifier()));
    for (std::size_t index = 1; index < 4; ++index) {
        participants.push_back(OpenConsensus::random_participant(network.id(), Utils::generate_random_hex(64)));
    }
    const auto start = OpenConsensus::make_start(network.id(), participants);
    const auto home  = directory / "participant";
    OpenConsensus::install(home, start, &participants.front());
    auto shadow = ShadowConsensus::load(home, network.id());
    TEST_REQUIRE(shadow.has_value());
    const std::string near   = participants[1].record.node_identifier;
    const std::string second = participants[2].record.node_identifier;
    const std::string author = participants[3].record.node_identifier;
    {
        auto connections = *node->network()->connections();
        connections->insert(std::make_shared<PeerSocket>(*node->network(), near));
        connections->insert(std::make_shared<PeerSocket>(*node->network(), second));
    }
    ConsensusService service(*node, home);
    ConsensusStateTestFixture::attach(service, std::move(shadow.value()));

    Proposal proposal { .header =
                            ConsensusHeader { .network_id = network.id(), .epoch = 1, .height = 1, .view = 1 },
                        .proposer_id = participants[3].validator_id() };
    ConsensusStateTestFixture::request(service, proposal, author);
    TEST_REQUIRE(asked == std::vector<std::string> { author });

    // The block is still missing when the window closes: the others are asked one by one, and each once
    asked.clear();
    ConsensusStateTestFixture::lowest(service, proposal);
    ConsensusStateTestFixture::ask_again(service, std::chrono::milliseconds(0));
    TEST_REQUIRE_EQ(asked.size(), std::size_t(1));
    ConsensusStateTestFixture::ask_again(service, std::chrono::milliseconds(50));
    TEST_REQUIRE_EQ(asked.size(), std::size_t(1));
    ConsensusStateTestFixture::ask_again(service, std::chrono::milliseconds(250));
    TEST_REQUIRE_EQ(asked.size(), std::size_t(2));
    TEST_REQUIRE((asked == std::vector<std::string> { near, second })
                 || (asked == std::vector<std::string> { second, near }));
    ConsensusStateTestFixture::ask_again(service, std::chrono::milliseconds(250));
    TEST_REQUIRE_EQ(asked.size(), std::size_t(2));

    // The next block starts again
    ++proposal.header.view;
    ConsensusStateTestFixture::lowest(service, proposal);
    ConsensusStateTestFixture::ask_again(service, std::chrono::milliseconds(0));
    TEST_REQUIRE_EQ(asked.size(), std::size_t(3));

    ConsensusStateTestFixture::detach(service);
    {
        auto connections = *node->network()->connections();
        connections->clear();
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("LATE BATCH: pass\n");
    return 0;
}
