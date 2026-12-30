#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <utility>

#include "chain/actor_id.h"
#include "extrachain_global.h"
#include "utils/bignumber_float.h"

namespace ExtraChain::Consensus {
    using AccountBalances = std::map<std::pair<ActorId, ActorId>, BigNumberFloat>;
    using AccountNonces   = std::map<ActorId, std::uint64_t>;

    // At which height each balance was last seen to change. A light client names the height it holds and takes the
    // rows changed since: it needs no list of its own wallets for that
    class EXTRACHAIN_EXPORT BalanceJournal {
    public:
        void advance(std::uint64_t height, const AccountBalances& balances, const AccountNonces& nonces);
        // The rows that a final block changed. A balance that went up and came back between two calls of advance
        // looks the same there, and a client between them kept the value of the middle
        void touch(std::uint64_t height, const AccountBalances& changed, std::span<const ActorId> senders);
        // Nobody has asked for changes yet: a node without light clients has nothing to follow
        [[nodiscard]] bool empty() const noexcept;
        // A height before the first one seen here cannot be answered with changes
        [[nodiscard]] bool covers(std::uint64_t height) const noexcept;
        // A zero stands for a row that is gone
        [[nodiscard]] std::pair<AccountBalances, AccountNonces> changes_after(std::uint64_t height) const;

    private:
        std::uint64_t                                        first_ = 0;
        std::uint64_t                                        last_  = 0;
        AccountBalances                                      balances_;
        AccountNonces                                        nonces_;
        std::map<std::pair<ActorId, ActorId>, std::uint64_t> changed_balances_;
        std::map<ActorId, std::uint64_t>                     changed_nonces_;
    };
} // namespace ExtraChain::Consensus
