#include "consensus/consensus_service.h"

#include "core/extrachain_node.h"
#include "network/network_service.h"
#include "network/responder.h"
#include "utils/serialization.h"

// A storage proof takes some 50 KB, and every validator relayed it under its own envelope to every peer: a node
// got each proof about ten times, and that was over half of its traffic. A large intent goes by its hash instead,
// and a peer that lacks it asks one of those that have it.
namespace ExtraChain::Consensus {
    namespace {
        // A smaller one goes whole: a transfer must not wait for one more round trip
        constexpr std::size_t DirectIntentBytes    = 4096;
        constexpr std::size_t MaximumOfferedHashes = 64;
        constexpr std::size_t MaximumFetches       = 4096;
        constexpr auto        MaximumPeerFetches   = std::ptrdiff_t { 256 };
        constexpr std::size_t MaximumOtherSources  = 8;
        constexpr auto        FetchTimeout         = std::chrono::milliseconds(1500);
        constexpr auto        FetchTick            = std::chrono::milliseconds(500);

        bool valid_hashes(const std::vector<std::string>& hashes) {
            return !hashes.empty() && hashes.size() <= MaximumOfferedHashes
                   && std::ranges::all_of(hashes, [](const std::string& hash) {
                          return hash.size() == 64 && std::ranges::all_of(hash, [](char value) {
                                     return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
                                 });
                      });
        }
    } // namespace

    void ConsensusService::share_intent(const IntentEnvelope& envelope, std::string_view source) {
        auto payload = MessagePack::serialize(envelope);
        if (payload.size() <= DirectIntentBytes) {
            if (!send_relay(MessageType::ConsensusIntent, MessageStatus::NoStatus, std::move(payload))) {
                node_.network()->send_message(envelope,
                                              MessageType::ConsensusIntent,
                                              SendMode::Broadcast,
                                              MessageStatus::NoStatus);
            }
            return;
        }
        Responder  offered(nullptr);
        Responder  whole(nullptr);
        const auto offers = node_.network()->active_full_peers_with_capability(SHADOW_INTENT_OFFER_CAPABILITY);
        for (const auto& peer : node_.network()->active_full_peers_with_capability(SHADOW_CONSENSUS_CAPABILITY)) {
            if (peer != source) {
                (std::ranges::binary_search(offers, peer) ? offered : whole).add_identifier(peer);
            }
        }
        if (!offered.identifiers().empty()) {
            node_.network()->send_message(std::vector<std::string> { hash_intent(envelope.intent) },
                                          MessageType::ConsensusIntentOffer,
                                          SendMode::Focused,
                                          MessageStatus::NoStatus,
                                          offered);
        }
        if (!whole.identifiers().empty()) {
            node_.network()->send_message(envelope,
                                          MessageType::ConsensusIntent,
                                          SendMode::Focused,
                                          MessageStatus::NoStatus,
                                          whole);
        }
    }

    bool ConsensusService::holds_intent(const std::string& hash) const {
        if (intent_pool_.find(hash) != nullptr) {
            return true;
        }
        const auto refused = refused_admissions_.find(hash);
        if (refused != refused_admissions_.end()
            && std::chrono::steady_clock::now() - refused->second.second < RefusedAdmissionTime) {
            return true;
        }
        const auto receipt = intent_store_ ? intent_store_->receipt(hash)
                                           : std::expected<std::optional<IntentReceipt>, ConsensusError> {};
        return receipt.has_value() && receipt.value().has_value()
               && (receipt.value().value().status == IntentStatus::Finalized
                   || receipt.value().value().status == IntentStatus::Rejected);
    }

    void ConsensusService::receive_intent_offer(const std::vector<std::string>& hashes, std::string_view peer) {
        std::lock_guard lock(mutex_);
        if (!consensus_ || !intent_fetch_task_ || !valid_hashes(hashes)) {
            return;
        }
        const auto               now     = std::chrono::steady_clock::now();
        auto                     fetches = std::ranges::count(intent_fetches_, peer, [](const auto& entry) {
            return std::string_view(entry.second.peer);
        });
        std::vector<std::string> wanted;
        for (const auto& hash : hashes) {
            if (const auto fetch = intent_fetches_.find(hash); fetch != intent_fetches_.end()) {
                auto& others = fetch->second.others;
                if (fetch->second.peer != peer && others.size() < MaximumOtherSources
                    && std::ranges::find(others, peer) == others.end()) {
                    others.emplace_back(peer);
                }
                continue;
            }
            if (intent_fetches_.size() >= MaximumFetches || fetches >= MaximumPeerFetches || holds_intent(hash)) {
                continue;
            }
            ++fetches;
            intent_fetches_.emplace(hash, IntentFetch { std::string(peer), now, {} });
            wanted.push_back(hash);
        }
        request_intents(wanted, std::string(peer));
    }

    void ConsensusService::request_intents(const std::vector<std::string>& hashes, const std::string& peer) {
        if (hashes.empty()) {
            return;
        }
        Responder responder(nullptr);
        responder.add_identifier(peer);
        node_.network()->send_message(hashes,
                                      MessageType::ConsensusIntentRequest,
                                      SendMode::Focused,
                                      MessageStatus::Request,
                                      responder);
        intent_fetch_task_->schedule_earlier(FetchTick);
    }

    // A peer that left or stays silent must not cost the intent: another one that offered it is asked
    void ConsensusService::retry_intent_fetches() {
        std::lock_guard lock(mutex_);
        if (!intent_fetch_task_) {
            return;
        }
        const auto now       = std::chrono::steady_clock::now();
        const auto connected = node_.network()->active_connection_identifiers();
        std::map<std::string, std::vector<std::string>> again;
        for (auto fetch = intent_fetches_.begin(); fetch != intent_fetches_.end();) {
            auto&      current = fetch->second;
            const bool gone    = std::ranges::find(connected, current.peer) == connected.end();
            if (!gone && now - current.sent < FetchTimeout) {
                ++fetch;
                continue;
            }
            std::erase_if(current.others, [&](const std::string& other) {
                return std::ranges::find(connected, other) == connected.end();
            });
            // With nobody left the next offer starts over
            if (current.others.empty()) {
                fetch = intent_fetches_.erase(fetch);
                continue;
            }
            current.peer = std::move(current.others.front());
            current.others.erase(current.others.begin());
            current.sent = now;
            auto& hashes = again[current.peer];
            hashes.push_back(fetch->first);
            if (hashes.size() == MaximumOfferedHashes) {
                request_intents(std::exchange(hashes, {}), current.peer);
            }
            ++fetch;
        }
        for (const auto& [peer, hashes] : again) {
            request_intents(hashes, peer);
        }
        if (!intent_fetches_.empty()) {
            intent_fetch_task_->schedule_earlier(FetchTick);
        }
    }

    void ConsensusService::receive_intent_request(const std::vector<std::string>& hashes, std::string_view peer) {
        std::lock_guard lock(mutex_);
        if (!valid_hashes(hashes)) {
            return;
        }
        Responder responder(nullptr);
        responder.add_identifier(std::string(peer));
        for (const auto& hash : hashes) {
            const auto* held = intent_pool_.find(hash);
            if (held == nullptr) {
                continue;
            }
            if (!may_ask(peer, 1)) {
                return;
            }
            node_.network()->send_message(*held,
                                          MessageType::ConsensusIntent,
                                          SendMode::Focused,
                                          MessageStatus::NoStatus,
                                          responder);
        }
    }
} // namespace ExtraChain::Consensus
