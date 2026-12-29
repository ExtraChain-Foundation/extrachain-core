/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "utils/exc_msgpack_describe.h"

namespace Network {

    struct PeerEndpoint {
        std::string   host;
        std::uint16_t port = 0;

        auto operator<=>(const PeerEndpoint&) const = default;
    };

    // "host", "host:port" or "[v6]:port". A bare host uses the default port.
    std::optional<PeerEndpoint> parse_endpoint(std::string_view text, std::uint16_t default_port);
    // Nodes before the address book read a listed address as a host, so the default port is left out
    std::string format_endpoint(const PeerEndpoint& endpoint, std::uint16_t default_port);
    // One owner of a network range must not fill the book: a range is an IPv4 /16, an IPv6 /32, or a host
    // name. Loopback addresses have no range and no limit, so a local test network can be larger.
    std::string address_range(std::string_view host);
    bool        is_loopback(std::string_view host);

    struct AddressEntry {
        std::string   host;
        std::uint16_t port = 0;
        std::string   identifier;
        bool          tried           = false;
        std::int64_t  last_success_ms = 0;
        std::uint32_t failures        = 0;
        std::int64_t  next_attempt_ms = 0;
    };
    BOOST_DESCRIBE_STRUCT(AddressEntry,
                          (),
                          (host, port, identifier, tried, last_success_ms, failures, next_attempt_ms))

    struct AddressBookFile {
        std::uint32_t             version = 1;
        std::vector<AddressEntry> entries;
    };
    BOOST_DESCRIBE_STRUCT(AddressBookFile, (), (version, entries))

    /**
     * @brief The addresses through which a node enters the network
     *
     * A node keeps the gateway it entered through and the addresses that peers send. "Tried" addresses
     * accepted an outgoing connection of this node; only they are sent to other nodes. A new address
     * never removes a tried address that still works.
     */
    class AddressBook {
    public:
        static constexpr std::size_t   MaximumTried    = 256;
        static constexpr std::size_t   MaximumNew      = 1024;
        static constexpr std::size_t   TriedPerRange   = 32;
        static constexpr std::size_t   NewPerRange     = 64;
        static constexpr std::uint32_t MaximumFailures = 8;
        // How long a tried address keeps its place without an answer
        static constexpr std::int64_t KeptWithoutAnswerMs = 7LL * 24 * 60 * 60 * 1000;

        explicit AddressBook(std::filesystem::path path = {});

        // A missing or damaged file gives an empty book
        bool load();
        // Writes the book only when it changed
        bool save();

        void learned(const PeerEndpoint& endpoint);
        // `alone`: nobody is connected, so a failure can be of this device or of the whole network
        void attempted(const PeerEndpoint& endpoint, std::int64_t now_ms, bool alone = false);
        // Tried addresses are due at once, whatever failed before
        void forget_waits();
        void succeeded(const PeerEndpoint& endpoint, std::string_view identifier, std::int64_t now_ms);
        // A host of another network is never a way into this one
        void forget_host(std::string_view host);

        // Addresses whose wait after a failure ended, tried ones first, each group in random order
        [[nodiscard]] std::vector<PeerEndpoint> due(std::size_t count, std::int64_t now_ms);
        // Tried addresses without a recent failure, in random order. A remote peer gets no address of its own
        // host and no loopback address, which would point to that host itself. A loopback peer shares the host
        // with this node, so it gets the other ports of the host too.
        [[nodiscard]] std::vector<AddressEntry> shareable(std::size_t count, std::string_view remote_host);

        [[nodiscard]] std::size_t                 tried_count() const;
        [[nodiscard]] std::size_t                 new_count() const;
        [[nodiscard]] std::optional<AddressEntry> find(const PeerEndpoint& endpoint) const;

    private:
        [[nodiscard]] std::size_t count(bool tried) const;
        [[nodiscard]] std::size_t count_in_range(bool tried, const std::string& range) const;
        bool                      make_room_in_new(const std::string& range);
        void                      promote(AddressEntry& entry);

        mutable std::mutex                   mutex_;
        std::filesystem::path                path_;
        std::map<PeerEndpoint, AddressEntry> entries_;
        std::mt19937_64                      random_;
        bool                                 changed_ = false;
    };

} // namespace Network
