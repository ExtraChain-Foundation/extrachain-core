#include "consensus/batch_body.h"

#include "utils/serialization.h"

// Each validator puts the storage proofs of all others in its own block, 50 KB each, and every node fetched every
// such block: 12 participants moved the same proofs 12 times, 19 MB in a second and a half, and lost views to it.
// A node has the proofs in its pool before the blocks come, so a body names them and travels without them.
namespace ExtraChain::Consensus {
    namespace {
        // Below this a name costs about as much as what it replaces
        constexpr std::size_t MinimumCutBytes = 256;

        // The hash of a contract request leaves out what its execution added, so two nodes may hold different
        // metadata under one hash
        const std::string* shared_metadata(const SectionBatchManifest& manifest,
                                           std::uint32_t               request,
                                           const IntentPool&           pool) {
            if (request >= manifest.transaction_hashes.size()) {
                return nullptr;
            }
            const auto* envelope = pool.find(manifest.transaction_hashes[request]);
            return envelope != nullptr && envelope->metadata.size() >= MinimumCutBytes
                           && !is_contract_operation(envelope->intent.operation)
                       ? &envelope->metadata
                       : nullptr;
        }
    } // namespace

    std::vector<std::uint32_t> held_requests(const SectionBatchManifest& manifest, const IntentPool& pool) {
        std::vector<std::uint32_t> held;
        for (std::uint32_t request = 0; request < manifest.transaction_hashes.size(); ++request) {
            if (shared_metadata(manifest, request, pool) != nullptr) {
                held.push_back(request);
            }
        }
        return held;
    }

    SectionBatchBody cut_batch(SectionBatchData                  batch,
                               const std::vector<std::uint32_t>& held,
                               const IntentPool&                 pool) {
        SectionBatchBody body { .header_hash = std::move(batch.header_hash),
                                .manifest    = std::move(batch.manifest),
                                .sections    = std::move(batch.sections) };
        if (held.size() > body.manifest.transaction_hashes.size()) {
            return body;
        }
        std::size_t section = 0;
        std::size_t copied  = 0;
        std::string left;
        const auto  finish_section = [&] {
            auto& bytes = body.sections[section++].second;
            if (copied != 0) {
                bytes = left.append(bytes, copied);
            }
            left.clear();
            copied = 0;
        };
        // The manifest names the requests in the order of the sections, so one pass finds them all
        for (const auto request : held) {
            const auto* metadata = shared_metadata(body.manifest, request, pool);
            if (metadata == nullptr) {
                continue;
            }
            const auto text  = Json::serialize(*metadata);
            auto       found = std::string::npos;
            while (section < body.sections.size()
                   && (found = body.sections[section].second.find(text, copied)) == std::string::npos) {
                finish_section();
            }
            if (section == body.sections.size()) {
                return body;
            }
            left.append(body.sections[section].second, copied, found - copied);
            body.gaps.push_back(BatchGap { .section = static_cast<std::uint32_t>(section),
                                           .request = request,
                                           .offset  = left.size() });
            copied = found + text.size();
        }
        if (section < body.sections.size()) {
            finish_section();
        }
        return body;
    }

    std::optional<SectionBatchData> fill_batch(SectionBatchBody  body,
                                               const IntentPool& pool,
                                               std::uint64_t     maximum_bytes) {
        SectionBatchData batch { .header_hash = std::move(body.header_hash),
                                 .manifest    = std::move(body.manifest),
                                 .sections    = std::move(body.sections) };
        if (body.gaps.empty()) {
            return batch;
        }
        std::uint64_t total = 0;
        for (const auto& [_, bytes] : batch.sections) {
            total += bytes.size();
        }
        auto gap = body.gaps.cbegin();
        for (std::size_t section = 0; section < batch.sections.size(); ++section) {
            auto&       bytes  = batch.sections[section].second;
            std::size_t copied = 0;
            std::string whole;
            for (; gap != body.gaps.cend() && gap->section == section; ++gap) {
                const auto* metadata = shared_metadata(batch.manifest, gap->request, pool);
                if (metadata == nullptr || gap->offset < copied || gap->offset > bytes.size()
                    || (gap != body.gaps.cbegin() && gap->request <= std::prev(gap)->request)) {
                    return std::nullopt;
                }
                const auto text = Json::serialize(*metadata);
                total += text.size();
                if (total > maximum_bytes) {
                    return std::nullopt;
                }
                whole.append(bytes, copied, gap->offset - copied).append(text);
                copied = gap->offset;
            }
            if (!whole.empty()) {
                bytes = whole.append(bytes, copied);
            }
        }
        if (gap != body.gaps.cend() || calculate_data_root(batch.sections) != batch.manifest.data_root) {
            return std::nullopt;
        }
        return batch;
    }
} // namespace ExtraChain::Consensus
