#include "chain/dag.h"
#include "consensus/batch_body.h"
#include "consensus/consensus_service.h"
#include "consensus/relay_transport.h"
#include "contracts/contract_transaction.h"
#include "core/extrachain_node.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "network/wire_format.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/exc_utils_base64.h"

#include <cstdio>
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
        static void authenticate(ConsensusService& service, const KeyPrivate& key, const std::string& peer) {
            std::lock_guard   lock(service.mutex_);
            PeerAuthenticator responder(service.consensus_->engine().validators(),
                                        ValidatorIdentity { validator_id_for(key.public_key()), key });
            const auto challenge = service.authenticator_->create_challenge("batch-body-test", peer).value();
            TEST_REQUIRE(
                service.authenticator_->verify_response(responder.answer_challenge(challenge, peer).value(), peer)
                    .has_value());
        }
        static void pool(ConsensusService&        service,
                         const IntentEnvelope&    envelope,
                         const Actor<KeyPrivate>& sender) {
            std::lock_guard lock(service.mutex_);
            TEST_REQUIRE(service.intent_pool_
                             .submit(envelope,
                                     Utils::to_base64(sender.key().public_key()),
                                     envelope.intent.account_nonce - 1,
                                     1)
                             .has_value());
        }
        static void forget(ConsensusService& service, const std::string& hash) {
            std::lock_guard lock(service.mutex_);
            service.intent_pool_.erase({ hash });
        }
        static void request(ConsensusService& service, const Proposal& proposal, const std::string& peer) {
            std::lock_guard lock(service.mutex_);
            service.pending_proposals_.insert_or_assign(hash_header(proposal.header), proposal);
            service.request_batch(proposal, peer);
        }
        static void detach(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            service.consensus_.reset();
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

namespace {
    // The requests for a block body that left this node
    std::vector<SectionBatchRequest> asked;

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
            return "batch-body-test";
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
            if (body.value().message_type != MessageType::ConsensusRelay) {
                return;
            }
            const auto envelope = MessagePack::deserialize<RelayEnvelope>(body.value().data);
            TEST_REQUIRE(envelope.has_value());
            if (envelope.value().type == MessageType::ConsensusBatchRequest) {
                asked.push_back(MessagePack::deserialize<SectionBatchRequest>(envelope.value().payload).value());
            }
        }
    };

    IntentEnvelope request_of(const ActorId&           network,
                              const Actor<KeyPrivate>& sender,
                              std::uint64_t            nonce,
                              const std::string&       metadata,
                              IntentOperation          operation = IntentOperation::Transfer) {
        const auto intent = make_intent(TransactionIntentV2 { .network_id           = network,
                                                              .sender               = sender.id(),
                                                              .receiver             = network,
                                                              .token                = sender.id(),
                                                              .amount               = "1",
                                                              .operation            = operation,
                                                              .account_nonce        = nonce,
                                                              .expires_after_height = 1'000 },
                                        metadata,
                                        sender);
        TEST_REQUIRE(intent.has_value());
        return IntentEnvelope { intent.value(), metadata };
    }

    // Two sections of requests with an empty one between them
    SectionBatchData batch_of(const std::vector<std::vector<IntentEnvelope>>& requests) {
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        SectionBatchData  batch;
        batch.manifest.first_section = 21;
        batch.manifest.last_section  = 20 + requests.size();
        for (std::size_t index = 0; index < requests.size(); ++index) {
            Section section { .id = SectionId(21 + index) };
            for (const auto& envelope : requests[index]) {
                const auto transaction = materialize_intent(envelope, 21 + index, 1'000, {});
                TEST_REQUIRE(transaction.has_value());
                TEST_REQUIRE(section.transactions.insert(transaction.value()).second);
            }
            for (const auto& transaction : section.transactions) {
                batch.manifest.transaction_hashes.push_back(consensus_transaction_hash(transaction));
            }
            batch.sections.emplace_back(21 + index, Json::serialize(section));
            batch.manifest.payload_bytes += batch.sections.back().second.size();
        }
        batch.manifest.transaction_root = calculate_transaction_root(batch.manifest.transaction_hashes);
        batch.manifest.data_root        = calculate_data_root(batch.sections);
        return batch;
    }

    std::string proof_text(char fill) {
        // What JSON writes differently must come back as it was
        return "{\"proof\":\"\\\\ \t\n/ \xD0\xB4 " + std::string(45'000, fill) + "\"}";
    }
} // namespace

int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-batch-body-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);

    Actor<KeyPrivate> network, first, second, third;
    network.create(ActorType::Service);
    std::vector<Actor<KeyPrivate>*> senders { &first, &second, &third };
    IntentPool                      ours, theirs;
    std::vector<IntentEnvelope>     proofs;
    const auto submit = [&](IntentPool& pool, const IntentEnvelope& envelope, const auto& sender) {
        TEST_REQUIRE(pool.submit(envelope,
                                 Utils::to_base64(sender.key().public_key()),
                                 envelope.intent.account_nonce - 1,
                                 1)
                         .has_value());
    };
    for (std::size_t index = 0; index < senders.size(); ++index) {
        senders[index]->create(ActorType::User);
        proofs.push_back(request_of(network.id(), *senders[index], 1, proof_text(static_cast<char>('a' + index))));
        submit(ours, proofs.back(), *senders[index]);
        submit(theirs, proofs.back(), *senders[index]);
    }
    const auto small = request_of(network.id(), first, 2, "a short note");
    submit(ours, small, first);
    submit(theirs, small, first);

    // Both nodes hold the proofs: the body travels without them and comes back byte for byte
    const auto batch = batch_of({ { proofs[0], small, proofs[1] }, {}, { proofs[2] } });
    const auto held  = held_requests(batch.manifest, theirs);
    TEST_REQUIRE_EQ(held.size(), 3U);
    const auto body  = cut_batch(batch, held, ours);
    const auto bytes = MessagePack::serialize(body);
    std::printf("the body of 3 proofs: %zu bytes, %zu whole\n",
                bytes.size(),
                MessagePack::serialize(batch).size());
    TEST_REQUIRE_EQ(body.gaps.size(), 3U);
    TEST_REQUIRE(bytes.size() < 10'000);
    const auto received = MessagePack::deserialize<SectionBatchBody>(bytes);
    TEST_REQUIRE(received.has_value());
    const auto filled = fill_batch(received.value(), theirs, 1'000'000);
    TEST_REQUIRE(filled.has_value());
    TEST_REQUIRE(MessagePack::serialize(filled.value()) == MessagePack::serialize(batch));

    // The asker lacks one of them, or the sender does: that one travels whole
    IntentPool some;
    submit(some, proofs[1], second);
    submit(some, proofs[2], third);
    const auto two = cut_batch(batch, held_requests(batch.manifest, some), ours);
    TEST_REQUIRE_EQ(two.gaps.size(), 2U);
    TEST_REQUIRE(MessagePack::serialize(fill_batch(two, some, 1'000'000).value())
                 == MessagePack::serialize(batch));
    TEST_REQUIRE_EQ(cut_batch(batch, held, some).gaps.size(), 2U);
    TEST_REQUIRE(MessagePack::serialize(fill_batch(cut_batch(batch, held, some), theirs, 1'000'000).value())
                 == MessagePack::serialize(batch));

    // An asker that names nothing gets all of it, also one that does not know the names; both read each other
    TEST_REQUIRE(cut_batch(batch, {}, ours).gaps.empty());
    TEST_REQUIRE(cut_batch(batch, std::vector<std::uint32_t>(100, 0), ours).gaps.empty());
    const auto as_before =
        MessagePack::deserialize<SectionBatchData>(MessagePack::serialize(cut_batch(batch, {}, ours)));
    TEST_REQUIRE(as_before.has_value() && as_before.value().sections == batch.sections);
    const auto from_before = MessagePack::deserialize<SectionBatchBody>(MessagePack::serialize(batch));
    TEST_REQUIRE(from_before.has_value() && from_before.value().gaps.empty());
    TEST_REQUIRE(fill_batch(from_before.value(), some, 1'000'000).value().sections == batch.sections);
    const auto request_before = MessagePack::deserialize<SectionBatchRequest>(MessagePack::serialize(
        std::tuple { ProtocolVersion, network.id(), std::uint64_t(3), std::string("hash") }));
    TEST_REQUIRE(request_before.has_value() && request_before.value().held.empty());

    // Broken or hostile gaps: no body, no crash
    const auto refused = [&](auto change) {
        auto broken = received.value();
        change(broken);
        return !fill_batch(broken, theirs, 1'000'000).has_value();
    };
    TEST_REQUIRE(!fill_batch(received.value(), some, 1'000'000).has_value());
    TEST_REQUIRE(!fill_batch(received.value(), theirs, 100'000).has_value());
    TEST_REQUIRE(refused([](auto& broken) {
        broken.gaps[0].offset = 1U << 30;
    }));
    TEST_REQUIRE(refused([](auto& broken) {
        ++broken.gaps[1].offset;
    }));
    TEST_REQUIRE(refused([](auto& broken) {
        broken.gaps[1] = broken.gaps[0];
    }));
    TEST_REQUIRE(refused([](auto& broken) {
        std::swap(broken.gaps[0], broken.gaps[2]);
    }));
    TEST_REQUIRE(refused([](auto& broken) {
        broken.gaps[2].section = 9;
    }));
    TEST_REQUIRE(refused([](auto& broken) {
        broken.gaps[2].request = 900;
    }));
    TEST_REQUIRE(refused([](auto& broken) {
        broken.gaps.pop_back();
    }));

    // One hash of a contract request stands for the metadata before its execution and after it
    ContractTransactionData call;
    call.method           = "transfer";
    call.arguments_base64 = std::string(2'000, 'A');
    const auto called = request_of(network.id(), first, 3, Json::serialize(call), IntentOperation::ContractCall);
    submit(theirs, called, first);
    SectionBatchManifest with_call { .transaction_hashes = { hash_intent(called.intent) } };
    TEST_REQUIRE(held_requests(with_call, theirs).empty());

    // A node asks with the names of what it holds. A body it can no longer fill is asked for whole, once
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    node->account_controller()->create_profile("batch-body", ActorType::User);
    std::vector<OpenConsensus::Participant> participants;
    participants.push_back(OpenConsensus::random_participant(network.id(), node->node_identifier()));
    for (std::size_t index = 1; index < 4; ++index) {
        participants.push_back(OpenConsensus::random_participant(network.id(), Utils::generate_random_hex(64)));
    }
    const auto home = directory / "participant";
    OpenConsensus::install(home, OpenConsensus::make_start(network.id(), participants), &participants.front());
    auto shadow = ShadowConsensus::load(home, network.id());
    TEST_REQUIRE(shadow.has_value());
    const std::string author = participants[1].record.node_identifier;
    {
        auto connections = *node->network()->connections();
        connections->insert(std::make_shared<PeerSocket>(*node->network(), author));
    }
    ConsensusService service(*node, home);
    ConsensusStateTestFixture::attach(service, std::move(shadow.value()));
    ConsensusStateTestFixture::authenticate(service, participants[1].key, author);
    for (std::size_t index = 0; index < proofs.size(); ++index) {
        ConsensusStateTestFixture::pool(service, proofs[index], *senders[index]);
    }
    const Proposal proposal { .header      = ConsensusHeader { .network_id = network.id(),
                                                               .epoch      = 1,
                                                               .height     = 1,
                                                               .view       = 1,
                                                               .batch_root = hash_batch_manifest(batch.manifest) },
                              .batch       = batch.manifest,
                              .proposer_id = participants[1].validator_id() };
    ConsensusStateTestFixture::request(service, proposal, author);
    TEST_REQUIRE_EQ(asked.size(), 1U);
    TEST_REQUIRE(asked.back().held == held);

    auto answer        = body;
    answer.header_hash = hash_header(proposal.header);
    ConsensusStateTestFixture::forget(service, hash_intent(proofs[2].intent));
    service.receive_batch_data(answer, author);
    TEST_REQUIRE_EQ(asked.size(), 2U);
    TEST_REQUIRE(asked.back().held.empty() && asked.back().header_hash == answer.header_hash);
    service.receive_batch_data(answer, author);
    TEST_REQUIRE_EQ(asked.size(), 2U);

    ConsensusStateTestFixture::detach(service);
    {
        auto connections = *node->network()->connections();
        connections->clear();
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("BATCH BODY: pass\n");
    return 0;
}
