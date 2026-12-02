#include <filesystem>
#include <set>

#include "dfs/catalog_metadata.h"
#include "dfs/catalog_sync.h"
#include "dfs/legacy_catalog.h"
#include "test_support.h"

// Catalog rows of the old network: an owner signed a vector's row with the hash of its template, and every node
// later wrote the hash of the rows there while keeping the signature
int main() {
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-legacy-catalog-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    Actor<KeyPrivate> owner, stranger;
    owner.create(ActorType::User);
    stranger.create(ActorType::User);
    const auto owner_key = owner.to_public();

    const auto legacy_row = [&](const std::string& name, Dfs::FileType type, const std::string& signed_hash) {
        Dfs::DirRow row;
        row.owner_id = owner.id();
        row.actor_id = owner.id();
        row.file_id  = Utils::calculate_hash("legacy-" + name);
        row.name     = name;
        row.type     = type;
        row.hash     = signed_hash;
        row.size     = 42;
        row.state    = Dfs::FileState::Ready;
        row.sign     = owner.key().sign(row.calculate_legacy_hash(owner.id())).value();
        return row;
    };
    const auto rows_hash = std::string(64, 'e');

    // A dictionary: the template is the core's own, as the old network serialized it
    const auto dictionary_template = Utils::calculate_hash(Dfs::legacy_dictionary_template());
    auto       dictionary = legacy_row("SubscriptionsPay", Dfs::FileType::Dictionary, dictionary_template);
    TEST_REQUIRE(Dfs::legacy_signed_row(dictionary, owner_key).has_value());
    auto drifted = dictionary;
    drifted.hash = rows_hash;
    const auto restored = Dfs::legacy_signed_row(drifted, owner_key);
    TEST_REQUIRE(restored.has_value() && restored.value().hash == dictionary.hash);
    auto renamed = drifted;
    renamed.name = "Another";
    TEST_REQUIRE(!Dfs::legacy_signed_row(renamed, owner_key).has_value());
    TEST_REQUIRE(!Dfs::legacy_signed_row(drifted, stranger.to_public()).has_value());
    auto current              = drifted;
    current.metadata_revision = 1;
    TEST_REQUIRE(!Dfs::legacy_signed_row(current, owner_key).has_value());

    // A vector: its template file is the one the owner signed
    const std::string template_text = R"({"name":"Names","fields":[{"name":"name","type":5}]})";
    auto vector = legacy_row("Names", Dfs::FileType::Vector, Utils::calculate_hash(template_text));
    vector.hash = rows_hash;
    TEST_REQUIRE(!Dfs::legacy_signed_row(vector, owner_key).has_value());
    TEST_REQUIRE(Dfs::legacy_signed_row(vector, owner_key, template_text).has_value());
    TEST_REQUIRE(!Dfs::legacy_signed_row(vector, owner_key, template_text + " ").has_value());
    TEST_REQUIRE(Dfs::legacy_template_signed(vector, owner_key, template_text));
    TEST_REQUIRE(!Dfs::legacy_template_signed(vector, owner_key, R"({"name":"Names","fields":[]})"));

    // A node keeps the first copy it holds; a copy with a replaced hash takes back the signed one
    auto database = std::make_shared<DbConnector>(home / "catalog.sqlite");
    TEST_REQUIRE(database->open());
    TEST_REQUIRE(database->query(Dfs::Tables::DirsFile::CreateTableQueryActorsFiles));
    const auto stored = Dfs::store_legacy_catalog_row(database, restored.value(), owner_key);
    TEST_REQUIRE(stored.has_value() && stored.value().changed);
    TEST_REQUIRE(stored.value().current.state == Dfs::FileState::Known);
    TEST_REQUIRE(!Dfs::store_legacy_catalog_row(database, renamed, owner_key).has_value());
    TEST_REQUIRE(!Dfs::store_catalog_metadata(database, restored.value(), owner_key).has_value());
    auto local = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(database, owner.id(), dictionary.file_id).value();
    TEST_REQUIRE(local.hash == dictionary.hash);
    TEST_REQUIRE(database->query("UPDATE ActorsFiles SET hash='" + rows_hash + "'"));
    const auto again = Dfs::store_legacy_catalog_row(database, restored.value(), owner_key);
    TEST_REQUIRE(again.has_value() && !again.value().changed);
    local = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(database, owner.id(), dictionary.file_id).value();
    TEST_REQUIRE(local.hash == dictionary.hash);

    // Pages carry only rows that verify, and a refused row neither travels nor breaks the cursor
    auto pages = std::make_shared<DbConnector>(home / "pages.sqlite");
    TEST_REQUIRE(pages->open());
    TEST_REQUIRE(pages->query(Dfs::Tables::DirsFile::CreateTableQueryActorsFiles));
    std::set<std::string> expected;
    TEST_REQUIRE(pages->query("BEGIN IMMEDIATE"));
    for (unsigned index = 0; index < 400; ++index) {
        auto row = legacy_row("entry-" + std::to_string(index), Dfs::FileType::File,
                              Utils::calculate_hash("content-" + std::to_string(index)));
        if (index % 3 == 0)
            row.name += " forged";
        else
            expected.insert(row.file_id);
        auto fields = Utils::to_dbrow(row);
        fields.erase("prev_file_id");
        TEST_REQUIRE(pages->insert("ActorsFiles", fields));
    }
    TEST_REQUIRE(pages->query("COMMIT"));
    const auto keep = [&](Dfs::DirRow& row) {
        const auto signed_row = Dfs::legacy_signed_row(row, owner_key);
        if (!signed_row.has_value())
            return false;
        row = signed_row.value();
        return true;
    };
    TEST_REQUIRE(Dfs::read_catalog_page(pages, { }).value().rows.empty());
    Dfs::CatalogRowsRequest request;
    std::set<std::string>   actual;
    while (true) {
        const auto page = Dfs::read_catalog_page(pages, request, keep);
        TEST_REQUIRE(page.has_value() && Dfs::valid_catalog_page(page.value(), request));
        for (const auto& row : page.value().rows)
            TEST_REQUIRE(actual.insert(row.file_id).second);
        if (!page.value().next.has_value())
            break;
        request.after = page.value().next.value();
    }
    TEST_REQUIRE(actual == expected);

    std::filesystem::remove_all(home);
    return 0;
}
