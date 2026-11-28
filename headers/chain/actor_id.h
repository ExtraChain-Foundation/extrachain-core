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

#include <cstddef>
#include <expected>
#include <stdexcept>
#include <msgpack.hpp>

#include "extrachain_global.h"
#include "utils/exc_magic.h"

/**
 * Acting entity.
 * Users, Smart-contracts
 */

enum class ActorType {
    User       = 0,
    DAppMaster = 1,
    Service    = 2
};
MSGPACK_ADD_ENUM(ActorType)
// FORMAT_ENUM(ActorType)

enum class ActorError {
    IncorrectSize,
    IncorrectFormat
};

// Thrown when a malformed id reaches ActorId. Deserialization tries a packet
// against every known type, so a foreign packet lands here routinely: it must
// unwind into the caller's catch instead of taking the process down
class ActorIdException final : public std::runtime_error {
public:
    explicit ActorIdException(const std::string &message)
        : std::runtime_error(message) {
    }
};

class EXTRACHAIN_EXPORT ActorId final {
public:
    static constexpr std::size_t SIZE = 40;

    ActorId();
    explicit ActorId(const std::string &actorId);
    ActorId(const ActorId &other);
    ActorId(ActorId &&other) noexcept;

    [[nodiscard]] static std::expected<ActorId, ActorError> create(const std::string &actor_id);

    const std::string &value() const;
    const std::string &to_string() const;
    bool               is_zero() const;

    bool operator==(const ActorId &) const = default;
    bool operator<(const ActorId &other) const {
        return m_id < other.m_id;
    }
    ActorId &operator=(const ActorId &actorId);
    ActorId &operator=(const std::string &actorId);
    ActorId &operator=(ActorId &&other) noexcept;

    template <typename Packer>
    void msgpack_pack(Packer &msgpack_pk) const {
        msgpack_pk.pack_str(static_cast<uint32_t>(m_id.size()));
        msgpack_pk.pack_str_body(m_id.data(), m_id.size());
    }

    void msgpack_unpack(msgpack::object const &msgpack_o) {
        if (msgpack_o.type != msgpack::type::STR || msgpack_o.via.str.size > SIZE) {
            throw msgpack::type_error();
        }
        const auto value = create(msgpack_o.as<std::string>());
        if (!value.has_value()) {
            throw msgpack::type_error();
        }
        m_id = value.value().m_id;
    }

private:
    void normalize();

    std::string m_id;
};

MAKE_CUSTOM_MAGICAL(ActorId)

using TokenId = ActorId;

struct NodeId {
    ActorId     actor_id;
    std::string node_identifier;

    bool operator==(const NodeId &) const = default;
    bool operator<(const NodeId &other) const;

    bool empty() {
        return actor_id.is_zero() || node_identifier.empty();
    }
};
BOOST_DESCRIBE_STRUCT(NodeId, (), (actor_id, node_identifier))

namespace std {
    template <>
    struct hash<ActorId> {
        size_t operator()(const ActorId &id) const {
            return std::hash<std::string> {}(id.value());
        }
    };

    template <>
    struct hash<NodeId> {
        size_t operator()(const NodeId &node_id) const {
            return std::hash<std::string> {}(node_id.actor_id.to_string() + node_id.node_identifier);
        }
    };
} // namespace std
