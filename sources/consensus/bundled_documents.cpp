/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#include "consensus/bundled_documents.h"

#include <array>
#include <optional>
#include <string>

#include "consensus/bundled_test_network.h"
#include "consensus/consensus_protocol.h"
#include "utils/exc_logs.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

namespace ExtraChain::Consensus {
    namespace {
        constexpr std::string_view AnchorFile       = "trust-anchor.msgpack";
        constexpr std::string_view ValidatorSetFile = "validator-set.msgpack";
        constexpr std::string_view IdentityFile     = "identity.msgpack";

        std::string to_string(std::span<const unsigned char> content) {
            return { reinterpret_cast<const char*>(content.data()), content.size() };
        }

        // The network the installed documents name: nullopt without any, a zero id for ones that do not decode
        std::optional<ActorId> installed_network(const std::filesystem::path& directory) {
            if (const auto anchor = FileIo::read_all(directory / AnchorFile); anchor.has_value()) {
                const auto decoded = MessagePack::deserialize<TrustAnchorV1>(anchor.value());
                return decoded.has_value() ? decoded.value().network_id : ActorId();
            }
            if (const auto validators = FileIo::read_all(directory / ValidatorSetFile); validators.has_value()) {
                const auto decoded = MessagePack::deserialize<ValidatorSet>(validators.value());
                return decoded.has_value() ? decoded.value().network_id : ActorId();
            }
            return std::nullopt;
        }

        bool move_aside(const std::filesystem::path& directory) {
            std::error_code error;
            if (!std::filesystem::exists(directory, error) || std::filesystem::is_empty(directory, error)) {
                return !error;
            }
            const auto previous = std::filesystem::path(directory.string() + ".prev");
            std::filesystem::remove_all(previous, error);
            std::filesystem::rename(directory, previous, error);
            return !error;
        }
    } // namespace

    std::span<const BundledDocument> bundled_documents() {
        // The same choice of network as the seed addresses
#if !defined(NDEBUG) || defined(EXTRACHAIN_TEST_NETWORK)
        static const std::array documents {
            BundledDocument { "activation-manifest.msgpack", Bundled::activation_manifest },
            BundledDocument { "governance-policy.msgpack", Bundled::governance_policy },
            BundledDocument { "recovery-policy.msgpack", Bundled::recovery_policy },
            BundledDocument { "shadow-config.msgpack", Bundled::shadow_config },
            BundledDocument { "validator-set.msgpack", Bundled::validator_set },
            BundledDocument { AnchorFile, Bundled::trust_anchor },
        };
        return documents;
#else
        return {};
#endif
    }

    BundledDocumentsAction apply_bundled_documents(const std::filesystem::path&     directory,
                                                   const ActorId&                   network_id,
                                                   std::span<const BundledDocument> documents,
                                                   const std::function<void()>&     release) {
        if (documents.empty() || documents.back().name != AnchorFile) {
            return BundledDocumentsAction::Keep;
        }
        std::error_code error;
        if (std::filesystem::exists(directory / IdentityFile, error) || error) {
            return BundledDocumentsAction::Keep;
        }
        const auto bundled = to_string(documents.back().content);
        const auto anchor  = MessagePack::deserialize<TrustAnchorV1>(bundled);
        if (!anchor.has_value()) {
            eCritical("[Shadow] The trust anchor of this build does not decode");
            return BundledDocumentsAction::Keep;
        }
        const auto installed = FileIo::read_all(directory / AnchorFile);
        const bool own       = installed.has_value() && installed.value() == bundled;

        BundledDocumentsAction action = BundledDocumentsAction::Install;
        if (!network_id.is_zero() && network_id != anchor.value().network_id) {
            if (!own) {
                return BundledDocumentsAction::Keep;
            }
            action = BundledDocumentsAction::Remove;
        } else if (own) {
            return BundledDocumentsAction::Keep;
        } else if (const auto network = installed_network(directory); network.has_value()) {
            // Documents that do not decode, or of another network, are not this build's to replace
            if (network.value() != anchor.value().network_id) {
                return BundledDocumentsAction::Keep;
            }
            action = BundledDocumentsAction::Replace;
        }

        if (release) {
            release();
        }
        if (!move_aside(directory)) {
            eWarning("[Shadow] Cannot move the committee documents in {} aside", directory.string());
            return BundledDocumentsAction::Keep;
        }
        if (action == BundledDocumentsAction::Remove) {
            eWarning(
                "[Shadow] The committee documents of this build do not belong to network {}: moved to {}.prev",
                network_id.to_string(),
                directory.string());
            return action;
        }
        std::filesystem::create_directories(directory, error);
        for (const auto& document : documents) {
            if (error
                || !FileIo::write_atomic(directory / document.name, to_string(document.content)).has_value()) {
                eWarning("[Shadow] Cannot install the committee document {}", document.name);
                return BundledDocumentsAction::Keep;
            }
        }
        if (action == BundledDocumentsAction::Replace) {
            eWarning(
                "[Shadow] The profile followed an older committee: it is in {}.prev, the documents of this "
                "build replace it",
                directory.string());
        } else {
            eLog("[Shadow] Installed the committee documents of this build");
        }
        return action;
    }

} // namespace ExtraChain::Consensus
