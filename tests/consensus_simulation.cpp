#include "consensus/light_client.h"
#include "consensus_cluster.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <optional>
#include <queue>
#include <random>
#include <set>
#include <variant>

using namespace ConsensusCluster;

// A network with virtual time around real engines and real safety stores. First, it loses and delays
// messages, splits the network, and restarts nodes. Then it heals, and the chain must become final
// again. A faulty validator is a pair of twins: two nodes with one key that know nothing about each
// other and are usually in different parts of the network.
namespace {
    struct Scenario {
        std::string                name;
        std::vector<std::uint64_t> weights;
        std::set<std::size_t>      twins;
        std::uint64_t              trouble_ms   = 60'000;
        std::uint64_t              healthy_ms   = 120'000;
        std::uint64_t              delay_ms     = 400;
        unsigned                   loss_percent = 20;
        bool                       split        = true;
        bool                       restart      = true;
        // Time that a validator needs to check a block before its vote.
        std::uint64_t check_ms           = 50;
        std::uint64_t minimum_blocks     = 5;
        std::uint64_t timeout_ms         = 4'000;
        std::uint64_t maximum_timeout_ms = 30'000;
        // Attacks. These validators send and get no message in the trouble time.
        std::set<std::size_t> offline;
        // These validators never propose a block: they censor all transactions of their views.
        std::set<std::size_t> withhold;
        // These validators start only when the trouble time ends: they enter a running network.
        std::set<std::size_t> late;
        // These validators stop for all time in the middle of the trouble time: they leave the network.
        std::set<std::size_t> leave;
        // Less than a quorum is online in the trouble time, so no block can become final then.
        bool stall = false;
    };

    struct Block {
        Proposal         proposal;
        SectionBatchData batch;
    };
    struct SyncRequest {
        std::uint64_t finalized_height = 0;
    };
    using Message = std::
        variant<Block, Vote, QuorumCertificate, TimeoutVote, TimeoutCertificate, SyncRequest, ShadowSyncResponse>;

    class Simulation final {
    public:
        Simulation(Scenario scenario, std::uint64_t seed)
            : scenario_(std::move(scenario))
            , random_(seed)
            , committee_(scenario_.weights, {}, seed)
            , directory_("simulation")
            , light_(LightClientVerifier::bootstrap(committee_.start()).value()) {
            for (std::size_t index = 0; index < committee_.size(); ++index) {
                nodes_.push_back(Node { .validator = index, .faulty = scenario_.twins.contains(index) });
                if (scenario_.twins.contains(index))
                    nodes_.push_back(Node { .validator = index, .faulty = true });
            }
            for (std::size_t node = 0; node < nodes_.size(); ++node) {
                if (scenario_.late.contains(nodes_[node].validator))
                    schedule_global(scenario_.trouble_ms, [this, node] {
                        start(node);
                    });
                else
                    start(node);
                if (scenario_.leave.contains(nodes_[node].validator))
                    schedule_global(scenario_.trouble_ms / 2, [this, node] {
                        nodes_[node].gone = true;
                        ++nodes_[node].incarnation;
                    });
            }
        }

        void run() {
            const auto end = scenario_.trouble_ms + scenario_.healthy_ms;
            if (scenario_.split)
                change_groups();
            if (scenario_.restart)
                plan_restart();
            run_until(scenario_.trouble_ms);
            std::map<std::size_t, std::uint64_t> healed;
            for (std::size_t node = 0; node < nodes_.size(); ++node) {
                healed[node] = height(node);
                TEST_REQUIRE_MESSAGE(!scenario_.stall || nodes_[node].faulty || healed[node] == 0,
                                     "a block became final without a quorum");
            }
            run_until(end);
            std::uint64_t highest = 0;
            for (std::size_t node = 0; node < nodes_.size(); ++node) {
                if (!counted(node))
                    continue;
                highest = std::max(highest, height(node));
                TEST_REQUIRE_MESSAGE(height(node) >= healed.at(node) + scenario_.minimum_blocks,
                                     "node " + std::to_string(node) + " stays at height "
                                         + std::to_string(height(node)));
            }
            // One certificate can make many blocks final, so the nodes can differ for a short time. Each
            // node must still reach every height that another one had.
            run_until(end + CatchUpMs);
            for (std::size_t node = 0; node < nodes_.size(); ++node)
                TEST_REQUIRE_MESSAGE(!counted(node) || height(node) >= highest,
                                     "node " + std::to_string(node) + " does not reach height "
                                         + std::to_string(highest));
            check_proofs();
            std::printf("  %s: final height %llu, view %llu, %llu blocks with a gap, %llu restarts\n",
                        scenario_.name.c_str(),
                        static_cast<unsigned long long>(highest),
                        static_cast<unsigned long long>(nodes_.front().engine->safety_state().current_view),
                        static_cast<unsigned long long>(long_proofs_),
                        static_cast<unsigned long long>(restarts_));
        }

    private:
        static constexpr std::uint64_t CatchUpMs = 30'000;

        struct Node {
            std::size_t                          validator = 0;
            bool                                 faulty    = false;
            bool                                 gone      = false;
            std::unique_ptr<ConsensusEngine>     engine;
            std::uint64_t                        incarnation   = 0;
            std::uint64_t                        timer         = 0;
            std::uint64_t                        proposed_view = 0;
            std::uint64_t                        group         = 0;
            std::map<std::string, std::uint64_t> timeout_views;
        };

        struct Event {
            std::uint64_t time  = 0;
            std::uint64_t order = 0;
            // A restart of the node cancels its events. Events without a node belong to the network.
            std::optional<std::size_t> node;
            std::uint64_t              incarnation = 0;
            std::function<void()>      action;

            bool operator<(const Event& other) const {
                return std::tie(time, order) > std::tie(other.time, other.order);
            }
        };

        struct HonestVotes {
            std::uint64_t last_view = 0;
            std::string   last_hash;
            std::uint64_t lock = 0;
        };

        void run_until(std::uint64_t end) {
            while (!events_.empty() && events_.top().time < end) {
                const auto event = events_.top();
                events_.pop();
                now_ = event.time;
                if (!event.node.has_value() || event.incarnation == nodes_[event.node.value()].incarnation) {
                    event.action();
                }
            }
            now_ = end;
        }

        std::uint64_t pick(std::uint64_t low, std::uint64_t high) {
            return std::uniform_int_distribution<std::uint64_t>(low, high)(random_);
        }

        [[nodiscard]] bool healthy() const {
            return now_ >= scenario_.trouble_ms;
        }

        [[nodiscard]] std::uint64_t height(std::size_t node) const {
            return nodes_[node].engine ? nodes_[node].engine->safety_state().finalized_height : 0;
        }

        // The checks of progress and proofs are for the correct validators that stay in the network.
        [[nodiscard]] bool counted(std::size_t node) const {
            return !nodes_[node].faulty && !nodes_[node].gone;
        }

        [[nodiscard]] bool offline(std::size_t node) const {
            return !healthy() && scenario_.offline.contains(nodes_[node].validator);
        }

        void schedule(std::size_t node, std::uint64_t delay, std::function<void()> action) {
            events_.push({ now_ + delay, ++order_, node, nodes_[node].incarnation, std::move(action) });
        }

        void start(std::size_t node) {
            nodes_[node].engine =
                committee_.engine(nodes_[node].validator, directory_.file("node-" + std::to_string(node)));
            schedule(node, pick(0, 200), [this, node] {
                enter_view(node);
                request_sync(node);
            });
        }

        void plan_restart() {
            const auto node = static_cast<std::size_t>(pick(0, nodes_.size() - 1));
            const auto wait = pick(1'000, 6'000);
            if (now_ + wait >= scenario_.trouble_ms)
                return;
            schedule_global(wait, [this, node] {
                if (!nodes_[node].engine || nodes_[node].gone) {
                    plan_restart();
                    return;
                }
                // The node loses its memory and all messages on the way to it.
                const auto before = nodes_[node].engine->safety_state();
                ++nodes_[node].incarnation;
                ++restarts_;
                nodes_[node].timeout_views.clear();
                nodes_[node].engine.reset();
                start(node);
                const auto& after = nodes_[node].engine->safety_state();
                TEST_REQUIRE(MessagePack::serialize(before) == MessagePack::serialize(after));
                plan_restart();
            });
        }

        void change_groups() {
            const auto wait = healthy() ? 0 : pick(1'000, 8'000);
            for (auto& node : nodes_)
                node.group = healthy() ? 0 : pick(0, 1);
            // Twins see different parts of the network, if it has two parts.
            for (std::size_t node = 0; !healthy() && node + 1 < nodes_.size(); ++node)
                if (nodes_[node].validator == nodes_[node + 1].validator)
                    nodes_[node + 1].group = 1 - nodes_[node].group;
            if (wait != 0)
                schedule_global(std::min(wait, scenario_.trouble_ms - now_), [this] {
                    change_groups();
                });
        }

        void schedule_global(std::uint64_t delay, std::function<void()> action) {
            events_.push({ now_ + delay, ++order_, std::nullopt, 0, std::move(action) });
        }

        void send(std::size_t from, std::size_t to, Message message) {
            if (!nodes_[to].engine || nodes_[from].gone || nodes_[to].gone || offline(from) || offline(to))
                return;
            if (!healthy() && (nodes_[from].group != nodes_[to].group || pick(0, 99) < scenario_.loss_percent)) {
                return;
            }
            const auto delay = healthy() ? pick(5, 60) : pick(5, scenario_.delay_ms);
            schedule(to, delay, [this, from, to, message = std::move(message)] {
                std::visit(
                    [&](const auto& value) {
                        receive(to, from, value);
                    },
                    message);
            });
        }

        void broadcast(std::size_t from, const Message& message) {
            for (std::size_t to = 0; to < nodes_.size(); ++to)
                if (to != from)
                    send(from, to, message);
        }

        void send_to_validator(std::size_t from, const std::string& validator_id, const Message& message) {
            for (std::size_t to = 0; to < nodes_.size(); ++to)
                if (to != from && committee_.id(nodes_[to].validator) == validator_id)
                    send(from, to, message);
        }

        void enter_view(std::size_t node) {
            auto&      self      = nodes_[node];
            const auto doublings = std::min<std::uint64_t>(self.engine->timer_doublings(), 10);
            const auto timeout   = std::min(scenario_.maximum_timeout_ms, scenario_.timeout_ms << doublings);
            const auto timer     = ++self.timer;
            schedule(node, timeout + node * 20, [this, node, timer] {
                if (nodes_[node].timer == timer)
                    time_out(node);
            });
            schedule(node, 300, [this, node] {
                propose_block(node);
            });
        }

        void propose_block(std::size_t node) {
            auto&       self  = nodes_[node];
            const auto& state = self.engine->safety_state();
            if (committee_.leader(state.current_view) != self.validator || self.proposed_view >= state.current_view
                || state.last_voted_view >= state.current_view || scenario_.withhold.contains(self.validator)) {
                return;
            }
            auto made = propose(*self.engine, "node-" + std::to_string(node));
            if (!made.has_value()) {
                if (made.error() == ConsensusError::DataUnavailable
                    || made.error() == ConsensusError::InvalidParent)
                    request_sync(node);
                return;
            }
            self.proposed_view = state.current_view;
            const Block block { made.value().first, made.value().second };
            TEST_REQUIRE(self.engine->stage_batch(block.batch).has_value());
            vote(node, node, block);
            broadcast(node, block);
        }

        void vote(std::size_t node, std::size_t proposer, const Block& block) {
            auto&      engine   = *nodes_[node].engine;
            const auto accepted = engine.accept_proposal(block.proposal);
            if (!accepted.has_value()) {
                if (accepted.error() == ConsensusError::DataUnavailable)
                    request_sync(node, proposer);
                return;
            }
            if (!nodes_[node].faulty)
                check_vote(node, block.proposal, accepted.value());
            if (node == proposer)
                receive(node, node, accepted.value());
            else
                send_to_validator(node, block.proposal.proposer_id, accepted.value());
        }

        // The two faults that the evidence proves must never appear for a correct validator.
        void check_vote(std::size_t node, const Proposal& proposal, const Vote& vote) {
            auto& votes = honest_votes_[nodes_[node].validator];
            if (vote.view == votes.last_view) {
                TEST_REQUIRE(vote.header_hash == votes.last_hash);
                return;
            }
            TEST_REQUIRE(vote.view > votes.last_view);
            TEST_REQUIRE(proposal.parent_certificate.view >= votes.lock);
            const auto parent = nodes_[node].engine->proposal_for(proposal.parent_certificate.header_hash);
            if (parent.has_value())
                votes.lock = std::max(votes.lock, parent.value().parent_certificate.view);
            votes.last_view = vote.view;
            votes.last_hash = vote.header_hash;
        }

        void time_out(std::size_t node) {
            auto&      engine = *nodes_[node].engine;
            const auto vote   = engine.make_timeout_vote();
            TEST_REQUIRE(vote.has_value());
            const auto accepted = engine.accept_timeout_vote(vote.value());
            TEST_REQUIRE(accepted.has_value());
            broadcast(node, vote.value());
            if (accepted.value().has_value())
                apply_timeout(node, accepted.value().value(), true);
            for (const auto& [validator, view] : nodes_[node].timeout_views)
                if (view < engine.safety_state().current_view)
                    send_view_end(node, validator, view);
            enter_view(node);
        }

        void send_view_end(std::size_t node, const std::string& validator, std::uint64_t view) {
            const auto& state = nodes_[node].engine->safety_state();
            if (state.highest_certificate.value().phase != Phase::Genesis
                && state.highest_certificate.value().view >= view)
                send_to_validator(node, validator, state.highest_certificate.value());
            if (state.highest_timeout_certificate.has_value()
                && state.highest_timeout_certificate.value().view >= view)
                send_to_validator(node, validator, state.highest_timeout_certificate.value());
        }

        void learn(std::size_t node, std::size_t peer, const QuorumCertificate& certificate) {
            auto& engine = *nodes_[node].engine;
            if (certificate.phase == Phase::Genesis || certificate.height <= engine.safety_state().finalized_height
                || engine.certified(certificate.header_hash)) {
                return;
            }
            if (!engine.proposal_for(certificate.header_hash).has_value())
                request_sync(node, peer);
            else
                apply_certificate(node, certificate);
        }

        void apply_certificate(std::size_t node, const QuorumCertificate& certificate) {
            auto&      engine   = *nodes_[node].engine;
            const auto view     = engine.safety_state().current_view;
            const auto accepted = engine.accept_certificate(certificate);
            if (!accepted.has_value()) {
                TEST_REQUIRE(nodes_[node].faulty || accepted.error() == ConsensusError::InvalidParent);
                return;
            }
            record(node, accepted.value().finalized);
            record(node, engine.resume_deferred_finalization());
            if (accepted.value().deferred)
                request_sync(node);
            if (engine.safety_state().current_view != view)
                enter_view(node);
        }

        void apply_timeout(std::size_t node, const TimeoutCertificate& certificate, bool announce) {
            auto&      engine = *nodes_[node].engine;
            const auto view   = engine.safety_state().current_view;
            TEST_REQUIRE(engine.accept_timeout_certificate(certificate).has_value());
            if (announce)
                broadcast(node, certificate);
            if (engine.safety_state().current_view != view)
                enter_view(node);
        }

        void record(std::size_t node, const std::vector<FinalizedCheckpoint>& checkpoints) {
            if (nodes_[node].faulty)
                return;
            for (const auto& checkpoint : checkpoints) {
                const auto [known, _] = final_.try_emplace(checkpoint.height, checkpoint.header_hash);
                TEST_REQUIRE_MESSAGE(known->second == checkpoint.header_hash,
                                     "two blocks of one height are final");
            }
        }

        void check_proofs() {
            for (std::size_t node = 0; node < nodes_.size(); ++node) {
                if (!counted(node))
                    continue;
                for (std::uint64_t after = 0; after < height(node);) {
                    const auto proofs = nodes_[node].engine->finality_proofs_after(after, 32);
                    TEST_REQUIRE(proofs.has_value() && !proofs.value().empty());
                    for (const auto& proof : proofs.value()) {
                        const auto& header = proof.finalized_proposal.header;
                        TEST_REQUIRE_EQ(header.height, after + 1);
                        TEST_REQUIRE(final_.at(header.height) == hash_header(header));
                        TEST_REQUIRE(light_.verify_finality_proof(proof));
                        long_proofs_ += proof.descendants.size() > 2 ? 1 : 0;
                        after = header.height;
                    }
                }
            }
        }

        void request_sync(std::size_t node, std::optional<std::size_t> peer = std::nullopt) {
            auto target = peer.value_or(node);
            while (target == node)
                target = static_cast<std::size_t>(pick(0, nodes_.size() - 1));
            send(node, target, SyncRequest { height(node) });
        }

        void receive(std::size_t node, std::size_t peer, const Block& block) {
            auto& engine = *nodes_[node].engine;
            learn(node, peer, block.proposal.parent_certificate);
            if (block.proposal.timeout_certificate.has_value()
                && block.proposal.timeout_certificate.value().view >= engine.safety_state().current_view)
                apply_timeout(node, block.proposal.timeout_certificate.value(), false);
            if (!engine.observe_proposal(block.proposal).has_value()
                || !engine.stage_batch(block.batch).has_value())
                return;
            record(node, engine.resume_deferred_finalization());
            schedule(node, scenario_.check_ms, [this, node, peer, block] {
                vote(node, peer, block);
            });
        }

        void receive(std::size_t node, std::size_t, const Vote& vote) {
            auto&      engine   = *nodes_[node].engine;
            const auto accepted = engine.accept_vote(vote);
            if (!accepted.has_value())
                return;
            if (accepted.value().double_vote.has_value())
                TEST_REQUIRE(scenario_.twins.contains(committee_.index_of(vote.validator_id)));
            if (accepted.value().certificate.has_value()) {
                broadcast(node, accepted.value().certificate.value());
                apply_certificate(node, accepted.value().certificate.value());
            }
        }

        void receive(std::size_t node, std::size_t peer, const QuorumCertificate& certificate) {
            learn(node, peer, certificate);
        }

        void receive(std::size_t node, std::size_t peer, const TimeoutVote& vote) {
            auto&      engine   = *nodes_[node].engine;
            const auto accepted = engine.accept_timeout_vote(vote);
            TEST_REQUIRE(accepted.has_value());
            auto& seen = nodes_[node].timeout_views[vote.validator_id];
            seen       = std::max(seen, vote.view);
            if (vote.view < engine.safety_state().current_view)
                send_view_end(node, vote.validator_id, vote.view);
            if (accepted.value().has_value())
                apply_timeout(node, accepted.value().value(), true);
            learn(node, peer, vote.highest_certificate);
        }

        void receive(std::size_t node, std::size_t peer, const TimeoutCertificate& certificate) {
            apply_timeout(node, certificate, false);
            learn(node, peer, certificate.highest_certificate);
        }

        void receive(std::size_t node, std::size_t peer, const SyncRequest& request) {
            auto&              engine = *nodes_[node].engine;
            const auto&        state  = engine.safety_state();
            ShadowSyncResponse response;
            const auto proofs = engine.finality_proofs_after(request.finalized_height, MaximumShadowSyncProofs);
            TEST_REQUIRE(proofs.has_value());
            auto last = request.finalized_height;
            for (const auto& proof : proofs.value()) {
                const auto batch = engine.batch_for(hash_header(proof.finalized_proposal.header));
                TEST_REQUIRE(batch.has_value());
                response.proofs.push_back(proof);
                response.batches.push_back(batch.value());
                last = proof.finalized_proposal.header.height;
            }
            if (last >= state.finalized_height) {
                response.certified_tip = state.highest_certificate;
                for (auto certificate = state.highest_certificate.value();
                     certificate.phase != Phase::Genesis && certificate.height > state.finalized_height;) {
                    const auto proposal = engine.proposal_for(certificate.header_hash);
                    if (!proposal.has_value())
                        break;
                    const auto batch = engine.batch_for(certificate.header_hash);
                    if (batch.has_value())
                        response.batches.push_back(batch.value());
                    certificate = proposal.value().parent_certificate;
                    response.certified.insert(response.certified.begin(), proposal.value());
                }
            }
            send(node, peer, std::move(response));
        }

        void receive(std::size_t node, std::size_t peer, const ShadowSyncResponse& response) {
            auto&      engine = *nodes_[node].engine;
            const auto stage  = [&](const Proposal& proposal) {
                const auto hash = hash_header(proposal.header);
                for (const auto& batch : response.batches)
                    if (batch.header_hash == hash && !engine.has_batch(hash))
                        TEST_REQUIRE(engine.stage_batch(batch).has_value());
            };
            for (const auto& proof : response.proofs) {
                const auto wanted = height(node) + 1;
                if (proof.finalized_proposal.header.height < wanted)
                    continue;
                if (proof.finalized_proposal.header.height != wanted)
                    return;
                TEST_REQUIRE(engine.verify_finality_proof(proof));
                TEST_REQUIRE(engine.observe_certified_proposal(proof.finalized_proposal).has_value());
                stage(proof.finalized_proposal);
                for (const auto& descendant : proof.descendants)
                    TEST_REQUIRE(engine.observe_certified_proposal(descendant).has_value());
                for (const auto& descendant : proof.descendants)
                    if (height(node) < wanted)
                        apply_certificate(node, descendant.parent_certificate);
                if (height(node) < wanted)
                    apply_certificate(node, proof.decision_certificate);
                TEST_REQUIRE(height(node) >= wanted);
            }
            if (!response.certified_tip.has_value() || response.certified.empty()
                || response.certified.front().header.height > height(node) + 1)
                return;
            for (std::size_t index = 0; index < response.certified.size(); ++index) {
                const auto& proposal = response.certified[index];
                if (proposal.header.height <= height(node))
                    continue;
                if (!engine.observe_certified_proposal(proposal).has_value())
                    return;
                stage(proposal);
                learn(node,
                      peer,
                      index + 1 < response.certified.size() ? response.certified[index + 1].parent_certificate
                                                            : response.certified_tip.value());
            }
        }

        Scenario                             scenario_;
        std::mt19937_64                      random_;
        Committee                            committee_;
        Directory                            directory_;
        LightClientVerifier                  light_;
        std::vector<Node>                    nodes_;
        std::priority_queue<Event>           events_;
        std::map<std::size_t, HonestVotes>   honest_votes_;
        std::map<std::uint64_t, std::string> final_;
        std::uint64_t                        now_         = 0;
        std::uint64_t                        order_       = 0;
        std::uint64_t                        restarts_    = 0;
        std::uint64_t                        long_proofs_ = 0;
    };
} // namespace

// Arguments: the number of seeds for each scenario (1) and the first seed (1).
int main(int argc, char** argv) {
    const auto seeds = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1;
    const auto first = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;

    const std::vector<Scenario> scenarios {
        { .name = "seven validators", .weights = { 1, 1, 1, 1, 1, 1, 1 } },
        { .name = "weights and one pair of twins", .weights = { 5, 4, 4, 3, 2, 2 }, .twins = { 1 } },
        { .name = "two pairs of twins of seven", .weights = { 1, 1, 1, 1, 1, 1, 1 }, .twins = { 2, 5 } },
        // The check of a block is longer than the first timer, so the timer must become longer.
        { .name           = "slow blocks",
          .weights        = { 1, 1, 1, 1 },
          .trouble_ms     = 1,
          .healthy_ms     = 240'000,
          .split          = false,
          .restart        = false,
          .check_ms       = 5'000,
          .minimum_blocks = 8 },
        // Attacks of stage 9. The faulty weight is 33 of 100: the correct weight is exactly a quorum.
        { .name = "faulty weight of one third", .weights = { 33, 17, 17, 17, 16 }, .twins = { 0 } },
        { .name    = "one isolated validator",
          .weights = { 1, 1, 1, 1, 1, 1, 1 },
          .split   = false,
          .restart = false,
          .offline = { 3 } },
        { .name    = "mass failure of three of seven",
          .weights = { 1, 1, 1, 1, 1, 1, 1 },
          .split   = false,
          .offline = { 1, 2, 3 },
          .stall   = true },
        { .name     = "two censoring leaders",
          .weights  = { 1, 1, 1, 1, 1, 1, 1 },
          .split    = false,
          .restart  = false,
          .withhold = { 1, 4 } },
        { .name = "two validators enter", .weights = { 1, 1, 1, 1, 1, 1, 1 }, .split = false, .late = { 5, 6 } },
        { .name = "one validator leaves", .weights = { 1, 1, 1, 1, 1, 1, 1 }, .leave = { 6 } },
    };
    TestSupport::Runner runner;
    for (const auto& scenario : scenarios) {
        for (auto seed = first; seed < first + seeds; ++seed) {
            runner.run(scenario.name + ", seed " + std::to_string(seed), [&] {
                Simulation(scenario, seed).run();
            });
        }
    }
    return runner.result();
}
