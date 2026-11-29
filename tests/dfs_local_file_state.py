"""Compile the actual local file state repair against controlled files and catalog rows."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class LocalFileStateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which(os.environ.get('RACCOON_TEST_CXX', 'c++'))
        if not compiler:
            raise unittest.SkipTest('a C++ compiler is required')
        source = (Path(__file__).resolve().parents[1] / 'sources/dfs/dfs_controller.cpp').read_text(encoding='utf-8')
        start = source.index('bool DfsController::repair_local_file_state(')
        method = source[start:source.index('\nvoid DfsController::check_all_files(', start)]
        cls.temporary = tempfile.TemporaryDirectory(prefix='dfs local file state ')
        cls.addClassCleanup(cls.temporary.cleanup)
        root = Path(cls.temporary.name)
        cls.binary = root / ('fixture.exe' if os.name == 'nt' else 'fixture')
        code = root / 'fixture.cpp'
        code.write_text(r'''
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using ActorId = std::string;
int logs = 0;
template<class... T> void eLog(const char*, T&&...) { ++logs; }
std::filesystem::path root;
struct FsPath {
    std::filesystem::path path;
    bool exists() const { return std::filesystem::exists(path); }
    std::expected<std::uintmax_t, int> file_size() const {
        std::error_code error;
        auto size = std::filesystem::file_size(path, error);
        if (error) { return std::unexpected(1); }
        return size;
    }
};
namespace Dfs {
enum class FileType { Folder = 0, File = 10, Vector = 30 };
enum class FileState { Removed = 0, Known = 1, Ready = 2, Partial = 3 };
struct DirRow {
    std::string file_id = "file";
    FileType type = FileType::File;
    FileState state = FileState::Known;
    std::uint64_t size = 8;
    std::string hash = "h:complete";
};
namespace Path {
std::expected<FsPath, int> file_path(const ActorId& owner, const std::string& file) {
    if (file == "no-path") { return std::unexpected(1); }
    return FsPath{root / owner / file};
}
}
}
namespace Utils {
std::expected<std::string, int> calculate_hash_file(const FsPath& path) {
    std::ifstream input(path.path, std::ios::binary);
    std::stringstream content;
    content << input.rdbuf();
    return "h:" + content.str();
}
}
struct Database { std::vector<std::tuple<ActorId, std::string, Dfs::FileState>> updates; };
namespace Dfs::Tables::DirsFile::ActorSpace {
void update_file_state(const std::shared_ptr<Database> db, const ActorId& owner, const std::string file,
                       Dfs::FileState state) {
    db->updates.emplace_back(owner, file, state);
}
}
struct DirsManager {
    std::shared_ptr<Database> db = std::make_shared<Database>();
    auto get_db_instance() { return db; }
};
struct DfsController {
    DirsManager dirs_manager_;
    bool repair_local_file_state(const ActorId& owner_id, const Dfs::DirRow& row);
};
''' + method + r'''
void require(bool condition) { if (!condition) { throw std::runtime_error("fixture assertion"); } }
int main(int argc, char** argv) {
    if (argc != 3) { return 3; }
    try {
        root = argv[2];
        const std::string mode = argv[1];
        std::filesystem::create_directories(root / "owner");
        Dfs::DirRow row;
        std::string content = "complete";
        if (mode == "partial") { row.state = Dfs::FileState::Partial; }
        if (mode == "ready") { row.state = Dfs::FileState::Ready; }
        if (mode == "removed") { row.state = Dfs::FileState::Removed; }
        if (mode == "vector") { row.type = Dfs::FileType::Vector; }
        if (mode == "folder") { row.type = Dfs::FileType::Folder; }
        if (mode == "short") { content = "partial"; row.hash = "h:partial"; }
        if (mode == "other-hash") { content = "corrupt!"; }
        if (mode == "no-path") { row.file_id = "no-path"; }
        if (mode != "missing") { std::ofstream(root / "owner" / row.file_id, std::ios::binary) << content; }
        DfsController controller;
        const bool repaired = controller.repair_local_file_state("owner", row);
        const auto& updates = controller.dirs_manager_.db->updates;
        if (mode == "known" || mode == "partial") {
            require(repaired && logs == 1 && updates.size() == 1);
            require(updates[0] == std::make_tuple(std::string("owner"), std::string("file"), Dfs::FileState::Ready));
            return 0;
        }
        require(!repaired && logs == 0 && updates.empty());
        return 0;
    } catch (...) { return 2; }
}
''', encoding='utf-8')
        if Path(compiler).name.lower() in ('cl', 'cl.exe'):
            command = [compiler, '/nologo', '/std:c++latest', '/EHsc', str(code), '/Fe:' + str(cls.binary)]
        else:
            command = [compiler, '-std=c++23', str(code), '-o', str(cls.binary)]
        result = subprocess.run(command, cwd=root, capture_output=True, text=True, timeout=60)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def test_complete_local_file_becomes_ready(self):
        for mode in ('known', 'partial', 'ready', 'removed', 'vector', 'folder', 'missing', 'short',
                     'other-hash', 'no-path'):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(prefix='dfs files ') as files:
                result = subprocess.run([str(self.binary), mode, files], capture_output=True, text=True, timeout=5)
                self.assertEqual(result.returncode, 0, mode)


if __name__ == '__main__':
    unittest.main()
