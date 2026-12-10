#include "chain/actor_index.h"
#include "chain/chain_index.h"
#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "managers/account_controller.h"
#include "network/responder.h"
#include "test_support.h"

#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {
    // The derived worker publishes a local transaction after it wrote the index rows of its
    // batch. The subscriber stops the worker there, so later batches stay in the queue.
    class DerivedWorkerHold final {
    public:
        explicit DerivedWorkerHold(Dag& dag)
            : connection_(dag.transaction_cache().self_transaction_event().subscribe(
                  [this, released = released_.get_future().share()](const Transaction&, StatusTrx::StatusTrxType) {
                      entered_.set_value();
                      released.wait();
                  })) {
        }

        ~DerivedWorkerHold() {
            release();
        }

        bool entered() {
            return entered_.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        }

        void release() {
            if (!std::exchange(is_released_, true))
                released_.set_value();
        }

    private:
        std::promise<void>                    entered_;
        std::promise<void>                    released_;
        bool                                  is_released_ = false;
        ExtraChain::Core::Event<>::Connection connection_;
    };
} // namespace

int main() {
    const auto original = std::filesystem::current_path();
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-index-order-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);
    Actor<KeyPrivate> owner;
    Actor<KeyPrivate> contract;
    owner.create(ActorType::User);
    contract.create(ActorType::Service);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    node->account_controller()->create_profile("index-order", ActorType::User, owner);
    TEST_REQUIRE(node->actor_index()->save_actor(contract.to_public()).has_value());
    auto& dag = *node->dag();
    dag.set_mode(DagMode::Full);
    dag.start();
    auto* index = dag.chain_index();
    TEST_REQUIRE(index != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!index->derived_index_ready() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_REQUIRE(index->derived_index_ready());

    // Each sender sends one transaction, because admission limits the rate of a sender.
    const TokenId                  token(ChainConst::ROCC_TOKEN_ID);
    std::vector<Actor<KeyPrivate>> senders(9);
    Balances                       balances;
    for (auto& sender : senders) {
        sender.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->save_actor(sender.to_public()).has_value());
        balances.insert_or_assign({ sender.id(), token }, BigNumberFloat(10));
    }
    const auto sign = [&](Transaction& transaction, const Actor<KeyPrivate>& sender, const ActorId& receiver) {
        transaction.set_sender(sender.id());
        transaction.set_receiver(receiver);
        TEST_REQUIRE(transaction.sign(sender));
    };
    Transaction initial;
    initial.set_type(TransactionType::Balance);
    initial.set_token(token);
    initial.set_section(SectionId(1));
    initial.set_amount(BigNumberFloat(10));
    sign(initial, owner, senders.front().id());
    TEST_REQUIRE(dag.save_transaction(initial));
    TEST_REQUIRE(dag.cache().write_cached_balances(balances, SectionId(20)));
    dag.set_current_section(SectionId(20));
    dag.set_status(DagStatus::Ready);

    std::size_t next_sender = 0;
    const auto  transfer    = [&](const ActorId& receiver, const SectionId& section) {
        Transaction transaction;
        transaction.set_type(TransactionType::Regular);
        transaction.set_token(token);
        transaction.set_section(section);
        transaction.set_amount(BigNumberFloat(1));
        sign(transaction, senders.at(next_sender++), receiver);
        return transaction;
    };
    const auto rows = [&](const Transaction& transaction) {
        return index->find_sent_by(transaction.sender().to_string(), token.to_string()).size();
    };
    // Admits a transaction in a new section. Its index rows wait in the queue.
    const auto queue_section = [&] {
        const auto transaction = transfer(contract.id(), dag.current_section() + SectionId(1));
        TEST_REQUIRE(dag.network_transaction(transaction, Responder(nullptr)).has_value());
        TEST_REQUIRE_EQ(rows(transaction), std::size_t(0));
        return transaction;
    };
    const auto stop_worker = [&](DerivedWorkerHold& hold) {
        const auto local = transfer(owner.id(), dag.current_section() + SectionId(1));
        TEST_REQUIRE(dag.network_transaction(local, Responder(nullptr)).has_value());
        TEST_REQUIRE(hold.entered());
        TEST_REQUIRE_EQ(rows(local), std::size_t(1));
    };

    TestSupport::Runner tests;
    tests.run("a queued section does not replace newer rows", [&] {
        DerivedWorkerHold hold(dag);
        stop_worker(hold);
        const auto first   = queue_section();
        const auto section = first.section();

        // The section is not new now, so the admission worker writes it at once. Its completion
        // stores a contract call from the same thread.
        Transaction call;
        call.set_type(TransactionType::ContractCall);
        call.set_section(section);
        call.set_meta(Json::serialize(ContractTransactionData { .schema = 4 }));
        sign(call, owner, contract.id());
        const auto         second = transfer(contract.id(), section);
        std::promise<bool> stored;
        TEST_REQUIRE(dag.submit_network_transaction(second, Responder(nullptr), [&](auto result, bool) {
            stored.set_value(result.has_value() && dag.save_transaction(call));
        }));
        TEST_REQUIRE(stored.get_future().get());
        const std::vector<SectionId> call_sections { section };
        TEST_REQUIRE_EQ(dag.read_section(section).value().transactions.size(), std::size_t(3));
        TEST_REQUIRE_EQ(rows(first), std::size_t(1));
        TEST_REQUIRE_EQ(rows(second), std::size_t(1));
        TEST_REQUIRE(index->find_contract_sections(contract.id().to_string()) == call_sections);
        const auto unchanged = queue_section();

        hold.release();
        dag.flush_admission();
        TEST_REQUIRE(index->derived_index_ready());
        TEST_REQUIRE(index->find_contract_sections(contract.id().to_string()) == call_sections);
        TEST_REQUIRE_EQ(rows(first), std::size_t(1));
        TEST_REQUIRE_EQ(rows(second), std::size_t(1));
        TEST_REQUIRE_EQ(rows(unchanged), std::size_t(1));
    });

    tests.run("a queued section does not replace rebuilt rows", [&] {
        DerivedWorkerHold hold(dag);
        stop_worker(hold);
        const auto first  = queue_section();
        const auto second = transfer(contract.id(), first.section());
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag,
                                                                { .id           = first.section(),
                                                                  .transactions = { first, second } }));
        index->rebuild_from_disk();
        TEST_REQUIRE(index->derived_index_ready());
        TEST_REQUIRE_EQ(rows(second), std::size_t(1));

        hold.release();
        dag.flush_admission();
        TEST_REQUIRE_EQ(rows(first), std::size_t(1));
        TEST_REQUIRE_EQ(rows(second), std::size_t(1));
    });

    tests.run("the wallet history answers its first page, and waits for an index being rebuilt", [&] {
        dag.flush_admission();
        index->rebuild_from_disk();
        TEST_REQUIRE(index->derived_index_ready());
        std::mutex               mutex;
        std::vector<std::size_t> answers;
        std::condition_variable  answered;
        auto connection = dag.transaction_cache().response_event().subscribe(
            [&](ActorId, TokenId, int, std::vector<TransactionInfo> transactions) {
                std::lock_guard lock(mutex);
                answers.push_back(transactions.size());
                answered.notify_all();
            });
        const auto wait_answers = [&](std::size_t count, std::chrono::seconds timeout) {
            std::unique_lock lock(mutex);
            return answered.wait_for(lock, timeout, [&] { return answers.size() >= count; });
        };
        dag.transaction_cache().request(senders.front().id(), token, false, 0);
        TEST_REQUIRE(wait_answers(1, std::chrono::seconds(5)));
        TEST_REQUIRE(answers.front() > 0);

        TEST_REQUIRE(index->invalidate_derived_index());
        dag.transaction_cache().request(senders.front().id(), token, false, 0);
        TEST_REQUIRE(!wait_answers(2, std::chrono::seconds(1)));
        index->rebuild_from_disk();
        dag.transaction_cache().index_ready();
        TEST_REQUIRE(wait_answers(2, std::chrono::seconds(5)));
        TEST_REQUIRE_EQ(answers.back(), answers.front());
    });

    tests.run("a full node answers a wallet's page for a light client, which takes only its own rows", [&] {
        // What the node sends back
        class Outbox final : public ResponseSender {
        public:
            std::string send_response(const std::string& data,
                                      MessageType        type,
                                      SendMode,
                                      MessageStatus status,
                                      const Responder&) override {
                std::lock_guard lock(mutex);
                if (type == MessageType::DagHistory && status == MessageStatus::Response)
                    pages.push_back(MessagePack::deserialize<WalletHistoryPage>(data).value());
                arrived.notify_all();
                return "sent";
            }
            std::mutex                     mutex;
            std::condition_variable        arrived;
            std::vector<WalletHistoryPage> pages;
        } outbox;
        const auto ask = [&](const WalletHistoryRequest& request) {
            Responder client(&outbox);
            client.add_identifier("light-client");
            std::size_t before = 0;
            {
                std::lock_guard lock(outbox.mutex);
                before = outbox.pages.size();
            }
            dag.transaction_cache().network_request(request, client);
            std::unique_lock lock(outbox.mutex);
            TEST_REQUIRE(outbox.arrived.wait_for(lock, std::chrono::seconds(5), [&] {
                return outbox.pages.size() > before;
            }));
            return outbox.pages.back();
        };
        const auto wallet = senders.front().id();
        const auto page   = ask({ .actor = wallet, .token = token });
        TEST_REQUIRE(page.actor == wallet && page.token == token && !page.rows.empty());
        TEST_REQUIRE(page.rows.size() <= TransactionCache::HistoryPageRows);
        for (const auto& row : page.rows) {
            TEST_REQUIRE((row.sender == wallet || row.receiver == wallet) && row.token == token);
            TEST_REQUIRE(row.hash.size() == 64);
        }
        const auto shown = TransactionCache::history_from_page(page);
        TEST_REQUIRE_EQ(shown.size(), page.rows.size());
        TEST_REQUIRE(shown.front().hash == page.rows.front().hash);
        TEST_REQUIRE(shown.front().transaction.amount().to_string(NumeralBase::Dec) == page.rows.front().amount);
        TEST_REQUIRE(shown.front().transaction.timestamp() == page.rows.front().timestamp);

        // A page asked from a moment holds only what is older, and a wallet the chain never saw has no rows
        const auto bound = page.rows.front().timestamp + 1;
        for (const auto& row : ask({ .actor = wallet, .token = token, .before = bound }).rows)
            TEST_REQUIRE(row.timestamp < bound);
        Actor<KeyPrivate> unknown;
        unknown.create(ActorType::User);
        TEST_REQUIRE(ask({ .actor = unknown.id(), .token = token }).rows.empty());

        // The client drops what a node should not have sent
        auto forged = page;
        auto row    = page.rows.front();
        forged.rows.clear();
        auto foreign     = row;
        foreign.sender   = unknown.id();
        foreign.receiver = unknown.id();
        forged.rows.push_back(foreign);
        auto amount   = row;
        amount.amount = "1e9";
        forged.rows.push_back(amount);
        auto hash = row;
        hash.hash = "abc";
        forged.rows.push_back(hash);
        auto type = row;
        type.type = 77;
        forged.rows.push_back(type);
        forged.rows.push_back(row);
        forged.rows.push_back(row);
        auto late      = row;
        late.timestamp = row.timestamp + 500;
        late.hash      = std::string(64, 'a');
        forged.rows.push_back(late);
        TEST_REQUIRE_EQ(TransactionCache::history_from_page(forged).size(), std::size_t(2));
        // A row newer than the moment the page was asked from
        forged.before = row.timestamp + 400;
        TEST_REQUIRE_EQ(TransactionCache::history_from_page(forged).size(), std::size_t(1));
        // A check for new rows takes only what is newer than its moment
        forged.before = 0;
        forged.after  = row.timestamp + 400;
        const auto newer = TransactionCache::history_from_page(forged);
        TEST_REQUIRE(newer.size() == 1 && newer.front().hash == late.hash);
    });

    tests.run("a queued section does not add rows to a cleared index", [&] {
        DerivedWorkerHold hold(dag);
        stop_worker(hold);
        queue_section();
        index->clear();

        hold.release();
        dag.flush_admission();
        TEST_REQUIRE_EQ(index->row_count(), std::uint64_t(0));
    });

    tests.run("a wallet's lookup takes a time range and can leave rewards out", [&] {
        Actor<KeyPrivate> miner, payer;
        miner.create(ActorType::User);
        payer.create(ActorType::User);
        const auto paid = [&](TransactionType type, std::uint64_t moment) {
            Transaction transaction;
            transaction.set_type(type);
            transaction.set_token(token);
            transaction.set_sender(payer.id());
            transaction.set_receiver(miner.id());
            transaction.set_amount(BigNumberFloat(1));
            transaction.set_timestamp(moment);
            return transaction;
        };
        // Two transfers with a hundred rewards between them
        Section section;
        section.id = SectionId(900);
        section.transactions.insert(paid(TransactionType::Regular, 1000));
        for (std::uint64_t reward = 0; reward < 100; ++reward) {
            const auto type = reward % 2 == 0 ? TransactionType::Reward : TransactionType::Conversion;
            section.transactions.insert(paid(type, 2000 + reward));
        }
        section.transactions.insert(paid(TransactionType::Regular, 5000));
        index->on_section_written(section);
        index->flush();

        using Moments    = std::vector<std::uint64_t>;
        const auto found = [&](std::uint64_t before, int limit, std::uint64_t after, bool without_rewards) {
            Moments moments;
            for (const auto& entry : index->find_for_actor(miner.id().to_string(),
                                                           token.to_string(),
                                                           before,
                                                           limit,
                                                           after,
                                                           without_rewards))
                moments.push_back(entry.timestamp);
            return moments;
        };
        TEST_REQUIRE_EQ(found(0, 50, 0, false).size(), std::size_t(50));
        TEST_REQUIRE(found(0, 2, 0, false) == Moments({ 5000, 2099 }));
        TEST_REQUIRE(found(0, 50, 0, true) == Moments({ 5000, 1000 }));
        // The transfer under a hundred rewards is the next row of a wallet that hides them
        TEST_REQUIRE(found(5000, 1, 0, true) == Moments({ 1000 }));
        TEST_REQUIRE(found(5000, 2, 0, false) == Moments({ 2099, 2098 }));
        TEST_REQUIRE(found(0, 50, 2098, false) == Moments({ 5000, 2099 }));
        TEST_REQUIRE(found(0, 50, 1000, true) == Moments({ 5000 }));
        TEST_REQUIRE(found(0, 50, 5000, false).empty());
        index->clear();
    });

    tests.run("a history page ends between two moments, so a batch split by its limit loses no rows", [&] {
        Actor<KeyPrivate> wallet, payer;
        wallet.create(ActorType::User);
        payer.create(ActorType::User);
        const auto paid = [&](std::uint64_t moment, int amount) {
            Transaction transaction;
            transaction.set_type(TransactionType::Regular);
            transaction.set_token(token);
            transaction.set_sender(payer.id());
            transaction.set_receiver(wallet.id());
            transaction.set_amount(BigNumberFloat(amount));
            transaction.set_timestamp(moment);
            return transaction;
        };
        // All transfers of one batch carry the moment of the batch
        Section section;
        section.id = SectionId(920);
        section.transactions.insert(paid(1000, 1));
        for (int amount = 2; amount <= 6; ++amount)
            section.transactions.insert(paid(3000, amount));
        section.transactions.insert(paid(4000, 7));
        index->on_section_written(section);
        index->flush();

        using Moments    = std::vector<std::uint64_t>;
        const auto found = [&](std::uint64_t before, int limit) {
            Moments moments;
            for (const auto& entry :
                 index->find_for_actor(wallet.id().to_string(), token.to_string(), before, limit))
                moments.push_back(entry.timestamp);
            return moments;
        };
        TEST_REQUIRE(found(0, 3) == Moments({ 4000, 3000, 3000, 3000, 3000, 3000 }));
        TEST_REQUIRE(found(3000, 3) == Moments({ 1000 }));
        TEST_REQUIRE(found(0, 1) == Moments({ 4000 }));
        TEST_REQUIRE_EQ(index->find_received_by(wallet.id().to_string(), token.to_string(), 4000, 2).size(),
                        std::size_t(5));
        index->clear();
    });

    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
    return tests.result();
}
