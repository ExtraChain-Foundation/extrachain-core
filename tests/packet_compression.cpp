#include "network/isocket_service.h"
#include "network/packet_compression.h"
#include "network/peer_identity.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

#include <random>
#include <set>

#include <zstd.h>

namespace {
    using Data = SocketService::Data;

    Data noise(std::size_t size) {
        std::mt19937 random(42);
        Data         data(size);
        for (auto& value : data)
            value = static_cast<std::uint8_t>(random());
        return data;
    }

    // An envelope as the network sends it: hex ids around the data, the signature behind
    Data envelope(MessageType type, std::string data) {
        Actor<KeyPrivate> sender;
        sender.create(ActorType::User);
        const auto body   = make_init_message(data,
                                            SendMode::Focused,
                                            type,
                                            MessageStatus::Response,
                                            sender.id(),
                                              {},
                                            Utils::generate_random_hex(64));
        const auto packet = body.serialize();
        Data       bytes(packet.begin(), packet.end());
        const auto signature = noise(crypto_sign_BYTES);
        bytes.insert(bytes.end(), signature.begin(), signature.end());
        return bytes;
    }

    std::string balances(unsigned count) {
        std::string text;
        for (unsigned index = 0; index < count; ++index)
            text += Utils::generate_random_hex(40) + std::string(40, '0') + std::to_string(index) + ".25";
        return text;
    }

    Data zstd_frame(std::size_t zeros) {
        const std::string source(zeros, '\0');
        Data              frame(ZSTD_compressBound(zeros));
        frame.resize(ZSTD_compress(frame.data(), frame.size(), source.data(), source.size(), 3));
        return frame;
    }

    void check_packing() {
        const auto message = envelope(MessageType::DagLightData, balances(1000));
        const auto packed  = Network::pack_message(message);
        TEST_REQUIRE(packed.has_value());
        std::printf("1000 balances: %zu bytes, packed %zu\n", message.size(), packed.value().size());
        std::fflush(stdout);
        TEST_REQUIRE(packed.value().size() * 2 < message.size());
        TEST_REQUIRE(Network::is_packed_message(packed.value()));
        TEST_REQUIRE(Network::unpack_message(packed.value(), message.size()) == message);

        TEST_REQUIRE(!Network::is_packed_message(message));
        TEST_REQUIRE(!Network::is_packed_message({}));
        TEST_REQUIRE(!Network::pack_message({}).has_value());
        TEST_REQUIRE(!Network::pack_message(Data(Network::MinPackedMessageBytes - 1, 'x')).has_value());
        // Encrypted data: the frame would not be smaller
        TEST_REQUIRE(!Network::pack_message(noise(256 * 1024)).has_value());
    }

    void check_types() {
        for (const auto type : { MessageType::DfsFileFragment,
                                 MessageType::DagPackData,
                                 MessageType::DagFileSections,
                                 MessageType::Custom })
            TEST_REQUIRE(!Network::can_shrink(type));
        for (const auto type : { MessageType::ConsensusBatchData,
                                 MessageType::ConsensusProposal,
                                 MessageType::DagLightData,
                                 MessageType::ConsensusRelay })
            TEST_REQUIRE(Network::can_shrink(type));
    }

    void check_limits() {
        constexpr std::size_t mebibyte = 1024 * 1024;
        const auto            allowed  = zstd_frame(mebibyte);
        const auto            opened   = Network::unpack_message(allowed, 72 * mebibyte);
        TEST_REQUIRE(opened.has_value());
        TEST_REQUIRE_EQ(opened.value().size(), mebibyte);
        TEST_REQUIRE(!Network::unpack_message(allowed, mebibyte - 1).has_value());
        // A few kilobytes that ask for 72 MB
        const auto bomb = zstd_frame(72 * mebibyte);
        TEST_REQUIRE(bomb.size() < 16 * 1024);
        TEST_REQUIRE(!Network::unpack_message(bomb, 72 * mebibyte).has_value());
        // The sender keeps the same limit, so an honest message always opens
        TEST_REQUIRE(!Network::pack_message(Data(8 * mebibyte, 0)).has_value());

        const auto message  = envelope(MessageType::ConsensusBatchData, balances(200));
        const auto packed   = Network::pack_message(message).value();
        auto       cut      = packed;
        auto       trailing = packed;
        auto       two      = packed;
        cut.resize(cut.size() / 2);
        trailing.push_back(1);
        two.insert(two.end(), packed.begin(), packed.end());
        for (const auto& broken : { cut, trailing, two, Data { 0x28, 0xB5, 0x2F, 0xFD }, Data {} })
            TEST_REQUIRE(!Network::unpack_message(broken, 72 * mebibyte).has_value());
        for (std::size_t index = 4; index < packed.size(); index += 7) {
            auto changed = packed;
            changed[index] ^= 0x55;
            const auto result = Network::unpack_message(changed, 72 * mebibyte);
            TEST_REQUIRE(!result.has_value() || result.value().size() <= 72 * mebibyte);
        }
    }

    class Context final : public PeerContext {
    public:
        Context() {
            actor.create(ActorType::User);
            nonce = Utils::generate_random_hex(64);
        }
        Actor<KeyPrivate> actor;
        std::string       nonce;
        ActorId           local_network_id() const override {
            return {};
        }
        void adopt_network_id(const ActorId&) override {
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
        }
        std::uint16_t local_server_port() const override {
            return 0;
        }
        bool peer_processing_enabled() const override {
            return true;
        }
    };

    class Socket final : public SocketService {
    public:
        explicit Socket(PeerContext& context)
            : SocketService(context) {
        }
        using SocketService::check_first_message;
        using SocketService::generate_first_message;
        using SocketService::prepare_packable_message;
        using SocketService::prepare_receive_message;
        using SocketService::set_peer_key;
        const PublicKey& session_key() const {
            return private_key_.public_key();
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "packing-test";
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
        void send_message(std::span<const std::uint8_t>, Priority) override {
        }
    };

    // A node without packing must get the plain envelope, or the update would cut the network in two
    void check_old_peer(bool reads_packed) {
        Context local, remote;
        auto    ours   = std::make_shared<Socket>(local);
        auto    theirs = std::make_shared<Socket>(remote);
        TEST_REQUIRE(ours->set_peer_key(theirs->session_key()));
        TEST_REQUIRE(theirs->set_peer_key(ours->session_key()));
        auto handshake = Json::deserialize<SocketService::HandshakeMessage>(
                             ByteArray(theirs->generate_first_message()).toString())
                             .value();
        TEST_REQUIRE(handshake.capabilities.value().contains(std::string(PACKET_COMPRESSION_CAPABILITY)));
        if (!reads_packed) {
            handshake.capabilities.value().erase(std::string(PACKET_COMPRESSION_CAPABILITY));
            handshake.signature = {};
            handshake.signature =
                remote.actor.key()
                    .sign(ByteArray("extrachain-peer-handshake-v1:" + Json::serialize(handshake)).toBytes())
                    .value();
        }
        TEST_REQUIRE(ours->check_first_message(handshake));
        const auto message  = envelope(MessageType::ConsensusBatchData, balances(500));
        const auto received = theirs->prepare_receive_message(ours->prepare_packable_message(message));
        TEST_REQUIRE_EQ(Network::is_packed_message(received), reads_packed);
        TEST_REQUIRE_EQ(ours->bytes_compressed() > 0, reads_packed);
        TEST_REQUIRE((reads_packed ? Network::unpack_message(received, message.size()).value() : received)
                     == message);
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    TestSupport::Runner runner;
    runner.run("a message packs and opens the same", check_packing);
    runner.run("encrypted and packed types go as they are", check_types);
    runner.run("a small frame cannot fill the memory", check_limits);
    runner.run("a peer that announced packing gets packed messages", [] {
        check_old_peer(true);
    });
    runner.run("an older peer gets plain messages", [] {
        check_old_peer(false);
    });
    return runner.result();
}
