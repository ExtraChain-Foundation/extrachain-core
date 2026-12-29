#include "chain/actor_index.h"
#include "chain/chain_index.h"
#include "chain/dag.h"
#include "chain/transaction_cache.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "network/responder.h"
#include "test_support.h"
#include "utils/exc_utils.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {
    WalletHistoryRow row(std::uint64_t      section,
                         const ActorId     &sender,
                         const ActorId     &receiver,
                         std::uint64_t      timestamp,
                         const std::string &amount = "1.5") {
        return WalletHistoryRow { .section   = std::to_string(section),
                                  .sender    = sender,
                                  .receiver  = receiver,
                                  .token     = TokenId(ChainConst::ROCC_TOKEN_ID),
                                  .type      = static_cast<int>(TransactionType::Regular),
                                  .timestamp = timestamp,
                                  .amount    = amount,
                                  .hash      = Utils::generate_random_hex(64) };
    }

    ActorId random_actor() {
        Actor<KeyPrivate> actor;
        actor.create(ActorType::User);
        return actor.id();
    }

    void check_store(const std::filesystem::path &directory) {
        const auto   token = TokenId(ChainConst::ROCC_TOKEN_ID);
        const auto   mine = random_actor(), other = random_actor(), third = random_actor();
        TransferFeed feed(directory / "feed" / "Transfers.db");
        TEST_REQUIRE(feed.next() == 0 && feed.total() == TransferTotal {});

        TransferFeedPage page { .next = 100, .more = true };
        for (std::uint64_t index = 0; index < 60; ++index) {
            // Two rows of a moment, the 50th and the 51st among them
            page.rows.push_back(row(index, other, index % 2 == 0 ? mine : third, 1000 + index / 4));
        }
        TEST_REQUIRE(feed.apply(page) && feed.next() == 100 && feed.total().count == 60);
        // The same page again, a page from the future, a row outside of its page, one that is no transaction:
        // nothing
        TEST_REQUIRE(!feed.apply(page));
        TEST_REQUIRE(!feed.apply({ .from = 101, .next = 102 }));
        TEST_REQUIRE(!feed.apply({ .from = 100, .next = 101, .rows = { row(101, mine, other, 1) } }));
        TEST_REQUIRE(!feed.apply({ .from = 100, .next = 101, .rows = { row(99, mine, other, 1) } }));
        TEST_REQUIRE(!feed.apply({ .from = 100, .next = 101, .rows = { row(100, mine, other, 1, "1e9") } }));
        const auto twice = row(100, mine, other, 1);
        TEST_REQUIRE(!feed.apply({ .from = 100, .next = 101, .rows = { twice, twice } }));
        TEST_REQUIRE(!feed.apply({ .from = 100, .next = 100, .more = true }));
        TEST_REQUIRE(feed.next() == 100 && feed.total().count == 60);
        TEST_REQUIRE(feed.apply({ .from = 100, .next = 100 }));
        TEST_REQUIRE(feed.apply({ .from = 100, .next = 200, .rows = { row(150, mine, mine, 5000) } }));

        // A wallet's pages: newest first, a whole moment on one page, and all its rows once
        std::set<std::string> seen;
        std::uint64_t         before = 0;
        for (;;) {
            const auto found = feed.rows(mine, token, before, 0, 7);
            if (found.empty()) {
                break;
            }
            for (const auto &one : found) {
                TEST_REQUIRE((one.sender == mine || one.receiver == mine) && seen.insert(one.hash).second);
                TEST_REQUIRE(before == 0 || one.timestamp < before);
            }
            before = found.back().timestamp;
        }
        TEST_REQUIRE_EQ(seen.size(), std::size_t(31));
        TEST_REQUIRE_EQ(feed.rows(mine, token, 0, 4999, 50).size(), std::size_t(1));
        TEST_REQUIRE(feed.rows(mine, other, 0, 0, 50).empty()
                     && feed.rows(random_actor(), token, 0, 0, 50).empty());

        // It is there after a restart
        const auto total = feed.total();
        {
            TransferFeed again(directory / "feed" / "Transfers.db");
            TEST_REQUIRE(again.next() == 200 && again.total() == total);
        }
        TEST_REQUIRE(feed.whole() && feed.skip_to(5000) && feed.next() == 5000 && !feed.whole());
        TEST_REQUIRE(feed.total() == total && feed.rows(mine, token, 0, 4999, 50).size() == 1);
        TEST_REQUIRE(feed.apply({ .from = 5000, .next = 5001, .rows = { row(5000, mine, other, 6000) } }));
        {
            TransferFeed skipped(directory / "feed" / "Transfers.db");
            TEST_REQUIRE(skipped.next() == 5001 && !skipped.whole());
        }
        feed.clear();
        TEST_REQUIRE(feed.next() == 0 && feed.total() == TransferTotal {} && feed.whole());
        TEST_REQUIRE(feed.apply({ .next = 1 }));
    }

    struct Outbox final : public ResponseSender {
        std::mutex                    mutex;
        std::condition_variable       arrived;
        std::vector<TransferFeedPage> pages;

        std::string send_response(const std::string &data,
                                  MessageType        type,
                                  SendMode,
                                  MessageStatus status,
                                  const Responder &) override {
            std::lock_guard lock(mutex);
            if (type == MessageType::DagTransfers && status == MessageStatus::Response) {
                pages.push_back(MessagePack::deserialize<TransferFeedPage>(data).value());
            }
            arrived.notify_all();
            return "sent";
        }
    };

    // A full node that the client is connected to: what it is asked goes to the test
    class PeerSocket final : public SocketService {
    public:
        PeerSocket(PeerContext &context, std::string identifier)
            : SocketService(context) {
            identifier_ = std::move(identifier);
            peer_meta_.capabilities.insert(std::string(TRANSFER_FEED_CAPABILITY));
            activated_.store(true);
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "transfer-feed-test";
        }
        Network::Protocol protocol() const override {
            return Network::Protocol::WebSocket;
        }
        std::uint16_t port() const override {
            return 0;
        }
        std::uint16_t server_port() const override {
            return 0;
        }
        void flush() override {
        }
        void send_message(std::span<const std::uint8_t> data, Priority) override {
            std::lock_guard lock(mutex_);
            sent_.emplace_back(data.begin(), data.end());
        }
        std::vector<std::string> take() {
            std::lock_guard lock(mutex_);
            return std::exchange(sent_, {});
        }

    private:
        std::mutex               mutex_;
        std::vector<std::string> sent_;
    };

    std::string raw(const std::string &hex) {
        std::string bytes;
        for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
            bytes.push_back(static_cast<char>(std::stoi(hex.substr(index, 2), nullptr, 16)));
        }
        return bytes;
    }
} // namespace

// A light client named its wallet to a node whenever its list of transactions opened. Now it takes the transfers
// of the whole network after a section and finds its own ones itself
int main() {
    const auto original = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("exc-transfers-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory / "node");
    std::filesystem::create_directories(directory / "client");
    check_store(directory);

    Actor<KeyPrivate> payer, wallet, stranger;
    payer.create(ActorType::User);
    wallet.create(ActorType::User);
    stranger.create(ActorType::User);
    const TokenId token(ChainConst::ROCC_TOKEN_ID);

    // The node: two hundred and fifty transfers, among them rewards and storage proofs
    std::vector<TransferFeedPage> pages;
    std::filesystem::current_path(directory / "node");
    {
        auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
        node->process();
        node->account_controller()->create_profile("transfers", ActorType::User, payer);
        auto &dag = *node->dag();
        dag.set_mode(DagMode::Full);
        dag.start();
        auto      *index = dag.chain_index();
        const auto made  = [&](TransactionType type, const ActorId &receiver, std::uint64_t section) {
            Transaction transaction;
            transaction.set_type(type);
            transaction.set_token(token);
            transaction.set_section(SectionId(section));
            transaction.set_sender(payer.id());
            transaction.set_receiver(receiver);
            transaction.set_amount(BigNumberFloat(1));
            transaction.set_timestamp(1'000'000 + section);
            TEST_REQUIRE(transaction.sign(payer));
            return transaction;
        };
        const auto store = [&](std::uint64_t id) {
            Section section { .id = SectionId(id) };
            section.transactions.insert(made(TransactionType::Reward, wallet.id(), id));
            section.transactions.insert(made(TransactionType::StorageProof, wallet.id(), id));
            section.transactions.insert(
                made(TransactionType::Regular, id % 10 == 0 ? wallet.id() : stranger.id(), id));
            TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, section));
            index->on_section_written(section);
        };
        for (std::uint64_t id = 1; id <= 250; ++id) {
            store(id);
        }
        index->flush();
        dag.set_current_section(SectionId(250));
        index->rebuild_from_disk();
        TEST_REQUIRE(index->derived_index_ready());

        Outbox     outbox;
        const auto ask = [&](std::uint64_t from, bool check) {
            Responder client(&outbox);
            client.add_identifier("light-client");
            dag.transaction_cache().network_transfers_request({ .from = from, .check = check }, client);
            std::unique_lock lock(outbox.mutex);
            TEST_REQUIRE(outbox.arrived.wait_for(lock, 10s, [&] {
                return !outbox.pages.empty();
            }));
            auto page = outbox.pages.front();
            outbox.pages.clear();
            return page;
        };
        const auto first = ask(0, true);
        TEST_REQUIRE(first.more && !first.checked && first.rows.size() == TransactionCache::TransferPageRows);
        TEST_REQUIRE_EQ(first.next, std::uint64_t(TransactionCache::TransferPageRows + 1));
        const auto last = ask(first.next, true);
        TEST_REQUIRE(!last.more && last.checked && last.rows.size() == 50 && last.next == 251
                     && last.count == 250);
        for (const auto &one : first.rows) {
            TEST_REQUIRE(one.type == static_cast<int>(TransactionType::Regular) && TransferFeed::valid(one));
        }
        TEST_REQUIRE(!ask(first.next, false).checked);
        const auto nothing = ask(last.next, true);
        TEST_REQUIRE(nothing.next == 251 && nothing.rows.empty() && !nothing.more);
        TEST_REQUIRE_EQ(ask(5000, true).next, std::uint64_t(251));
        store(251);
        index->flush();
        const auto fresh = ask(last.next, true);
        TEST_REQUIRE(fresh.rows.size() == 1 && fresh.next == 252 && fresh.count == 251);
        // An index that is not complete answers that it cannot tell
        TEST_REQUIRE(index->invalidate_derived_index());
        TEST_REQUIRE_EQ(ask(last.next, true).next, std::uint64_t(0));
        pages = { first, last, fresh };
        node->cleanUp();
    }

    // The client: a page goes to it as an answer of the node it asked
    std::filesystem::current_path(directory / "client");
    {
        auto node =
            std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0, RuntimeProfile::MobileLight);
        node->process();
        // The envelope of a message carries the service account of the profile, which is not a wallet
        node->account_controller()->create_profile("transfers", ActorType::User, stranger);
        auto &dag = *node->dag();
        TEST_REQUIRE(dag.mode() == DagMode::Light);
        auto                                                            &cache = dag.transaction_cache();
        std::vector<std::pair<std::string, std::shared_ptr<PeerSocket>>> peers;
        for (const std::string name : { "a", "b", "c" }) {
            const auto identifier = std::string(64, name.front());
            peers.emplace_back(identifier, std::make_shared<PeerSocket>(*node->network(), identifier));
            node->network()->connections()->insert(peers.back().second);
        }
        std::mutex                                mutex;
        std::condition_variable                   shown;
        std::vector<std::vector<TransactionInfo>> lists;
        auto                                      connection = cache.response_event().subscribe(
            [&](ActorId actor, TokenId, int, std::vector<TransactionInfo> transactions) {
                std::lock_guard lock(mutex);
                TEST_REQUIRE(actor == wallet.id());
                lists.push_back(std::move(transactions));
                shown.notify_all();
            });
        const auto list = [&](std::chrono::milliseconds timeout =
                                  10s) -> std::optional<std::vector<TransactionInfo>> {
            std::unique_lock lock(mutex);
            if (!shown.wait_for(lock, timeout, [&] {
                    return !lists.empty();
                })) {
                return std::nullopt;
            }
            auto result = lists.front();
            lists.erase(lists.begin());
            return result;
        };
        // Which node was asked; no question names the wallet
        const auto asked = [&]() -> std::string {
            const auto until = std::chrono::steady_clock::now() + 10s;
            while (std::chrono::steady_clock::now() < until) {
                for (const auto &[identifier, socket] : peers) {
                    const auto messages = socket->take();
                    for (const auto &message : messages) {
                        const auto id = wallet.id().to_string();
                        TEST_REQUIRE(message.find(id) == std::string::npos
                                     && message.find(raw(id)) == std::string::npos);
                    }
                    if (!messages.empty()) {
                        return identifier;
                    }
                }
                std::this_thread::sleep_for(5ms);
            }
            return {};
        };
        const auto answer = [&](const std::string &identifier, const TransferFeedPage &page) {
            Responder node_answers(nullptr);
            node_answers.add_identifier(identifier);
            cache.network_transfers_response(page, node_answers);
        };

        // Until a snapshot tells where the present is, nobody is asked
        cache.request(wallet.id(), token, false, 0);
        TEST_REQUIRE(list().value().empty());
        for (const auto &[_, socket] : peers) {
            TEST_REQUIRE(socket->take().empty());
        }
        dag.set_current_section(SectionId(250));
        cache.request(wallet.id(), token, false, 0);
        auto peer = asked();
        TEST_REQUIRE(!peer.empty());
        // A page from a node that was not asked is no answer
        answer(peer == peers.front().first ? peers.back().first : peers.front().first, pages[0]);
        TEST_REQUIRE(!list(300ms).has_value());
        answer(peer, pages[0]);
        peer = asked();
        answer(peer, pages[1]);
        const auto opened = list();
        TEST_REQUIRE(opened.has_value() && opened->size() == 25);
        TEST_REQUIRE(opened->front().transaction.section() == SectionId(250)
                     && opened->front().operation == TransactionAmountOperation::Plus);

        // From now on the list and its older pages come at once; a quiet network adds nothing
        cache.request(wallet.id(), token, false, 0);
        TEST_REQUIRE(list().value().size() == 25);
        const auto second = asked();
        TEST_REQUIRE(second != peer);
        answer(second,
               { .from = 251, .next = 251, .checked = true, .count = pages[1].count, .sum = pages[1].sum });
        TEST_REQUIRE(!list(300ms).has_value());
        cache.request(wallet.id(), token, false, opened->at(9).transaction.timestamp());
        TEST_REQUIRE(list().value().size() == 15);
        TEST_REQUIRE(!list(300ms).has_value());

        // A new transfer of anyone shows the newest page again
        cache.request_newer(wallet.id(), token, false, opened->front().transaction.timestamp());
        answer(asked(), pages[2]);
        TEST_REQUIRE(list().value().size() == 25);

        // One node with another total changes nothing. After two in a row the client goes on from the present:
        // the rows it has stay, and no node is asked for old ones
        const auto differs = [&] {
            cache.request_newer(wallet.id(), token, false, opened->front().transaction.timestamp());
            answer(asked(), { .from = 252, .next = 252, .checked = true, .count = 7, .sum = 7 });
        };
        dag.set_current_section(SectionId(300));
        differs();
        differs();
        std::this_thread::sleep_for(300ms);
        cache.request(wallet.id(), token, false, 0);
        TEST_REQUIRE(list().value().size() == 25);
        answer(asked(), { .from = 300, .next = 301 });
        TEST_REQUIRE(!list(300ms).has_value());

        // After a long pause it does not take what it missed
        dag.set_current_section(SectionId(5'000'000));
        cache.request(wallet.id(), token, false, 0);
        TEST_REQUIRE(list().value().size() == 25);
        answer(asked(), { .from = 5'000'000, .next = 5'000'001 });
        TEST_REQUIRE(!list(300ms).has_value());

        connection.disconnect();
        {
            auto connections = *node->network()->connections();
            connections->clear();
        }
        node->cleanUp();
    }
    std::filesystem::current_path(original);
    std::filesystem::remove_all(directory);
    std::printf("TRANSFER FEED: pass\n");
    return 0;
}
