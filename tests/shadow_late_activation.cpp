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

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static auto accept_remote(ConsensusService& service, const IntentEnvelope& envelope) {
            std::lock_guard lock(service.mutex_);
            return service.accept_intent(envelope, false);
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

class DagAdmissionTestFixture {
public:
    static std::optional<SectionId> pending_activation_boundary(const Dag& dag) {
        return dag.pending_activation_boundary();
    }
};

namespace {
    // A connected Shadow peer that counts the consensus messages the node sends to it.
    class CountingSocket final : public SocketService {
    public:
        CountingSocket(PeerContext& context, std::string identifier)
            : SocketService(context) {
            identifier_ = std::move(identifier);
            peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
            activated_.store(true);
            mode_ = SocketMode::Full;
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "late-activation-test";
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
            if (body.value().message_type == MessageType::ConsensusChallenge)
                ++challenges;
            if (body.value().message_type == MessageType::ConsensusIntent)
                ++intents;
        }
        std::atomic<unsigned> challenges { 0 }, intents { 0 };
    };

    void save_rewards(Dag& dag, const Actor<KeyPrivate>& actor, int first, int last) {
        for (int section = first; section <= last; ++section) {
            Transaction reward;
            reward.set_sender(actor.id());
            reward.set_receiver(actor.id());
            reward.set_token(actor.id());
            reward.set_type(TransactionType::Reward);
            reward.set_amount(BigNumberFloat("1"));
            reward.set_section(SectionId(section));
            reward.set_timestamp(static_cast<std::uint64_t>(section + 1));
            TEST_REQUIRE(reward.sign(actor));
            TEST_REQUIRE(dag.save_transaction(reward));
        }
        dag.flush_admission();
    }

    // Installs the start document of an observer (no participant keys) in `directory`.
    void install_observer_documents(const std::filesystem::path& directory,
                                    const Actor<KeyPrivate>&     network,
                                    std::uint64_t                activation_section) {
        std::vector<OpenConsensus::Participant> participants;
        for (std::size_t index = 0; index < 7; ++index)
            participants.push_back(
                OpenConsensus::random_participant(network.id(), "late-" + std::to_string(index)));
        OpenConsensus::install(directory,
                               OpenConsensus::make_start(network.id(), participants, activation_section, std::string(64, 'a')));
    }

    TransactionIntentV2 cancel_intent(const ActorId& network, const ActorId& sender) {
        return TransactionIntentV2 { .network_id = network,
                                     .sender     = sender,
                                     .receiver   = sender,
                                     .amount     = "0",
                                     .operation  = IntentOperation::Cancel };
    }
} // namespace

// A user node that stopped before the Shadow activation boundary upgrades later. It must wait
// for the legacy history up to the boundary without Shadow, activate when the history is there,
// authenticate the peers it is already connected to, and send its own intents again.
int main() {
    constexpr std::uint64_t ActivationSection = 2 * ShadowSectionInterval;
    constexpr std::uint64_t Boundary          = ActivationSection - ShadowSectionInterval;

    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-late-activation-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    auto* dag     = node->dag();
    auto* service = node->consensus();
    dag->set_mode(DagMode::Full);
    Actor<KeyPrivate> actor;
    actor.create(ActorType::User);
    node->account_controller()->create_profile("late-activation-profile", ActorType::User, actor);
    // The node stopped at section Boundary / 2, before the boundary.
    save_rewards(*dag, actor, 0, static_cast<int>(Boundary / 2));
    dag->set_status(DagStatus::Ready);

    // A validator of the committee of install_observer_documents (the node challenges validators only).
    auto peer = std::make_shared<CountingSocket>(*node->network(), "late-0");
    {
        auto connections = *node->network()->connections();
        connections->insert(peer);
    }

    // Without a start document the node is a legacy node.
    TEST_REQUIRE(!service->activation_pending());
    TEST_REQUIRE(!service->controls_section(ActivationSection));
    TEST_REQUIRE(!DagAdmissionTestFixture::pending_activation_boundary(*dag).has_value());

    Actor<KeyPrivate> network;
    network.create(ActorType::Service);
    install_observer_documents(directory / "consensus", network, ActivationSection);
    // Before its genesis section a node does not know its network, but the installed documents already bound
    // the history it takes without proofs; without that bound it took the whole chain
    TEST_REQUIRE(node->actor_index()->network_id().is_zero());
    node->activate_consensus();
    TEST_REQUIRE(!service->active());
    TEST_REQUIRE_EQ(service->pending_activation_boundary().value_or(0), Boundary);
    node->actor_index()->set_network_id(network.id());

    // Defect 1: the DAG is short of the boundary, so the activation stays pending.
    node->activate_consensus();
    TEST_REQUIRE(!service->active());
    TEST_REQUIRE(service->activation_pending());
    TEST_REQUIRE_EQ(service->pending_activation_boundary().value_or(0), Boundary);
    TEST_REQUIRE(DagAdmissionTestFixture::pending_activation_boundary(*dag) == SectionId(Boundary));
    // The installed documents own the sections from the activation section on.
    TEST_REQUIRE(!service->controls_section(ActivationSection - 1));
    TEST_REQUIRE(service->controls_section(ActivationSection));
    TEST_REQUIRE(service->controls_section(ActivationSection + 1000));
    // A pending node sends no legacy transfer.
    Actor<KeyPrivate> receiver;
    receiver.create(ActorType::User);
    Transaction transfer;
    transfer.set_sender(actor.id());
    transfer.set_receiver(receiver.id());
    transfer.set_token(actor.id());
    transfer.set_type(TransactionType::Regular);
    transfer.set_amount(BigNumberFloat("1"));
    const auto legacy = dag->send_transaction(transfer, actor);
    TEST_REQUIRE(!legacy.has_value());
    TEST_REQUIRE_EQ(legacy.error(), TransactionError::IntentRequired);
    // A repeated attempt (the watchdog tick) waits and does not activate.
    node->activate_consensus();
    TEST_REQUIRE(!service->active() && service->activation_pending());
    TEST_REQUIRE_EQ(peer->challenges.load(), 0U);

    // A phone updated in place kept the intent store of protocol 8, applied far above this start: it never activated
    {
        IntentStore stale(directory / "consensus" / "intent-pool.sqlite");
        TEST_REQUIRE(stale.open().has_value());
        TEST_REQUIRE(
            stale.commit_finalized({}, AppliedCheckpoint { .height = 11'160, .header_hash = std::string(64, 'a') })
                .has_value());
    }

    // The legacy history reaches the boundary: the next attempt activates.
    save_rewards(*dag, actor, static_cast<int>(Boundary / 2) + 1, static_cast<int>(Boundary + 5));
    node->activate_consensus();
    TEST_REQUIRE(service->active());
    TEST_REQUIRE(std::filesystem::exists(directory / "consensus" / "intent-pool.sqlite.stale"));
    TEST_REQUIRE(!service->voting());
    TEST_REQUIRE(!service->activation_pending());
    TEST_REQUIRE(!service->pending_activation_boundary().has_value());
    TEST_REQUIRE(!DagAdmissionTestFixture::pending_activation_boundary(*dag).has_value());
    TEST_REQUIRE(!service->controls_section(ActivationSection - 1));
    TEST_REQUIRE(service->controls_section(ActivationSection));

    // Defect 3: the node was connected before it activated, so it challenges that peer now.
    TEST_REQUIRE_EQ(peer->challenges.load(), 1U);

    // Defect 2: a Full node sends its own ready intents again on each watchdog tick.
    service->resend_local_intents();
    TEST_REQUIRE_EQ(peer->intents.load(), 0U);
    Actor<KeyPrivate> sender;
    sender.create(ActorType::User);
    TEST_REQUIRE(node->actor_index()->store_new_actor(sender.to_public()).has_value());
    const auto local = service->submit_local_intent(cancel_intent(network.id(), sender.id()), "", sender);
    TEST_REQUIRE_MESSAGE(local.has_value(), "the local intent is accepted");
    const auto after_submit = peer->intents.load();
    TEST_REQUIRE(after_submit >= 1U);
    service->resend_local_intents();
    TEST_REQUIRE_EQ(peer->intents.load(), after_submit + 1);
    service->resend_local_intents();
    TEST_REQUIRE_EQ(peer->intents.load(), after_submit + 2);

    // An intent of another sender that came from the network is not sent again.
    Actor<KeyPrivate> remote;
    remote.create(ActorType::User);
    TEST_REQUIRE(node->actor_index()->store_new_actor(remote.to_public()).has_value());
    auto remote_intent                 = cancel_intent(network.id(), remote.id());
    remote_intent.account_nonce        = 1;
    remote_intent.expires_after_height = 10'000;
    const auto signed_remote           = make_intent(remote_intent, "", remote);
    TEST_REQUIRE(signed_remote.has_value());
    const auto accepted =
        ConsensusStateTestFixture::accept_remote(*service, IntentEnvelope { signed_remote.value(), "" });
    TEST_REQUIRE_MESSAGE(accepted.has_value(), "the remote intent is accepted");
    const auto after_remote = peer->intents.load();
    service->resend_local_intents();
    TEST_REQUIRE_EQ(peer->intents.load(), after_remote + 1);

    // The rewards gave 26: a transfer beyond it, with the transfers still on their way, is refused before signing
    transfer.set_amount(BigNumberFloat("27"));
    const auto beyond = node->send_transaction(transfer, actor);
    TEST_REQUIRE(!beyond.has_value());
    TEST_REQUIRE_EQ(beyond.error(), TransactionError::InsufficientFunds);
    transfer.set_amount(BigNumberFloat("20"));
    TEST_REQUIRE_MESSAGE(node->send_transaction(transfer, actor).has_value(), "a covered transfer is sent");
    transfer.set_amount(BigNumberFloat("7"));
    const auto pending_beyond = node->send_transaction(transfer, actor);
    TEST_REQUIRE(!pending_beyond.has_value());
    TEST_REQUIRE_EQ(pending_beyond.error(), TransactionError::InsufficientFunds);
    transfer.set_amount(BigNumberFloat("6"));
    TEST_REQUIRE_MESSAGE(node->send_transaction(transfer, actor).has_value(), "the rest of the balance is sent");
    // From the network the pool takes no transfer beyond the balance either: an empty account sent them for free,
    // and each one became a refusal in the chain
    const auto from_empty = make_intent(TransactionIntentV2 { .network_id           = network.id(),
                                                              .sender               = remote.id(),
                                                              .receiver             = receiver.id(),
                                                              .token                = remote.id(),
                                                              .amount               = "1",
                                                              .operation            = IntentOperation::Transfer,
                                                              .account_nonce        = 2,
                                                              .expires_after_height = 10'000 },
                                        "",
                                        remote);
    TEST_REQUIRE(from_empty.has_value());
    const auto empty_refused =
        ConsensusStateTestFixture::accept_remote(*service, IntentEnvelope { from_empty.value(), "" });
    TEST_REQUIRE(!empty_refused.has_value());
    TEST_REQUIRE_EQ(empty_refused.error(), ConsensusError::InsufficientFunds);
    for (const auto& pooled : service->ready_intents(64, 8 * 1024 * 1024))
        TEST_REQUIRE(hash_intent(pooled.intent) != hash_intent(from_empty.value()));
    // A copy sent again is refused at once
    const auto refused_again =
        ConsensusStateTestFixture::accept_remote(*service, IntentEnvelope { from_empty.value(), "" });
    TEST_REQUIRE(!refused_again.has_value());
    TEST_REQUIRE_EQ(refused_again.error(), ConsensusError::InsufficientFunds);
    const auto after_transfers = peer->intents.load();

    // A deactivated service has no pending activation left.
    service->deactivate();
    TEST_REQUIRE(!service->active());
    TEST_REQUIRE(!service->activation_pending());
    service->resend_local_intents();
    TEST_REQUIRE_EQ(peer->intents.load(), after_transfers);

    {
        auto connections = *node->network()->connections();
        connections->erase(peer);
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("SHADOW LATE ACTIVATION: pass\n");
    return 0;
}
