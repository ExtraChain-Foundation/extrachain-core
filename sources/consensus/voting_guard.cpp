/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License, or
 * (at your option) any later version.
 */

#include "consensus/voting_guard.h"
#include "utils/exc_logs.h"
#include "utils/file_io.h"

#include <fmt/format.h>
#include <sodium.h>
#include <sqlite3.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <pwd.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace ExtraChain::Consensus {
    namespace {
        namespace fs = std::filesystem;

        constexpr std::size_t TokenSize = 64;
        constexpr std::size_t PairSize  = 2 * (TokenSize + 1);

        constexpr std::string_view LocalPrefix = "voting-guard-";
        constexpr std::string_view LocalSuffix = ".token";

        struct FileId {
            std::uintmax_t volume;
            std::uintmax_t file;

            bool operator==(const FileId&) const = default;
        };

        std::optional<FileId> identify(const fs::path& path) {
#ifdef _WIN32
            const auto handle = CreateFileW(path.c_str(),
                                            0,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                            nullptr,
                                            OPEN_EXISTING,
                                            FILE_FLAG_OPEN_REPARSE_POINT,
                                            nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                return std::nullopt;
            }
            BY_HANDLE_FILE_INFORMATION info { };
            const bool                 available = GetFileInformationByHandle(handle, &info) != 0;
            CloseHandle(handle);
            if (!available || info.nNumberOfLinks != 1
                || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
                return std::nullopt;
            }
            return FileId { info.dwVolumeSerialNumber,
                            (static_cast<std::uintmax_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow };
#else
            struct stat info { };
            if (::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1) {
                return std::nullopt;
            }
            return FileId { static_cast<std::uintmax_t>(info.st_dev), static_cast<std::uintmax_t>(info.st_ino) };
#endif
        }

        bool missing(const fs::path& path) {
            std::error_code error;
            const auto      status = fs::symlink_status(path, error);
            return status.type() == fs::file_type::not_found
                   && (!error || error == std::errc::no_such_file_or_directory);
        }

        bool outside(const fs::path& path, const fs::path& root) {
            for (auto parent = path; !parent.empty();) {
                std::error_code error;
                if (parent == root || (fs::exists(parent, error) && fs::equivalent(parent, root, error))
                    || error) {
                    return false;
                }
                const auto next = parent.parent_path();
                if (next == parent) {
                    break;
                }
                parent = next;
            }
            return true;
        }

        fs::path external_directory() {
#ifdef _WIN32
            const auto* override_path = _wgetenv(L"EXTRACHAIN_VOTING_GUARD_DIR");
            const auto* home          = _wgetenv(L"LOCALAPPDATA");
#else
            const auto* override_path = std::getenv("EXTRACHAIN_VOTING_GUARD_DIR");
            const auto* home          = std::getenv("HOME");
            // A service can run without it
            if (home == nullptr || *home == 0) {
                const auto* user = ::getpwuid(::getuid());
                home             = user != nullptr ? user->pw_dir : nullptr;
            }
#endif
            if (override_path != nullptr) {
                return fs::path(override_path);
            }
            if (home == nullptr || *home == 0) {
                return { };
            }
            return fs::path(home) / ".extrachain" / "voting-guards";
        }

        std::string to_hex(const std::array<unsigned char, TokenSize / 2>& bytes) {
            std::array<char, TokenSize + 1> hex { };
            sodium_bin2hex(hex.data(), hex.size(), bytes.data(), bytes.size());
            return std::string(hex.data(), TokenSize);
        }

        std::string identity_key(const std::string& network, const std::string& validator) {
            const auto identity = std::to_string(network.size()) + ":" + network + validator;
            std::array<unsigned char, TokenSize / 2> bytes { };
            crypto_generichash(bytes.data(),
                               bytes.size(),
                               reinterpret_cast<const unsigned char*>(identity.data()),
                               identity.size(),
                               nullptr,
                               0);
            return to_hex(bytes);
        }

        std::string random_token() {
            std::array<unsigned char, TokenSize / 2> bytes { };
            randombytes_buf(bytes.data(), bytes.size());
            return to_hex(bytes);
        }

        bool valid_token(std::string_view token) {
            return token.size() == TokenSize && token.find_first_not_of("0123456789abcdef") == token.npos;
        }

        struct TokenPair {
            std::string previous;
            std::string next;

            bool operator==(const TokenPair&) const = default;
        };

        std::optional<TokenPair> read_pair(const fs::path& path) {
            std::error_code error;
            if (fs::file_size(path, error) != PairSize || error) {
                return std::nullopt;
            }
            auto stored = FileIo::read_all(path);
            if (!stored.has_value() || stored.value().size() != PairSize) {
                return std::nullopt;
            }
            const auto& text     = stored.value();
            const auto  previous = std::string_view(text).substr(0, TokenSize);
            const auto  next     = std::string_view(text).substr(TokenSize + 1, TokenSize);
            if (text[TokenSize] != '\n' || text.back() != '\n' || !valid_token(previous) || !valid_token(next)
                || previous == next) {
                return std::nullopt;
            }
            return TokenPair { std::string(previous), std::string(next) };
        }

        bool exec(sqlite3* db, const char* sql) {
            return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
        }

        using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

        Statement prepare(sqlite3* db, const char* sql) {
            sqlite3_stmt* statement = nullptr;
            sqlite3_prepare_v2(db, sql, -1, &statement, nullptr);
            return Statement(statement, sqlite3_finalize);
        }

        bool bind_text(sqlite3_stmt* statement, int index, const std::string& value) {
            return sqlite3_bind_text64(statement, index, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8)
                   == SQLITE_OK;
        }

        std::string column_text(sqlite3_stmt* statement, int index) {
            if (sqlite3_column_type(statement, index) != SQLITE_TEXT) {
                return { };
            }
            const auto* value = sqlite3_column_text(statement, index);
            if (value == nullptr) {
                return { };
            }
            return std::string(reinterpret_cast<const char*>(value), sqlite3_column_bytes(statement, index));
        }

        bool pragma(sqlite3* db, const char* sql, std::string_view expected) {
            auto statement = prepare(db, sql);
            return statement && sqlite3_step(statement.get()) == SQLITE_ROW
                   && column_text(statement.get(), 0) == expected && sqlite3_step(statement.get()) == SQLITE_DONE;
        }
    } // namespace

    struct VotingGuard::State {
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database { nullptr, sqlite3_close };
        fs::path                                           external_path;
        fs::path                                           local_path;
        std::optional<FileId>                              external_id;
        std::optional<FileId>                              local_id;
        std::string                                        start_hash;
        std::string                                        previous_start;
        TokenPair                                          tokens;
        std::mutex                                         mutex;
        bool                                               failed = false;

        bool external_matches() const {
            int        moved  = 0;
            const auto result = sqlite3_file_control(database.get(), "main", SQLITE_FCNTL_HAS_MOVED, &moved);
            return (result == SQLITE_OK || result == SQLITE_NOTFOUND) && moved == 0 && external_id.has_value()
                   && identify(external_path) == external_id;
        }

        bool local_matches() const {
            return local_id.has_value() && identify(local_path) == local_id && read_pair(local_path) == tokens;
        }

        bool write_local(TokenPair pair) {
            if (pair.previous == pair.next
                || !FileIo::write_private_atomic(local_path, pair.previous + '\n' + pair.next + '\n')
                        .has_value()) {
                return false;
            }
            local_id = identify(local_path);
            tokens   = std::move(pair);
            return local_matches();
        }

        bool replace_token(const std::string& previous) {
            auto statement = prepare(database.get(),
                                     "UPDATE voting_guard SET token = ?1, start_hash = ?2 "
                                     "WHERE id = 1 AND start_hash IN (?2, ?4) AND token = ?3");
            return statement && bind_text(statement.get(), 1, tokens.next)
                   && bind_text(statement.get(), 2, start_hash) && bind_text(statement.get(), 3, previous)
                   && bind_text(statement.get(), 4, previous_start.empty() ? start_hash : previous_start)
                   && sqlite3_step(statement.get()) == SQLITE_DONE && sqlite3_changes(database.get()) == 1;
        }

        // The first start stopped before its commit: nothing was signed with this record yet
        bool never_written() const {
            auto statement = prepare(database.get(), "SELECT count(*) FROM sqlite_master");
            return statement && sqlite3_step(statement.get()) == SQLITE_ROW
                   && sqlite3_column_int(statement.get(), 0) == 0;
        }

        // The start and the token of the record, both empty when it cannot be read
        std::pair<std::string, std::string> stored() const {
            auto statement = prepare(database.get(), "SELECT id, start_hash, token FROM voting_guard");
            if (!statement || sqlite3_step(statement.get()) != SQLITE_ROW
                || sqlite3_column_int(statement.get(), 0) != 1) {
                return { };
            }
            auto start = column_text(statement.get(), 1);
            auto token = column_text(statement.get(), 2);
            if (!valid_token(token) || sqlite3_step(statement.get()) != SQLITE_DONE) {
                return { };
            }
            return { std::move(start), std::move(token) };
        }

        bool enroll() {
            if (!exec(database.get(),
                      "CREATE TABLE voting_guard(id INTEGER PRIMARY KEY CHECK(id = 1), "
                      "start_hash TEXT NOT NULL, token TEXT NOT NULL)")
                || !write_local({ random_token(), random_token() })) {
                return false;
            }
            auto statement = prepare(database.get(), "INSERT INTO voting_guard VALUES(1, ?1, ?2)");
            return statement && bind_text(statement.get(), 1, start_hash)
                   && bind_text(statement.get(), 2, tokens.next) && sqlite3_step(statement.get()) == SQLITE_DONE;
        }

        // The reason why the record does not let this profile vote, empty when it does
        std::string_view resume() {
            const auto pair = read_pair(local_path);
            if (!pair.has_value()) {
                return "its part in the consensus folder cannot be read";
            }
            tokens                    = pair.value();
            const auto [start, token] = stored();
            if (token.empty()) {
                return "it cannot be read";
            }
            if (start != start_hash && (previous_start.empty() || start != previous_start)) {
                return "it belongs to another start of this network";
            }
            // The local pair is durable before SQLite changes. A crash in that gap leaves the previous token.
            if (token != tokens.next && token != tokens.previous) {
                return "it is newer than this data folder: the folder was restored from an older copy";
            }
            // The first start after a continuation takes the record over to the new chain
            if ((token != tokens.next || start != start_hash) && !replace_token(token)) {
                return "it cannot be written";
            }
            return {};
        }
    };

    VotingGuard::VotingGuard(std::unique_ptr<State> state)
        : state_(std::move(state)) {
    }

    VotingGuard::~VotingGuard() = default;

    bool VotingGuard::is_local_record(std::string_view file_name) {
        return file_name.starts_with(LocalPrefix) && file_name.ends_with(LocalSuffix);
    }

    std::shared_ptr<VotingGuard> VotingGuard::open(const fs::path&           directory,
                                                   const std::string&        network,
                                                   const std::string&        validator,
                                                   const std::string&        start_hash,
                                                   const std::string&        previous_start,
                                                   std::chrono::milliseconds wait) {
        fs::path   external_path;
        const auto refuse = [&](std::string_view reason) -> std::shared_ptr<VotingGuard> {
            eWarning("[Shadow] The voting record does not let this node vote: {} ({})",
                     reason,
                     external_path.string());
            return nullptr;
        };
        if (directory.empty() || network.empty() || validator.empty() || start_hash.empty() || sodium_init() < 0) {
            return refuse("no validator to keep it for");
        }

        std::error_code error;
        auto            absolute = fs::absolute(directory, error);
        if (error) {
            return refuse("the consensus folder is not there");
        }
        if (absolute.filename().empty()) {
            absolute = absolute.parent_path();
        }
        const auto node_root = fs::canonical(absolute.parent_path(), error);
        if (error) {
            return refuse("the consensus folder is not there");
        }
        const auto local_directory = fs::canonical(absolute, error);
        if (error || !fs::is_directory(local_directory, error) || error) {
            return refuse("the consensus folder is not there");
        }
        external_path = external_directory();
        if (!external_path.is_absolute()) {
            return refuse("no absolute folder for it, set EXTRACHAIN_VOTING_GUARD_DIR");
        }
        const auto external = fs::weakly_canonical(external_path, error);
        if (error || !outside(external, node_root) || !outside(external, local_directory)) {
            return refuse("it has to be outside the data folder of the node, set EXTRACHAIN_VOTING_GUARD_DIR");
        }
        fs::create_directories(external, error);
        if (error) {
            return refuse("its folder cannot be created");
        }
        const auto external_resolved = fs::canonical(external, error);
        if (error || !outside(external_resolved, node_root) || !outside(external_resolved, local_directory)) {
            return refuse("it has to be outside the data folder of the node, set EXTRACHAIN_VOTING_GUARD_DIR");
        }

        const auto key        = identity_key(network, validator);
        auto       state      = std::make_unique<State>();
        external_path         = external_resolved / (key + ".sqlite3");
        state->external_path  = external_path;
        state->local_path     = local_directory / fmt::format("{}{}{}", LocalPrefix, key, LocalSuffix);
        state->start_hash     = start_hash;
        state->previous_start = previous_start;
        const bool created    = missing(state->external_path);
        if (created && !missing(state->local_path)) {
            return refuse("it is missing, and the data folder has its part: the home folder or the volume is new");
        }

        sqlite3*   db       = nullptr;
        const auto filename = state->external_path.u8string();
        const int  flags    = SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW | (created ? SQLITE_OPEN_CREATE : 0);
        const int  opened = sqlite3_open_v2(reinterpret_cast<const char*>(filename.c_str()), &db, flags, nullptr);
        state->database.reset(db);
        if (opened != SQLITE_OK || sqlite3_db_readonly(db, "main") != 0) {
            return refuse("it cannot be opened for writing");
        }
        state->external_id = identify(state->external_path);
        sqlite3_busy_timeout(db, static_cast<int>(wait.count()));
        if (!state->external_matches() || !pragma(db, "PRAGMA locking_mode=EXCLUSIVE", "exclusive")
            || !pragma(db, "PRAGMA journal_mode=DELETE", "delete")
            || !exec(db, "PRAGMA synchronous=FULL; PRAGMA fullfsync=ON; BEGIN EXCLUSIVE")) {
            return refuse(sqlite3_errcode(db) == SQLITE_BUSY ? "another process of this validator holds it"
                                                             : "it cannot be locked");
        }
        if (state->never_written()) {
            if (!state->enroll()) {
                return refuse("it cannot be written");
            }
        } else {
            state->local_id = identify(state->local_path);
            if (!state->local_id.has_value()) {
                return refuse("the data folder has no part of it: another folder of this validator voted here");
            }
            if (const auto reason = state->resume(); !reason.empty()) {
                return refuse(reason);
            }
        }
        if (!exec(db, "COMMIT") || !state->external_matches() || !state->local_matches()) {
            return refuse("it cannot be written");
        }
        // A signature waits for each write: a record that is locked now is a fault, not a neighbour
        sqlite3_busy_timeout(db, 0);

        return std::shared_ptr<VotingGuard>(new VotingGuard(std::move(state)));
    }

    bool VotingGuard::advance() {
        std::lock_guard lock(state_->mutex);
        if (state_->failed) {
            return false;
        }
        const auto previous = state_->tokens.next;
        // A signature can leave the process only after both markers are durable.
        state_->failed = !state_->external_matches() || !state_->local_matches()
                         || !state_->write_local({ previous, random_token() }) || !state_->replace_token(previous)
                         || !state_->external_matches() || !state_->local_matches();
        return !state_->failed;
    }
} // namespace ExtraChain::Consensus
