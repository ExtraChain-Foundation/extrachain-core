/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, Inc., either version 3 of the License,
 * or (at your option) any later version.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <span>
#include <string_view>

#include "chain/actor_id.h"
#include "extrachain_global.h"

namespace ExtraChain::Consensus {

    struct BundledDocument {
        std::string_view               name;
        std::span<const unsigned char> content;
    };

    enum class BundledDocumentsAction {
        Keep,
        Install,
        Replace,
        Remove
    };

    // The observer documents of the committee of the network this build dials, the trust anchor last; none for a
    // network without one. Nothing in the network hands the anchor out, so every build carries it
    EXTRACHAIN_EXPORT std::span<const BundledDocument> bundled_documents();

    // Puts the documents into a profile with no committee or with an older committee of their network; one of a
    // validator or of another network keeps its own, and one of another network loses them if they came from the
    // build. The previous folder moves to <directory>.prev, after `release` lets go of the files in it
    EXTRACHAIN_EXPORT BundledDocumentsAction apply_bundled_documents(const std::filesystem::path&     directory,
                                                                     const ActorId&                   network_id,
                                                                     std::span<const BundledDocument> documents,
                                                                     const std::function<void()>& release = {});

} // namespace ExtraChain::Consensus
