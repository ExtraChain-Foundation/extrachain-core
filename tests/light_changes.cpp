#include "consensus/balance_snapshot.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/serialization.h"

#include <array>
#include <chrono>
#include <map>
#include <random>

using namespace ExtraChain::Consensus;

namespace {
    ActorId random_actor() {
        return ActorId::create(Utils::generate_random_hex(40)).value();
    }

    std::string digits(std::mt19937 &random, std::size_t count) {
        std::string text;
        for (std::size_t index = 0; index < count; ++index)
            text += static_cast<char>('0' + random() % 10);
        return text;
    }

    // As on the test network: most amounts are short, a third fills all 60 places
    BigNumberFloat random_amount(std::mt19937 &random) {
        const auto places = random() % 3 == 0 ? 60 : random() % 5;
        const auto whole  = std::to_string(random() % 1000);
        return BigNumberFloat::create(places == 0 ? whole : whole + "." + digits(random, places)).value();
    }

    // What a client that knows nothing of the packed form sends
    struct OldRequest {
        std::vector<ActorId>                           owners;
        std::vector<ActorId>                           contracts;
        std::vector<std::string>                       intents;
        std::vector<std::pair<ActorId, std::uint64_t>> taken_nonces;
        MSGPACK_DEFINE(owners, contracts, intents, taken_nonces)
    };
} // namespace

// Each answer to a light client carried every balance of the network with 40 characters for an address, and the
// request named all wallets of the client. Now the client names a height and takes what changed after it
int main() {
    std::mt19937    random(7);
    const auto      coin = ActorId {}, token = random_actor();
    AccountBalances balances;
    AccountNonces   nonces;
    for (int index = 0; index < 800; ++index) {
        const auto account = random_actor();
        balances.emplace(std::pair { account, coin }, random_amount(random));
        if (index % 6 == 0)
            balances.emplace(std::pair { account, token }, random_amount(random));
        if (index % 90 == 0)
            nonces.emplace(account, random());
    }
    for (const auto *text : { "0",
                              "0.05",
                              "0.000000000000000000000000000000000000000000000000000000000001",
                              "100",
                              "120000000000000000000000",
                              "0.10000000000000000000000000000000000000000000000000001" })
        balances.emplace(std::pair { random_actor(), coin }, BigNumberFloat::create(text).value());

    const auto packed = pack_balances(balances, nonces);
    TEST_REQUIRE(packed.has_value());
    const auto read = unpack_balances(packed.value());
    TEST_REQUIRE(read.has_value());
    TEST_REQUIRE_EQ(read.value().first.size(), balances.size());
    TEST_REQUIRE(read.value().second == nonces);
    // The root is over the text, so the text has to come back to the last digit
    for (const auto &[key, amount] : balances)
        TEST_REQUIRE_EQ(read.value().first.at(key).to_string(), amount.to_string());
    TEST_REQUIRE_EQ(balance_snapshot_root(read.value().first, read.value().second),
                    balance_snapshot_root(balances, nonces));
    BalanceSnapshotV2 snapshot { .balances = balances, .nonces = nonces };
    const auto        text_size = MessagePack::serialize(snapshot).size();
    const auto        whole     = encode_light_answer(snapshot);
    std::printf("%zu balances: %zu bytes as text, %zu packed\n", balances.size(), text_size, whole.size());
    TEST_REQUIRE(whole.size() * 3 < text_size);

    // Cut or changed bytes are refused or give another list, and never a crash
    for (std::size_t size = 0; size < packed.value().size(); size += 1 + size / 40)
        TEST_REQUIRE(!unpack_balances(std::span(packed.value()).first(size)).has_value());
    for (int index = 0; index < 2000; ++index) {
        auto broken = packed.value();
        broken[random() % (index % 2 == 0 ? broken.size() : 64)] ^= static_cast<std::uint8_t>(1 + random() % 255);
        static_cast<void>(unpack_balances(broken));
    }
    auto longer = packed.value();
    longer.push_back(0);
    TEST_REQUIRE(!unpack_balances(longer).has_value());
    TEST_REQUIRE(!unpack_balances(std::vector<std::uint8_t> { 0xff, 0xff, 0xff, 0xff, 0x7f }).has_value());

    // Both forms are read, and an old request is told from a new one
    TEST_REQUIRE(decode_light_answer(whole).value().snapshot.balances == balances);
    const auto old_form = decode_light_answer(MessagePack::serialize(snapshot));
    TEST_REQUIRE(old_form.has_value() && old_form.value().base_height == 0
                 && old_form.value().snapshot.balances == balances && old_form.value().snapshot.nonces == nonces);
    TEST_REQUIRE(!decode_light_answer("invalid").has_value());
    const auto old_request = MessagePack::deserialize<LightSnapshotRequestV1>(
        MessagePack::serialize(OldRequest { .owners = { token } }));
    TEST_REQUIRE(old_request.has_value() && old_request.value().format == 0 && old_request.value().base_height == 0
                 && old_request.value().owners.size() == 1);
    const auto new_request = MessagePack::deserialize<OldRequest>(
        MessagePack::serialize(LightSnapshotRequestV1 { .contracts = { token }, .format = 1, .base_height = 9 }));
    TEST_REQUIRE(new_request.has_value() && new_request.value().contracts.size() == 1);

    // The changes on top of any earlier height give the balances of the last one
    BalanceJournal                                                     journal;
    std::map<std::uint64_t, std::pair<AccountBalances, AccountNonces>> states;
    TEST_REQUIRE(!journal.covers(1));
    for (std::uint64_t height = 100; height < 140; ++height) {
        // A node looks at some of the heights only
        if (height % 3 != 0)
            journal.advance(height, balances, nonces);
        states.emplace(height, std::pair { balances, nonces });
        for (int step = 0; step < 4; ++step) {
            const auto row = std::next(balances.begin(), static_cast<std::ptrdiff_t>(random() % balances.size()));
            switch (random() % 3) {
            case 0:
                balances.erase(row);
                break;
            case 1:
                row->second = random_amount(random) + BigNumberFloat(1);
                nonces[row->first.first] += 1;
                break;
            default:
                balances.emplace(std::pair { random_actor(), coin }, random_amount(random) + BigNumberFloat(1));
            }
        }
    }
    TEST_REQUIRE(!journal.covers(0) && !journal.covers(99) && journal.covers(100));
    constexpr std::uint64_t Last = 139;
    static_assert(Last % 3 != 0);
    std::size_t largest = 0;
    for (const auto &[height, state] : states) {
        auto [rows, counters]          = journal.changes_after(height);
        const auto encoded             = pack_balances(rows, counters).value();
        largest                        = std::max(largest, encoded.size());
        const auto [changed, advanced] = unpack_balances(encoded).value();
        auto merged                    = state;
        for (const auto &[key, amount] : changed) {
            if (amount == 0)
                merged.first.erase(key);
            else
                merged.first.insert_or_assign(key, amount);
        }
        for (const auto &[account, nonce] : advanced)
            merged.second.insert_or_assign(account, nonce);
        TEST_REQUIRE_EQ(balance_snapshot_root(merged.first, merged.second),
                        balance_snapshot_root(states.at(Last).first, states.at(Last).second));
    }
    TEST_REQUIRE(journal.changes_after(Last).first.empty() && journal.changes_after(Last + 5).first.empty());
    std::printf("at most %zu bytes of changes for 39 heights\n", largest);
    // A payment came and went back between two looks of a node. A client that took its balances in the middle kept
    // the amount of the middle, and the changes did not give the root (Mi 8 and a server, 30.12)
    {
        const auto      payer = random_actor(), payee = random_actor();
        AccountBalances before { { { payer, coin }, BigNumberFloat(5) }, { { payee, coin }, BigNumberFloat(1) } };
        AccountBalances middle { { { payer, coin }, BigNumberFloat(4) }, { { payee, coin }, BigNumberFloat(2) } };
        BalanceJournal  looks;
        TEST_REQUIRE(looks.empty());
        looks.touch(9, middle, {});
        TEST_REQUIRE(looks.empty());
        looks.advance(10, before, { { payer, 1 } });
        TEST_REQUIRE(!looks.empty());
        looks.touch(12, middle, std::array { payer });
        looks.touch(15, before, std::array { payee });
        looks.advance(16, before, { { payer, 2 }, { payee, 1 } });
        for (const auto &[height, held] : std::map<std::uint64_t, std::pair<AccountBalances, AccountNonces>> {
                 { 10, { before, { { payer, 1 } } } },
                 { 13, { middle, { { payer, 2 } } } },
                 { 15, { before, { { payer, 2 }, { payee, 1 } } } } }) {
            auto merged                 = held;
            const auto [rows, counters] = looks.changes_after(height);
            for (const auto &[key, amount] : rows)
                merged.first.insert_or_assign(key, amount);
            for (const auto &[account, nonce] : counters)
                merged.second.insert_or_assign(account, nonce);
            TEST_REQUIRE(merged.first == before);
            TEST_REQUIRE(merged.second == (AccountNonces { { payer, 2 }, { payee, 1 } }));
        }
        TEST_REQUIRE(looks.changes_after(15).first.empty());
    }
    // A chain that was put back starts the journal again
    journal.advance(50, balances, nonces);
    TEST_REQUIRE(journal.covers(50) && !journal.covers(49) && journal.changes_after(50).first.empty());

    // A hundred thousand accounts
    AccountBalances many;
    while (many.size() < 100'000)
        many.emplace(std::pair { random_actor(), coin }, random_amount(random));
    const auto start = std::chrono::steady_clock::now();
    snapshot         = BalanceSnapshotV2 { .balances = many };
    const auto large = encode_light_answer(snapshot);
    const auto half  = std::chrono::steady_clock::now();
    TEST_REQUIRE(decode_light_answer(large).value().snapshot.balances.size() == many.size());
    const auto end = std::chrono::steady_clock::now();
    const auto ms  = [](auto span) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(span).count());
    };
    std::printf("100000 balances: %zu bytes, packed in %lld ms, read in %lld ms\n",
                large.size(),
                ms(half - start),
                ms(end - half));
    return 0;
}
