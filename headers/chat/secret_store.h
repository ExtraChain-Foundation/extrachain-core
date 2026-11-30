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

#pragma once

#include "chat/secret_session.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Secret chat state kept on this device: one file per record in a directory, each sealed with a
// key of the device (XChaCha20-Poly1305). The key comes from the platform key store, never from the
// seed: restoring the seed elsewhere brings no secret chat back.
//
// File names say nothing: a file is named by a keyed hash of the record name (BLAKE2b with a key
// derived from the device key), and the name itself is sealed inside the file, so the directory
// does not show who one talks to. The record name is the associated data of the contents and the
// file name that of the sealed name, so a file copied or renamed over another record does not open.
//
// A write goes to a temporary file, which is flushed to the disk (fsync) before it replaces the
// record in one rename; the directory is flushed after the rename.
namespace SecretChat {

class SecretStore {
public:
    SecretStore(std::filesystem::path dir, const Key32 &key);
    ~SecretStore();
    SecretStore(const SecretStore &)            = delete;
    SecretStore &operator=(const SecretStore &) = delete;

    // Names are 1 to 255 bytes, without NUL
    bool                 put(const std::string &name, std::span<const std::uint8_t> data);
    std::optional<Bytes> get(const std::string &name) const;
    void                 remove(const std::string &name);
    // Names of the records that start with `prefix`, sorted. Read from the records themselves (only
    // their sealed names are opened): a file this key does not open is not listed.
    std::vector<std::string> names(std::string_view prefix = {}) const;
    // Removes every record and the directory
    void wipe();

    static bool valid_name(const std::string &name);

private:
    std::string file_id(const std::string &name) const;
    void        drop_older();

    std::filesystem::path dir_;
    Key32                 seal_key_ {};
    Key32                 name_key_ {};
};

} // namespace SecretChat
