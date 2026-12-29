#include "consensus/relay_fetches.h"
#include "consensus/relay_transport.h"
#include "open_consensus_support.h"
#include "test_support.h"

#include <cstdio>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace ExtraChain::Consensus;

namespace {
    constexpr int           Nodes      = 25;
    constexpr int           Validators = 11;
    constexpr std::uint64_t Start      = 1'000;

    enum class Kind {
        Honest,
        Old,    // Reads no offers and passes everything on whole
        Silent, // Offers all that it hears of and answers nothing
        Liar,   // Answers with a changed copy
    };

    std::string name(int index) {
        return "node-" + std::to_string(index);
    }

    // The nodes of a network with their delays, on a clock of its own
    class Mesh {
    public:
        Mesh(const ValidatorSetView& view, unsigned seed)
            : view_(view)
            , random_(seed) {
            for (int from = 0; from < Nodes; ++from) {
                for (int to = 0; to < Nodes; ++to) {
                    if (from != to) {
                        edges_[from].insert(to);
                    }
                }
            }
        }

        void kind(int node, Kind value) {
            kinds_[node] = value;
        }
        void cut(int left, int right) {
            edges_[left].erase(right);
            edges_[right].erase(left);
        }
        // The author hands its envelope to these peers only
        void publish(int author, const RelayEnvelope& envelope, const std::set<int>& peers) {
            transports_[author].accept(envelope, view_, name(author), {}, {}, Start + now_);
            got_[RelayTransport::identifier(envelope)][author] = now_;
            for (const int peer : peers) {
                if (edges_[author].contains(peer)) {
                    send_whole(author, peer, envelope);
                }
            }
        }
        void at(std::uint64_t time, std::function<void()> action) {
            events_.emplace(time, std::move(action));
        }
        void run() {
            while (!events_.empty()) {
                auto next = events_.extract(events_.begin());
                now_      = next.key();
                TEST_REQUIRE(now_ < 60'000);
                next.mapped()();
            }
        }
        void offer(int from, int to, const RelayOffer& value) {
            ++offers;
            at(now_ + delay(), [this, from, to, value] {
                receive_offer(to, from, value);
            });
        }
        // When the last honest node got it
        [[nodiscard]] std::uint64_t complete(const RelayEnvelope& envelope) {
            const auto&   got  = got_[RelayTransport::identifier(envelope)];
            std::uint64_t last = 0;
            for (int node = 0; node < Nodes; ++node) {
                const auto kind = kinds_[node];
                if (kind == Kind::Honest || kind == Kind::Old) {
                    if (!got.contains(node)) {
                        std::printf("%s never got it\n", name(node).c_str());
                        std::fflush(stdout);
                    }
                    TEST_REQUIRE(got.contains(node));
                    last = std::max(last, got.at(node));
                }
            }
            return last;
        }
        [[nodiscard]] std::size_t open_fetches(int node) {
            return fetches_[node].size();
        }

        std::size_t whole    = 0;
        std::size_t offers   = 0;
        std::size_t requests = 0;

    private:
        std::uint64_t delay() {
            return 5 + random_() % 76;
        }
        void send_whole(int from, int to, RelayEnvelope envelope) {
            ++whole;
            ++envelope.hops;
            at(now_ + delay(), [this, from, to, envelope] {
                receive_whole(to, from, envelope);
            });
        }
        void receive_whole(int node, int from, const RelayEnvelope& envelope) {
            if (kinds_[node] == Kind::Silent) {
                announce(node, { RelayTransport::identifier(envelope), envelope.origin });
                return;
            }
            std::vector<std::string> peers;
            for (const int peer : edges_[node]) {
                peers.push_back(name(peer));
            }
            const auto delivery =
                transports_[node].accept(envelope, view_, name(node), name(from), peers, Start + now_);
            if (!delivery.deliver) {
                return;
            }
            got_[delivery.id][node] = now_;
            const auto holders      = fetches_[node].finish(delivery.id);
            for (const int peer : edges_[node]) {
                if (peer == from || std::ranges::find(holders, name(peer)) != holders.end()) {
                    continue;
                }
                if (kinds_[node] == Kind::Old || kinds_[peer] == Kind::Old) {
                    send_whole(node, peer, envelope);
                } else {
                    offer(node, peer, { delivery.id, envelope.origin });
                }
            }
        }
        void announce(int node, const RelayOffer& value) {
            if (announced_[node].insert(value.id).second) {
                for (const int peer : edges_[node]) {
                    offer(node, peer, value);
                }
            }
        }
        void receive_offer(int node, int from, const RelayOffer& value) {
            if (kinds_[node] == Kind::Old) {
                return;
            }
            if (kinds_[node] == Kind::Silent) {
                announce(node, value);
                return;
            }
            if (transports_[node].seen(value.id, Start + now_)) {
                return;
            }
            const auto* author = view_.find(value.origin);
            bool        direct = false;
            for (const int peer : edges_[node]) {
                direct |= author != nullptr && peer != from && author->node_identifier == name(peer);
            }
            fetches_[node].offer(value.id, name(from), from < Validators, direct, now_);
            ask(node);
        }
        void ask(int node) {
            for (const auto& [peer, ids] : fetches_[node].due(now_, [](const std::string&) {
                     return true;
                 })) {
                const int to = std::stoi(peer.substr(5));
                ++requests;
                at(now_ + delay(), [this, node, to, ids] {
                    receive_request(to, node, ids);
                });
            }
            if (const auto next = fetches_[node].next_due(); next.has_value()) {
                at(std::max(next.value(), now_), [this, node] {
                    ask(node);
                });
            }
        }
        void receive_request(int node, int from, const std::vector<std::string>& ids) {
            for (const auto& id : ids) {
                if (kinds_[node] == Kind::Silent) {
                    continue;
                }
                if (const auto* held = transports_[node].serve(id, name(from)); held != nullptr) {
                    auto envelope = *held;
                    if (kinds_[node] == Kind::Liar) {
                        envelope.payload.back() ^= 1;
                    }
                    send_whole(node, from, envelope);
                }
            }
        }

        const ValidatorSetView&                             view_;
        std::mt19937                                        random_;
        std::uint64_t                                       now_ = 0;
        std::multimap<std::uint64_t, std::function<void()>> events_;
        std::map<int, std::set<int>>                        edges_;
        std::map<int, Kind>                                 kinds_;
        std::map<int, RelayTransport>                       transports_;
        std::map<int, RelayFetches>                         fetches_;
        std::map<int, std::set<std::string>>                announced_;
        std::map<std::string, std::map<int, std::uint64_t>> got_;
    };
} // namespace

// Each node passed a block on whole to all its peers. Now its author sends it whole and the others pass on its
// identifier: every honest node must still get every block, whoever else is in the network
int main() {
    Actor<KeyPrivate> network;
    network.create(ActorType::Service);
    std::vector<OpenConsensus::Participant> participants;
    for (int index = 0; index < Validators; ++index) {
        participants.push_back(OpenConsensus::random_participant(network.id(), name(index)));
    }
    auto set = OpenConsensus::make_set(network.id(), 1, participants);
    // The seats of the test network: a build with rotation takes no others
    set.expected_seats = 7'500;
    set.quorum_seats   = 5'049;
    const auto view    = ValidatorSetView::create(std::move(set));
    TEST_REQUIRE(view.has_value());
    const auto block = [&](int author, char fill, MessageType type = MessageType::ConsensusProposal) {
        const auto envelope = RelayTransport::create(view.value(),
                                                     participants[author].identity(),
                                                     type,
                                                     MessageStatus::NoStatus,
                                                     std::string(20'000, fill),
                                                     {},
                                                     {},
                                                     Start);
        TEST_REQUIRE(envelope.has_value());
        return envelope.value();
    };
    std::set<int> everyone;
    for (int index = 0; index < Nodes; ++index) {
        everyone.insert(index);
    }

    TEST_REQUIRE(RelayTransport::offered(block(0, 'a')));
    TEST_REQUIRE(RelayTransport::offered(block(0, 'a', MessageType::ConsensusCertificate)));
    TEST_REQUIRE(!RelayTransport::offered(block(0, 'a', MessageType::ConsensusTimeoutCertificate)));

    for (unsigned seed = 1; seed <= 40; ++seed) {
        const int author = static_cast<int>(seed) % Validators;
        {
            // All are connected: one whole copy for each node, and no request while the author sends in time
            Mesh       mesh(view.value(), seed);
            const auto value = block(author, 'a');
            mesh.publish(author, value, everyone);
            mesh.run();
            TEST_REQUIRE(mesh.complete(value) <= 80);
            TEST_REQUIRE_EQ(mesh.whole, std::size_t(Nodes - 1));
            TEST_REQUIRE_EQ(mesh.requests, std::size_t(0));
        }
        {
            // A third of the links is missing
            Mesh         mesh(view.value(), seed);
            std::mt19937 random(seed);
            for (int left = 0; left < Nodes; ++left) {
                for (int right = left + 1; right < Nodes; ++right) {
                    if (random() % 3 == 0 && right != left + 1) {
                        mesh.cut(left, right);
                    }
                }
            }
            const auto value = block(author, 'a');
            mesh.publish(author, value, everyone);
            mesh.run();
            TEST_REQUIRE(mesh.complete(value) <= 600);
            TEST_REQUIRE(mesh.whole < 2 * Nodes);
        }
        {
            // Two differing blocks of one view, each to half of the network: every node has to see both
            Mesh          mesh(view.value(), seed);
            const auto    first = block(author, 'a'), second = block(author, 'b');
            std::set<int> left, right;
            for (int index = 0; index < Nodes; ++index) {
                (index % 2 == 0 ? left : right).insert(index);
            }
            mesh.publish(author, first, left);
            mesh.publish(author, second, right);
            mesh.run();
            TEST_REQUIRE(mesh.complete(first) <= 800 && mesh.complete(second) <= 800);
        }
        {
            // The author shows its block to one node only
            Mesh       mesh(view.value(), seed);
            const auto value = block(author, 'a');
            mesh.publish(author, value, { (author + 1) % Nodes });
            mesh.run();
            TEST_REQUIRE(mesh.complete(value) <= 800);
        }
        {
            // Two validators and all nodes without a vote but two offer everything first and answer nothing, the
            // author gives its block to one honest validator only
            Mesh mesh(view.value(), seed);
            for (int index = Validators; index < Nodes - 2; ++index) {
                mesh.kind(index, Kind::Silent);
            }
            mesh.kind((author + 1) % Validators, Kind::Silent);
            mesh.kind((author + 2) % Validators, Kind::Silent);
            const auto    value = block(author, 'a');
            std::set<int> peers { (author + 3) % Validators };
            for (int index = Validators; index < Nodes - 2; ++index) {
                peers.insert(index);
            }
            mesh.publish(author, value, peers);
            mesh.run();
            TEST_REQUIRE(mesh.complete(value) <= 1'900);
        }
        {
            // Changed copies: the envelope is taken from the next peer
            Mesh mesh(view.value(), seed);
            mesh.kind((author + 1) % Validators, Kind::Liar);
            mesh.kind((author + 2) % Validators, Kind::Liar);
            mesh.kind(Nodes - 1, Kind::Liar);
            const auto value = block(author, 'a');
            mesh.publish(author,
                         value,
                         { (author + 1) % Validators,
                           (author + 2) % Validators,
                           (author + 3) % Validators,
                           Nodes - 1 });
            mesh.run();
            TEST_REQUIRE(mesh.complete(value) <= 1'900);
        }
        {
            // Half of the nodes do not know the offers yet
            Mesh mesh(view.value(), seed);
            for (int index = 0; index < Nodes; index += 2) {
                mesh.kind(index, Kind::Old);
            }
            const auto value = block(author, 'a');
            mesh.publish(author, value, { (author + 1) % Nodes });
            mesh.run();
            TEST_REQUIRE(mesh.complete(value) <= 800);
        }
        {
            // Offers of envelopes that do not exist take no place from the real ones
            Mesh mesh(view.value(), seed);
            for (int number = 0; number < 4'000; ++number) {
                mesh.offer(Nodes - 1 - number % 8,
                           0,
                           { Utils::calculate_hash(std::to_string(number), Utils::HashAlgorithm::Blake3), {} });
            }
            const int  other = author == 0 ? 1 : author;
            const auto value = block(other, 'a');
            mesh.at(85, [&] {
                TEST_REQUIRE(mesh.open_fetches(0) <= RelayFetches::MaximumForeignFetches);
                mesh.publish(other, value, { other + 1 });
            });
            mesh.run();
            TEST_REQUIRE(mesh.complete(value) <= 1'000);
            TEST_REQUIRE_EQ(mesh.open_fetches(0), std::size_t(0));
        }
    }

    // An author that floods displaces only its own envelopes, and a peer gets an envelope once
    RelayTransport holder;
    const auto     kept = block(1, 'k');
    TEST_REQUIRE(holder.accept(kept, view.value(), "holder", "node-1", {}, Start).deliver);
    std::vector<RelayEnvelope> flood;
    for (char fill = 'A'; fill < 'A' + 12; ++fill) {
        flood.push_back(block(2, fill));
        TEST_REQUIRE(holder.accept(flood.back(), view.value(), "holder", "node-2", {}, Start).deliver);
    }
    TEST_REQUIRE(holder.serve(RelayTransport::identifier(flood.front()), "node-3") == nullptr);
    TEST_REQUIRE(holder.serve(RelayTransport::identifier(flood.back()), "node-3") != nullptr);
    TEST_REQUIRE(holder.serve(RelayTransport::identifier(kept), "node-3") != nullptr);
    TEST_REQUIRE(holder.serve(RelayTransport::identifier(kept), "node-3") == nullptr);
    TEST_REQUIRE(holder.serve(RelayTransport::identifier(kept), "node-4") != nullptr);
    std::printf("RELAY FETCHES: pass\n");
    return 0;
}
