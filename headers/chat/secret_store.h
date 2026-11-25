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
#include <vector>

// Secret chat state kept on this device: one file per record in a directory, each sealed with a
// key of the device (XChaCha20-Poly1305, the record name as associated data, so a file renamed to
// another record does not open). The key comes from the platform key store, never from the seed:
// restoring the seed elsewhere brings no secret chat back. Writes go to a temporary file first and
// replace the record in one rename.
namespace SecretChat {

class SecretStore {
public:
    SecretStore(std::filesystem::path dir, const Key32 &key);
    ~SecretStore();
    SecretStore(const SecretStore &)            = delete;
    SecretStore &operator=(const SecretStore &) = delete;

    // Names are letters, digits, '-' and '_' only
    bool                 put(const std::string &name, std::span<const std::uint8_t> data);
    std::optional<Bytes> get(const std::string &name) const;
    void                 remove(const std::string &name);
    std::vector<std::string> names() const;
    // Removes every record and the directory
    void wipe();

    static bool valid_name(const std::string &name);

private:
    std::filesystem::path dir_;
    Key32                 key_ {};
};

} // namespace SecretChat
