#include "consensus/relay_fetches.h"

#include <algorithm>
#include <utility>

namespace ExtraChain::Consensus {
    void RelayFetches::offer(const std::string& id,
                             std::string_view   peer,
                             bool               validator,
                             bool               direct,
                             std::uint64_t      now_ms) {
        auto fetch = fetches_.find(id);
        if (fetch == fetches_.end()) {
            // The first source of a fetch is the one that opened it
            std::size_t foreign = 0;
            std::size_t own     = 0;
            for (const auto& [_, open] : fetches_) {
                foreign += open.sources.front().validator ? 0 : 1;
                own += open.sources.front().peer == peer ? 1 : 0;
            }
            if (fetches_.size() >= MaximumFetches || own >= MaximumPeerFetches
                || (!validator && foreign >= MaximumForeignFetches)) {
                return;
            }
            fetch = fetches_.emplace(id, Fetch { {}, now_ms + (direct ? GraceMs : 0) }).first;
        }
        auto&      sources = fetch->second.sources;
        const auto foreign = std::ranges::count(sources, false, &Source::validator);
        if (sources.size() >= MaximumSources || std::ranges::find(sources, peer, &Source::peer) != sources.end()
            || (!validator && std::cmp_greater_equal(foreign, MaximumForeignSources))) {
            return;
        }
        sources.push_back({ std::string(peer), validator });
    }

    RelayFetches::Requests RelayFetches::due(std::uint64_t                                  now_ms,
                                             const std::function<bool(const std::string&)>& connected) {
        Requests requests;
        for (auto fetch = fetches_.begin(); fetch != fetches_.end();) {
            auto& [sources, due_ms, ask] = fetch->second;
            if (due_ms > now_ms) {
                ++fetch;
                continue;
            }
            // Twice as many with each round: silent peers cannot line up and hold the envelope back
            std::size_t asked = 0;
            for (const bool validator : { true, false }) {
                for (auto& source : sources) {
                    if (asked < ask && source.validator == validator && !source.asked && connected(source.peer)) {
                        source.asked = true;
                        requests[source.peer].push_back(fetch->first);
                        ++asked;
                    }
                }
            }
            // With nobody left the next offer starts over
            if (asked == 0) {
                fetch = fetches_.erase(fetch);
                continue;
            }
            ask *= 2;
            due_ms = now_ms + TimeoutMs;
            ++fetch;
        }
        return requests;
    }

    std::vector<std::string> RelayFetches::finish(const std::string& id) {
        std::vector<std::string> peers;
        const auto               fetch = fetches_.find(id);
        if (fetch != fetches_.end()) {
            for (auto& source : fetch->second.sources) {
                peers.push_back(std::move(source.peer));
            }
            fetches_.erase(fetch);
        }
        return peers;
    }

    std::optional<std::uint64_t> RelayFetches::next_due() const {
        const auto next = std::ranges::min_element(fetches_, {}, [](const auto& entry) {
            return entry.second.due_ms;
        });
        return next == fetches_.end() ? std::nullopt : std::optional(next->second.due_ms);
    }

    std::size_t RelayFetches::size() const {
        return fetches_.size();
    }

    void RelayFetches::clear() {
        fetches_.clear();
    }
} // namespace ExtraChain::Consensus
