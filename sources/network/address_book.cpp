/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "network/address_book.h"

#include <boost/asio/ip/address.hpp>

#include "utils/file_io.h"
#include "utils/serialization.h"

namespace Network {

    namespace {
        constexpr std::size_t   MaximumHostSize  = 253;
        constexpr std::int64_t  FirstRetryMs     = 5'000;
        constexpr std::int64_t  LongestRetryMs   = 600'000;
        constexpr std::int64_t  AloneRetryMs     = 20'000;
        constexpr std::uint32_t LongestRetryStep = 7;
        constexpr std::size_t   MaximumFileSize  = 4 * 1024 * 1024;

        bool valid(const PeerEndpoint& endpoint) {
            return !endpoint.host.empty() && endpoint.host.size() <= MaximumHostSize && endpoint.port != 0;
        }

        std::int64_t retry_delay(std::uint32_t failures) {
            return std::min(FirstRetryMs << std::min(failures, LongestRetryStep), LongestRetryMs);
        }

        std::optional<std::uint16_t> parse_port(std::string_view text) {
            std::uint32_t value     = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc() || end != text.data() + text.size() || value == 0 || value > 65535)
                return std::nullopt;
            return static_cast<std::uint16_t>(value);
        }
    } // namespace

    std::optional<PeerEndpoint> parse_endpoint(std::string_view text, std::uint16_t default_port) {
        if (text.empty() || text.size() > MaximumHostSize + 8)
            return std::nullopt;
        PeerEndpoint endpoint { .host = std::string(text), .port = default_port };
        if (text.front() == '[') {
            const auto close = text.find(']');
            if (close == std::string_view::npos)
                return std::nullopt;
            endpoint.host   = std::string(text.substr(1, close - 1));
            const auto rest = text.substr(close + 1);
            if (!rest.empty()) {
                if (rest.front() != ':')
                    return std::nullopt;
                const auto port = parse_port(rest.substr(1));
                if (!port.has_value())
                    return std::nullopt;
                endpoint.port = port.value();
            }
        } else if (const auto colon = text.rfind(':');
                   colon != std::string_view::npos && text.find(':') == colon) {
            const auto port = parse_port(text.substr(colon + 1));
            if (!port.has_value())
                return std::nullopt;
            endpoint.host = std::string(text.substr(0, colon));
            endpoint.port = port.value();
        }
        boost::system::error_code error;
        const auto                address = boost::asio::ip::make_address(endpoint.host, error);
        if (!error) {
            endpoint.host =
                address.is_v6() && address.to_v6().is_v4_mapped()
                    ? boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6()).to_string()
                    : address.to_string();
        } else if (endpoint.host.find_first_not_of(
                       "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-")
                   != std::string::npos) {
            return std::nullopt;
        }
        if (!valid(endpoint))
            return std::nullopt;
        return endpoint;
    }

    std::string format_endpoint(const PeerEndpoint& endpoint, std::uint16_t default_port) {
        if (endpoint.port == default_port)
            return endpoint.host;
        if (endpoint.host.find(':') != std::string::npos)
            return fmt::format("[{}]:{}", endpoint.host, endpoint.port);
        return fmt::format("{}:{}", endpoint.host, endpoint.port);
    }

    std::string address_range(std::string_view host) {
        boost::system::error_code error;
        const auto                address = boost::asio::ip::make_address(std::string(host), error);
        if (error) {
            std::string name(host);
            std::ranges::transform(name, name.begin(), [](unsigned char letter) {
                return static_cast<char>(std::tolower(letter));
            });
            return name;
        }
        if (address.is_loopback())
            return {};
        if (address.is_v4() || address.to_v6().is_v4_mapped()) {
            const auto bytes =
                address.is_v4()
                    ? address.to_v4().to_bytes()
                    : boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6()).to_bytes();
            return fmt::format("{}.{}", bytes[0], bytes[1]);
        }
        const auto bytes = address.to_v6().to_bytes();
        return fmt::format("{:02x}{:02x}:{:02x}{:02x}", bytes[0], bytes[1], bytes[2], bytes[3]);
    }

    bool is_loopback(std::string_view host) {
        boost::system::error_code error;
        const auto                address = boost::asio::ip::make_address(std::string(host), error);
        return !error && address.is_loopback();
    }

    AddressBook::AddressBook(std::filesystem::path path)
        : path_(std::move(path))
        , random_(std::random_device {}()) {
    }

    bool AddressBook::load() {
        std::lock_guard lock(mutex_);
        entries_.clear();
        changed_ = false;
        if (path_.empty())
            return false;
        std::error_code error;
        if (!std::filesystem::exists(path_, error) || std::filesystem::file_size(path_, error) > MaximumFileSize)
            return false;
        const auto bytes = FileIo::read_all(path_);
        if (!bytes.has_value())
            return false;
        const auto file = MessagePack::deserialize<AddressBookFile>(bytes.value());
        if (!file.has_value() || file.value().version != 1)
            return false;
        // The file passes the same limits as live updates: an edited file cannot fill the book with one range
        for (auto entry : file.value().entries) {
            const PeerEndpoint endpoint { entry.host, entry.port };
            if (!valid(endpoint) || entries_.contains(endpoint))
                continue;
            const auto range = address_range(entry.host);
            if (entry.tried
                && (count(true) >= MaximumTried
                    || (!range.empty() && count_in_range(true, range) >= TriedPerRange)))
                entry.tried = false;
            if (!entry.tried
                && (count(false) >= MaximumNew || (!range.empty() && count_in_range(false, range) >= NewPerRange)))
                continue;
            entry.failures = std::min(entry.failures, MaximumFailures);
            entries_.emplace(endpoint, std::move(entry));
        }
        return true;
    }

    bool AddressBook::save() {
        AddressBookFile file;
        {
            std::lock_guard lock(mutex_);
            if (!changed_ || path_.empty())
                return true;
            file.entries.reserve(entries_.size());
            for (const auto& [endpoint, entry] : entries_)
                file.entries.push_back(entry);
            changed_ = false;
        }
        const auto written = FileIo::write_atomic(path_, MessagePack::serialize(file));
        if (!written.has_value()) {
            std::lock_guard lock(mutex_);
            changed_ = true;
            return false;
        }
        return true;
    }

    void AddressBook::learned(const PeerEndpoint& endpoint) {
        if (!valid(endpoint))
            return;
        std::lock_guard lock(mutex_);
        if (entries_.contains(endpoint))
            return;
        const auto range = address_range(endpoint.host);
        if (!make_room_in_new(range))
            return;
        entries_.emplace(endpoint, AddressEntry { .host = endpoint.host, .port = endpoint.port });
        changed_ = true;
    }

    void AddressBook::attempted(const PeerEndpoint& endpoint, std::int64_t now_ms, bool alone) {
        std::lock_guard lock(mutex_);
        const auto      found = entries_.find(endpoint);
        if (found == entries_.end())
            return;
        auto& entry = found->second;
        if (alone && entry.tried) {
            entry.next_attempt_ms = now_ms + AloneRetryMs;
            changed_              = true;
            return;
        }
        // The first attempt after a link: it worked until now
        if (entry.tried && entry.failures == 0)
            entry.last_success_ms = now_ms;
        entry.failures        = std::min(entry.failures + 1, MaximumFailures);
        entry.next_attempt_ms = now_ms + retry_delay(entry.failures);
        changed_              = true;
        // A node that was off for 45 minutes was forgotten for good by all that dialed it
        if (entry.failures < MaximumFailures
            || (entry.tried && now_ms - entry.last_success_ms < KeptWithoutAnswerMs))
            return;
        if (!entry.tried) {
            entries_.erase(found);
            return;
        }
        // A tried address that stopped working becomes new again, if new addresses have room for it
        const auto range = address_range(entry.host);
        entry.tried      = false;
        if (count(false) > MaximumNew || (!range.empty() && count_in_range(false, range) > NewPerRange))
            entries_.erase(found);
    }

    void AddressBook::forget_waits() {
        std::lock_guard lock(mutex_);
        for (auto& [endpoint, entry] : entries_) {
            if (entry.tried && (entry.failures != 0 || entry.next_attempt_ms != 0)) {
                entry.failures        = 0;
                entry.next_attempt_ms = 0;
                changed_              = true;
            }
        }
    }

    void AddressBook::succeeded(const PeerEndpoint& endpoint, std::string_view identifier, std::int64_t now_ms) {
        if (!valid(endpoint))
            return;
        std::lock_guard lock(mutex_);
        auto            found = entries_.find(endpoint);
        if (found == entries_.end()) {
            if (!make_room_in_new(address_range(endpoint.host)))
                return;
            found =
                entries_.emplace(endpoint, AddressEntry { .host = endpoint.host, .port = endpoint.port }).first;
        }
        auto& entry           = found->second;
        entry.identifier      = std::string(identifier);
        entry.last_success_ms = now_ms;
        entry.failures        = 0;
        entry.next_attempt_ms = 0;
        if (!entry.tried)
            promote(entry);
        changed_ = true;
    }

    void AddressBook::forget_host(std::string_view host) {
        std::lock_guard lock(mutex_);
        changed_ |= std::erase_if(entries_,
                                  [&](const auto& item) {
                                      return item.first.host == host;
                                  })
                    != 0;
    }

    std::vector<PeerEndpoint> AddressBook::due(std::size_t count, std::int64_t now_ms) {
        std::lock_guard           lock(mutex_);
        std::vector<PeerEndpoint> tried;
        std::vector<PeerEndpoint> fresh;
        for (const auto& [endpoint, entry] : entries_) {
            if (entry.next_attempt_ms <= now_ms)
                (entry.tried ? tried : fresh).push_back(endpoint);
        }
        std::ranges::shuffle(tried, random_);
        std::ranges::shuffle(fresh, random_);
        tried.insert(tried.end(), fresh.begin(), fresh.end());
        if (tried.size() > count)
            tried.resize(count);
        return tried;
    }

    std::vector<AddressEntry> AddressBook::shareable(std::size_t count, std::string_view remote_host) {
        const bool                local_peer = is_loopback(remote_host);
        std::lock_guard           lock(mutex_);
        std::vector<AddressEntry> result;
        for (const auto& [endpoint, entry] : entries_) {
            if (entry.tried && entry.failures == 0
                && (local_peer || (endpoint.host != remote_host && !is_loopback(endpoint.host))))
                result.push_back(entry);
        }
        std::ranges::shuffle(result, random_);
        if (result.size() > count)
            result.resize(count);
        return result;
    }

    std::size_t AddressBook::tried_count() const {
        std::lock_guard lock(mutex_);
        return count(true);
    }

    std::size_t AddressBook::new_count() const {
        std::lock_guard lock(mutex_);
        return count(false);
    }

    std::optional<AddressEntry> AddressBook::find(const PeerEndpoint& endpoint) const {
        std::lock_guard lock(mutex_);
        const auto      found = entries_.find(endpoint);
        if (found == entries_.end())
            return std::nullopt;
        return found->second;
    }

    std::size_t AddressBook::count(bool tried) const {
        return static_cast<std::size_t>(std::ranges::count_if(entries_, [&](const auto& item) {
            return item.second.tried == tried;
        }));
    }

    std::size_t AddressBook::count_in_range(bool tried, const std::string& range) const {
        return static_cast<std::size_t>(std::ranges::count_if(entries_, [&](const auto& item) {
            return item.second.tried == tried && address_range(item.first.host) == range;
        }));
    }

    // A full range keeps its addresses. Otherwise, the new address with the most failures goes, or a random one.
    bool AddressBook::make_room_in_new(const std::string& range) {
        if (!range.empty() && count_in_range(false, range) >= NewPerRange)
            return false;
        if (count(false) < MaximumNew)
            return true;
        std::vector<std::map<PeerEndpoint, AddressEntry>::iterator> worst;
        std::uint32_t                                               failures = 0;
        for (auto item = entries_.begin(); item != entries_.end(); ++item) {
            if (item->second.tried)
                continue;
            if (worst.empty() || item->second.failures > failures) {
                worst.assign(1, item);
                failures = item->second.failures;
            } else if (item->second.failures == failures) {
                worst.push_back(item);
            }
        }
        if (worst.empty())
            return false;
        entries_.erase(worst[std::uniform_int_distribution<std::size_t>(0, worst.size() - 1)(random_)]);
        return true;
    }

    // A full tried table gives a place only for an address that failed. Otherwise, the address stays new.
    void AddressBook::promote(AddressEntry& entry) {
        const auto range = address_range(entry.host);
        if (!range.empty() && count_in_range(true, range) >= TriedPerRange)
            return;
        if (count(true) >= MaximumTried) {
            auto          failed   = entries_.end();
            std::uint32_t failures = 0;
            for (auto item = entries_.begin(); item != entries_.end(); ++item) {
                if (item->second.tried && item->second.failures > failures) {
                    failed   = item;
                    failures = item->second.failures;
                }
            }
            if (failed == entries_.end())
                return;
            failed->second.tried    = false;
            const auto failed_range = address_range(failed->first.host);
            if (count(false) > MaximumNew
                || (!failed_range.empty() && count_in_range(false, failed_range) > NewPerRange))
                entries_.erase(failed);
        }
        entry.tried = true;
    }

} // namespace Network
