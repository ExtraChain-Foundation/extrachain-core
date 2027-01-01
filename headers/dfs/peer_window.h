#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace Dfs {
    // How many fragments may be on their way from one peer. More than the connection carries only stand in its
    // queue, and everything else of this node stands behind them: while 300 files came, the proposals of the
    // consensus were seconds late and finality stopped for 16 s
    class PeerWindow {
    public:
        using Clock = std::chrono::steady_clock;

        // The time that the files of a peer may add to the way of any other message
        static constexpr Clock::duration Delay = std::chrono::milliseconds(100);
        static constexpr double          First = 8;
        static constexpr double          Most  = 64;

        [[nodiscard]] std::size_t size() const {
            return static_cast<std::size_t>(size_);
        }

        // A fragment came so long after its request, sent when that many were on their way from the peer
        void arrived(Clock::duration response, std::size_t outstanding, Clock::time_point now) {
            // The best time of the last minute or two: a phone that changed networks has another one
            if (now - best_since_ > std::chrono::minutes(1)) {
                earlier_    = best_;
                best_       = Clock::duration::max();
                best_since_ = now;
            }
            best_           = std::min(best_, response);
            const auto base = std::min(best_, earlier_);
            if (response - base > Delay) {
                fast_ = false;
                // One cut for all that were on their way together
                if (now - cut_ >= response) {
                    cut_             = now;
                    const auto ratio = std::chrono::duration<double>(base + Delay) / response;
                    size_            = std::max(1.0, std::min(size_, static_cast<double>(outstanding)) * ratio);
                }
            } else if (static_cast<double>(outstanding) * 2 >= size_) {
                size_ = std::min(Most, size_ + (fast_ ? 1.0 : 1.0 / size_));
            }
        }

    private:
        double            size_    = First;
        bool              fast_    = true;
        Clock::duration   best_    = Clock::duration::max();
        Clock::duration   earlier_ = Clock::duration::max();
        Clock::time_point best_since_ {};
        Clock::time_point cut_ {};
    };
} // namespace Dfs
