#include "consensus/balance_journal.h"

namespace ExtraChain::Consensus {
    namespace {
        template <typename Rows, typename Marks>
        void mark_changes(const Rows& before, const Rows& after, Marks& marks, std::uint64_t height) {
            auto was = before.begin();
            auto is  = after.begin();
            while (was != before.end() || is != after.end()) {
                if (is == after.end() || (was != before.end() && was->first < is->first)) {
                    marks.insert_or_assign(was->first, height);
                    ++was;
                } else if (was == before.end() || is->first < was->first) {
                    marks.insert_or_assign(is->first, height);
                    ++is;
                } else {
                    if (!(was->second == is->second)) {
                        marks.insert_or_assign(is->first, height);
                    }
                    ++was;
                    ++is;
                }
            }
        }

        template <typename Rows, typename Marks>
        Rows rows_after(const Rows& rows, const Marks& marks, std::uint64_t height) {
            Rows result;
            for (const auto& [key, changed] : marks) {
                if (changed > height) {
                    const auto row = rows.find(key);
                    result.emplace(key,
                                   row == rows.end() ? typename Rows::mapped_type(std::uint64_t { 0 })
                                                     : row->second);
                }
            }
            return result;
        }
    } // namespace

    void BalanceJournal::advance(std::uint64_t          height,
                                 const AccountBalances& balances,
                                 const AccountNonces&   nonces) {
        if (first_ != 0 && height == last_) {
            return;
        }
        if (first_ == 0 || height < last_) {
            changed_balances_.clear();
            changed_nonces_.clear();
            first_ = height;
        } else {
            // The change came somewhere after the last height seen: a client between the two takes it once more
            mark_changes(balances_, balances, changed_balances_, height);
            mark_changes(nonces_, nonces, changed_nonces_, height);
        }
        last_     = height;
        balances_ = balances;
        nonces_   = nonces;
    }

    void BalanceJournal::touch(std::uint64_t            height,
                               const AccountBalances&   changed,
                               std::span<const ActorId> senders) {
        if (first_ == 0 || height <= last_) {
            return;
        }
        for (const auto& [key, amount] : changed) {
            changed_balances_.insert_or_assign(key, height);
        }
        for (const auto& sender : senders) {
            changed_nonces_.insert_or_assign(sender, height);
        }
    }

    bool BalanceJournal::empty() const noexcept {
        return first_ == 0;
    }

    bool BalanceJournal::covers(std::uint64_t height) const noexcept {
        return first_ != 0 && height >= first_;
    }

    std::pair<AccountBalances, AccountNonces> BalanceJournal::changes_after(std::uint64_t height) const {
        return { rows_after(balances_, changed_balances_, height), rows_after(nonces_, changed_nonces_, height) };
    }
} // namespace ExtraChain::Consensus
