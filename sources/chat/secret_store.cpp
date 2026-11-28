/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include "chat/secret_store.h"
#include "secret_util.h"

#include <sodium.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace SecretChat {

namespace {

// 2: opaque file names, the record name sealed inside. 3: keys and names by BLAKE3
constexpr std::array<std::uint8_t, 4> StoreMagic { 'S', 'C', 'R', 3 };
constexpr std::string_view            Extension = ".rec";
constexpr std::string_view            TempExtension = ".tmp";
constexpr std::size_t                 MaxRecord = 64 * 1024 * 1024;
constexpr std::size_t                 MaxName   = 255;
constexpr std::size_t                 NonceSize = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr std::size_t                 TagSize   = crypto_aead_xchacha20poly1305_ietf_ABYTES;
// Magic, nonce and length of the sealed name
constexpr std::size_t                 HeadSize  = 4 + NonceSize + 2;
constexpr std::size_t                 FileIdSize = 16;
// BLAKE3 contexts of the two keys made from the device key
constexpr std::string_view            SealLabel = "RaccoonLine 2026-11-28 secret-store seal";
constexpr std::string_view            NameLabel = "RaccoonLine 2026-11-28 secret-store name";
constexpr std::string_view            NameAd    = "secret-store/name-of/v3:";

Key32 derive(const Key32 &key, std::string_view label) {
    Key32 out {};
    SecretChat::detail::blake3_derive(label, key, out);
    return out;
}

std::span<const std::uint8_t> bytes_of(std::string_view s) {
    return { reinterpret_cast<const std::uint8_t *>(s.data()), s.size() };
}

std::string name_ad(const std::string &file) {
    return std::string(NameAd) + file;
}

Bytes seal_bytes(std::span<const std::uint8_t> plain, std::span<const std::uint8_t> ad, const Key32 &key, std::uint8_t *nonce) {
    randombytes_buf(nonce, NonceSize);
    Bytes              out(plain.size() + TagSize);
    unsigned long long len = 0;
    crypto_aead_xchacha20poly1305_ietf_encrypt(out.data(), &len, plain.data(), plain.size(), ad.data(), ad.size(),
                                               nullptr, nonce, key.data());
    out.resize(len);
    return out;
}

std::optional<Bytes> open_bytes(std::span<const std::uint8_t> sealed, std::span<const std::uint8_t> ad, const Key32 &key,
                          const std::uint8_t *nonce) {
    if (sealed.size() < TagSize)
        return std::nullopt;
    Bytes              out(sealed.size() - TagSize);
    unsigned long long len = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(out.data(), &len, nullptr, sealed.data(), sealed.size(), ad.data(),
                                                   ad.size(), nonce, key.data())
        != 0)
        return std::nullopt;
    out.resize(len);
    return out;
}

// Writes a whole file and makes the system put it on the disk before returning
bool write_synced(const std::filesystem::path &path, std::span<const std::uint8_t> data) {
#ifdef _WIN32
    std::FILE *file = _wfopen(path.c_str(), L"wb");
#else
    std::FILE *file = std::fopen(path.c_str(), "wb");
#endif
    if (file == nullptr)
        return false;
    bool ok = std::fwrite(data.data(), 1, data.size(), file) == data.size() && std::fflush(file) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(file)) == 0;
#else
    ok = ok && ::fsync(fileno(file)) == 0;
#endif
    return std::fclose(file) == 0 && ok;
}

// A rename or removal is on the disk only once the directory is. Windows has no such call for a
// directory and puts the rename there itself.
void sync_dir(const std::filesystem::path &dir) {
#ifndef _WIN32
    const int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        (void)::fsync(fd);
        ::close(fd);
    }
#else
    (void)dir;
#endif
}

struct Head {
    std::array<std::uint8_t, NonceSize> name_nonce {};
    Bytes                               sealed_name;
};

// Reads the part of a record before its contents: the magic and the sealed record name
std::optional<Head> read_head(std::istream &in) {
    std::array<std::uint8_t, HeadSize> raw {};
    if (!in.read(reinterpret_cast<char *>(raw.data()), raw.size())
        || !std::equal(StoreMagic.begin(), StoreMagic.end(), raw.begin()))
        return std::nullopt;
    Head head;
    std::copy(raw.begin() + 4, raw.begin() + 4 + NonceSize, head.name_nonce.begin());
    const std::size_t len = static_cast<std::size_t>(raw[4 + NonceSize]) | (static_cast<std::size_t>(raw[5 + NonceSize]) << 8);
    if (len < TagSize + 1 || len > TagSize + MaxName)
        return std::nullopt;
    head.sealed_name.resize(len);
    if (!in.read(reinterpret_cast<char *>(head.sealed_name.data()), static_cast<std::streamsize>(len)))
        return std::nullopt;
    return head;
}

} // namespace

SecretStore::SecretStore(std::filesystem::path dir, const Key32 &key) : dir_(std::move(dir)) {
    (void)sodium_init();
    seal_key_ = derive(key, SealLabel);
    name_key_ = derive(key, NameLabel);
    drop_older();
}

// Records of an older format are named and sealed with keys this one does not make: nothing could
// open them again, so they go instead of lying in the folder for good
void SecretStore::drop_older() {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir_, ec)) {
        return;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir_, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != Extension) {
            continue;
        }
        std::array<std::uint8_t, 4> magic {};
        std::ifstream               in(entry.path(), std::ios::binary);
        const bool                  read = static_cast<bool>(in.read(reinterpret_cast<char *>(magic.data()), magic.size()));
        in.close();
        if (read && magic[0] == StoreMagic[0] && magic[1] == StoreMagic[1] && magic[2] == StoreMagic[2]
            && magic[3] < StoreMagic[3]) {
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

SecretStore::~SecretStore() {
    sodium_memzero(seal_key_.data(), seal_key_.size());
    sodium_memzero(name_key_.data(), name_key_.size());
}

bool SecretStore::valid_name(const std::string &name) {
    return !name.empty() && name.size() <= MaxName && name.find('\0') == std::string::npos;
}

std::string SecretStore::file_id(const std::string &name) const {
    std::array<std::uint8_t, FileIdSize> hash {};
    SecretChat::detail::blake3_keyed(name_key_, { reinterpret_cast<const std::uint8_t *>(name.data()), name.size() }, hash);
    std::string hex(hash.size() * 2 + 1, '\0');
    sodium_bin2hex(hex.data(), hex.size(), hash.data(), hash.size());
    hex.pop_back();
    return hex;
}

bool SecretStore::put(const std::string &name, std::span<const std::uint8_t> data) {
    if (!valid_name(name) || data.size() > MaxRecord) {
        return false;
    }
    std::error_code ec;
    const bool      created = std::filesystem::create_directories(dir_, ec);
    if (ec) {
        return false;
    }
    if (created) {
        sync_dir(dir_.parent_path());
    }

    const std::string id = file_id(name);
    Bytes             out(StoreMagic.begin(), StoreMagic.end());
    std::array<std::uint8_t, NonceSize> nonce {};
    const Bytes sealed_name = seal_bytes(bytes_of(name), bytes_of(name_ad(id)), seal_key_, nonce.data());
    out.insert(out.end(), nonce.begin(), nonce.end());
    out.push_back(static_cast<std::uint8_t>(sealed_name.size()));
    out.push_back(static_cast<std::uint8_t>(sealed_name.size() >> 8));
    out.insert(out.end(), sealed_name.begin(), sealed_name.end());
    const Bytes sealed = seal_bytes(data, bytes_of(name), seal_key_, nonce.data());
    out.insert(out.end(), nonce.begin(), nonce.end());
    out.insert(out.end(), sealed.begin(), sealed.end());

    const auto target = dir_ / (id + std::string(Extension));
    const auto temp   = dir_ / (id + std::string(TempExtension));
    if (!write_synced(temp, out)) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    std::filesystem::rename(temp, target, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    sync_dir(dir_);
    return true;
}

std::optional<Bytes> SecretStore::get(const std::string &name) const {
    if (!valid_name(name)) {
        return std::nullopt;
    }
    const std::string id = file_id(name);
    std::ifstream     file(dir_ / (id + std::string(Extension)), std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    const auto head = read_head(file);
    if (!head.has_value()) {
        return std::nullopt;
    }
    const auto stored = open_bytes(head->sealed_name, bytes_of(name_ad(id)), seal_key_, head->name_nonce.data());
    if (!stored.has_value() || std::string(stored->begin(), stored->end()) != name) {
        return std::nullopt;
    }
    std::array<std::uint8_t, NonceSize> nonce {};
    if (!file.read(reinterpret_cast<char *>(nonce.data()), nonce.size())) {
        return std::nullopt;
    }
    const Bytes sealed((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (sealed.size() > MaxRecord + TagSize) {
        return std::nullopt;
    }
    return open_bytes(sealed, bytes_of(name), seal_key_, nonce.data());
}

void SecretStore::remove(const std::string &name) {
    if (!valid_name(name)) {
        return;
    }
    std::error_code ec;
    if (std::filesystem::remove(dir_ / (file_id(name) + std::string(Extension)), ec)) {
        sync_dir(dir_);
    }
}

std::vector<std::string> SecretStore::names(std::string_view prefix) const {
    std::vector<std::string> out;
    std::error_code          ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir_, ec)) {
        const auto file = entry.path().filename().string();
        if (file.size() != FileIdSize * 2 + Extension.size() || !file.ends_with(Extension)) {
            continue;
        }
        const auto    id = file.substr(0, FileIdSize * 2);
        std::ifstream in(entry.path(), std::ios::binary);
        const auto    head = read_head(in);
        if (!head.has_value()) {
            continue;
        }
        const auto opened = open_bytes(head->sealed_name, bytes_of(name_ad(id)), seal_key_, head->name_nonce.data());
        if (!opened.has_value()) {
            continue;
        }
        std::string name(opened->begin(), opened->end());
        if (valid_name(name) && file_id(name) == id && name.starts_with(prefix)) {
            out.push_back(std::move(name));
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

void SecretStore::wipe() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
}

} // namespace SecretChat
