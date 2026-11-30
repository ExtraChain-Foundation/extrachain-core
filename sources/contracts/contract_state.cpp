/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "contracts/contract_state.h"

#include <algorithm>

#include <msgpack.hpp>

namespace ExtraChain::Contracts {
    namespace {

        using Bytes = ContractStateView::Bytes;

        class Cursor final {
        public:
            explicit Cursor(Bytes source)
                : source_(source) {
            }

            bool array(std::uint32_t &length) {
                std::uint8_t marker = 0;
                if (!byte(marker))
                    return false;
                if ((marker & 0xf0) == 0x90) {
                    length = marker & 0x0f;
                    return true;
                }
                if (marker == 0xdc)
                    return big_endian(2, length) && length > 0x0f;
                if (marker == 0xdd)
                    return big_endian(4, length) && length > 0xffff;
                return false;
            }

            bool binary(Bytes &value) {
                std::uint8_t  marker = 0;
                std::uint32_t length = 0;
                if (!byte(marker))
                    return false;
                if (marker == 0xc4) {
                    if (!big_endian(1, length))
                        return false;
                } else if (marker == 0xc5) {
                    if (!big_endian(2, length) || length <= 0xff)
                        return false;
                } else if (marker == 0xc6) {
                    if (!big_endian(4, length) || length <= 0xffff)
                        return false;
                } else {
                    return false;
                }
                if (length > source_.size() - offset_)
                    return false;
                value = source_.subspan(offset_, length);
                offset_ += length;
                return true;
            }

            [[nodiscard]] bool empty() const {
                return offset_ == source_.size();
            }

        private:
            bool byte(std::uint8_t &value) {
                if (offset_ >= source_.size())
                    return false;
                value = source_[offset_++];
                return true;
            }

            bool big_endian(std::size_t size, std::uint32_t &value) {
                value = 0;
                for (std::size_t index = 0; index < size; ++index) {
                    std::uint8_t next = 0;
                    if (!byte(next))
                        return false;
                    value = (value << 8) | next;
                }
                return true;
            }

            Bytes       source_;
            std::size_t offset_ = 0;
        };

        bool less(Bytes left, Bytes right) {
            return std::ranges::lexicographical_compare(left, right);
        }

        bool valid_key(Bytes key) {
            return !key.empty() && key.size() <= ContractMaximumEntryKeyBytes;
        }

    } // namespace

    std::expected<ContractStateView, std::string> ContractStateView::parse(Bytes state) {
        ContractStateView result;
        if (state.empty())
            return result;
        Cursor        cursor(state);
        std::uint32_t fields = 0;
        std::uint32_t count  = 0;
        if (!cursor.array(fields) || fields != 2 || !cursor.binary(result.root_) || !cursor.array(count))
            return std::unexpected("Contract state is malformed");
        if (result.root_.size() > ContractMaximumRootBytes || count > state.size())
            return std::unexpected("Contract state is malformed");
        result.entries_.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            std::uint32_t pair = 0;
            Bytes         key;
            Bytes         value;
            if (!cursor.array(pair) || pair != 2 || !cursor.binary(key) || !cursor.binary(value) || !valid_key(key)
                || value.empty() || value.size() > ContractMaximumEntryValueBytes
                || (!result.entries_.empty() && !less(result.entries_.back().first, key))) {
                return std::unexpected("Contract state entry is malformed");
            }
            result.entries_.emplace_back(key, value);
        }
        if (!cursor.empty())
            return std::unexpected("Contract state has trailing data");
        return result;
    }

    Bytes ContractStateView::root() const {
        return root_;
    }

    std::optional<Bytes> ContractStateView::find(Bytes key) const {
        const auto found = std::ranges::lower_bound(entries_, key, less, &std::pair<Bytes, Bytes>::first);
        if (found == entries_.end() || !std::ranges::equal(found->first, key))
            return std::nullopt;
        return found->second;
    }

    std::size_t ContractStateView::size() const {
        return entries_.size();
    }

    const std::vector<std::pair<Bytes, Bytes>> &ContractStateView::entries() const {
        return entries_;
    }

    ContractStateAccess::ContractStateAccess(const ContractStateView &base)
        : base_(base) {
    }

    bool ContractStateAccess::use_bytes(std::size_t bytes) {
        if (bytes > ContractMaximumEntryBytes - bytes_)
            return false;
        bytes_ += bytes;
        return true;
    }

    std::expected<std::optional<Bytes>, std::string> ContractStateAccess::get(Bytes key) {
        if (!valid_key(key))
            return std::unexpected("Contract state key is invalid");
        if (++reads_ > ContractMaximumEntryReads)
            return std::unexpected("Contract call reads too many state entries");
        std::optional<Bytes> value;
        const auto           written = writes_.find(std::vector<std::uint8_t>(key.begin(), key.end()));
        if (written == writes_.end())
            value = base_.find(key);
        else if (written->second.has_value())
            value = Bytes(written->second.value());
        if (!use_bytes(key.size() + (value.has_value() ? value->size() : 0)))
            return std::unexpected("Contract call uses too many state bytes");
        return value;
    }

    std::expected<void, std::string> ContractStateAccess::set(Bytes key, Bytes value) {
        if (!valid_key(key) || value.size() > ContractMaximumEntryValueBytes)
            return std::unexpected("Contract state entry is invalid");
        if (++write_count_ > ContractMaximumEntryWrites)
            return std::unexpected("Contract call writes too many state entries");
        if (!use_bytes(key.size() + value.size()))
            return std::unexpected("Contract call uses too many state bytes");
        auto &slot = writes_[std::vector<std::uint8_t>(key.begin(), key.end())];
        if (value.empty())
            slot.reset();
        else
            slot = std::vector<std::uint8_t>(value.begin(), value.end());
        return {};
    }

    bool ContractStateAccess::changed() const {
        return std::ranges::any_of(writes_, [&](const auto &write) {
            const auto stored = base_.find(write.first);
            if (!write.second.has_value())
                return stored.has_value();
            return !stored.has_value() || !std::ranges::equal(stored.value(), write.second.value());
        });
    }

    std::expected<std::vector<std::uint8_t>, std::string> ContractStateAccess::commit(Bytes root) const {
        if (root.size() > ContractMaximumRootBytes)
            return std::unexpected("Contract state root exceeds the limit");
        const auto                          &base = base_.entries();
        std::vector<std::pair<Bytes, Bytes>> merged;
        merged.reserve(base.size() + writes_.size());
        auto current = base.begin();
        for (const auto &[key, value] : writes_) {
            const Bytes write_key(key);
            while (current != base.end() && less(current->first, write_key))
                merged.push_back(*current++);
            if (current != base.end() && std::ranges::equal(current->first, write_key))
                ++current;
            if (value.has_value())
                merged.emplace_back(write_key, Bytes(value.value()));
        }
        merged.insert(merged.end(), current, base.end());
        auto state = encode_contract_state(root, merged);
        if (state.size() > ContractMaximumStateBytes)
            return std::unexpected("Contract state exceeds the limit");
        return state;
    }

    std::vector<std::uint8_t> encode_contract_state(Bytes root, std::span<const std::pair<Bytes, Bytes>> entries) {
        msgpack::sbuffer buffer(root.size() + entries.size() * 48 + 16);
        msgpack::packer  packer(buffer);
        const auto       binary = [&](Bytes value) {
            packer.pack_bin(static_cast<std::uint32_t>(value.size()));
            packer.pack_bin_body(reinterpret_cast<const char *>(value.data()),
                                 static_cast<std::uint32_t>(value.size()));
        };
        packer.pack_array(2);
        binary(root);
        packer.pack_array(static_cast<std::uint32_t>(entries.size()));
        for (const auto &[key, value] : entries) {
            packer.pack_array(2);
            binary(key);
            binary(value);
        }
        const auto *begin = reinterpret_cast<const std::uint8_t *>(buffer.data());
        return { begin, begin + buffer.size() };
    }

} // namespace ExtraChain::Contracts
