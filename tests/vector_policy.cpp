#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "managers/account_controller.h"
#include "test_support.h"

#include <algorithm>
#include <filesystem>
#include <memory>

int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-vector-policy-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    Actor<KeyPrivate> owner, stranger;
    owner.create(ActorType::User);
    stranger.create(ActorType::User);
    node->account_controller()->create_profile("vector-policy", ActorType::User, owner);
    TEST_REQUIRE(node->actor_index()->save_actor(stranger.to_public()).has_value());
    auto schema = Dfs::CollectionTemplate::create("OwnerRows").value();
    schema.use_id().add_fields({ Dfs::Field::String("payload") });
    const auto owned_file = node->dfs()->store_vector(owner.id(), owner.id(), "OwnerRows", schema);
    TEST_REQUIRE(owned_file.has_value());
    auto  owned        = node->dfs()->make_vector(owner.id(), owned_file.value().file_id).value().second;
    auto  unauthorized = DfsVector::load(node.get(), stranger, owner.id(), owned_file.value().file_id).value();
    DbRow row { { "id", "one" }, { "payload", "original" } };
    TEST_REQUIRE(owned.store_add(row));
    DbRow attempt { { "id", "one" }, { "payload", "replacement" } };
    TEST_REQUIRE(!unauthorized.store_add(attempt));
    const auto sign = [&](DfsVector& vector, DbRow candidate) {
        candidate["actor"]     = stranger.id().to_string();
        candidate["timestamp"] = std::to_string(Utils::current_date_ms() + 1000);
        const auto hash        = vector.calculate_hash(candidate);
        TEST_REQUIRE(!hash.first.empty());
        candidate["sign"] = ByteArray(stranger.key().sign(hash.first).value()).toString();
        return candidate;
    };
    auto forged = sign(owned, row);
    // Until a separate system of access rights any account writes its own rows (owner 18.12), but a row of the
    // owner stays its own
    TEST_REQUIRE(owned.verify(forged));
    TEST_REQUIRE(!owned.local_add(forged, true).has_value());
    TEST_REQUIRE_EQ(owned.read_row("one").value().at("payload"), std::string("original"));
    TEST_REQUIRE(!unauthorized.remove("one").has_value());
    auto added       = row;
    added["id"]      = "free";
    added["payload"] = "stranger";
    added            = sign(owned, added);
    TEST_REQUIRE(owned.local_add(added, true).has_value());
    TEST_REQUIRE_EQ(owned.read_row("free").value().at("payload"), std::string("stranger"));
    // A row changed after its author signed it is refused as before
    auto tampered       = added;
    tampered["payload"] = "changed";
    TEST_REQUIRE(!owned.verify(tampered));
    auto package          = owned.generate_content_package_empty().value();
    package.content       = { tampered };
    const auto owned_path = Dfs::Path::file_path(owner.id(), owned_file.value().file_id).value();
    std::filesystem::remove(owned_path.native());
    TEST_REQUIRE(!owned.handle_package(package));
    TEST_REQUIRE(!std::filesystem::exists(owned_path.native()));
    package.content = { row };
    TEST_REQUIRE(owned.handle_package(package));

    schema.set_write_policy(Dfs::VectorWritePolicy::ActorNamespace);
    const auto shared_file = node->dfs()->store_vector(owner.id(), owner.id(), "SharedRows", schema);
    TEST_REQUIRE(shared_file.has_value());
    auto  shared = node->dfs()->make_vector(owner.id(), shared_file.value().file_id).value().second;
    auto  writer = DfsVector::load(node.get(), stranger, owner.id(), shared_file.value().file_id).value();
    DbRow first { { "id", "same" }, { "payload", "owner" } };
    DbRow second { { "id", "same" }, { "payload", "participant" } };
    TEST_REQUIRE(shared.store_add(first));
    TEST_REQUIRE(writer.store_add(second));
    TEST_REQUIRE_EQ(first.at("id"), owner.id().to_string() + ":same");
    TEST_REQUIRE_EQ(second.at("id"), stranger.id().to_string() + ":same");
    TEST_REQUIRE_EQ(shared.read_row("same").value().at("payload"), std::string("owner"));
    TEST_REQUIRE_EQ(writer.read_row("same").value().at("payload"), std::string("participant"));
    TEST_REQUIRE_EQ(shared.read_row(second.at("id")).value().at("payload"), std::string("participant"));
    forged = sign(shared, first);
    TEST_REQUIRE(!shared.local_add(forged, true).has_value());
    DbRow preclaim { { "id", owner.id().to_string() + ":absent" }, { "payload", "preclaim" } };
    TEST_REQUIRE(!writer.store_add(preclaim));
    const auto root = shared.index_root().value().hash;
    package         = shared.generate_content_package().value();
    std::ranges::reverse(package.content);
    const auto shared_path = Dfs::Path::file_path(owner.id(), shared_file.value().file_id).value();
    std::filesystem::remove(shared_path.native());
    auto invalid = package;
    invalid.content.clear();
    invalid.vector_template.set_write_policy(Dfs::VectorWritePolicy::OwnerOnly);
    invalid.vector_file = Json::serialize(invalid.vector_template);
    TEST_REQUIRE(!shared.handle_package(invalid));
    TEST_REQUIRE(!std::filesystem::exists(shared_path.native()));
    invalid         = package;
    invalid.content = { forged };
    TEST_REQUIRE(!shared.handle_package(invalid));
    TEST_REQUIRE(!std::filesystem::exists(shared_path.native()));
    TEST_REQUIRE(shared.handle_package(package));
    TEST_REQUIRE_EQ(shared.index_root().value().hash, root);
    TEST_REQUIRE(!writer.remove(first.at("id")).has_value());
    const auto removed = writer.remove("same");
    TEST_REQUIRE(removed.has_value() && removed.value().at("status") == "0");
    TEST_REQUIRE(shared.verify(removed.value()));
    TEST_REQUIRE(shared.read_row("same").has_value());
    TEST_REQUIRE(!shared.read_row(second.at("id")).has_value());
    invalid = package;
    invalid.vector_template.set_write_policy(Dfs::VectorWritePolicy::OwnerOnly);
    invalid.vector_file = Json::serialize(invalid.vector_template);
    TEST_REQUIRE(!shared.handle_package(invalid));

    auto names = Dfs::CollectionTemplate::create("Names").value();
    names.set_write_policy(Dfs::VectorWritePolicy::ActorNamespace).add_fields({ Dfs::Field::String("name") });
    const auto names_file = node->dfs()->store_vector(owner.id(), owner.id(), "Names", names);
    TEST_REQUIRE(names_file.has_value());
    auto  owner_name = node->dfs()->make_vector(owner.id(), names_file.value().file_id).value().second;
    auto  other_name = DfsVector::load(node.get(), stranger, owner.id(), names_file.value().file_id).value();
    DbRow alias { { "name", "same display name" } }, other_alias = alias;
    TEST_REQUIRE(owner_name.store_add(alias) && other_name.store_add(other_alias));
    TEST_REQUIRE_EQ(owner_name.read_rows().value().size(), std::size_t(2));
    names.add_fields({ Dfs::Field::String("unique_value").unique() });
    TEST_REQUIRE(!Dfs::vector_storage_template(names, false).has_value());
    schema.set_write_policy(static_cast<Dfs::VectorWritePolicy>(99));
    TEST_REQUIRE(!Dfs::vector_storage_template(schema, false).has_value());

    // A catalog written before template hashes: a dictionary has the system schema, a vector has none to trust
    const auto catalog        = node->dfs()->dirs_manager().get_db_instance();
    const auto legacy_catalog = [&](const std::string& file_id) {
        TEST_REQUIRE(catalog->update(Dfs::Tables::DirsFile::TableNameActorsFiles,
                                     { { "template_hash", "" }, { "metadata_revision", "0" } },
                                     { { "owner_id", owner.id().to_string() }, { "file_id", file_id } }));
    };
    const auto dictionary_file = node->dfs()->store_dictionary(owner.id(), owner.id(), "LegacyDictionary");
    TEST_REQUIRE(dictionary_file.has_value());
    const auto& dictionary_id = dictionary_file.value().file_id;
    legacy_catalog(dictionary_id);
    TEST_REQUIRE(node->dfs()->dictionary_set_value(owner.id(), dictionary_id, "key", "value", owner.id()));
    TEST_REQUIRE_EQ(node->dfs()->read_dictionary(owner.id(), dictionary_id, "key").value(), std::string("value"));
    auto dictionary = node->dfs()->make_vector(owner.id(), dictionary_id).value().second;
    package         = dictionary.generate_content_package().value();
    invalid         = package;
    invalid.vector_template.set_write_policy(Dfs::VectorWritePolicy::ActorNamespace);
    const auto dictionary_path = Dfs::Path::file_path(owner.id(), dictionary_id).value();
    std::filesystem::remove(dictionary_path.native());
    TEST_REQUIRE(!dictionary.handle_package(invalid));
    TEST_REQUIRE(dictionary.handle_package(package));
    TEST_REQUIRE_EQ(node->dfs()->read_dictionary(owner.id(), dictionary_id, "key").value(), std::string("value"));

    // Any account adds its own keys to a dictionary (owner 18.12), but changes and removes only the keys it wrote;
    // the creator changes every key
    auto guest = DfsVector::load(node.get(),
                                 stranger,
                                 owner.id(),
                                 dictionary_id,
                                 Dfs::DataSecurity::Public,
                                 { },
                                 Dfs::FileType::Dictionary)
                     .value();
    DbRow theirs { { "id", "guest" }, { "value", "theirs" } }, taken { { "id", "key" }, { "value", "taken" } };
    TEST_REQUIRE(guest.store_add(theirs));
    TEST_REQUIRE(!guest.store_add(taken));
    TEST_REQUIRE(!guest.remove("key").has_value());
    TEST_REQUIRE_EQ(node->dfs()->read_dictionary(owner.id(), dictionary_id, "key").value(), std::string("value"));
    TEST_REQUIRE_EQ(node->dfs()->read_dictionary(owner.id(), dictionary_id, "guest").value(),
                    std::string("theirs"));
    TEST_REQUIRE(node->dfs()->dictionary_set_value(owner.id(), dictionary_id, "guest", "creator", owner.id()));
    TEST_REQUIRE_EQ(node->dfs()->read_dictionary(owner.id(), dictionary_id, "guest").value(),
                    std::string("creator"));
    TEST_REQUIRE(node->dfs()->dictionary_remove_value(owner.id(), dictionary_id, "guest", owner.id()));
    TEST_REQUIRE(!node->dfs()->read_dictionary(owner.id(), dictionary_id, "guest").has_value());

    // A row signed before the v1 row signature: valid in a vector from that time, refused in a current one
    const auto old_row = [&](const std::string& file_id, const std::string& id, const std::string& name) {
        DbRow old { { "id", id },
                    { name, "legacy" },
                    { "status", "1" },
                    { "timestamp", std::to_string(Utils::current_date_ms()) },
                    { "actor", owner.id().to_string() } };
        const auto hash =
            Utils::calculate_hash("1" + old.at("timestamp") + owner.id().to_string() + file_id + id + "legacy");
        old["sign"] = ByteArray(owner.key().sign(hash).value()).toString();
        return old;
    };
    const auto old_entry = old_row(dictionary_id, "old", "value");
    TEST_REQUIRE(dictionary.verify(old_entry));
    TEST_REQUIRE(dictionary.local_add(old_entry, true).has_value());
    TEST_REQUIRE_EQ(node->dfs()->read_dictionary(owner.id(), dictionary_id, "old").value(), std::string("legacy"));
    package = dictionary.generate_content_package().value();
    std::filesystem::remove(dictionary_path.native());
    TEST_REQUIRE(dictionary.handle_package(package));
    TEST_REQUIRE_EQ(node->dfs()->read_dictionary(owner.id(), dictionary_id, "old").value(), std::string("legacy"));
    TEST_REQUIRE(
        !shared.verify(old_row(shared_file.value().file_id, owner.id().to_string() + ":old", "payload")));
    legacy_catalog(owned_file.value().file_id);
    DbRow later { { "id", "two" }, { "payload", "later" } };
    TEST_REQUIRE(!owned.store_add(later));
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    return 0;
}
