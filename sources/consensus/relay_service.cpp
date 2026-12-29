#include "consensus/consensus_service.h"

#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "network/responder.h"
#include "utils/exc_utils.h"

namespace ExtraChain::Consensus {
    std::optional<std::string> ConsensusService::authenticated_sender(std::string_view identifier) const {
        if (relay_context_.has_value() && relay_context_.value().node_identifier == identifier) {
            return relay_context_.value().validator_id;
        }
        return authenticator_ ? authenticator_->authenticated_validator(identifier) : std::nullopt;
    }

    namespace {
        // Relay traffic dominates the node's bandwidth; name what the large envelopes carry.
        void log_large_relay(std::string_view action, const RelayEnvelope& envelope, std::size_t peers) {
            if (envelope.payload.size() < 64 * 1024)
                return;
            eTemp("[Shadow] {} relay {} {} bytes from {} hops {} to {} peers",
                  action,
                  envelope.type,
                  envelope.payload.size(),
                  envelope.origin.substr(0, 8),
                  envelope.hops,
                  peers);
        }

        // Intents are bulk: a storage proof is 180 KB, and the high lane they shared stalled
        // round-0 proposals and pack sync behind them. Votes, proposals, certificates and
        // batches keep the high lane.
        std::optional<NetworkService::PriorityScope> relay_priority(const RelayEnvelope& envelope) {
            if (envelope.type != MessageType::ConsensusIntent)
                return std::nullopt;
            return std::optional<NetworkService::PriorityScope>(std::in_place, SocketService::Priority::Normal);
        }

        constexpr std::size_t MaximumRequestedRelays = 64;

        // A clock that is set back must not hold a request up
        std::uint64_t steady_ms() {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::steady_clock::now().time_since_epoch())
                                                  .count());
        }

        bool is_hash(std::string_view value) {
            return value.size() == 64 && std::ranges::all_of(value, [](char digit) {
                       return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
                   });
        }
    } // namespace

    bool ConsensusService::send_relay(MessageType   type,
                                      MessageStatus status,
                                      std::string   payload,
                                      std::string   destination) {
        std::lock_guard lock(mutex_);
        switch (type) {
        case MessageType::ConsensusIntent:
        case MessageType::ConsensusProposal:
        case MessageType::ConsensusVote:
        case MessageType::ConsensusCertificate:
        case MessageType::ConsensusTimeoutVote:
        case MessageType::ConsensusTimeoutCertificate:
        case MessageType::ConsensusBatchRequest:
        case MessageType::ConsensusBatchData:
        case MessageType::ConsensusSyncRequest:
        case MessageType::ConsensusSyncResponse:
        case MessageType::ConsensusRecovery:
            break;
        default:
            return false;
        }
        if (!consensus_ || !consensus_->engine().identity().has_value()) {
            return false;
        }
        if (!destination.empty()) {
            const auto& validators = consensus_->engine().validators().active();
            if (std::ranges::none_of(validators, [&](const auto& validator) {
                    return validator.node_identifier == destination;
                })) {
                return false;
            }
        }
        const auto now      = static_cast<std::uint64_t>(Utils::current_date_ms());
        auto       envelope = RelayTransport::create(consensus_->engine().validators(),
                                               consensus_->engine().identity().value(),
                                               type,
                                               status,
                                               std::move(payload),
                                               std::move(destination),
                                               status == MessageStatus::Response && relay_context_.has_value()
                                                         ? relay_context_.value().request_id
                                                         : std::string {},
                                               now);
        if (!envelope.has_value()) {
            eWarning("[Shadow] Cannot create relay message: {}", std::to_underlying(envelope.error()));
            return true;
        }
        const auto connected = node_.network()->active_full_peers_with_capability(SHADOW_RELAY_CAPABILITY);
        const std::vector<std::string> peers(connected.begin(), connected.end());
        const auto                     delivery =
            relay_transport_
                .accept(envelope.value(),
                        consensus_->engine().validators(),
                        node_.node_identifier(),
                        {},
                        peers,
                        now,
                        authenticator_
                            && authenticator_->authenticated_validator(envelope.value().destination).has_value());
        if (!delivery.peers.empty()) {
            log_large_relay("Send", envelope.value(), delivery.peers.size());
            const auto lane = relay_priority(envelope.value());
            Responder  responder(node_.network());
            for (const auto& peer : delivery.peers) {
                responder.add_identifier(peer);
            }
            node_.network()->send_message(envelope.value(),
                                          MessageType::ConsensusRelay,
                                          SendMode::Focused,
                                          MessageStatus::NoStatus,
                                          responder);
        }
        return true;
    }

    bool ConsensusService::should_drop_duplicate_relay(std::string_view serialized) const {
        if (serialized.size() > RelayTransport::MaximumDuplicateBytes) {
            return false;
        }
        std::lock_guard lock(mutex_);
        return consensus_
               && relay_transport_.should_drop_duplicate(serialized,
                                                         static_cast<std::uint64_t>(Utils::current_date_ms()));
    }

    void ConsensusService::receive_relay(const RelayEnvelope& envelope, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_) {
            return;
        }
        const auto now       = static_cast<std::uint64_t>(Utils::current_date_ms());
        const auto connected = node_.network()->active_full_peers_with_capability(SHADOW_RELAY_CAPABILITY);
        const std::vector<std::string> peers(connected.begin(), connected.end());
        const auto                     delivery =
            relay_transport_
                .accept(envelope,
                        consensus_->engine().validators(),
                        node_.node_identifier(),
                        peer_identifier,
                        peers,
                        now,
                        authenticator_
                            && authenticator_->authenticated_validator(envelope.destination).has_value());
        forward_relay(envelope, delivery);
        if (!delivery.deliver) {
            return;
        }
        const auto* author = consensus_->engine().validators().find(envelope.origin);
        if (author == nullptr) {
            return;
        }
        struct RestoreContext {
            std::optional<RelayContext>& current;
            std::optional<RelayContext>  previous;
            ~RestoreContext() {
                current = std::move(previous);
            }
        } restore { relay_context_, relay_context_ };
        const std::string author_identifier = author->node_identifier;
        relay_context_ = RelayContext { envelope.origin, author_identifier, envelope.request_id };
        Responder responder(node_.network());
        responder.add_identifier(std::string(peer_identifier));
        dispatch_message(envelope.type, envelope.status, envelope.payload, responder, author_identifier);
    }

    // Every node passed each block on whole to all its peers: a node got a proposal once from its proposer and
    // then again from each other peer, and those copies were three quarters of its traffic
    void ConsensusService::forward_relay(const RelayEnvelope& envelope, const RelayDelivery& delivery) {
        if (delivery.id.empty() || !RelayTransport::offered(envelope)) {
            send_envelope(envelope, delivery.peers);
            return;
        }
        const auto holders = relay_fetches_.finish(delivery.id);
        const auto offers  = node_.network()->active_full_peers_with_capability(SHADOW_RELAY_OFFER_CAPABILITY);
        std::vector<std::string> whole;
        Responder                offered(nullptr);
        for (const auto& peer : delivery.peers) {
            if (std::ranges::find(holders, peer) != holders.end()) {
                continue;
            }
            if (std::ranges::binary_search(offers, peer)) {
                offered.add_identifier(peer);
            } else {
                whole.push_back(peer);
            }
        }
        if (!offered.identifiers().empty()) {
            node_.network()->send_message(RelayOffer { delivery.id, envelope.origin },
                                          MessageType::ConsensusRelayOffer,
                                          SendMode::Focused,
                                          MessageStatus::NoStatus,
                                          offered);
        }
        send_envelope(envelope, whole);
    }

    void ConsensusService::send_envelope(const RelayEnvelope& envelope, const std::vector<std::string>& peers) {
        if (peers.empty()) {
            return;
        }
        log_large_relay("Forward", envelope, peers.size());
        const auto lane      = relay_priority(envelope);
        auto       forwarded = envelope;
        ++forwarded.hops;
        Responder responder(node_.network());
        for (const auto& peer : peers) {
            responder.add_identifier(peer);
        }
        node_.network()->send_message(forwarded,
                                      MessageType::ConsensusRelay,
                                      SendMode::Focused,
                                      MessageStatus::NoStatus,
                                      responder);
    }

    void ConsensusService::receive_relay_offer(const RelayOffer& offer, std::string_view peer_identifier) {
        std::lock_guard lock(mutex_);
        const auto      now = static_cast<std::uint64_t>(Utils::current_date_ms());
        if (!consensus_ || !relay_fetch_task_ || !is_hash(offer.id) || offer.origin.size() > 128
            || relay_transport_.seen(offer.id, now)) {
            return;
        }
        const auto* author = consensus_->engine().validators().find(offer.origin);
        const bool  direct = author != nullptr && author->node_identifier != peer_identifier
                            && authenticated_sender(author->node_identifier) == offer.origin;
        relay_fetches_.offer(offer.id,
                             peer_identifier,
                             authenticated_sender(peer_identifier).has_value(),
                             direct,
                             steady_ms());
        request_offered_relays();
    }

    void ConsensusService::request_offered_relays() {
        if (!relay_fetch_task_) {
            return;
        }
        const auto now       = steady_ms();
        const auto connected = node_.network()->active_connection_identifiers();
        const auto requests  = relay_fetches_.due(now, [&](const std::string& peer) {
            return std::ranges::find(connected, peer) != connected.end();
        });
        for (const auto& [peer, ids] : requests) {
            Responder responder(nullptr);
            responder.add_identifier(peer);
            for (std::size_t first = 0; first < ids.size(); first += MaximumRequestedRelays) {
                const auto last = std::min(ids.size(), first + MaximumRequestedRelays);
                node_.network()->send_message(std::vector<std::string>(ids.begin() + first, ids.begin() + last),
                                              MessageType::ConsensusRelayRequest,
                                              SendMode::Focused,
                                              MessageStatus::Request,
                                              responder);
            }
        }
        if (const auto next = relay_fetches_.next_due(); next.has_value()) {
            relay_fetch_task_->schedule_earlier(
                std::chrono::milliseconds(next.value() > now ? next.value() - now : 0));
        }
    }

    void ConsensusService::receive_relay_request(const std::vector<std::string>& ids,
                                                 std::string_view                peer_identifier) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || ids.size() > MaximumRequestedRelays) {
            return;
        }
        for (const auto& id : ids) {
            if (!is_hash(id) || !may_ask(peer_identifier, 1)) {
                return;
            }
            if (const auto* envelope = relay_transport_.serve(id, peer_identifier); envelope != nullptr) {
                send_envelope(*envelope, { std::string(peer_identifier) });
            }
        }
    }
} // namespace ExtraChain::Consensus
