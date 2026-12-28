#include <atomic>
#include <functional>
#include <filesystem>

#include "core/extrachain_node.h"
#include "consensus/shadow_consensus.h"
#include "chain/actor_index.h"
#include "dfs/dfs_service.h"
#include "network/network_service.h"
#include "managers/account_controller.h"
#include "utils/exc_utils.h"
#include <string>

#include "network/isocket_service.h"
#include "network/peer_identity.h"
#include "network/peer_access.h"
#include "test_support.h"
#include "utils/serialization.h"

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
        bool keeps_chain = true;
        bool local_keeps_chain() const override {
            return keeps_chain;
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
            std::set<PeerConnection> peers;
            for (unsigned i = 0; i < 16; ++i) {
                peers.insert({ std::string(253, static_cast<char>('a' + i)), std::string(64, 'a') });
            }
            return peers;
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
    class Socket final : public SocketService {
    public:
        explicit Socket(PeerContext& context)
            : SocketService(context) {
        }
        using SocketService::check_first_message;
        using SocketService::generate_first_message;
        using SocketService::set_peer_key;
        const PublicKey& session_key() const {
            return private_key_.public_key();
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "identity-test";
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
        std::atomic<unsigned> forbidden_sent { 0 };
        std::atomic<unsigned> fragments_sent { 0 };
        void                  restrict_for_dispatch(std::string identifier) {
            identifier_                = std::move(identifier);
            peer_meta_.update_required = true;
            peer_meta_.capabilities.insert(std::string(SHADOW_CONSENSUS_CAPABILITY));
            activated_.store(true);
            mode_ = SocketMode::Full;
        }
        void join(std::string identifier) {
            identifier_ = std::move(identifier);
            activated_.store(true);
        }
        void authenticate(const Actor<KeyPublic>& actor) {
            peer_meta_.authenticated   = true;
            peer_meta_.handshake_actor = actor;
        }
        void join_full_peer(std::string identifier, const ActorId& network) {
            peer_meta_.handshake_network_id = network;
            mode_                           = SocketMode::Full;
            set_keeps_chain(true);
            join(std::move(identifier));
        }
        void send_message(std::span<const std::uint8_t> bytes, Priority) override {
            if (bytes.size() < crypto_sign_BYTES)
                return;
            const auto body = MessagePack::deserialize<MessageBody>(
                std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size() - crypto_sign_BYTES));
            TEST_REQUIRE(body.has_value());
            const auto type = body.value().message_type;
            if (type == MessageType::Custom || type == MessageType::CoinReward
                || (std::to_underlying(type) >= 120 && std::to_underlying(type) <= 135))
                ++forbidden_sent;
            if (type == MessageType::DfsFileFragment)
                ++fragments_sent;
        }
    };
    void pair(Socket& left, Socket& right) {
        TEST_REQUIRE(left.set_peer_key(right.session_key()));
        TEST_REQUIRE(right.set_peer_key(left.session_key()));
    }
} // namespace

int main() {
    TEST_REQUIRE(sodium_init() >= 0);
    // Actors created before 2025-01-06 keep their SHA3-512 ids
    const auto legacy = Actor<KeyPublic>::fromJson(
        R"(["46710a2d823c23db9fc2ac01e0f84212a8128373",1,"lwiqDsEnbrfmYWDqshZDVCGpHs6ahbEHYykzCkrSutE"])");
    TEST_REQUIRE(!legacy.empty() && legacy.has_valid_id());
    const auto legacy_token = Actor<KeyPublic>::fromJson(
        R"(["468faf2f1be6504a9a26f7f027f7e43380b0d77d",2,"YSa4cmnQ8NsaZTOe3n3LzBo9LXHVB4PIz2iHcsyH3cI"])");
    TEST_REQUIRE(!legacy_token.empty() && legacy_token.has_valid_id());
    const auto foreign_key = Actor<KeyPublic>::fromJson(
        R"(["46710a2d823c23db9fc2ac01e0f84212a8128373",1,"YSa4cmnQ8NsaZTOe3n3LzBo9LXHVB4PIz2iHcsyH3cI"])");
    TEST_REQUIRE(foreign_key.empty());
    Context alice, bob, impostor;
    auto    incoming = std::make_shared<Socket>(alice);
    auto    outgoing = std::make_shared<Socket>(bob);
    pair(*incoming, *outgoing);
    const auto data = outgoing->generate_first_message();
    TEST_REQUIRE(((data.size() + 40 + 2) / 3) * 4 <= 8192);
    const auto good = Json::deserialize<SocketService::HandshakeMessage>(ByteArray(data).toString()).value();
    TEST_REQUIRE_EQ(good.identifier, bob.local_node_identifier());
    const std::vector<std::function<void(SocketService::HandshakeMessage&)>> mutations {
        [&](auto& value) {
            value.identifier = alice.local_node_identifier();
        },
        [&](auto& value) {
            value.node_nonce = alice.nonce;
        },
        [&](auto& value) {
            value.system_actor = impostor.actor.to_public();
        },
        [&](auto& value) {
            value.system_actor.set_id(impostor.actor.id());
        },
        [&](auto& value) {
            value.session_key = impostor.actor.key().public_key();
        },
        [&](auto& value) {
            value.peer_session_key = impostor.actor.key().public_key();
        },
        [&](auto& value) {
            value.network_id = impostor.actor.id().to_string();
        },
        [&](auto& value) {
            value.dfs_mode = DfsMode::Light;
        },
        [&](auto& value) {
            value.signature[0] ^= 1;
        }
    };
    for (const auto& mutate : mutations) {
        auto forged = good;
        mutate(forged);
        TEST_REQUIRE(!incoming->check_first_message(forged));
        TEST_REQUIRE(!incoming->is_active());
        TEST_REQUIRE(incoming->identifier().empty());
        TEST_REQUIRE_EQ(alice.duplicate_checks, 0U);
        TEST_REQUIRE_EQ(alice.activations, 0U);
        TEST_REQUIRE(alice.network.is_zero());
    }
    auto forged         = good;
    forged.system_actor = impostor.actor.to_public();
    forged.signature    = { };
    forged.signature    = impostor.actor.key()
                              .sign(ByteArray("extrachain-peer-handshake-v1:" + Json::serialize(forged)).toBytes())
                              .value();
    TEST_REQUIRE(!incoming->check_first_message(forged));

    auto new_connection = std::make_shared<Socket>(alice);
    TEST_REQUIRE(new_connection->set_peer_key(outgoing->session_key()));
    TEST_REQUIRE(!new_connection->check_first_message(good));
    TEST_REQUIRE(incoming->check_first_message(good));
    TEST_REQUIRE_EQ(alice.activations, 1U);
    TEST_REQUIRE_EQ(incoming->identifier(), bob.local_node_identifier());
    TEST_REQUIRE(outgoing->check_first_message(Json::deserialize<SocketService::HandshakeMessage>(
                                                   ByteArray(incoming->generate_first_message()).toString())
                                                   .value()));
    TEST_REQUIRE_EQ(bob.activations, 1U);
    TEST_REQUIRE(!Network::peer_identifier(bob.actor.key().public_key(), std::string(65, 'a')).has_value());
    TEST_REQUIRE(!Network::peer_identifier(bob.actor.key().public_key(), std::string(64, 'z')).has_value());
    TEST_REQUIRE(!Network::peer_identifier(PublicKey { }, bob.nonce).has_value());
    TEST_REQUIRE(!incoming->peer_meta().update_required && incoming->peer_meta().authenticated);
    {
        // A light client says in its handshake that it keeps no chain
        TEST_REQUIRE(incoming->keeps_chain() && outgoing->told_keeps_chain());
        Context server, phone;
        phone.keeps_chain = false;
        auto to_phone     = std::make_shared<Socket>(server);
        auto to_server    = std::make_shared<Socket>(phone);
        pair(*to_phone, *to_server);
        TEST_REQUIRE(to_phone->check_first_message(Json::deserialize<SocketService::HandshakeMessage>(
                                                       ByteArray(to_server->generate_first_message()).toString())
                                                       .value()));
        TEST_REQUIRE(!to_phone->keeps_chain() && !to_server->told_keeps_chain());
        TEST_REQUIRE(to_phone->peer_meta().supports_shadow_consensus());
    }
    {
        Context current, old;
        auto    current_socket = std::make_shared<Socket>(current);
        auto    old_socket     = std::make_shared<Socket>(old);
        pair(*current_socket, *old_socket);
        auto legacy         = Json::deserialize<SocketService::HandshakeMessage>(
                                  ByteArray(old_socket->generate_first_message()).toString())
                                  .value();
        legacy.system_actor = { };
        legacy.node_nonce.clear();
        legacy.session_key      = { };
        legacy.peer_session_key = { };
        legacy.signature        = { };
        legacy.identifier =
            current.local_node_identifier(); // Cannot reserve the local or another signed identity.
        legacy.network_id = old.actor.id().to_string();
        for (int field = 0; field < 6; ++field) {
            auto partial = legacy;
            if (field == 0)
                partial.system_actor = old.actor.to_public();
            if (field == 1)
                partial.node_nonce = old.nonce;
            if (field == 2)
                partial.session_key = old_socket->session_key();
            if (field == 3)
                partial.peer_session_key = current_socket->session_key();
            if (field == 4)
                partial.signature[0] = 1;
            if (field == 5)
                partial.system_actor.set_id(old.actor.id());
            TEST_REQUIRE(!current_socket->check_first_message(partial));
            TEST_REQUIRE(current_socket->identifier().empty());
        }
        unsigned shared                      = 0;
        current_socket->on_share_connections = [&](auto, auto) {
            ++shared;
        };
        TEST_REQUIRE(current_socket->check_first_message(legacy));
        TEST_REQUIRE(current_socket->is_active());
        TEST_REQUIRE(current_socket->identifier().size() == 64);
        TEST_REQUIRE(current_socket->identifier() != legacy.identifier);
        TEST_REQUIRE(current_socket->peer_meta().update_required);
        TEST_REQUIRE(!current_socket->peer_meta().authenticated);
        TEST_REQUIRE(!current_socket->peer_meta().supports_shadow_consensus());
        TEST_REQUIRE(current_socket->peer_meta().capabilities.empty());
        TEST_REQUIRE(current.network.is_zero() && current.activations == 0 && shared == 0);
        // A fresh signed session after an update restores protocol access.
        auto updated      = std::make_shared<Socket>(current);
        auto updated_peer = std::make_shared<Socket>(old);
        pair(*updated, *updated_peer);
        const auto full = Json::deserialize<SocketService::HandshakeMessage>(
                              ByteArray(updated_peer->generate_first_message()).toString())
                              .value();
        TEST_REQUIRE(updated->check_first_message(full));
        TEST_REQUIRE(!updated->peer_meta().update_required && updated->peer_meta().authenticated);
        TEST_REQUIRE(updated->peer_meta().supports_shadow_consensus());
        TEST_REQUIRE(updated->identifier() == old.local_node_identifier());
        // The old v5 to v8 gates must permit their own outgoing file requests to an updated peer.
        TEST_REQUIRE(full.capabilities.value().contains("shadow_consensus_v5"));
        TEST_REQUIRE(full.capabilities.value().contains("shadow_consensus_v6"));
        TEST_REQUIRE(full.capabilities.value().contains("shadow_consensus_v7"));
        TEST_REQUIRE(full.capabilities.value().contains("shadow_consensus_v8"));
        TEST_REQUIRE(full.capabilities.value().contains("shadow_consensus_v9"));
        // Signed old protocol versions get the same restricted data access.
        for (const auto version :
             { "shadow_consensus_v4", "shadow_consensus_v5", "shadow_consensus_v6", "shadow_consensus_v7",
               "shadow_consensus_v8" }) {
            auto signed_old = full;
            signed_old.capabilities = std::set<std::string> { version, "shadow_relay_v1" };
            signed_old.signature = { };
            signed_old.signature =
                old.actor.key()
                    .sign(ByteArray("extrachain-peer-handshake-v1:" + Json::serialize(signed_old)).toBytes())
                    .value();
            TEST_REQUIRE(updated->check_first_message(signed_old));
            TEST_REQUIRE(updated->peer_meta().update_required && updated->peer_meta().authenticated);
            TEST_REQUIRE(!updated->peer_meta().supports_shadow_consensus());
            TEST_REQUIRE(updated->peer_meta().capabilities.empty());
            signed_old.capabilities = full.capabilities;
            TEST_REQUIRE(!updated->check_first_message(signed_old));
        }
        TEST_REQUIRE(updated->check_first_message(full));
        TEST_REQUIRE(updated->peer_meta().supports_shadow_consensus());
    }
    for (int type = 120; type <= 139; ++type) {
        for (const auto status : { MessageStatus::NoStatus, MessageStatus::Request, MessageStatus::Response }) {
            TEST_REQUIRE(!Network::restricted_peer_message_allowed(static_cast<MessageType>(type), status, true));
            TEST_REQUIRE(!Network::restricted_peer_message_allowed(static_cast<MessageType>(type), status, false));
        }
    }
    for (const auto type : { MessageType::CoinReward,
                             MessageType::DagTransaction,
                             MessageType::DagTransactionBatch,
                             MessageType::DfsStoreFile,
                             MessageType::DfsFileRemove,
                             MessageType::DfsDictionaryAdd,
                             MessageType::DfsCollectionRowChange,
                             MessageType::TokenMigrationReadiness,
                             MessageType::ShareConnections,
                             MessageType::ChainMode }) {
        for (const auto status : { MessageStatus::NoStatus, MessageStatus::Request, MessageStatus::Response }) {
            TEST_REQUIRE(!Network::restricted_peer_message_allowed(type, status, true));
            TEST_REQUIRE(!Network::restricted_peer_message_allowed(type, status, false));
        }
    }
    // A vector row leaves for an old peer as it follows a service vector, and comes in only as its name
    for (const auto status : { MessageStatus::NoStatus, MessageStatus::Request, MessageStatus::Response }) {
        TEST_REQUIRE(Network::restricted_peer_message_allowed(MessageType::DfsVectorAdd, status, true)
                     == (status == MessageStatus::NoStatus));
        TEST_REQUIRE(Network::restricted_peer_message_allowed(MessageType::DfsVectorAdd, status, false)
                     == (status == MessageStatus::NoStatus));
    }
    TEST_REQUIRE(
        Network::restricted_peer_message_allowed(MessageType::DfsFileRequest, MessageStatus::NoStatus, true));
    TEST_REQUIRE(
        Network::restricted_peer_message_allowed(MessageType::DfsFileFragment, MessageStatus::NoStatus, false));
    TEST_REQUIRE(
        !Network::restricted_peer_message_allowed(MessageType::DfsFileFragment, MessageStatus::NoStatus, true));
    TEST_REQUIRE(
        Network::restricted_peer_message_allowed(MessageType::DagFileSections, MessageStatus::Request, true));
    TEST_REQUIRE(
        Network::restricted_peer_message_allowed(MessageType::DagFileSections, MessageStatus::Response, false));
    TEST_REQUIRE(
        !Network::restricted_peer_message_allowed(MessageType::DagFileSections, MessageStatus::Response, true));
    TEST_REQUIRE(
        Network::restricted_peer_message_allowed(MessageType::DfsTempSyncAll, MessageStatus::Response, true));
    TEST_REQUIRE(
        !Network::restricted_peer_message_allowed(MessageType::DfsTempSyncAll, MessageStatus::Response, false));
    TEST_REQUIRE(
        !Network::restricted_peer_message_allowed(MessageType::DfsSyncDirRows, MessageStatus::Response, true));
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-peer-id-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    node->account_controller()->create_profile("stable-identity", ActorType::User);
    // A pinned profile without a document must suppress ordinary traffic in both directions.
    const bool waiting = !ExtraChain::Consensus::pinned_start_hash().empty();
    {
        auto restricted = std::make_shared<Socket>(*node->network());
        restricted->restrict_for_dispatch(std::string(64, 'c'));
        {
            auto connections = *node->network()->connections();
            connections->insert(restricted);
        }
        TEST_REQUIRE(node->network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY).empty());
        // It is connected, yet no data source: a download request to it reached no connected target
        const auto connected = node->network()->active_connection_identifiers();
        const auto sources   = node->network()->active_data_peer_identifiers();
        TEST_REQUIRE(std::ranges::find(connected, restricted->identifier()) != connected.end());
        TEST_REQUIRE(std::ranges::find(sources, restricted->identifier()) == sources.end());
        // Of all the public vectors of a service, it writes only into the user names: its messenger stops until
        // a name is set
        const ActorId service("46710a2d823c23db9fc2ac01e0f84212a8128373");
        const auto    self   = node->account_controller()->system_actor().id();
        const auto    legacy = [&](const std::string& name) {
            const auto stored = node->dfs()->store_dictionary(self, self, name);
            TEST_REQUIRE(stored.has_value());
            const auto file = stored.value().file_id;
            TEST_REQUIRE(node->dfs()->get_db_instance()->query(
                "UPDATE ActorsFiles SET owner_id='" + service.to_string() + "', actor_id='" + service.to_string()
                + "', folder=':Vector', type=30, state=2, hash='ab', metadata_revision=0, template_hash='' "
                + "WHERE file_id='" + file + "'"));
            return file;
        };
        const auto  names = legacy("Usernames");
        const auto  paid  = legacy("RaccoonSubscription");
        const DbRow name { { "id", self.to_string() },
                           { "actor", self.to_string() },
                           { "sign", std::string(crypto_sign_BYTES, 's') },
                           { "timestamp", "1" },
                           { "status", "1" },
                           { "name", "old" } };
        TEST_REQUIRE(node->dfs()->network_vector_add(service, names, name, restricted->identifier(), { }));
        TEST_REQUIRE(!node->dfs()->network_vector_add(service, paid, name, restricted->identifier(), { }));
        TEST_REQUIRE(node->dfs()->network_vector_add(service, paid, name, std::string(64, 'd'), { }));
        Responder target(node->network());
        target.add_identifier(restricted->identifier());
        for (const auto mode : { SendMode::Focused,
                                 SendMode::Neighbours,
                                 SendMode::NeighboursRandom,
                                 SendMode::OneNeighbourRandom,
                                 SendMode::Broadcast,
                                 SendMode::Except }) {
            for (const auto type : { MessageType::Custom,
                                     MessageType::CoinReward,
                                     MessageType::ConsensusIntent,
                                     MessageType::ConsensusRelay,
                                     MessageType::ConsensusVote }) {
                node->network()
                    ->send_message_send("blocked", "blocked", type, mode, MessageStatus::NoStatus, target);
            }
        }
        TEST_REQUIRE_EQ(restricted->forbidden_sent.load(), 0U);
        node->network()->send_message_send("update-fragment",
                                           "update-fragment",
                                           MessageType::DfsFileFragment,
                                           SendMode::Focused,
                                           MessageStatus::NoStatus,
                                           target);
        TEST_REQUIRE_EQ(restricted->fragments_sent.load(), waiting ? 0U : 1U);
        Actor<KeyPrivate> source;
        source.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->save_actor(source.to_public()).has_value());
        unsigned delivered    = 0;
        auto     subscription = node->network()->custom_message_event().subscribe(
            [&](const NetworkPackageStorage&, const CustomMessage&) {
                ++delivered;
            });
        {
            // The mode of a peer can change while the link lives
            auto peer = std::make_shared<Socket>(*node->network());
            peer->join(std::string(64, 'e'));
            Actor<KeyPrivate> direct;
            direct.create(ActorType::User);
            peer->authenticate(direct.to_public());
            {
                auto connections = *node->network()->connections();
                connections->insert(peer);
            }
            const auto mode = [&](bool keeps, const Actor<KeyPrivate>& signer) {
                const auto body      = make_init_message(MessagePack::serialize(keeps),
                                                    SendMode::Focused,
                                                    MessageType::ChainMode,
                                                    MessageStatus::NoStatus,
                                                    direct.id(),
                                                    "",
                                                    peer->identifier());
                const auto signature = signer.key().sign(ByteArray(body.calculate_hash()).toBytes()).value();
                node->network()->message_received(body.serialize() + ByteArray(signature).toString(),
                                                  "127.0.0.1",
                                                  peer->identifier());
            };
            const auto listed = [&] {
                const auto peers = node->network()->active_full_peer_identifiers();
                return std::ranges::find(peers, peer->identifier()) != peers.end();
            };
            TEST_REQUIRE(listed());
            mode(false, source);
            TEST_REQUIRE(peer->keeps_chain() && listed());
            mode(false, direct);
            TEST_REQUIRE(peer->keeps_chain() == waiting && listed() == waiting);
            mode(true, direct);
            TEST_REQUIRE(peer->keeps_chain() && listed());
            auto connections = *node->network()->connections();
            connections->erase(peer);
        }
        const auto packet = [&]() {
            const auto body      = make_init_message(MessagePack::serialize(CustomMessage { source.id(), "test" }),
                                                     SendMode::Focused,
                                                     MessageType::Custom,
                                                     MessageStatus::NoStatus,
                                                     source.id(),
                                                     "",
                                                     restricted->identifier());
            const auto signature = source.key().sign(ByteArray(body.calculate_hash()).toBytes()).value();
            return body.serialize() + ByteArray(signature).toString();
        };
        node->network()->message_received(packet(), "127.0.0.1", "unrestricted-test-origin");
        TEST_REQUIRE_EQ(delivered, waiting ? 0U : 1U);
        node->network()->message_received(packet(), "127.0.0.1", restricted->identifier());
        TEST_REQUIRE_EQ(delivered, waiting ? 0U : 1U);
        {
            auto connections = *node->network()->connections();
            connections->erase(restricted);
        }
    }
    {
        const auto network = node->account_controller()->system_actor().id();
        Actor<KeyPrivate> foreign_network;
        foreign_network.create(ActorType::User);

        auto correct = std::make_shared<Socket>(*node->network());
        correct->join_full_peer(std::string(64, 'd'), network);
        std::vector<std::shared_ptr<Socket>> peers { correct };
        for (char name : { 'a', 'b', 'c' }) {
            auto foreign = std::make_shared<Socket>(*node->network());
            foreign->join_full_peer(std::string(64, name), foreign_network.id());
            peers.push_back(std::move(foreign));
        }
        {
            auto connections = *node->network()->connections();
            connections->insert(peers.begin(), peers.end());
        }
        TEST_REQUIRE_EQ(node->network()->active_full_peer_identifiers().size(), peers.size());

        node->actor_index()->set_network_id(network);
        const auto sources = node->network()->active_full_peer_identifiers();
        TEST_REQUIRE_EQ(sources, std::vector<std::string> { correct->identifier() });
        {
            auto connections = *node->network()->connections();
            for (const auto& peer : peers) {
                connections->erase(peer);
            }
        }
    }
    const auto identifier = node->node_identifier();
    const auto nonce      = node->node_nonce();
    TEST_REQUIRE_EQ(Utils::read_settings().node_identifier.value(), identifier);
    node.reset();
    node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    TEST_REQUIRE(node->login("stable-identity").has_value());
    TEST_REQUIRE_EQ(node->node_identifier(), identifier);
    TEST_REQUIRE_EQ(node->node_nonce(), nonce);
    const auto renewed = node->generate_node_identifier();
    TEST_REQUIRE(renewed != identifier);
    TEST_REQUIRE(node->node_nonce() != nonce);
    TEST_REQUIRE_EQ(Utils::read_settings().node_identifier.value(), renewed);
    node.reset();
    // A test build has no built-in seeds
    {
        auto settings  = Utils::read_settings();
        settings.seeds = std::nullopt;
        TEST_REQUIRE(Utils::write_settings(settings));
        node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        TEST_REQUIRE(node->network()->seed_addresses().empty());
        node.reset();
    }
    // A node of a private or test network replaces the built-in seeds by its own list, also by an empty one
    for (const auto& seeds : { std::vector<std::string> {}, std::vector<std::string> { "203.0.113.7" } }) {
        auto settings  = Utils::read_settings();
        settings.seeds = seeds;
        TEST_REQUIRE(Utils::write_settings(settings));
        TEST_REQUIRE(Utils::read_settings().seeds == seeds);
        node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        TEST_REQUIRE(node->network()->seed_addresses() == seeds);
        node.reset();
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
