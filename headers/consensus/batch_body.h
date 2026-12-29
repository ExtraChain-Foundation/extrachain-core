#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "consensus/consensus_protocol.h"

namespace ExtraChain::Consensus {
    // Where a section of a block body lacks the metadata of a request
    struct BatchGap {
        std::uint32_t section = 0; // Among the sections of the body
        std::uint32_t request = 0; // Among the transaction hashes of the manifest
        std::uint64_t offset  = 0; // In the bytes that were left

        MSGPACK_DEFINE(section, request, offset)
    };

    // A block body as it travels. Without gaps it reads as SectionBatchData, and the other way round
    struct SectionBatchBody {
        std::string                                        header_hash;
        SectionBatchManifest                               manifest;
        std::vector<std::pair<std::uint64_t, std::string>> sections;
        std::vector<BatchGap>                              gaps;

        MSGPACK_DEFINE(header_hash, manifest, sections, gaps)
    };

    // The requests of a block whose metadata this pool can put back, by their places in the manifest
    EXTRACHAIN_EXPORT std::vector<std::uint32_t> held_requests(const SectionBatchManifest& manifest,
                                                               const IntentPool&           pool);
    EXTRACHAIN_EXPORT SectionBatchBody           cut_batch(SectionBatchData                  batch,
                                                           const std::vector<std::uint32_t>& held,
                                                           const IntentPool&                 pool);
    // Nothing when the pool lacks a request by now, or the bytes are not those of the manifest
    EXTRACHAIN_EXPORT std::optional<SectionBatchData> fill_batch(SectionBatchBody  body,
                                                                 const IntentPool& pool,
                                                                 std::uint64_t     maximum_bytes);
} // namespace ExtraChain::Consensus
