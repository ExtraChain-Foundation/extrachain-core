#include "consensus/consensus_service.h"
#include "core/extrachain_node.h"
#include "open_consensus_support.h"
#include "runtime/deadline_task.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static void attach(ConsensusService&                 service,
                           ExtraChain::Core::ExtraChainNode& node,
                           std::unique_ptr<ShadowConsensus>  shadow) {
            std::lock_guard lock(service.mutex_);
            service.authenticator_ =
                std::make_unique<PeerAuthenticator>(shadow->engine().validators(), shadow->engine().identity());
            service.consensus_      = std::move(shadow);
            service.voting_enabled_ = true;
            service.timeout_task_   = ExtraChain::Core::DeadlineTask::create(node.runtime_executor(), [&service] {
                service.timeout_elapsed();
            });
        }
        // The timer fires while this thread holds the lock, as a slow write does. Then the next view arms it
        // again, or nothing does
        static bool gave_up_the_view(ConsensusService& service, bool next_view) {
            {
                std::lock_guard lock(service.mutex_);
                service.arm_timeout(10ms);
                std::this_thread::sleep_for(200ms);
                if (next_view) {
                    service.reset_timeout();
                }
            }
            std::this_thread::sleep_for(500ms);
            std::lock_guard lock(service.mutex_);
            const auto&     safety = service.consensus_->engine().safety_state();
            return safety.last_voted_view >= safety.current_view;
        }
        static void detach(ConsensusService& service) {
            std::lock_guard lock(service.mutex_);
            service.voting_enabled_ = false;
            service.timeout_task_.reset();
        }
    };
} // namespace ExtraChain::Consensus
using namespace ExtraChain::Consensus;

// A timeout vote ends the votes of its view. A timer that fired in the view before and waited for the lock gave it
// in the new view, so a node on a slow disk lost its vote there
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-stale-timer-" + Utils::generate_random_hex(12));
    TEST_REQUIRE(std::filesystem::create_directory(directory));
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    Actor<KeyPrivate> network;
    network.create(ActorType::Service);
    std::vector<OpenConsensus::Participant> participants;
    for (std::size_t index = 0; index < 4; ++index) {
        participants.push_back(OpenConsensus::random_participant(network.id(), "timer-" + std::to_string(index)));
    }
    const auto home = directory / "participant";
    OpenConsensus::install(home, OpenConsensus::make_start(network.id(), participants), &participants.front());
    auto shadow = ShadowConsensus::load(home, network.id());
    TEST_REQUIRE(shadow.has_value());

    bool stale = true;
    bool due   = false;
    {
        ConsensusService service(*node, home);
        ConsensusStateTestFixture::attach(service, *node, std::move(shadow.value()));
        stale = ConsensusStateTestFixture::gave_up_the_view(service, true);
        due   = ConsensusStateTestFixture::gave_up_the_view(service, false);
        ConsensusStateTestFixture::detach(service);
    }
    std::printf("a timer of the view before ends the votes of the new view: %s\n", stale ? "yes" : "no");
    std::printf("a timer of this view ends its votes: %s\n", due ? "yes" : "no");
    std::fflush(stdout);

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    TEST_REQUIRE(!stale);
    TEST_REQUIRE(due);
}
