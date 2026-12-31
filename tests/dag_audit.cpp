/*
 * Full self-integrity audit of a DAG store. Logs into <home> and verifies the
 * on-disk chain is internally consistent — nothing lost or corrupted — without
 * comparing against any peer.
 *
 *   extrachain-dag-audit <home> [seed|joiner]
 *
 * Checks:
 *   1. Section continuity   — every section in [first..current] reads back.
 *   2. Transaction integrity— each tx: hash matches, signature verifies.
 *   3. Control chain        — recompute the control hash chain from sections and
 *                             compare to the stored control at each boundary.
 *   4. Control index        — Control.db matches section.control everywhere.
 *   5. Range file           — first/last consistent with what is on disk.
 *   6. Balance cache        — rows match a DAG replay and both section markers.
 */
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <set>

#include "chain/actor_index.h"
#include "chain/dag.h"
#include "chain/transaction.h"
#include "encryption/key_public.h"
#include "core/extrachain_node.h"
#include "consensus/consensus_service.h"
#include "consensus/base_state.h"
#include "consensus/mining_transaction.h"
#include "managers/data_mining_manager.h"
#include "network/network_runtime.h"
#include "utils/db_connector.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"

namespace {
    const std::string LOGIN    = "gen-login";
    const std::string PASSWORD = "gen-password";
    constexpr int     CTRL_MOD = 20;

    // Per-section hash exactly as hash_interval() composes it (independent reimpl, so
    // a bug in the production path is caught rather than mirrored).
    std::string section_component(Dag *dag, const SectionId &i, long long &missing_reads) {
        auto section = dag->read_section(i);
        if (!section.has_value()) {
            ++missing_reads;
            std::printf("  [ctrl] cannot read section %s\n", i.to_string().c_str());
        }
        const bool empty = !section.has_value() || section.value().transactions.empty();
        if (empty)
            return Utils::calculate_hash(i.to_string());
        return Utils::calculate_hash(i.to_string() + section->calculate_hash());
    }

    std::string interval_hash(Dag *dag, const SectionId &from, const SectionId &to, long long &missing_reads) {
        std::string acc;
        for (SectionId i = from; i <= to; i++)
            acc += section_component(dag, i, missing_reads);
        return Utils::calculate_hash(acc);
    }

    std::string cache_digest(const Balances &balances) {
        std::string input;
        for (const auto &[key, balance] : balances) {
            input += key.first.to_string() + ':' + key.second.to_string() + ':' + balance.to_string() + '\n';
        }
        return Utils::calculate_hash(input);
    }

    void remove_zero_balances(Balances &balances) {
        std::erase_if(balances, [](const auto &entry) {
            return entry.second == 0;
        });
    }
} // namespace

int main(int argc, char *argv[]) {
    if (argc < 2) {
        std::printf("usage: %s <home> [seed|joiner]\n", argv[0]);
        return 64;
    }
    const std::string role = argc > 2 ? argv[2] : "seed";
    if (role != "seed" && role != "joiner") {
        std::printf("invalid role %s\n", role.c_str());
        return 64;
    }
    std::error_code directory_error;
    std::filesystem::current_path(argv[1], directory_error);
    if (directory_error) {
        std::printf("cannot use node home %s: %s\n", argv[1], directory_error.message().c_str());
        return 73;
    }

    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 17600);
    // Live timers and peer sync can change the store between audit passes.
    node->network_runtime().stop();
    node->process();
    node->data_mining_manager()->set_enabled(false);
    const auto login_hash = role == "seed"
                                ? Utils::calculate_hash(LOGIN + PASSWORD)
                                : Utils::calculate_hash(std::filesystem::current_path().string() + ":joiner");
    auto       res        = node->login(login_hash);
    if (!res.has_value()) {
        std::printf("login failed %d\n", (int)res.error());
        return 2;
    }
    node->dag()->set_mode(DagMode::Full);
    // The start posts the activation to the runtime, which is stopped here
    if (!node->consensus()->activate(node->network_id()).has_value())
        std::printf("consensus did not activate\n");
    node->dag()->stop();
    auto *dag = node->dag();

    SectionId first      = dag->first_saved_section();
    SectionId cur        = dag->current_section();
    SectionId closed_tip = std::min(cur, dag->cache().section());
    if (first < SectionId(0))
        first = SectionId(0);
    std::printf("=== DAG audit: sections [%s..%s] ===\n", first.to_string().c_str(), cur.to_string().c_str());
    // A chain that begins with a signed state has its first section and the ones after that state
    const auto      base  = dag->base();
    const SectionId floor = dag->history_floor();
    if (base != nullptr)
        std::printf("the chain begins with the state at section %s\n", floor.to_string().c_str());

    long long total_fail = 0;
    using namespace ExtraChain::Consensus;
    const char *mining_test_flag = std::getenv("EXC_SHADOW_MINING_TEST");
    if (mining_test_flag != nullptr && std::string_view(mining_test_flag) != "1")
        return 64;
    const auto    mining          = node->consensus()->finalized_mining_state();
    const bool    mining_required = mining_test_flag != nullptr || node->consensus()->native_mining_enabled();
    std::uint64_t mining_paid = 0, mining_settlements = 0;
    std::set<std::uint64_t> paid_epochs;
    // What was paid before the chain begins: only the kept state of that very section knows it
    std::optional<std::uint64_t> paid_before_base;
    if (base != nullptr) {
        for (const auto &entry : std::filesystem::directory_iterator("consensus")) {
            if (!entry.path().filename().string().starts_with("base-state-"))
                continue;
            const auto bytes = FileIo::read_all(entry.path());
            const auto state = bytes.has_value() ? decode_base_state(bytes.value())
                                                 : std::unexpected(ConsensusError::StorageFailure);
            if (!state.has_value())
                continue;
            const auto minted = MessagePack::deserialize<MiningState>(state.value().mining);
            if (minted.has_value() && minted.value().section == base->section)
                paid_before_base = minted.value().minted_units;
        }
    }
    if (mining_required && !mining.has_value()) {
        std::printf("mining state unavailable: active=%d enabled=%d error=%d\n",
                    node->consensus()->active(),
                    node->consensus()->native_mining_enabled(),
                    static_cast<int>(mining.error()));
        ++total_fail;
    }

    // 1. Section continuity + 2. tx integrity ---------------------------------
    long long sec_ok = 0, sec_missing = 0, tx_total = 0, tx_bad_hash = 0, tx_bad_sig = 0, tx_no_actor = 0;
    for (SectionId i = first; i <= cur; i++) {
        if (i > SectionId(0) && i < floor)
            i = floor;
        auto section = dag->read_section(i);
        if (!section.has_value()) {
            sec_missing++;
            if (sec_missing <= 5)
                std::printf("  [section] cannot read section %s\n", i.to_string().c_str());
            continue;
        }
        sec_ok++;
        for (const auto &tx : section->transactions) {
            tx_total++;
            auto nh = tx.calculate_hash();
            auto lh = tx.calculate_hash_hex();
            if (tx.hash() != nh && tx.hash() != lh) {
                tx_bad_hash++;
                if (tx_bad_hash <= 5)
                    std::printf("  [tx] bad hash in section %s: %s\n", i.to_string().c_str(), tx.hash().c_str());
                continue;
            }
            if (tx.type() == TransactionType::MiningSettlement) {
                const auto record = decode_mining_settlement_transaction(tx);
                if (!node->consensus()->verify_mining_transaction(tx) || !record.has_value()) {
                    ++tx_bad_sig;
                    continue;
                }
                if (mining.has_value() && i <= SectionId(mining.value().section)
                    && (base == nullptr || i > floor)) {
                    auto       epoch = record.value().witness.epoch;
                    const auto settled =
                        settle_mining_epoch(epoch, record.value().closure.finalized_proposal.header.dag_section);
                    if (!settled.has_value()) {
                        ++tx_bad_sig;
                        continue;
                    }
                    ++mining_settlements;
                    const auto paid_before = mining_paid;
                    for (const auto &[provider, units] : epoch.rewards) {
                        if (units > MaximumMiningEmissionUnits - mining_paid)
                            ++tx_bad_sig;
                        else
                            mining_paid += units;
                    }
                    std::printf(
                        "settlement: section=%s epoch=%llu challenge=%llu first=%llu last=%llu "
                        "closes_ms=%llu providers=%zu paid=%llu\n",
                        i.to_string().c_str(),
                        static_cast<unsigned long long>(epoch.epoch),
                        static_cast<unsigned long long>(epoch.challenge_section),
                        static_cast<unsigned long long>(epoch.proof_first_section),
                        static_cast<unsigned long long>(epoch.proof_last_section),
                        static_cast<unsigned long long>(epoch.proof_closes_ms),
                        epoch.rewards.size(),
                        static_cast<unsigned long long>(mining_paid - paid_before));
                    if (!paid_epochs.insert(epoch.epoch).second) {
                        std::printf("  [mining] epoch %llu is paid twice\n",
                                    static_cast<unsigned long long>(epoch.epoch));
                        ++total_fail;
                    }
                }
                continue;
            }
            if (tx.sender().is_zero())
                continue; // genesis/system edge
            auto actor = node->actor_index()->read_actor_old(tx.sender());
            if (actor.empty()) {
                tx_no_actor++;
                continue;
            }
            if (!tx.verify(actor)) {
                tx_bad_sig++;
                if (tx_bad_sig <= 5)
                    std::printf("  [tx] bad signature in section %s sender %s\n",
                                i.to_string().c_str(),
                                tx.sender().to_string().c_str());
            }
        }
        if ((i.to_int().value_or(0)) % 5000 == 0) {
            std::printf("  ... section %s\n", i.to_string().c_str());
            std::fflush(stdout);
        }
    }
    std::printf("[1/2] sections ok=%lld missing=%lld | tx total=%lld bad_hash=%lld bad_sig=%lld no_actor=%lld\n",
                sec_ok,
                sec_missing,
                tx_total,
                tx_bad_hash,
                tx_bad_sig,
                tx_no_actor);
    total_fail += sec_missing + tx_bad_hash + tx_bad_sig + tx_no_actor;
    if (mining.has_value()) {
        const auto &state = mining.value();
        std::printf("mining: section=%llu minted_units=%llu reserved_units=%llu settlements=%llu root=%s\n",
                    static_cast<unsigned long long>(state.section),
                    static_cast<unsigned long long>(state.minted_units),
                    static_cast<unsigned long long>(state.reserved_units),
                    static_cast<unsigned long long>(mining_settlements),
                    mining_state_root(state).c_str());
        if (base != nullptr && !paid_before_base.has_value())
            std::printf("  [mining] the sum before section %s is not known here\n", floor.to_string().c_str());
        const bool known = base == nullptr || paid_before_base.has_value();
        if ((known && mining_paid + paid_before_base.value_or(0) != state.minted_units)
            || state.minted_units > MaximumMiningEmissionUnits || state.reserved_units > MaximumMiningEmissionUnits
            || state.minted_units > state.reserved_units
            || (mining_test_flag != nullptr && (mining_paid == 0 || mining_settlements == 0)))
            ++total_fail;
    }

    // 3. Control chain --------------------------------------------------------
    // Recompute the chain independently and compare to stored control at each
    // boundary. start=0 -> interval [0..0]; start=1,21,... -> [start..start+19].
    long long   ctrl_checked = 0, ctrl_mismatch = 0, ctrl_missing = 0, ctrl_missing_reads = 0;
    std::string last_hash;
    if (base != nullptr) {
        last_hash = base->control;
        ctrl_checked++;
        const auto stored = dag->read_control(floor);
        if (!stored.has_value())
            ctrl_missing++;
        else if (stored->control != last_hash) {
            ctrl_mismatch++;
            std::printf("  [ctrl] mismatch where the chain begins\n");
        }
    } else { // genesis control at section 0
        last_hash   = interval_hash(dag, SectionId(0), SectionId(0), ctrl_missing_reads);
        auto stored = dag->read_control(SectionId(0));
        ctrl_checked++;
        if (!stored.has_value())
            ctrl_missing++;
        else if (stored->control != last_hash) {
            ctrl_mismatch++;
            std::printf("  [ctrl] mismatch at 0\n");
        }
    }
    // chained intervals: start = 1, 21, 41, ... end = start+19 (the %20 boundary)
    for (SectionId start = floor + SectionId(1); start + SectionId(CTRL_MOD - 1) <= closed_tip;
         start += CTRL_MOD) {
        SectionId end = start + SectionId(CTRL_MOD - 1); // a multiple of 20
        auto      ih  = interval_hash(dag, start, end, ctrl_missing_reads);
        last_hash     = Utils::calculate_hash(last_hash + ih);
        auto stored   = dag->read_control(end);
        ctrl_checked++;
        if (!stored.has_value()) {
            ctrl_missing++;
            if (ctrl_missing <= 5)
                std::printf("  [ctrl] missing at %s\n", end.to_string().c_str());
        } else if (stored->control != last_hash) {
            ctrl_mismatch++;
            if (ctrl_mismatch <= 5)
                std::printf("  [ctrl] mismatch at %s\n", end.to_string().c_str());
        }
    }
    std::printf("[3] control chain: checked=%lld mismatch=%lld missing=%lld\n",
                ctrl_checked,
                ctrl_mismatch,
                ctrl_missing);
    total_fail += ctrl_mismatch + ctrl_missing + ctrl_missing_reads;

    // 4. Control index vs sections -------------------------------------------
    long long ci_checked = 0, ci_mismatch = 0;
    for (SectionId i = floor; i <= closed_tip; i += CTRL_MOD) {
        auto                       sec = dag->read_section(i);
        std::optional<std::string> from_sec;
        if (sec.has_value() && sec->control.has_value())
            from_sec = sec->control.value();
        auto                       rc = dag->read_control(i);
        std::optional<std::string> from_idx;
        if (rc.has_value())
            from_idx = rc->control;
        ci_checked++;
        if (from_sec != from_idx) {
            ci_mismatch++;
            if (ci_mismatch <= 5)
                std::printf("  [index] mismatch at %s\n", i.to_string().c_str());
        }
    }
    std::printf("[4] control index vs sections: checked=%lld mismatch=%lld\n", ci_checked, ci_mismatch);
    total_fail += ci_mismatch;

    // 5. Range file -----------------------------------------------------------
    {
        bool tip_ok  = dag->read_section(cur).has_value();
        bool past_ok = !dag->read_section(cur + SectionId(1)).has_value();
        std::printf("[5] range: tip(%s) readable=%s, tip+1 absent=%s\n",
                    cur.to_string().c_str(),
                    tip_ok ? "yes" : "NO",
                    past_ok ? "yes" : "NO");
        if (!tip_ok || !past_ok)
            total_fail++;
    }

    // 6. Balance snapshot and section markers --------------------------------
    {
        auto [cache_section, cached_balances] = dag->cache().read_cached_balances();
        remove_zero_balances(cached_balances);

        Balances  replayed_balances;
        SectionId replay_from(0);
        if (base != nullptr) {
            const auto accounts = unpack_balances(base->accounts, MaximumBaseStateAccounts);
            if (accounts.has_value())
                replayed_balances = accounts.value().first;
            else
                ++total_fail;
            replay_from = floor + SectionId(1);
        }
        if (cache_section >= SectionId(0)) {
            for (SectionId section_id = replay_from; section_id <= cache_section; section_id += SectionId(1)) {
                const auto section = dag->read_section(section_id);
                if (!section.has_value()) {
                    std::printf("  [balance] cannot read section %s\n", section_id.to_string().c_str());
                    ++total_fail;
                    continue;
                }
                for (const auto &transaction : section->transactions) {
                    dag->cache().process_transaction(transaction, replayed_balances);
                }
            }
        }
        remove_zero_balances(replayed_balances);
        const bool replay_ok = replayed_balances == cached_balances;

        DbConnector cache_db(ChainConst::BALANCE_CACHE);
        bool        metadata_ok = cache_db.open(false);
        if (metadata_ok) {
            const auto rows = cache_db.select("SELECT section FROM balance_cache_meta WHERE id = 1");
            metadata_ok     = rows.size() == 1 && rows.front().contains("section")
                          && rows.front().at("section") == cache_section.to_string();
            static_cast<void>(cache_db.close());
        }

        bool       range_ok   = false;
        const auto range_data = FileIo::read_all(ChainConst::DAG_RANGE_PATH);
        if (range_data.has_value()) {
            const auto range = Json::deserialize<SectionRange>(range_data.value());
            range_ok         = range.has_value() && range->last_cached == cache_section.to_string();
        }

        std::printf("[6] balance cache: section=%s rows=%zu hash=%s replay=%s metadata=%s range=%s\n",
                    cache_section.to_string().c_str(),
                    cached_balances.size(),
                    cache_digest(cached_balances).c_str(),
                    replay_ok ? "yes" : "NO",
                    metadata_ok ? "yes" : "NO",
                    range_ok ? "yes" : "NO");
        if (!replay_ok || !metadata_ok || !range_ok) {
            total_fail++;
        }
    }

    std::printf("\n=== AUDIT %s (failures=%lld) ===\n", total_fail == 0 ? "PASS" : "FAIL", total_fail);
    node->cleanUp();
    return total_fail == 0 ? 0 : 1;
}
