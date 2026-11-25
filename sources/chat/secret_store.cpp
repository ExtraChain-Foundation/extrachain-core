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

#include <sodium.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <system_error>

namespace SecretChat {

namespace {

constexpr std::array<std::uint8_t, 4> StoreMagic { 'S', 'C', 'S', 1 };
constexpr std::string_view            Extension = ".rec";
constexpr std::size_t                 MaxRecord = 64 * 1024 * 1024;

} // namespace

SecretStore::SecretStore(std::filesystem::path dir, const Key32 &key) : dir_(std::move(dir)), key_(key) {
    (void)sodium_init();
}

SecretStore::~SecretStore() {
    sodium_memzero(key_.data(), key_.size());
}

bool SecretStore::valid_name(const std::string &name) {
    return !name.empty() && name.size() <= 128 && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

bool SecretStore::put(const std::string &name, std::span<const std::uint8_t> data) {
    if (!valid_name(name) || data.size() > MaxRecord) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    if (ec) {
        return false;
    }

    Bytes out(StoreMagic.begin(), StoreMagic.end());
    std::array<std::uint8_t, crypto_aead_xchacha20poly1305_ietf_NPUBBYTES> nonce {};
    randombytes_buf(nonce.data(), nonce.size());
    out.insert(out.end(), nonce.begin(), nonce.end());
    const std::size_t head = out.size();
    out.resize(head + data.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long sealed = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(out.data() + head, &sealed, data.data(), data.size(),
                                                   reinterpret_cast<const unsigned char *>(name.data()), name.size(),
                                                   nullptr, nonce.data(), key_.data())
        != 0) {
        return false;
    }
    out.resize(head + sealed);

    const auto target = dir_ / (name + std::string(Extension));
    const auto temp   = dir_ / (name + std::string(Extension) + ".tmp");
    {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        if (!file) {
            return false;
        }
        file.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
        file.flush();
        if (!file) {
            return false;
        }
    }
    std::filesystem::rename(temp, target, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    return true;
}

std::optional<Bytes> SecretStore::get(const std::string &name) const {
    if (!valid_name(name)) {
        return std::nullopt;
    }
    std::ifstream file(dir_ / (name + std::string(Extension)), std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    const Bytes raw((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::size_t head = StoreMagic.size() + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
    if (raw.size() < head + crypto_aead_xchacha20poly1305_ietf_ABYTES || raw.size() > MaxRecord + 1024
        || !std::equal(StoreMagic.begin(), StoreMagic.end(), raw.begin())) {
        return std::nullopt;
    }
    Bytes              plain(raw.size() - head - crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long opened = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(plain.data(), &opened, nullptr, raw.data() + head, raw.size() - head,
                                                   reinterpret_cast<const unsigned char *>(name.data()), name.size(),
                                                   raw.data() + StoreMagic.size(), key_.data())
        != 0) {
        return std::nullopt;
    }
    plain.resize(opened);
    return plain;
}

void SecretStore::remove(const std::string &name) {
    if (!valid_name(name)) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(dir_ / (name + std::string(Extension)), ec);
}

std::vector<std::string> SecretStore::names() const {
    std::vector<std::string> out;
    std::error_code          ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir_, ec)) {
        const auto file = entry.path().filename().string();
        if (file.size() > Extension.size() && file.ends_with(Extension)) {
            const auto name = file.substr(0, file.size() - Extension.size());
            if (valid_name(name)) {
                out.push_back(name);
            }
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
