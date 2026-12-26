#include <filesystem>
#include <fstream>
#include <memory>

#include "chain/actor.h"
#include "core/extrachain_node.h"
#include "dfs/dfs_service.h"
#include "dfs/dirs_manager.h"
#include "encryption/encryption_tools.h"
#include "managers/account_controller.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"

// The stream format replaced the encryption of files, and nobody could take out of the storage what they had put
// there with an earlier release: the export refused each such file
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("exc-export-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    Actor<KeyPrivate> owner;
    owner.create(ActorType::User);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    node->account_controller()->create_profile("export", ActorType::User, owner);
    node->dfs()->set_mode(DfsMode::Full);

    std::string content(200001, '\0');
    for (std::size_t i = 0; i < content.size(); ++i) {
        content[i] = static_cast<char>(i % 251);
    }
    TEST_REQUIRE(FileIo::write_atomic(directory / "photo.bin", content).has_value());
    const KeyPass key = Cryptography::keygen();

    int        folders  = 0;
    const auto exported = [&](const std::string &file_id, const std::optional<KeyPass> &with) -> std::string {
        const auto folder = directory / ("out-" + std::to_string(++folders));
        std::filesystem::create_directories(folder);
        const auto result =
            node->dfs()->export_file(owner.id(), file_id, FsPath::create(folder.string()).value(), with);
        const auto file = folder / "photo.bin";
        TEST_REQUIRE_EQ(result.has_value(), std::filesystem::exists(file));
        return result.has_value() ? FileIo::read_all(file).value() : "refused";
    };
    // The same file as an earlier release kept it: blocks of 60008 bytes, and their hash in the catalog
    const auto replace = [&](const std::string &file_id, const std::string &bytes, bool in_catalog) {
        const auto path = Dfs::Path::file_path(owner.id(), file_id).value();
        TEST_REQUIRE(FileIo::write_atomic(path.native(), bytes).has_value());
        if (in_catalog) {
            const auto hash = Utils::calculate_hash_file(path);
            TEST_REQUIRE(hash.has_value());
            TEST_REQUIRE(node->dfs()->get_db_instance()->query("UPDATE ActorsFiles SET hash = '" + hash.value()
                                                               + "' WHERE file_id = '" + file_id + "'"));
        }
    };

    for (const bool own : { true, false }) {
        const auto with = own ? std::nullopt : std::make_optional(key);
        const auto stored =
            node->dfs()->store_file(owner.id(),
                                    owner.id(),
                                    directory / "photo.bin",
                                    "",
                                    "photo.bin",
                                    own ? Dfs::DataSecurity::Self : Dfs::DataSecurity::Key,
                                    own ? Dfs::DataSecurityData(Dfs::DataSecuritySelf { .my_actor = owner.id() })
                                        : Dfs::DataSecurityData(Dfs::DataSecurityKey { .key = key }));
        TEST_REQUIRE(stored.has_value());
        TEST_REQUIRE(exported(stored->file_id, with) == content);

        std::string earlier;
        std::size_t last = 0;
        for (std::size_t offset = 0; offset < content.size(); offset += 60008) {
            const auto part  = content.substr(offset, 60008);
            const auto bytes = Bytes(part.begin(), part.end());
            const auto block =
                own ? Cryptography::asymmetric_encrypt(bytes, owner.key().secret_key(), owner.key().public_key())
                    : Cryptography::symmetric_encrypt(bytes, key);
            TEST_REQUIRE(block.has_value());
            last = earlier.size();
            earlier.append(block.value().begin(), block.value().end());
        }
        replace(stored->file_id, earlier, true);
        TEST_REQUIRE(exported(stored->file_id, with) == content);
        // Without its last block the file still opens, and its hash refuses it
        replace(stored->file_id, earlier.substr(0, last), false);
        TEST_REQUIRE(exported(stored->file_id, with) == "refused");
    }

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("EXPORT: pass\n");
    return 0;
}
