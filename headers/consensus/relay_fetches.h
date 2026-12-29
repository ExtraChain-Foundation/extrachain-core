#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "extrachain_global.h"

namespace ExtraChain::Consensus {

    // The relayed envelopes that neighbours hold and this node lacks, and whom to ask for them. Offers are not
    // signed: a false one costs a request without an answer, and must never keep the envelope from this node.
    class EXTRACHAIN_EXPORT RelayFetches {
    public:
        // The own copy of the author is on its way to a node that is connected to it
        static constexpr std::uint64_t GraceMs   = 200;
        static constexpr std::uint64_t TimeoutMs = 400;
        // Peers that are no validators cannot take the places of the validators
        static constexpr std::size_t MaximumFetches        = 1024;
        static constexpr std::size_t MaximumForeignFetches = 512;
        static constexpr std::size_t MaximumPeerFetches    = 64;
        static constexpr std::size_t MaximumSources        = 128;
        static constexpr std::size_t MaximumForeignSources = 4;

        // By peer: the identifiers to ask it for
        using Requests = std::map<std::string, std::vector<std::string>>;

        void     offer(const std::string& id,
                       std::string_view   peer,
                       bool               validator,
                       bool               direct,
                       std::uint64_t      now_ms);
        Requests due(std::uint64_t now_ms, const std::function<bool(const std::string&)>& connected);
        // The envelope came: returns the peers that offered it, they need no offer of this node
        std::vector<std::string>                   finish(const std::string& id);
        [[nodiscard]] std::optional<std::uint64_t> next_due() const;
        [[nodiscard]] std::size_t                  size() const;
        void                                       clear();

    private:
        struct Source {
            std::string peer;
            bool        validator = false;
            bool        asked     = false;
        };
        struct Fetch {
            std::vector<Source> sources;
            std::uint64_t       due_ms = 0;
            std::size_t         ask    = 1;
        };
        std::map<std::string, Fetch> fetches_;
    };
} // namespace ExtraChain::Consensus
