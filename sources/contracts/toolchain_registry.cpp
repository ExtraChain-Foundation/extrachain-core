/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "contracts/toolchain_registry.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>

#include "chain/actor_index.h"
#include "dfs/dfs_service.h"
#include "dfs/dfs_utils.h"
#include "extrachain_version.h"
#include "managers/account_controller.h"
#include "core/extrachain_node.h"
#include "utils/exc_utils.h"

namespace ExtraChain::Contracts {
    std::string_view toolchain_language_name(ToolchainLanguage language) {
        switch (language) {
        case ToolchainLanguage::Rust:
            return "rust";
        case ToolchainLanguage::AssemblyScript:
            return "assemblyscript";
        }
        return {};
    }

    std::expected<ToolchainLanguage, std::string> toolchain_language(std::string_view value) {
        if (value == "rust")
            return ToolchainLanguage::Rust;
        if (value == "assemblyscript")
            return ToolchainLanguage::AssemblyScript;
        return std::unexpected("Unsupported contract toolchain language");
    }

    namespace {
        constexpr std::uint64_t    MaxToolchainPackageSize = 2ULL * 1024 * 1024 * 1024;
        constexpr std::string_view AssemblyScriptVersion   = "0.28.20";

        ToolchainFailure failure(ToolchainError error, std::string detail) {
            return { error, std::move(detail) };
        }

        std::string content_hash(std::span<const std::uint8_t> content) {
            return Utils::calculate_hash(std::string(reinterpret_cast<const char*>(content.data()),
                                                     content.size()),
                                         Utils::HashAlgorithm::Blake3);
        }

        std::optional<std::array<std::uint64_t, 3>> version_parts(std::string_view value) {
            std::array<std::uint64_t, 3> parts {};
            std::size_t                  start = 0;
            if (value.empty()) {
                return std::nullopt;
            }
            for (std::size_t index = 0; index < parts.size(); ++index) {
                const auto end = value.find('.', start);
                if ((index < parts.size() - 1 && end == std::string_view::npos)
                    || (index == parts.size() - 1 && end != std::string_view::npos)) {
                    return std::nullopt;
                }
                const auto part =
                    value.substr(start, end == std::string_view::npos ? value.size() - start : end - start);
                if (part.empty() || !std::ranges::all_of(part, [](char character) {
                        return character >= '0' && character <= '9';
                    })) {
                    return std::nullopt;
                }
                try {
                    parts[index] = std::stoull(std::string(part));
                } catch (...) {
                    return std::nullopt;
                }
                if (end != std::string_view::npos) {
                    start = end + 1;
                }
            }
            return parts;
        }

        bool compatible(std::string_view current, std::string_view minimum, std::string_view maximum) {
            const auto current_parts = version_parts(current);
            const auto minimum_parts = version_parts(minimum);
            const auto maximum_parts = version_parts(maximum);
            return current_parts.has_value() && minimum_parts.has_value() && maximum_parts.has_value()
                   && *current_parts >= *minimum_parts && *current_parts <= *maximum_parts;
        }

        bool supported_archive(std::string_view value) {
            return value == "tar" || value == "tar.gz" || value == "tar.xz" || value == "tar.zst";
        }

        bool safe_identifier(std::string_view value) {
            return !value.empty() && value.size() <= 32 && std::ranges::all_of(value, [](char character) {
                return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9')
                       || character == '-' || character == '_';
            });
        }

        bool safe_file_name(std::string_view value) {
            return !value.empty() && value.size() <= 200 && value.find('/') == std::string_view::npos
                   && value.find('\\') == std::string_view::npos && value != "." && value != "..";
        }

        bool valid_hash(std::string_view value) {
            return value.size() == 64 && std::ranges::all_of(value, [](char character) {
                       return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
                   });
        }

        bool valid_package(const ToolchainPackage& package) {
            return safe_identifier(package.platform) && safe_identifier(package.architecture)
                   && supported_archive(package.archive_format) && safe_file_name(package.file_name)
                   && !package.file_id.empty() && valid_hash(package.hash) && package.size > 0
                   && package.size <= MaxToolchainPackageSize;
        }

        bool valid_manifest(const ToolchainManifest& manifest, ToolchainLanguage language) {
            const auto expected_language = toolchain_language_name(language);
            const bool legacy_rust       = manifest.schema == 2 && language == ToolchainLanguage::Rust;
            const bool current           = manifest.schema == 3 && manifest.language == expected_language
                                 && !manifest.compiler_version.empty() && !manifest.runtime_version.empty();
            const bool compiler_supported = language != ToolchainLanguage::AssemblyScript
                                            || (manifest.compiler_version == AssemblyScriptVersion
                                                && manifest.runtime_version.starts_with("24."));
            return (legacy_rust || current) && compiler_supported && manifest.release_sequence != 0
                   && manifest.channel == "stable" && !manifest.version.empty()
                   && (language != ToolchainLanguage::Rust || !manifest.rust_version.empty())
                   && !manifest.sdk_version.empty() && !manifest.components_version.empty()
                   && !manifest.catalog_version.empty() && !manifest.template_version.empty()
                   && manifest.contract_abi == std::to_string(ContractAbiVersion) && manifest.created != 0
                   && !manifest.packages.empty() && !manifest.core_min.empty() && !manifest.core_max.empty()
                   && version_parts(manifest.version).has_value() && version_parts(manifest.core_min).has_value()
                   && version_parts(manifest.core_max).has_value()
                   && *version_parts(manifest.core_min) <= *version_parts(manifest.core_max)
                   && std::ranges::none_of(manifest.packages, [](const ToolchainPackage& package) {
                          return !valid_package(package);
                      });
        }

        bool verify_signed_row(ExtraChain::Core::ExtraChainNode* node, Dfs::DirRow row, const ActorId& owner_id) {
            if (row.owner_id != owner_id || row.actor_id != owner_id) {
                return false;
            }
            const auto actor = node->actor_index()->read_actor(owner_id, ActorGetType::NoRequest);
            if (!actor.has_value()) {
                return false;
            }
            const auto verified = actor->key().verify(row.calculate_hash(owner_id), row.sign);
            return verified.has_value() && *verified;
        }

        bool toolchain_file_state(Dfs::FileState state) {
            return state == Dfs::FileState::Ready || state == Dfs::FileState::Known
                   || state == Dfs::FileState::Partial;
        }

        bool verify_toolchain_row(ExtraChain::Core::ExtraChainNode* node,
                                  Dfs::DirRow                       row,
                                  const ActorId&                    owner_id) {
            return toolchain_file_state(row.state) && !row.encryption
                   && row.folder == Dfs::Basic::TEMPLATE_CONTRACT_TOOLCHAIN
                   && verify_signed_row(node, std::move(row), owner_id);
        }

        bool verify_chain(ExtraChain::Core::ExtraChainNode* node,
                          const std::vector<Dfs::DirRow>&   rows,
                          const Dfs::DirRow&                leaf,
                          const ActorId&                    owner_id) {
            std::unordered_map<std::string, Dfs::DirRow> by_id;
            by_id.reserve(rows.size());
            for (const auto& row : rows) {
                by_id.emplace(row.file_id, row);
            }
            std::unordered_set<std::string> visited;
            auto                            current = leaf;
            while (true) {
                if (!visited.emplace(current.file_id).second || !verify_signed_row(node, current, owner_id)) {
                    return false;
                }
                if (!current.prev_file_id.has_value() || current.prev_file_id->empty()) {
                    return true;
                }
                const auto previous = by_id.find(*current.prev_file_id);
                if (previous == by_id.end()) {
                    return false;
                }
                current = previous->second;
            }
        }

        std::expected<std::vector<std::uint8_t>, ToolchainFailure> read_content(
            ExtraChain::Core::ExtraChainNode* node,
            const ActorId&                    owner_id,
            const Dfs::DirRow&                row) {
            if (row.state != Dfs::FileState::Ready) {
                node->dfs()->request_file(owner_id, row.file_id);
                return std::unexpected(
                    failure(ToolchainError::Unavailable, "Toolchain data is not available locally"));
            }
            auto content = Dfs::Tables::DirsFile::ActorSpace::get_file_content(owner_id, row.file_id);
            if (!content.has_value()) {
                node->dfs()->request_file(owner_id, row.file_id);
                return std::unexpected(
                    failure(ToolchainError::Unavailable, "Toolchain data is not available locally"));
            }
            if (content->size() != row.size || content_hash(*content) != row.hash) {
                return std::unexpected(
                    failure(ToolchainError::InvalidHash, "Toolchain DFS content does not match its metadata"));
            }
            return *content;
        }
    } // namespace

    ToolchainRegistry::ToolchainRegistry(ExtraChain::Core::ExtraChainNode* node)
        : node_(node) {
        for (const auto hash : ReleaseToolchainHashes) {
            accepted_.emplace(hash);
        }
        if (const char* setting = std::getenv("EXC_ACCEPTED_TOOLCHAINS"); setting != nullptr) {
            std::string_view hashes(setting);
            while (!hashes.empty()) {
                const auto end  = std::min(hashes.find(','), hashes.size());
                const auto hash = hashes.substr(0, end);
                if (valid_hash(hash)) {
                    accepted_.emplace(hash);
                }
                hashes.remove_prefix(std::min(end + 1, hashes.size()));
            }
        }
    }

    void ToolchainRegistry::accept_package(std::string hash) {
        if (!valid_hash(hash)) {
            return;
        }
        std::scoped_lock lock(accepted_mutex_);
        accepted_.insert(std::move(hash));
    }

    bool ToolchainRegistry::accepted(std::string_view hash) const {
        std::scoped_lock lock(accepted_mutex_);
        return accepted_.contains(std::string(hash));
    }

    std::expected<ToolchainManifest, ToolchainFailure> ToolchainRegistry::manifest(
        ToolchainLanguage language,
        std::uint64_t     minimum_release_sequence) const {
        if (node_ == nullptr || node_->dfs() == nullptr || node_->actor_index() == nullptr) {
            return std::unexpected(failure(ToolchainError::Unavailable, "ExtraChain DFS is not ready"));
        }
        struct Candidate {
            ActorId     owner;
            Dfs::DirRow row;
        };
        const auto                                  db            = node_->dfs()->get_db_instance();
        const auto               language_name = std::string(toolchain_language_name(language));
        std::vector<Candidate>                      candidates;
        std::map<ActorId, std::vector<Dfs::DirRow>> owner_rows;
        for (const auto& owner : Dfs::Tables::DirsFile::ActorSpace::get_owners(db)) {
            auto rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(db, owner);
            if (!rows.has_value()) {
                continue;
            }
            for (const auto& row : *rows) {
                const bool legacy_rust =
                    language == ToolchainLanguage::Rust && row.name.starts_with("contract-toolchain-manifest-");
                const bool named = row.name.starts_with("contract-toolchain-" + language_name + "-manifest-");
                if (row.folder == Dfs::Basic::TEMPLATE_CONTRACT_TOOLCHAIN && (legacy_rust || named)
                    && row.name.ends_with(".json") && toolchain_file_state(row.state)) {
                    candidates.push_back({ owner, row });
                }
            }
            owner_rows.emplace(owner, std::move(*rows));
        }
        std::optional<ToolchainManifest> selected;
        std::optional<ToolchainFailure>  waiting;
        for (const auto& [owner, row] : candidates) {
            if (!verify_toolchain_row(node_, row, owner)
                || !verify_chain(node_, owner_rows.at(owner), row, owner)) {
                continue;
            }
            auto content = read_content(node_, owner, row);
            if (!content.has_value()) {
                waiting = content.error();
                continue;
            }
            auto parsed = Json::deserialize<ToolchainManifest>(
                std::string(reinterpret_cast<const char*>(content->data()), content->size()));
            if (!parsed.has_value() || !valid_manifest(*parsed, language)) {
                continue;
            }
            std::erase_if(parsed->packages, [this](const ToolchainPackage& package) {
                return !accepted(package.hash);
            });
            if (parsed->packages.empty() || !compatible(extrachain_version, parsed->core_min, parsed->core_max)) {
                continue;
            }
            if (!selected.has_value() || parsed->release_sequence > selected->release_sequence) {
                selected = std::move(parsed.value());
            }
        }
        if (!selected.has_value()) {
            if (waiting.has_value()) {
                return std::unexpected(waiting.value());
            }
            return std::unexpected(failure(ToolchainError::InvalidManifest,
                                           "No manifest with an accepted toolchain package was found"));
        }
        if (selected->release_sequence < minimum_release_sequence) {
            return std::unexpected(
                failure(ToolchainError::Downgrade, "Toolchain release is older than the accepted release"));
        }
        return selected.value();
    }

    std::expected<ToolchainManifest, ToolchainFailure> ToolchainRegistry::manifest(
        std::uint64_t minimum_release_sequence) const {
        return manifest(ToolchainLanguage::Rust, minimum_release_sequence);
    }

    std::expected<std::vector<std::uint8_t>, ToolchainFailure> ToolchainRegistry::package(
        const ToolchainPackage& requested) const {
        if (!accepted(requested.hash)) {
            return std::unexpected(
                failure(ToolchainError::Unauthorized, "This node does not accept the toolchain package hash"));
        }
        return read_package(requested);
    }

    std::expected<std::vector<std::uint8_t>, ToolchainFailure> ToolchainRegistry::read_package(
        const ToolchainPackage& requested) const {
        if (node_ == nullptr || node_->dfs() == nullptr) {
            return std::unexpected(failure(ToolchainError::Unavailable, "ExtraChain DFS is not ready"));
        }
        const auto owner = ActorId::create(requested.owner_id);
        if (!owner.has_value() || owner->is_zero()) {
            return std::unexpected(failure(ToolchainError::PackageNotFound, "Toolchain package has no publisher"));
        }
        const auto owner_id = owner.value();
        auto       row      = Dfs::Tables::DirsFile::ActorSpace::get_dir_row(node_->dfs()->get_db_instance(),
                                                                  owner_id,
                                                                  requested.file_id,
                                                                  "file_id");
        const auto rows =
            Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(node_->dfs()->get_db_instance(), owner_id);
        if (!row.has_value() || !rows.has_value() || row->name != requested.file_name
            || !verify_toolchain_row(node_, *row, owner_id) || !verify_chain(node_, *rows, *row, owner_id)) {
            return std::unexpected(
                failure(ToolchainError::PackageNotFound, "Toolchain package is not signed by its publisher"));
        }
        auto content = read_content(node_, owner_id, *row);
        if (!content.has_value()) {
            return std::unexpected(content.error());
        }
        if (requested.size != content->size() || requested.hash != content_hash(*content)) {
            return std::unexpected(
                failure(ToolchainError::InvalidHash, "Toolchain package does not match the manifest"));
        }
        return *content;
    }

    std::expected<ToolchainPackage, ToolchainFailure> ToolchainRegistry::publish_package(
        ToolchainLanguage             language,
        std::string                   platform,
        std::string                   architecture,
        std::string                   archive_format,
        std::string                   version,
        std::span<const std::uint8_t> content) const {
        if (node_ == nullptr || node_->dfs() == nullptr || content.empty()
            || content.size() > MaxToolchainPackageSize || !safe_identifier(platform)
            || !safe_identifier(architecture) || !supported_archive(archive_format)
            || !version_parts(version).has_value()) {
            return std::unexpected(failure(ToolchainError::StorageError, "Toolchain package is empty"));
        }
        const auto wallet = node_->account_controller()->current_wallet();
        if (wallet.empty()) {
            return std::unexpected(failure(ToolchainError::Unauthorized, "No account can publish the toolchain"));
        }
        const auto publisher = wallet.id();
        const auto hash      = content_hash(content);
        const auto name   = fmt::format("contract-toolchain-{}-{}-{}-{}-{}.{}",
                                      toolchain_language_name(language),
                                      version,
                                      platform,
                                      architecture,
                                      hash.substr(0, 12),
                                      archive_format);
        auto       stored    = node_->dfs()->store_data_as_file(publisher,
                                                       publisher,
                                                                { content.begin(), content.end() },
                                                       Dfs::Basic::TEMPLATE_CONTRACT_TOOLCHAIN,
                                                       name,
                                                       Dfs::DataSecurity::Public);
        if (!stored.has_value()) {
            return std::unexpected(
                failure(ToolchainError::StorageError, "Cannot publish the toolchain package to DFS"));
        }
        return ToolchainPackage {
            .owner_id       = publisher.to_string(),
            .platform       = std::move(platform),
            .architecture   = std::move(architecture),
            .archive_format = std::move(archive_format),
            .file_name      = name,
            .file_id        = stored->file_id,
            .hash           = hash,
            .size           = static_cast<std::uint64_t>(content.size()),
        };
    }

    std::expected<ToolchainPackage, ToolchainFailure> ToolchainRegistry::publish_package(
        std::string                   platform,
        std::string                   architecture,
        std::string                   archive_format,
        std::string                   version,
        std::span<const std::uint8_t> content) const {
        return publish_package(ToolchainLanguage::Rust,
                               std::move(platform),
                               std::move(architecture),
                               std::move(archive_format),
                               std::move(version),
                               content);
    }

    std::expected<void, ToolchainFailure> ToolchainRegistry::publish_manifest(
        const ToolchainManifest& value) const {
        const auto language = toolchain_language(value.language);
        if (node_ == nullptr || node_->dfs() == nullptr || !language.has_value()
            || !valid_manifest(value, language.value())) {
            return std::unexpected(failure(ToolchainError::InvalidManifest, "Toolchain manifest is incomplete"));
        }
        const auto wallet = node_->account_controller()->current_wallet();
        if (wallet.empty()) {
            return std::unexpected(failure(ToolchainError::Unauthorized, "No account can publish the toolchain"));
        }
        const auto publisher = wallet.id();
        const auto current   = manifest(language.value());
        if (current.has_value() && value.release_sequence <= current->release_sequence) {
            return std::unexpected(failure(ToolchainError::Downgrade, "Toolchain release sequence must increase"));
        }
        for (const auto& artifact : value.packages) {
            auto verified = read_package(artifact);
            if (!verified.has_value()) {
                return std::unexpected(verified.error());
            }
        }
        const auto json = Json::serialize(value);
        const auto name =
            fmt::format("contract-toolchain-{}-manifest-r{:020}.json", value.language, value.release_sequence);
        auto stored = node_->dfs()->store_data_as_file(publisher,
                                                       publisher,
                                                       { json.begin(), json.end() },
                                                       Dfs::Basic::TEMPLATE_CONTRACT_TOOLCHAIN,
                                                       name,
                                                       Dfs::DataSecurity::Public);
        if (!stored.has_value()) {
            return std::unexpected(
                failure(ToolchainError::StorageError, "Cannot publish the toolchain manifest to DFS"));
        }
        return {};
    }

} // namespace ExtraChain::Contracts
