#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "dfs/legacy_catalog.h"
#include "managers/account_controller.h"
#include "network/message_body.h"
#include "network/responder.h"
#include "test_support.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>

namespace {
    // What the node addresses to a client of the old network
    class Outbox final : public ResponseSender {
    public:
        std::string send_response(const std::string& data,
                                  MessageType        type,
                                  SendMode,
                                  MessageStatus status,
                                  const Responder&) override {
            std::lock_guard lock(mutex_);
            sent_.push_back({ type, status, data });
            return "sent";
        }
        struct Message {
            MessageType   type;
            MessageStatus status;
            std::string   data;
        };
        std::vector<Message> wait(std::size_t count) {
            for (int attempt = 0; attempt < 200; ++attempt) {
                {
                    std::lock_guard lock(mutex_);
                    if (sent_.size() >= count)
                        return sent_;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            std::lock_guard lock(mutex_);
            return sent_;
        }

    private:
        std::mutex           mutex_;
        std::vector<Message> sent_;
    };

    // The row hash of the old network, written out on its own: status, timestamp, owner, file, key and value
    std::string old_row_hash(const ActorId& owner, const std::string& file, const DbRow& row) {
        return Utils::calculate_hash(row.at("status") + row.at("timestamp") + owner.to_string() + file
                                     + row.at("id") + row.at("value"));
    }

    bool signed_the_old_way(const Actor<KeyPrivate>& actor, const std::string& file, const DbRow& row) {
        const auto verified = actor.key().verify(old_row_hash(actor.id(), file, row),
                                                 ByteArray(row.at("sign")).toArray<crypto_sign_BYTES>());
        return verified.has_value() && verified.value();
    }
} // namespace

// A client of the old network checks a live row with the old hash, takes a dictionary whole without checking
// its rows, and its app trusts any row it finds there
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-legacy-client-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    Actor<KeyPrivate> owner, stranger;
    owner.create(ActorType::User);
    stranger.create(ActorType::User);
    node->account_controller()->create_profile("legacy-vector-client", ActorType::User, owner);
    const auto database = node->dfs()->get_db_instance();
    const auto catalog  = [&](const std::string& file) {
        return Dfs::Tables::DirsFile::ActorSpace::get_dir_row(database, owner.id(), file).value();
    };

    // A dictionary created today keeps today's row signature, and old clients never hear of it
    const auto current = node->dfs()->store_dictionary(owner.id(), owner.id(), "Current");
    TEST_REQUIRE(current.has_value());
    const auto today = current.value().file_id;
    TEST_REQUIRE(node->dfs()->dictionary_set_value(owner.id(), today, "key", "value", owner.id()));
    auto row = node->dfs()->read_vector_row(owner.id(), current.value().file_id, "key", { },
                                            Dfs::FileType::Dictionary);
    TEST_REQUIRE(row.has_value() && !signed_the_old_way(owner, current.value().file_id, row.value()));
    TEST_REQUIRE(!Dfs::legacy_public_vector(catalog(current.value().file_id)).has_value());

    // A dictionary of the old network: its catalog row has no template hash and no revision
    const auto created = node->dfs()->store_dictionary(owner.id(), owner.id(), "SubscriptionsPay");
    TEST_REQUIRE(created.has_value());
    const auto file = created.value().file_id;
    TEST_REQUIRE(node->dfs()->dictionary_set_value(owner.id(), file, "before", "today", owner.id()));
    TEST_REQUIRE(database->query("UPDATE ActorsFiles SET metadata_revision=0, template_hash='' WHERE file_id='"
                                 + file + "'"));
    TEST_REQUIRE(Dfs::legacy_catalog_row(catalog(file)));

    // A row written into it now carries the signature the old client verifies, and this core accepts it too
    TEST_REQUIRE(node->dfs()->dictionary_set_value(owner.id(), file, "subscriber", R"({"plan":2})", owner.id()));
    row = node->dfs()->read_vector_row(owner.id(), file, "subscriber", { }, Dfs::FileType::Dictionary);
    TEST_REQUIRE(row.has_value() && signed_the_old_way(owner, file, row.value()));
    auto vector = node->dfs()->make_vector(owner.id(), file).value().second;
    TEST_REQUIRE(vector.verify(row.value()));
    auto forged     = row.value();
    forged["value"] = R"({"plan":4})";
    TEST_REQUIRE(!vector.verify(forged));
    const auto earlier = node->dfs()->read_vector_row(owner.id(), file, "before", { }, Dfs::FileType::Dictionary);
    TEST_REQUIRE(earlier.has_value() && !signed_the_old_way(owner, file, earlier.value())
                 && vector.verify(earlier.value()));

    // The catalog row an old client stores: only a public, ready vector the old network created
    const auto legacy = Dfs::legacy_public_vector(catalog(file));
    TEST_REQUIRE(legacy.has_value() && legacy.value().name == "SubscriptionsPay"
                 && legacy.value().type == Dfs::FileType::Dictionary && legacy.value().hash == catalog(file).hash
                 && legacy.value().state == Dfs::FileState::Ready);
    auto hidden       = catalog(file);
    hidden.encryption = true;
    TEST_REQUIRE(!Dfs::legacy_public_vector(hidden).has_value());
    hidden       = catalog(file);
    hidden.state = Dfs::FileState::Known;
    TEST_REQUIRE(!Dfs::legacy_public_vector(hidden).has_value());
    hidden          = catalog(file);
    hidden.actor_id = stranger.id();
    TEST_REQUIRE(!Dfs::legacy_public_vector(hidden).has_value());

    // Anyone may still add a key to a dictionary; the old app would take such a row for the owner's word
    {
        DbConnector content(Dfs::Path::file_path(owner.id(), file).value());
        TEST_REQUIRE(content.open(false));
        TEST_REQUIRE(content.insert("Vector",
                                    { { "id", "self-made" },
                                      { "actor", stranger.id().to_string() },
                                      { "sign", std::string(crypto_sign_BYTES, 's') },
                                      { "timestamp", row.value().at("timestamp") },
                                      { "status", "1" },
                                      { "value", R"({"plan":4})" } }));
    }

    // The whole dictionary goes only to a service actor's old clients, with the owner's rows alone
    Outbox    outbox;
    Responder client(&outbox);
    client.add_identifier("old-client");
    node->dfs()->network_request_legacy_vector(owner.id(), file, client);
    node->dfs()->startup_metadata_actors_.insert(owner.id());
    node->dfs()->network_request_legacy_vector(owner.id(), current.value().file_id, client);
    node->dfs()->network_request_legacy_vector(owner.id(), file, client);
    const auto sent = outbox.wait(1);
    TEST_REQUIRE(sent.size() == 1 && sent.front().type == MessageType::DfsVectorContent
                 && sent.front().status == MessageStatus::Response);
    const auto package = MessagePack::deserialize<Dfs::Packets::DfsVectorContentPackage>(sent.front().data);
    TEST_REQUIRE(package.has_value() && package.value().owner_id == owner.id() && package.value().file_id == file);
    TEST_REQUIRE(package.value().vector_template.fields().size() == 1 && package.value().vector_file.empty());
    std::set<std::string> keys;
    for (const auto& item : package.value().content) {
        TEST_REQUIRE(item.at("actor") == owner.id().to_string());
        keys.insert(item.at("id"));
    }
    TEST_REQUIRE(keys == std::set<std::string>({ "before", "subscriber" }));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    TEST_REQUIRE(outbox.wait(1).size() == 1);

    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
