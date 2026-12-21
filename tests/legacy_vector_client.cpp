#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "dfs/legacy_catalog.h"
#include "managers/account_controller.h"
#include "network/message_body.h"
#include "network/responder.h"
#include "test_support.h"

#include <chrono>
#include <filesystem>
#include <fstream>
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
    TEST_REQUIRE(!Dfs::legacy_public_row(hidden).has_value());

    // The service template the old messenger waits for goes to it as well, a folder does not
    auto shared   = catalog(file);
    shared.type   = Dfs::FileType::File;
    shared.folder = Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE;
    shared.name   = "Usernames";
    TEST_REQUIRE(Dfs::legacy_public_row(shared).has_value() && !Dfs::legacy_public_vector(shared).has_value());
    shared.type = Dfs::FileType::Folder;
    TEST_REQUIRE(!Dfs::legacy_public_row(shared).has_value());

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

    // A vector the old network created after 23.04.2025 keeps a link to its template file, and its owner signed
    // the hash of that link: a client takes the vector with the template of the linked file, and nothing else
    {
        const std::string template_text =
            R"({"name":"FilesListState","fields":[{"name":"owner","type":6,"required":true},)"
            R"({"name":"state","type":3}],"primary":{"name":"id","type":5,"required":true,"unique":true}})";
        const auto schema = Json::deserialize<Dfs::CollectionTemplate>(template_text);
        TEST_REQUIRE(schema.has_value() && !schema.value().fields().empty());
        const auto template_id   = Utils::calculate_hash(std::string("linked-template"));
        const auto template_path = Dfs::Path::file_path(owner.id(), template_id).value();
        std::filesystem::create_directories(template_path.native().parent_path());
        {
            std::ofstream written(template_path.native(), std::ios::binary);
            written << template_text;
        }
        Dfs::DirRow template_row;
        template_row.owner_id = owner.id();
        template_row.actor_id = owner.id();
        template_row.file_id  = template_id;
        template_row.name     = "FilesListState";
        template_row.type     = Dfs::FileType::File;
        template_row.hash     = Utils::calculate_hash(template_text);
        template_row.size     = template_text.size();
        template_row.state    = Dfs::FileState::Ready;
        TEST_REQUIRE(database->insert("ActorsFiles", Utils::to_dbrow(template_row)));

        const auto link_to = [&](const std::string& id) {
            return fmt::format(R"({{"owner_id":"{}","file_id":"{}","name":"FilesListState"}})",
                               owner.id().to_string(),
                               id);
        };
        const auto  link = link_to(template_id);
        Dfs::DirRow linked;
        linked.owner_id = owner.id();
        linked.actor_id = owner.id();
        linked.file_id  = Utils::calculate_hash(std::string("linked-vector"));
        linked.name     = "FilesListState";
        linked.type     = Dfs::FileType::Vector;
        linked.created  = 1'763'741'858'125;
        linked.size     = 272;
        linked.state    = Dfs::FileState::Known;
        linked.hash     = Utils::calculate_hash(link);
        linked.sign     = owner.key().sign(linked.calculate_legacy_hash(owner.id())).value();
        // Every node of the old network wrote the hash of its rows there and kept the signature
        linked.hash = std::string(64, 'e');
        TEST_REQUIRE(database->insert("ActorsFiles", Utils::to_dbrow(linked)));
        TEST_REQUIRE(Dfs::legacy_catalog_row(catalog(linked.file_id)));

        auto made = node->dfs()->make_vector(owner.id(), linked.file_id, true);
        TEST_REQUIRE(made.has_value());
        // A copy of it that took only the template is empty and stays Known: it is not the whole vector, even when
        // the catalog carries the hash the owner signed
        {
            auto empty = made.value().second;
            auto first = Dfs::Packets::DfsVectorContentPackage { .owner_id        = owner.id(),
                                                                 .file_id         = linked.file_id,
                                                                 .vector_template = schema.value(),
                                                                 .vector_file     = link };
            TEST_REQUIRE(empty.handle_package(first));
            const DbRow where { { "owner_id", owner.id().to_string() }, { "file_id", linked.file_id } };
            TEST_REQUIRE(database->update(Dfs::Tables::DirsFile::TableNameActorsFiles,
                                          { { "hash", Utils::calculate_hash(link) }, { "state", "1" } },
                                          where));
            TEST_REQUIRE(!node->dfs()->is_file_already_downloaded(owner.id(), linked.file_id,
                                                                  Utils::calculate_hash(link)));
            TEST_REQUIRE(!node->dfs()->is_file_already_downloaded(owner.id(), linked.file_id,
                                                                  catalog(linked.file_id).hash));
        }
        auto&                                  target = made.value().second;
        Dfs::Packets::DfsVectorContentPackage package { .owner_id        = owner.id(),
                                                        .file_id         = linked.file_id,
                                                        .vector_template = schema.value(),
                                                        .vector_file     = link };
        auto other = package;
        other.vector_template =
            Json::deserialize<Dfs::CollectionTemplate>(
                std::string(R"({"name":"FilesListState","fields":[{"name":"owner","type":6,"required":true}]})"))
                .value();
        TEST_REQUIRE(!target.handle_package(other));
        auto unsigned_link        = package;
        unsigned_link.vector_file = link_to(Utils::calculate_hash(std::string("another-template")));
        TEST_REQUIRE(!target.handle_package(unsigned_link));
        TEST_REQUIRE(target.handle_package(package));

        // Another account wrote its own row there, as the old network let it: the row is taken, a forged one not
        TEST_REQUIRE(node->actor_index()->save_actor(stranger.to_public()).has_value());
        // The vector on disk now: its template signs the row, the network side takes the package
        auto stored = node->dfs()->make_vector(owner.id(), linked.file_id);
        TEST_REQUIRE(stored.has_value());
        DbRow written { { "id", "device-1" },
                        { "owner", stranger.id().to_string() },
                        { "state", "1" },
                        { "actor", stranger.id().to_string() },
                        { "timestamp", "1763741858200" },
                        { "status", "1" } };
        const auto [row_hash, no_content] = stored.value().second.calculate_hash(written);
        TEST_REQUIRE(!row_hash.empty() && !no_content);
        const auto signature = stranger.key().sign(row_hash);
        TEST_REQUIRE(signature.has_value());
        written["sign"] =
            std::string(reinterpret_cast<const char*>(signature.value().data()), signature.value().size());
        auto forged     = written;
        forged["state"] = "2";
        auto with_row    = package;
        with_row.content = { forged };
        TEST_REQUIRE(!target.handle_package(with_row));
        with_row.content = { written };
        TEST_REQUIRE(target.handle_package(with_row));
    }

    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
