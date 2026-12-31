/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/epoch_history.h"

#include <algorithm>
#include <fstream>
#include <limits>
#include <optional>
#include <utility>

#include "utils/exc_logs.h"
#include "utils/file_io.h"
#include "utils/hash.h"
#include "utils/msgpack_limits.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        std::string array_header(std::size_t count) {
            msgpack::sbuffer buffer;
            msgpack::packer  packer(buffer);
            packer.pack_array(static_cast<std::uint32_t>(count));
            return { buffer.data(), buffer.size() };
        }

        struct ArrayHeader {
            std::size_t count = 0;
            std::size_t size  = 0;
        };

        std::optional<ArrayHeader> read_array_header(std::string_view bytes) {
            const auto number = [&](std::size_t width) -> std::optional<ArrayHeader> {
                if (bytes.size() < 1 + width)
                    return std::nullopt;
                std::size_t count = 0;
                for (std::size_t index = 1; index <= width; ++index)
                    count = count << 8 | static_cast<std::uint8_t>(bytes[index]);
                return ArrayHeader { count, 1 + width };
            };
            if (bytes.empty())
                return std::nullopt;
            const auto first = static_cast<std::uint8_t>(bytes.front());
            if ((first & 0xf0) == 0x90)
                return ArrayHeader { static_cast<std::size_t>(first & 0x0f), 1 };
            if (first == 0xdc)
                return number(2);
            if (first == 0xdd)
                return number(4);
            return std::nullopt;
        }

        std::expected<EpochStartV1, ConsensusError> read_start(std::string_view bytes, std::size_t& offset) {
            try {
                return msgpack::unpack(bytes.data(),
                                       bytes.size(),
                                       offset,
                                       nullptr,
                                       nullptr,
                                       MessagePack::unpack_limits(bytes.size()))
                    .get()
                    .as<EpochStartV1>();
            } catch (const std::exception&) {
                return std::unexpected(ConsensusError::StorageFailure);
            }
        }
    } // namespace

    EpochHistory::EpochHistory(std::filesystem::path path, EpochStartV1 first)
        : path_(std::move(path))
        , current_(std::move(first)) {
        const auto packed = MessagePack::serialize(current_);
        places_.push_back({ current_.validators.epoch, current_.bootstrap.first_dag_section, 0, packed.size() });
        hash_ = Utils::calculate_hash(array_header(1) + packed);
    }

    std::expected<EpochHistory, ConsensusError> EpochHistory::load(const std::filesystem::path& path) {
        const auto bytes = FileIo::read_all(path);
        if (!bytes.has_value())
            return std::unexpected(ConsensusError::StorageUnavailable);
        const auto header = read_array_header(bytes.value());
        if (!header.has_value() || header->count == 0)
            return std::unexpected(ConsensusError::StorageFailure);
        EpochHistory history;
        history.path_    = path;
        history.written_ = true;
        auto offset      = header->size;
        for (std::size_t index = 0; index < header->count; ++index) {
            const auto begin = offset;
            auto       start = read_start(bytes.value(), offset);
            if (!start.has_value())
                return std::unexpected(start.error());
            history.places_.push_back({ start->validators.epoch,
                                        start->bootstrap.first_dag_section,
                                        begin - header->size,
                                        offset - begin });
            history.current_ = std::move(start.value());
        }
        if (offset != bytes->size())
            return std::unexpected(ConsensusError::StorageFailure);
        history.hash_ = Utils::calculate_hash(bytes.value());
        return history;
    }

    std::expected<EpochStartV1, ConsensusError> EpochHistory::first_of(const std::filesystem::path& path) {
        const auto bytes = FileIo::read_all(path);
        if (!bytes.has_value())
            return std::unexpected(ConsensusError::StorageUnavailable);
        const auto header = read_array_header(bytes.value());
        if (!header.has_value() || header->count == 0)
            return std::unexpected(ConsensusError::StorageFailure);
        auto offset = header->size;
        return read_start(bytes.value(), offset);
    }

    const EpochStartV1& EpochHistory::current() const noexcept {
        return current_;
    }

    std::size_t EpochHistory::size() const noexcept {
        return places_.size();
    }

    const std::string& EpochHistory::hash() const noexcept {
        return hash_;
    }

    std::uint64_t EpochHistory::epoch_at_section(std::uint64_t section) const noexcept {
        const auto next = std::ranges::upper_bound(places_, section, {}, &Place::first_section);
        return next == places_.begin() ? 0 : std::prev(next)->epoch;
    }

    std::expected<std::string, ConsensusError> EpochHistory::read() const {
        if (!written_)
            return array_header(1) + MessagePack::serialize(current_);
        auto bytes = FileIo::read_all(path_);
        if (!bytes.has_value()) {
            eWarning("[Shadow] The epoch history cannot be read");
            return std::unexpected(ConsensusError::StorageUnavailable);
        }
        if (Utils::calculate_hash(bytes.value()) != hash_) {
            eWarning("[Shadow] The epoch history was changed by somebody else");
            return std::unexpected(ConsensusError::StorageFailure);
        }
        return std::move(bytes.value());
    }

    std::expected<void, ConsensusError> EpochHistory::visit(const Visitor& visitor) const {
        const auto bytes = read();
        if (!bytes.has_value())
            return std::unexpected(bytes.error());
        auto                        offset = array_header(places_.size()).size();
        std::optional<EpochStartV1> previous;
        for (std::size_t index = 0; index < places_.size(); ++index) {
            auto start = read_start(bytes.value(), offset);
            if (!start.has_value())
                return std::unexpected(start.error());
            const auto visited = visitor(previous.has_value() ? &previous.value() : nullptr, start.value());
            if (!visited.has_value())
                return visited;
            previous = std::move(start.value());
        }
        return {};
    }

    std::expected<std::vector<EpochStartV1>, ConsensusError> EpochHistory::after(std::uint64_t epoch,
                                                                                 std::size_t   maximum) const {
        const auto first = std::ranges::upper_bound(places_, epoch, {}, &Place::epoch);
        const auto count = std::min<std::size_t>(maximum, static_cast<std::size_t>(places_.end() - first));
        std::vector<EpochStartV1> starts;
        if (count == 0)
            return starts;
        starts.reserve(count);
        const auto  last = first + static_cast<std::ptrdiff_t>(count);
        const auto  from = first->offset;
        std::string bytes;
        // The current start needs no file
        const auto stored = last == places_.end() ? std::prev(last) : last;
        if (stored != first) {
            bytes.resize(static_cast<std::size_t>(std::prev(stored)->offset + std::prev(stored)->size - from));
            // The header of the file, not of this history: another one may have added epochs since
            std::ifstream input(path_, std::ios::binary);
            std::string   head(5, '\0');
            input.read(head.data(), static_cast<std::streamsize>(head.size()));
            const auto header = read_array_header(head);
            if (header.has_value())
                input.seekg(static_cast<std::streamoff>(header->size + from));
            if (!header.has_value() || !input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
                eWarning("[Shadow] The epoch history cannot be read");
                return std::unexpected(ConsensusError::StorageUnavailable);
            }
        }
        std::size_t offset = 0;
        for (auto place = first; place != stored; ++place) {
            auto start = read_start(bytes, offset);
            if (!start.has_value() || start->validators.epoch != place->epoch
                || offset != place->offset + place->size - from) {
                eWarning("[Shadow] Epoch {} is not where the epoch history had it", place->epoch);
                return std::unexpected(ConsensusError::StorageFailure);
            }
            starts.push_back(std::move(start.value()));
        }
        if (stored != last)
            starts.push_back(current_);
        return starts;
    }

    std::expected<void, ConsensusError> EpochHistory::append(EpochStartV1 start) {
        return append(std::vector { std::move(start) });
    }

    std::expected<void, ConsensusError> EpochHistory::append(std::vector<EpochStartV1> starts) {
        return write(places_.size(), std::move(starts));
    }

    std::expected<void, ConsensusError> EpochHistory::replace_current(EpochStartV1 start) {
        return write(places_.size() - 1, std::vector { std::move(start) });
    }

    std::expected<void, ConsensusError> EpochHistory::write(std::size_t kept, std::vector<EpochStartV1> starts) {
        if (starts.empty())
            return {};
        const auto before = read();
        if (!before.has_value())
            return std::unexpected(before.error());
        auto offset = kept == 0 ? 0 : places_[kept - 1].offset + places_[kept - 1].size;
        auto bytes  = array_header(kept + starts.size());
        bytes.append(before.value(), array_header(places_.size()).size(), static_cast<std::size_t>(offset));
        std::vector<Place> added;
        added.reserve(starts.size());
        for (const auto& start : starts) {
            const auto packed = MessagePack::serialize(start);
            added.push_back({ start.validators.epoch, start.bootstrap.first_dag_section, offset, packed.size() });
            offset += packed.size();
            bytes.append(packed);
        }
        if (!FileIo::write_atomic(path_, bytes).has_value())
            return std::unexpected(ConsensusError::StorageFailure);
        written_ = true;
        hash_    = Utils::calculate_hash(bytes);
        places_.resize(kept);
        places_.insert(places_.end(), added.begin(), added.end());
        current_ = std::move(starts.back());
        return {};
    }
} // namespace ExtraChain::Consensus
