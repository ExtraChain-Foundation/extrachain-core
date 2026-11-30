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
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "contracts/contract_types.h"
#include "extrachain_global.h"

namespace ExtraChain::Contracts {

    // The stored state is [root, [[key, value], ...]] with keys in ascending byte order.
    // A module receives only the root; it reads and writes entries through host calls, so
    // the cost of a call does not depend on the number of entries.
    class EXTRACHAIN_EXPORT ContractStateView {
    public:
        using Bytes = std::span<const std::uint8_t>;

        [[nodiscard]] static std::expected<ContractStateView, std::string> parse(Bytes state);

        [[nodiscard]] Bytes                                       root() const;
        [[nodiscard]] std::optional<Bytes>                        find(Bytes key) const;
        [[nodiscard]] std::size_t                                 size() const;
        [[nodiscard]] const std::vector<std::pair<Bytes, Bytes>> &entries() const;

    private:
        Bytes                                root_;
        std::vector<std::pair<Bytes, Bytes>> entries_;
    };

    class EXTRACHAIN_EXPORT ContractStateAccess {
    public:
        explicit ContractStateAccess(const ContractStateView &base);

        // An empty optional means that the entry does not exist. An error means that the
        // call exceeded a limit and must stop. An empty value removes the entry.
        [[nodiscard]] std::expected<std::optional<ContractStateView::Bytes>, std::string> get(
            ContractStateView::Bytes key);
        [[nodiscard]] std::expected<void, std::string> set(ContractStateView::Bytes key,
                                                           ContractStateView::Bytes value);

        [[nodiscard]] bool                                                  changed() const;
        [[nodiscard]] std::expected<std::vector<std::uint8_t>, std::string> commit(
            ContractStateView::Bytes root) const;

    private:
        [[nodiscard]] bool use_bytes(std::size_t bytes);

        const ContractStateView                                                      &base_;
        std::map<std::vector<std::uint8_t>, std::optional<std::vector<std::uint8_t>>> writes_;
        std::uint32_t                                                                 reads_       = 0;
        std::uint32_t                                                                 write_count_ = 0;
        std::size_t                                                                   bytes_       = 0;
    };

    [[nodiscard]] EXTRACHAIN_EXPORT std::vector<std::uint8_t> encode_contract_state(
        ContractStateView::Bytes                                                       root,
        std::span<const std::pair<ContractStateView::Bytes, ContractStateView::Bytes>> entries);

} // namespace ExtraChain::Contracts
