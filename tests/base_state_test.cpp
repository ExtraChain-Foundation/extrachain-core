#include "chain/dag.h"
#include "consensus/base_state.h"
#include "consensus/mining_replay.h"
#include "consensus/proof_history.h"
#include "consensus/stake_state.h"
#include "consensus/validator_set.h"
#include "network/wire_format.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/exc_utils.h"
#include "utils/hash.h"
#include "utils/serialization.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>

using namespace ExtraChain::Consensus;

// A new full node takes a whole state from a peer that nobody vouches for. Whatever the peer changes in it, in the
// block it stands on or in the parts it sends, the node must notice
namespace {
    ActorId random_actor() {
        return ActorId::create(Utils::generate_random_hex(40)).value();
    }

    Actor<KeyPrivate> new_account() {
        Actor<KeyPrivate> account;
        account.create(ActorType::Service);
        return account;
    }

    std::string genesis_of(const Actor<KeyPrivate>&                 network,
                           const std::function<void(Transaction&)>& change = {}) {
        Transaction origin;
        origin.set_type(TransactionType::Genesis);
        origin.set_sender(network.id());
        origin.set_receiver(network.id());
        origin.set_section(SectionId(0));
        origin.set_amount(BigNumberFloat(0));
        origin.set_timestamp(1'700'000'000'000);
        TEST_REQUIRE(origin.sign(network));
        if (change)
            change(origin);
        Section section { .id = SectionId(0) };
        section.transactions.insert(origin);
        return Json::serialize(section);
    }

    // A network at the end of an epoch, with the state and the last block as its participants made them
    struct EndedEpoch {
        Actor<KeyPrivate> account = new_account();
        ActorId           id      = account.id();
        StartDocumentV1   document;
        EpochStartV1      before;
        EpochStartV1      start;
        BaseStateV1       state;
        AccountBalances   balances;
        AccountNonces     nonces;
        MiningState       mining;
        SectionBatchData  batch;

        explicit EndedEpoch(int accounts = 300) {
            std::vector<OpenConsensus::Participant> participants;
            for (std::size_t index = 0; index < 12; ++index)
                participants.push_back(
                    OpenConsensus::random_participant(id, "node-" + std::to_string(index), NativeCoinUnits));
            document           = OpenConsensus::make_start(id, participants);
            document.sortition = { .expected_seats = 7'500, .quorum_seats = 5'049, .proposal_seats = 26 };
            document.stake.minimum_stake_units = NativeCoinUnits;
            document.stake.epoch_duration_ms   = 10'000;
            const auto sets                    = start_validator_sets(document);
            const auto stakes                  = start_mining_state(document);
            TEST_REQUIRE(sets.has_value() && stakes.has_value());
            before.validators      = sets.value().first;
            before.next_validators = sets.value().second;
            mining                 = stakes.value();
            std::mt19937 random(11);
            for (int index = 0; index < accounts; ++index) {
                const auto account = random_actor();
                balances.emplace(std::pair { account, ActorId {} }, BigNumberFloat(1 + random() % 1000));
                if (index % 7 == 0)
                    nonces.emplace(account, 1 + random() % 50);
            }
            mining.section        = 420;
            mining.reserved_units = 90;
            mining.minted_units   = 60;
            seal();
        }

        void end_next_epoch() {
            before = start;
            mining.section += 420;
            seal();
        }

        void seal(std::optional<std::uint32_t> samples_override = std::nullopt) {
            const auto epoch = before.validators.epoch;
            const auto time  = 40'000 + epoch * 10'000;
            // Every participant was active and passed its storage checks: each profile keeps the committee
            for (auto& [_, entry] : mining.stakes) {
                entry.active_time   = time;
                entry.storage_units = 1;
                for (std::uint64_t round = 0; round <= time / 10'000; ++round)
                    entry.storage_checks[round] = PackedCheckRound { .checked = 1, .passed = 1 };
            }
            batch = {};
            for (auto section = mining.section - 19; section <= mining.section; ++section)
                batch.sections.emplace_back(section, "section " + std::to_string(section));
            auto& manifest            = batch.manifest;
            manifest.first_section    = batch.sections.front().first;
            manifest.last_section     = batch.sections.back().first;
            manifest.data_root        = calculate_data_root(batch.sections);
            manifest.transaction_root = calculate_transaction_root(manifest.transaction_hashes);
            for (const auto& [_, bytes] : batch.sections)
                manifest.payload_bytes += bytes.size();
            Proposal last;
            last.batch                         = manifest;
            last.state.network_id              = id;
            last.state.epoch                   = epoch;
            last.state.height                  = mining.section / 20;
            last.state.section_root            = std::string(64, 'a');
            last.state.account_state_root      = balance_snapshot_root(balances, nonces);
            last.state.contract_state_root     = empty_state_root("contracts");
            last.state.token_registry_root     = empty_state_root("tokens");
            last.state.mining_state_root       = mining_state_root(mining);
            last.state.next_validator_set_hash = hash_validator_set(before.next_validators);
            if (const auto samples = samples_override.value_or(configured_proof_samples(epoch)); samples != 0)
                last.state.proof_history = extend_proof_history({ }, samples, { }).value();
            last.header.network_id             = id;
            last.header.epoch                  = epoch;
            last.header.height                 = last.state.height;
            last.header.last_height            = last.state.height;
            last.header.dag_section            = manifest.last_section;
            last.header.section_root           = last.state.section_root;
            last.header.batch_root             = hash_batch_manifest(manifest);
            last.header.state_commitment       = hash_state_commitment(last.state);
            last.header.logical_time           = time;
            batch.header_hash                  = hash_header(last.header);
            start.validators                   = before.next_validators;
            start.previous_end                 = FinalityProof { .finalized_proposal = last };
            const auto bootstrap = make_epoch_bootstrap(start.previous_end.value(), start.validators);
            const auto next =
                derive_next_participants(document, before.validators, before.next_validators, last, mining);
            TEST_REQUIRE(bootstrap.has_value());
            TEST_REQUIRE(next.has_value());
            start.bootstrap       = bootstrap.value();
            start.next_validators = next.value();
            state                 = BaseStateV1 {
                                .network_id          = id,
                                .start_document_hash = hash_start_document(document),
                                .epoch               = epoch + 1,
                                .accounts            = pack_balances(balances, nonces).value(),
                                .mining              = MessagePack::serialize(mining),
                                .genesis             = genesis_of(account),
                                .last_batch          = batch,
            };
        }

        [[nodiscard]] std::expected<CheckedBaseState, ConsensusError> verify(const BaseStateV1&  candidate,
                                                                             const EpochStartV1& follows) const {
            return verify_base_state(candidate, document, before, follows, [&](const Transaction& genesis) {
                return genesis.verify(account.to_public());
            });
        }

        [[nodiscard]] bool holds(const BaseStateV1& candidate) const {
            return verify(candidate, start).has_value();
        }
    };

    void refuses_changed_accounts(const EndedEpoch& network) {
        const auto with = [&](const std::function<void(AccountBalances&, AccountNonces&)>& change) {
            auto balances = network.balances;
            auto nonces   = network.nonces;
            change(balances, nonces);
            auto state     = network.state;
            state.accounts = pack_balances(balances, nonces).value();
            return network.holds(state);
        };
        TEST_REQUIRE(with([](auto&, auto&) {
        }));
        TEST_REQUIRE(!with([](auto& balances, auto&) {
            balances.begin()->second += BigNumberFloat(1);
        }));
        TEST_REQUIRE(!with([](auto& balances, auto&) {
            balances.begin()->second += BigNumberFloat::create("0." + std::string(59, '0') + "1").value();
        }));
        TEST_REQUIRE(!with([](auto& balances, auto&) {
            balances.erase(balances.begin());
        }));
        TEST_REQUIRE(!with([](auto& balances, auto&) {
            balances.emplace(std::pair { random_actor(), ActorId {} }, BigNumberFloat(5));
        }));
        TEST_REQUIRE(!with([](auto& balances, auto&) {
            const auto moved = balances.extract(balances.begin());
            balances.emplace(std::pair { random_actor(), ActorId {} }, moved.mapped());
        }));
        // A lower nonce would let an old transfer of the account pass once more
        TEST_REQUIRE(!with([](auto&, auto& nonces) {
            nonces.begin()->second -= 1;
        }));
        TEST_REQUIRE(!with([](auto&, auto& nonces) {
            nonces.erase(nonces.begin());
        }));
        // The root says nothing of zeros: thousands of them would only fill the disk
        TEST_REQUIRE(!with([](auto& balances, auto&) {
            balances.emplace(std::pair { random_actor(), ActorId {} }, BigNumberFloat(0));
        }));
        TEST_REQUIRE(!with([](auto&, auto& nonces) {
            nonces.emplace(random_actor(), 0);
        }));
        auto state = network.state;
        state.accounts.push_back(0);
        TEST_REQUIRE(!network.holds(state));
        state.accounts.clear();
        TEST_REQUIRE(!network.holds(state));
    }

    void refuses_changed_mining(const EndedEpoch& network) {
        const auto with = [&](const std::function<void(MiningState&)>& change) {
            auto mining = network.mining;
            change(mining);
            auto state   = network.state;
            state.mining = MessagePack::serialize(mining);
            return network.holds(state);
        };
        TEST_REQUIRE(with([](auto&) {
        }));
        // Every field takes part in the signed root, or a peer could change it in silence
        TEST_REQUIRE(!with([](auto& mining) {
            mining.network = random_actor();
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.section += 20;
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.reserved_units += 1;
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.minted_units -= 1;
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.emission_policy_hash = std::string(64, 'b');
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.next_epoch += 1;
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.stake.epoch_duration_ms += 1;
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.stakes.emplace(random_actor().to_string(), StakeEntry {});
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.rules_signals.emplace(random_actor().to_string(), 2);
        }));
        TEST_REQUIRE(!with([](auto& mining) {
            mining.registrations.emplace(std::string(64, 'c'),
                                         MiningRegisteredDataset { .dataset = { .root = std::string(64, 'd') } });
        }));
        auto state = network.state;
        state.mining += '\0';
        TEST_REQUIRE(!network.holds(state));
    }

    void refuses_another_block(const EndedEpoch& network) {
        auto state = network.state;
        state.last_batch.sections[3].second += "!";
        TEST_REQUIRE(!network.holds(state));
        state = network.state;
        state.last_batch.sections.pop_back();
        TEST_REQUIRE(!network.holds(state));
        state = network.state;
        std::swap(state.last_batch.sections[0].second, state.last_batch.sections[1].second);
        TEST_REQUIRE(!network.holds(state));
        // The same sections under a manifest of their own
        state = network.state;
        state.last_batch.sections[3].second += "!";
        state.last_batch.manifest.data_root = calculate_data_root(state.last_batch.sections);
        state.last_batch.manifest.payload_bytes += 1;
        TEST_REQUIRE(!network.holds(state));
        state                        = network.state;
        state.last_batch.header_hash = std::string(64, 'e');
        TEST_REQUIRE(!network.holds(state));
        state         = network.state;
        state.genesis = genesis_of(new_account());
        TEST_REQUIRE(!network.holds(state));
        // The time and the note are joined in the old hash: a digit that moves over keeps the hash and the
        // signature
        state.genesis = genesis_of(network.account, [](Transaction& origin) {
            const auto digits = std::to_string(origin.timestamp());
            origin.set_timestamp(std::stoull(digits.substr(0, 1)));
            origin.set_meta(digits.substr(1));
        });
        TEST_REQUIRE(!network.holds(state));
        // The right network, but a date of the peer
        state.genesis = genesis_of(network.account, [](Transaction& origin) {
            origin.set_timestamp(1'600'000'000'000);
            origin.update_hash();
        });
        TEST_REQUIRE(!network.holds(state));
        state.genesis = "{}";
        TEST_REQUIRE(!network.holds(state));
    }

    // A state that was true once, a state of another network, and a block that no history proved
    void refuses_another_time(const EndedEpoch& earlier, const EndedEpoch& network) {
        const auto& old = earlier;
        TEST_REQUIRE(old.holds(old.state));
        TEST_REQUIRE(!network.holds(old.state));
        auto renamed  = old.state;
        renamed.epoch = network.state.epoch;
        TEST_REQUIRE(!network.holds(renamed));

        auto state       = network.state;
        state.network_id = random_actor();
        TEST_REQUIRE(!network.holds(state));
        state                     = network.state;
        state.start_document_hash = std::string(64, 'f');
        TEST_REQUIRE(!network.holds(state));

        // The epoch start names the block it follows: a forged end with roots that fit forged balances does not
        auto forged = network;
        forged.balances.begin()->second += BigNumberFloat(1'000'000);
        forged.seal();
        TEST_REQUIRE(forged.holds(forged.state));
        auto start         = network.start;
        start.previous_end = forged.start.previous_end;
        TEST_REQUIRE(!network.verify(forged.state, start).has_value());
        // Nor roots that the header does not commit to
        start = network.start;
        start.previous_end.value().finalized_proposal.state.account_state_root =
            balance_snapshot_root(forged.balances, forged.nonces);
        TEST_REQUIRE(!network.verify(forged.state, start).has_value());
        // The next participants stand in the last start alone, and nobody signed them there
        start                      = network.start;
        start.next_validators.seed = std::string(64, '3');
        const auto chosen          = network.verify(network.state, start);
        TEST_REQUIRE(!chosen.has_value());
        TEST_REQUIRE(chosen.error() == ConsensusError::InvalidValidatorSet);
        start.previous_end.reset();
        TEST_REQUIRE(!network.verify(network.state, start).has_value());
    }

    void bounds_the_bytes(const EndedEpoch& network) {
        const auto bytes = encode_base_state(network.state);
        const auto read  = decode_base_state(bytes);
        TEST_REQUIRE(read.has_value());
        TEST_REQUIRE(network.holds(read.value()));
        TEST_REQUIRE(!decode_base_state("").has_value());
        TEST_REQUIRE(!decode_base_state(bytes + '\0').has_value());
        TEST_REQUIRE(!decode_base_state(std::string_view(bytes).substr(0, bytes.size() - 1)).has_value());
        // Three bytes that promise four billion elements, and a tower of arrays
        TEST_REQUIRE(!decode_base_state(std::string("\xdd\xff\xff\xff\xff", 5)).has_value());
        TEST_REQUIRE(!decode_base_state(std::string(200'000, '\x91')).has_value());

        std::mt19937 random(5);
        std::size_t  read_again = 0;
        for (int round = 0; round < 4'000; ++round) {
            auto changed = bytes;
            for (unsigned count = 1 + random() % 3; count > 0; --count)
                changed[random() % changed.size()] = static_cast<char>(random());
            if (changed == bytes)
                continue;
            const auto candidate = decode_base_state(changed);
            if (!candidate.has_value())
                continue;
            ++read_again;
            TEST_REQUIRE(!network.holds(candidate.value()));
        }
        TEST_REQUIRE(read_again > 100);
    }

    void takes_parts_of_one_state_only() {
        const std::string whole(BaseStateChunkBytes * 2 + 100, 'x');
        const auto        part = [&](std::uint64_t offset) {
            return BaseStateChunk { .epoch  = 5,
                                           .size   = whole.size(),
                                           .offset = offset,
                                           .hash   = Utils::calculate_hash(whole),
                                           .bytes  = whole.substr(offset, BaseStateChunkBytes) };
        };
        BaseStateDownload download;
        TEST_REQUIRE(!download.complete());
        TEST_REQUIRE(!download.take().has_value());
        // Not from the middle
        TEST_REQUIRE(!download.add(part(BaseStateChunkBytes)));
        TEST_REQUIRE(download.add(part(0)));
        TEST_REQUIRE_EQ(download.next_offset(), BaseStateChunkBytes);
        TEST_REQUIRE(!download.add(part(0)));
        TEST_REQUIRE(!download.add(part(BaseStateChunkBytes * 2)));
        const auto refuses = [&](const std::function<void(BaseStateChunk&)>& change) {
            auto copy = download;
            auto next = part(BaseStateChunkBytes);
            change(next);
            return !copy.add(next);
        };
        TEST_REQUIRE(!refuses([](auto&) {
        }));
        TEST_REQUIRE(refuses([](auto& chunk) {
            chunk.epoch = 6;
        }));
        TEST_REQUIRE(refuses([](auto& chunk) {
            chunk.size += 1;
        }));
        TEST_REQUIRE(refuses([](auto& chunk) {
            chunk.hash[0] ^= 1;
        }));
        TEST_REQUIRE(refuses([](auto& chunk) {
            chunk.bytes.pop_back();
        }));
        TEST_REQUIRE(refuses([](auto& chunk) {
            chunk.bytes.clear();
        }));
        TEST_REQUIRE(refuses([](auto& chunk) {
            chunk.bytes += 'x';
        }));
        // A peer cannot promise more than the limit and fill the memory part by part
        BaseStateDownload endless;
        auto              first = part(0);
        first.size              = MaximumBaseStateBytes + 1;
        TEST_REQUIRE(!endless.add(first));

        TEST_REQUIRE(download.add(part(BaseStateChunkBytes)));
        auto lying = download;
        TEST_REQUIRE(download.add(part(BaseStateChunkBytes * 2)));
        TEST_REQUIRE(download.complete());
        TEST_REQUIRE_EQ(download.take().value(), whole);
        auto last     = part(BaseStateChunkBytes * 2);
        last.bytes[7] = 'y';
        TEST_REQUIRE(lying.add(last));
        TEST_REQUIRE(lying.complete());
        TEST_REQUIRE(!lying.take().has_value());
    }

    // EXC_BASE_STATE_ACCOUNTS=100000: how long a state of so many accounts takes
    void measure(int accounts) {
        const EndedEpoch network(accounts);
        const auto       timed = [](const char* name, const auto& work) {
            const auto began  = std::chrono::steady_clock::now();
            const auto result = work();
            std::printf("  %-22s %6lld ms\n",
                        name,
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - began)
                                                   .count()));
            return result;
        };
        timed("copy of the balances", [&] {
            return AccountBalances(network.balances).size();
        });
        timed("pack", [&] {
            return pack_balances(network.balances, network.nonces)->size();
        });
        timed("texts of the balances", [&] {
            std::size_t size = 0;
            for (const auto& [_, amount] : network.balances)
                size += amount.to_string().size();
            return size;
        });
        timed("texts of the accounts", [&] {
            std::size_t size = 0;
            for (const auto& [key, _] : network.balances)
                size += key.first.to_string().size() + key.second.to_string().size();
            return size;
        });
        timed("root", [&] {
            return balance_snapshot_root(network.balances, network.nonces);
        });
        const auto bytes = timed("encode", [&] {
            return encode_base_state(network.state);
        });
        const auto read  = timed("decode", [&] {
            return decode_base_state(bytes);
        });
        TEST_REQUIRE(read.has_value());
        TEST_REQUIRE(timed("verify", [&] {
            return network.holds(read.value());
        }));
        std::printf("  %d accounts, %zu KB\n", accounts, bytes.size() / 1024);
    }
} // namespace

int main() {
    WireFormat::Scope canonical(WireFormat::Mode::Canonical);
    if (const char* accounts = std::getenv("EXC_BASE_STATE_ACCOUNTS"); accounts != nullptr) {
        measure(std::atoi(accounts));
        return 0;
    }
    EndedEpoch network;
    const auto earlier = network;
    network.end_next_epoch();
    TEST_REQUIRE(network.holds(network.state));
    auto other_policy = network;
    other_policy.seal(configured_proof_samples(network.before.validators.epoch) == 0 ? 2 : 0);
    const auto rejected_policy = other_policy.verify(other_policy.state, other_policy.start);
    TEST_REQUIRE(!rejected_policy.has_value());
    TEST_REQUIRE_EQ(rejected_policy.error(), ConsensusError::InvalidProof);
    refuses_changed_accounts(network);
    refuses_changed_mining(network);
    refuses_another_block(network);
    refuses_another_time(earlier, network);
    bounds_the_bytes(network);
    takes_parts_of_one_state_only();
    return 0;
}
