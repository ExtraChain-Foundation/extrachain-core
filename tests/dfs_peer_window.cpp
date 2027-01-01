#include <cstdio>
#include <deque>
#include <vector>

#include "dfs/peer_window.h"
#include "test_support.h"

namespace {
    using Clock = Dfs::PeerWindow::Clock;

    struct Seen {
        // Parts of the line that were used, and the longest wait of another message after the first seconds
        double used  = 0;
        double delay = 0;
        double size  = 0;
    };

    // Receivers behind one line, each with a window of its own. A fragment stands in the queue of the line, and so
    // does everything else that comes over it
    Seen run(double bytes_a_second, double way, std::size_t receivers, double seconds) {
        struct Fragment {
            std::size_t receiver;
            double      asked;
            double      arrives;
            std::size_t outstanding;
        };
        constexpr double             Bytes = 256'000;
        std::vector<Dfs::PeerWindow> windows(receivers);
        std::vector<std::size_t>     outstanding(receivers, 0);
        std::deque<Fragment>         line;
        double                       now = 0, free = 0, carried = 0;
        Seen                         seen;
        const auto                   ask = [&](std::size_t receiver) {
            std::vector<Fragment> asked;
            while (outstanding[receiver] < windows[receiver].size()) {
                ++outstanding[receiver];
                free = std::max(free, now + way) + Bytes / bytes_a_second;
                asked.push_back({ receiver, now, free, 0 });
            }
            for (auto& fragment : asked) {
                fragment.outstanding = outstanding[receiver];
                line.push_back(fragment);
            }
        };
        for (std::size_t receiver = 0; receiver < receivers; ++receiver) {
            ask(receiver);
        }
        while (now < seconds) {
            const auto fragment = line.front();
            line.pop_front();
            now = fragment.arrives;
            --outstanding[fragment.receiver];
            const auto time = [](double value) {
                return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(value));
            };
            windows[fragment.receiver].arrived(time(now - fragment.asked),
                                               fragment.outstanding,
                                               Clock::time_point(std::chrono::hours(1)) + time(now));
            ask(fragment.receiver);
            if (now > seconds / 3) {
                carried += Bytes;
                seen.delay = std::max(seen.delay, free - now - way);
            }
        }
        seen.used = carried / (bytes_a_second * seconds * 2 / 3);
        for (const auto& window : windows) {
            seen.size += static_cast<double>(window.size()) / static_cast<double>(receivers);
        }
        std::printf("%.1f MB/s, way %.0f ms, %zu receivers: %.0f%% used, longest wait %.0f ms, window %.1f\n",
                    bytes_a_second / 1e6,
                    way * 1000,
                    receivers,
                    seen.used * 100,
                    seen.delay * 1000,
                    seen.size);
        return seen;
    }
} // namespace

int main() {
    // The line of a small server, alone and shared by eight nodes: 48 fragments each were 4 s of waiting
    const auto server = run(12.5e6, 0.03, 1, 60);
    TEST_REQUIRE(server.used > 0.85 && server.delay < 0.2);
    const auto shared = run(12.5e6, 0.03, 8, 60);
    TEST_REQUIRE(shared.used > 0.85 && shared.delay < 0.5);
    // A slow phone gets one fragment after another
    const auto phone = run(125e3, 0.05, 1, 300);
    TEST_REQUIRE(phone.used > 0.85 && phone.size <= 2);
    // A fast line is not held back, a long one neither
    TEST_REQUIRE(run(1e9, 0.001, 1, 10).size >= 48);
    TEST_REQUIRE(run(1e9, 0.3, 1, 60).size >= 48);
    return 0;
}
