#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <memory>
#include <vector>

#include "chain/actor_index.h"
#include "chain/dag.h"
#include "contracts/contract_codec.h"
#include "contracts/contract_transaction.h"
#include "core/extrachain_node.h"
#include "test_support.h"
#include "utils/file_io.h"

#include "chain/dag_cache.h"

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    const auto sender   = ActorId::create("1111111111111111111111111111111111111111");
    const auto receiver = ActorId::create("2222222222222222222222222222222222222222");
    if (!sender.has_value() || !receiver.has_value()) {
        return 1;
    }

    DagCache cache(nullptr, nullptr);
    Balances balances;

    Transaction allocation;
    allocation.set_type(TransactionType::Balance);
    allocation.set_sender(sender.value());
    allocation.set_receiver(receiver.value());
    allocation.set_token(TokenId());
    allocation.set_amount(BigNumberFloat(7));
    Balances allocated;
    cache.apply_transaction_delta(allocation, allocated);
    TEST_REQUIRE_EQ(allocated.at({ receiver.value(), TokenId() }), BigNumberFloat(7));
    TEST_REQUIRE(!allocated.contains({ sender.value(), TokenId() }));

    Transaction reward;
    reward.set_sender(sender.value());
    reward.set_receiver(sender.value());
    reward.set_amount(BigNumberFloat("3"));
    reward.set_type(TransactionType::Reward);
    reward.set_token(TokenId());
    cache.apply_transaction_delta(reward, balances);

    Transaction transfer;
    transfer.set_sender(sender.value());
    transfer.set_receiver(receiver.value());
    transfer.set_amount(BigNumberFloat("1.25"));
    transfer.set_type(TransactionType::Regular);
    transfer.set_token(TokenId());
    cache.apply_transaction_delta(transfer, balances);

    const auto sender_key   = std::pair { sender.value(), TokenId() };
    const auto receiver_key = std::pair { receiver.value(), TokenId() };
    const bool transferred =
        balances[sender_key] == BigNumberFloat("1.75") && balances[receiver_key] == BigNumberFloat("1.25");

    Transaction burn;
    burn.set_sender(receiver.value());
    burn.set_receiver(ActorId());
    burn.set_amount(BigNumberFloat("0.25"));
    burn.set_type(TransactionType::Burn);
    burn.set_token(TokenId());
    cache.apply_transaction_delta(burn, balances);

    const bool burned = balances[receiver_key] == BigNumberFloat("1");

    // Undoing the same three transactions in reverse order must land back on zero:
    // calculate_balances rewinds a cache with exactly this walk.
    cache.apply_transaction(burn, balances, true);
    cache.apply_transaction(transfer, balances, true);
    cache.apply_transaction(reward, balances, true);
    const bool reversed =
        balances[sender_key] == BigNumberFloat("0") && balances[receiver_key] == BigNumberFloat("0");

    // Minted ROCC from FrozenMintSince on also goes to the frozen key of the receiver, and the
    // reverse walk takes it out again. Earlier mints and other tokens stay spendable.
    {
        const TokenId rocc(ChainConst::ROCC_TOKEN_ID);
        TEST_REQUIRE(frozen_mint_token() != rocc && !frozen_mint_token().is_zero());
        Transaction early;
        early.set_type(TransactionType::Minting);
        early.set_sender(ActorId(ChainConst::ROCC_OWNER_ID));
        early.set_receiver(receiver.value());
        early.set_token(rocc);
        early.set_amount(BigNumberFloat(2));
        early.set_timestamp(FrozenMintSince - 1);
        Transaction late = early;
        late.set_amount(BigNumberFloat(5));
        late.set_timestamp(FrozenMintSince);
        Balances minted;
        cache.apply_transaction_delta(early, minted);
        cache.apply_transaction_delta(late, minted);
        TEST_REQUIRE_EQ(minted.at({ receiver.value(), rocc }), BigNumberFloat(7));
        TEST_REQUIRE_EQ(minted.at({ receiver.value(), frozen_mint_token() }), BigNumberFloat(5));
        cache.apply_transaction(late, minted, true);
        TEST_REQUIRE_EQ(minted.at({ receiver.value(), frozen_mint_token() }), BigNumberFloat(0));
    }

    const auto original_path = std::filesystem::current_path();
    const auto directory =
        std::filesystem::temp_directory_path() / ("extrachain-contract-balances-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(directory);
    std::filesystem::current_path(directory);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    Actor<KeyPrivate> signer;
    signer.create(ActorType::User);
    const auto token = ActorId::create("3333333333333333333333333333333333333333");
    TEST_REQUIRE(token.has_value());
    const auto arguments = MessagePack::serialize(
        std::vector<std::tuple<std::string, std::string>> { { receiver.value().to_string(), "5" } });
    const std::vector<ExtraChain::Contracts::ContractEffect> effects {
        { .kind      = ExtraChain::Contracts::ContractEffectKind::TokenDelta,
          .target    = token.value().to_string(),
          .operation = "mint",
          .arguments = std::vector<std::uint8_t>(arguments.begin(), arguments.end()) }
    };
    ContractTransactionData metadata;
    metadata.kind           = "fungible-token";
    metadata.effects_hash   = ExtraChain::Contracts::Codec::effect_hash(effects);
    metadata.effects_base64 = Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(effects));
    Transaction mint;
    mint.set_sender(signer.id());
    mint.set_receiver(token.value());
    mint.set_type(TransactionType::ContractCall);
    mint.set_section(SectionId(9));
    mint.set_meta(Json::serialize(metadata));
    TEST_REQUIRE(mint.sign(signer));
    const auto section = Json::serialize(Section { .id = SectionId(9), .transactions = { mint } });
    TEST_REQUIRE(
        FileIo::write_atomic(std::filesystem::path(ChainConst::DAG_HOT_FOLDER) / "9", section).has_value());
    const auto balance_key = std::pair { receiver.value(), token.value() };
    TEST_REQUIRE(node->dag()->cache().write_cached_balances({}, SectionId(0)));
    const auto forward =
        node->dag()->cache().calculate_balances({ receiver.value() }, SectionId(10), SectionId(0), SectionId(9));
    TEST_REQUIRE(forward.contains(balance_key));
    TEST_REQUIRE_EQ(forward.at(balance_key), BigNumberFloat("5"));
    TEST_REQUIRE(
        node->dag()->cache().write_cached_balances({ { balance_key, BigNumberFloat("5") } }, SectionId(10)));
    const auto rewind =
        node->dag()->cache().calculate_balances({ receiver.value() }, SectionId(10), SectionId(0), SectionId(8));
    TEST_REQUIRE(rewind.contains(balance_key));
    TEST_REQUIRE_EQ(rewind.at(balance_key), BigNumberFloat("0"));

    // A state commitment asks for every account at every height: on a node of 41 thousand it took ~190 ms a
    // height, the list was scanned once per balance and per transaction
    {
        const auto actors_from = [](std::size_t count) {
            std::vector<ActorId> actors;
            actors.reserve(count);
            for (std::size_t index = 0; index < count; ++index) {
                actors.push_back(ActorId::create(std::format("{:040x}", index + 16)).value());
            }
            return actors;
        };
        const auto everyone = actors_from(20000);
        Balances   cached;
        for (const auto& actor : everyone) {
            cached[{ actor, TokenId() }] = BigNumberFloat(1);
        }
        TEST_REQUIRE(node->dag()->cache().write_cached_balances(cached, SectionId(0)));
        const auto timed = [&](const std::vector<ActorId>& actors) {
            const auto began = std::chrono::steady_clock::now();
            auto       result =
                node->dag()->cache().calculate_balances(actors, SectionId(10), SectionId(0), SectionId(9));
            return std::pair { std::move(result), std::chrono::steady_clock::now() - began };
        };
        const auto some = timed(actors_from(2000));
        const auto all  = timed(everyone);
        const auto ms   = [](auto duration) {
            return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
        };
        std::printf("balances of 2000 accounts %lld ms, of 20000 %lld ms\n", ms(some.second), ms(all.second));
        TEST_REQUIRE_EQ(some.first.size(), std::size_t { 2000 });
        TEST_REQUIRE_EQ(all.first.size(), std::size_t { 20000 });
        TEST_REQUIRE_EQ(all.first.at({ everyone.back(), TokenId() }), BigNumberFloat(1));
        TEST_REQUIRE(all.second < some.second * 20);
        // An ordered list is read as it is; a list out of order or with repeats gives the same balances
        auto shuffled = everyone;
        std::ranges::reverse(shuffled);
        shuffled.push_back(everyone.front());
        shuffled.push_back(everyone[777]);
        TEST_REQUIRE(timed(shuffled).first == all.first);
        auto repeated = everyone;
        repeated.insert(repeated.begin() + 5000, everyone[5000]);
        TEST_REQUIRE(timed(repeated).first == all.first);
    }

    // The stored balances stay in memory after a read: through cache passes they are what a read of the table
    // gives, for amounts longer than the 60 digits a balance prints and for one that falls to zero
    {
        auto&                cache = node->dag()->cache();
        std::vector<ActorId> everyone;
        Balances             seeded;
        for (std::size_t index = 0; index < 1500; ++index) {
            everyone.push_back(ActorId::create(std::format("{:040x}", index + 0x100000)).value());
            seeded[{ everyone.back(), TokenId() }] =
                BigNumberFloat(1) / BigNumberFloat(3) + BigNumberFloat(static_cast<long long>(index));
        }
        TEST_REQUIRE(cache.write_cached_balances(seeded, SectionId(30)));
        const auto read_back = [&cache, &everyone] {
            auto stored = cache.read_cached_balances().second;
            std::erase_if(stored, [&everyone](const auto& entry) {
                return !std::binary_search(everyone.begin(), everyone.end(), entry.first.first);
            });
            return stored;
        };
        TEST_REQUIRE(cache.get_cached_balances_for_actors(everyone) == read_back());

        std::uint64_t timestamp = 1'797'000'000'000;
        const auto    transfer  = [&timestamp](TransactionType       type,
                                           const ActorId&        from,
                                           const ActorId&        to,
                                           const BigNumberFloat& amount) {
            Transaction transaction;
            transaction.set_type(type);
            transaction.set_sender(from);
            transaction.set_receiver(to);
            transaction.set_token(TokenId());
            transaction.set_amount(amount);
            transaction.set_timestamp(++timestamp);
            return transaction;
        };
        const auto long_amount = BigNumberFloat::create("0.12345678901234567890123456789012345678901234567890"
                                                        "12345678901234567").value();
        const auto seventh     = BigNumberFloat(1) / BigNumberFloat(7);
        const auto ninth       = BigNumberFloat(1) / BigNumberFloat(9);
        const auto all_of_one  = cache.read_cached_balance(everyone[1], TokenId());
        std::map<SectionId, Section> sections;
        sections[SectionId(31)] = Section {
            .id           = SectionId(31),
            .transactions = { transfer(TransactionType::Reward, everyone[0], everyone[0], long_amount),
                              transfer(TransactionType::Regular, everyone[1], everyone[2], all_of_one),
                              transfer(TransactionType::Regular, everyone[3], everyone[4], seventh) },
        };
        sections[SectionId(32)] = Section {
            .id           = SectionId(32),
            .transactions = { transfer(TransactionType::Reward, everyone[0], everyone[0], seventh),
                              transfer(TransactionType::Regular, everyone[2], everyone[1], ninth) },
        };
        const auto section_of = [&sections](const SectionId& id) -> std::optional<Section> {
            const auto found = sections.find(id);
            return found == sections.end() ? std::nullopt : std::optional<Section>(found->second);
        };
        // The first pass starts from the rows, the second from the balances the first one ended with
        for (const auto section : { SectionId(31), SectionId(32) }) {
            TEST_REQUIRE(cache.update_to_genesis_section(section, section, SectionId(0), section_of).first);
            const auto kept = cache.get_cached_balances_for_actors(everyone);
            TEST_REQUIRE(kept.has_value());
            TEST_REQUIRE(kept.value() == read_back());
            TEST_REQUIRE_EQ(kept.value().size(), everyone.size() - (section == SectionId(31) ? 1 : 0));
        }
        const auto returned = cache.get_cached_balances_for_actors(everyone).value();
        TEST_REQUIRE(returned.at({ everyone[1], TokenId() }).to_string() == ninth.to_string());
    }

    // The index keeps its ids in memory, and a new actor is among them at once
    {
        const auto        before = node->actor_index()->read_all_actors_ids();
        const auto        shared = node->actor_index()->sorted_actor_ids();
        Actor<KeyPrivate> newcomer;
        newcomer.create(ActorType::User);
        TEST_REQUIRE(node->actor_index()->save_actor(newcomer.to_public()).has_value());
        const auto after = node->actor_index()->read_all_actors_ids();
        TEST_REQUIRE_EQ(after.size(), before.size() + 1);
        TEST_REQUIRE(std::binary_search(after.begin(), after.end(), newcomer.id()));
        // A list given out before stays as it was, the next one has the newcomer
        TEST_REQUIRE(*shared == before);
        TEST_REQUIRE(*node->actor_index()->sorted_actor_ids() == after);
    }
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original_path);
    std::filesystem::remove_all(directory);

    std::printf("native transfer=%s burn=%s reverse=%s sender=%s receiver=%s\n",
                transferred ? "PASS" : "FAIL",
                burned ? "PASS" : "FAIL",
                reversed ? "PASS" : "FAIL",
                balances[sender_key].to_string().c_str(),
                balances[receiver_key].to_string().c_str());
    return transferred && burned && reversed ? 0 : 1;
}
