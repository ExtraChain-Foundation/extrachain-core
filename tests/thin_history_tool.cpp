// Makes the thinned records of a stopped full node and checks them as a stranger would.
//   extrachain-thin-history make <public-data of a stopped node> <start document> <folder>
//   extrachain-thin-history check <folder>
// `check` reads the folder only: the start document, the epoch history, the state at the start and the records.
// The consensus folder of a node that thins its history is such a folder.
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>

#include <sodium.h>
#include <sqlite3.h>

#include "chain/dag.h"
#include "chain/hot_section_store.h"
#include "chain/pack_registry.h"
#include "consensus/balance_snapshot.h"
#include "consensus/base_state.h"
#include "consensus/epoch_history.h"
#include "consensus/light_client.h"
#include "consensus/proof_history.h"
#include "consensus/safety_store.h"
#include "consensus/shadow_consensus.h"
#include "consensus/state_checkpoint.h"
#include "consensus/thin_history.h"
#include "network/wire_format.h"
#include "utils/compression.h"
#include "utils/exc_utils_base64.h"
#include "utils/file_io.h"
#include "utils/serialization.h"

namespace fs = std::filesystem;
using namespace ExtraChain::Consensus;

namespace {

    int fail(const std::string& text) {
        std::printf("FAIL: %s\n", text.c_str());
        return 1;
    }

    struct Key {
        sqlite3* db = nullptr;
        explicit Key(const fs::path& path) {
            sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
        }
        Key(const Key&)            = delete;
        Key& operator=(const Key&) = delete;
        ~Key() {
            sqlite3_close(db);
        }
        std::optional<std::string> operator()(const ActorId& id) const {
            sqlite3_stmt* statement = nullptr;
            const auto    name      = id.to_string();
            std::string   data;
            if (sqlite3_prepare_v2(db, "SELECT data FROM Actors WHERE id = ?1", -1, &statement, nullptr)
                == SQLITE_OK) {
                sqlite3_bind_text(statement, 1, name.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(statement) == SQLITE_ROW)
                    data = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
            }
            sqlite3_finalize(statement);
            const auto end   = data.rfind('"');
            const auto begin = end == std::string::npos ? end : data.rfind('"', end - 1);
            if (begin == std::string::npos) {
                std::printf("the key of %s is not here\n", name.c_str());
                return std::nullopt;
            }
            const auto key = Utils::from_base64(data.substr(begin + 1, end - begin - 1));
            return key.has_value() ? std::optional(key.value()) : std::nullopt;
        }
    };

    struct Starts {
        std::vector<EpochStartV1>         all;
        [[nodiscard]] const EpochStartV1& of(std::uint64_t epoch) const {
            return all.at(epoch - 1);
        }
        [[nodiscard]] std::optional<ThinEpochStarts> around(std::uint64_t epoch) const {
            return thin_epoch_starts(
                [this](std::uint64_t number) {
                    return number == 0 || number > all.size() ? std::nullopt : std::optional(of(number));
                },
                epoch);
        }
    };

    std::optional<Starts> read_starts(const fs::path& path) {
        const auto history = EpochHistory::load(path);
        if (!history.has_value())
            return std::nullopt;
        Starts     starts;
        const auto walked = history.value().visit([&](const EpochStartV1*, const EpochStartV1& start) {
            starts.all.push_back(start);
            return std::expected<void, ConsensusError> {};
        });
        return walked.has_value() ? std::optional(std::move(starts)) : std::nullopt;
    }

    bool prepare_thin_target(const fs::path& folder) {
        std::error_code error;
        if (fs::exists(folder, error)) {
            if (error || fs::is_symlink(folder, error) || !fs::is_directory(folder, error)
                || !fs::is_empty(folder, error) || error)
                return false;
        } else if (error || fs::is_symlink(folder, error)) {
            return false;
        }
        return fs::create_directories(folder / ThinFolderName, error) && !error;
    }

    int make(const fs::path& home, const fs::path& document_path, const fs::path& folder) {
        const auto document =
            MessagePack::deserialize<StartDocumentV1>(FileIo::read_all(document_path).value_or(""));
        const auto starts = read_starts(home / "consensus" / "epoch-history.msgpack");
        if (!document.has_value() || !starts.has_value() || starts->all.size() < 2 + ThinChoiceDelay)
            return fail("the start document or the epoch history cannot be read");
        auto light = LightClientVerifier::bootstrap(document.value());
        if (!light.has_value())
            return fail("the start document does not hold");
        for (std::size_t index = 1; index < starts->all.size(); ++index)
            if (const auto next = light.value().start_epoch(starts->all[index]); !next.has_value())
                return fail("the start of epoch " + std::to_string(index + 1)
                            + " does not hold: " + std::to_string(std::to_underlying(next.error())));
        std::printf("%zu epoch starts hold from the start document\n", starts->all.size());

        // A state before N can close records through N - 1 once a later epoch selects their samples.
        const auto start_hash = hash_start_document(document.value());
        std::optional<std::pair<AccountBalances, AccountNonces>> accounts;
        std::uint64_t                                            newest = starts->all.size() - ThinChoiceDelay;
        for (; newest >= 2; --newest) {
            const auto      path = home / "consensus" / ("base-state-" + std::to_string(newest) + ".msgpack");
            std::error_code error;
            if (!fs::is_regular_file(path, error))
                continue;
            const auto bytes = FileIo::read_all(path);
            if (!bytes.has_value())
                continue;
            const auto base = decode_base_state(bytes.value());
            if (!base.has_value() || base.value().protocol_version != ProtocolVersion
                || base.value().network_id != document.value().network_id
                || base.value().start_document_hash != start_hash || base.value().epoch != newest)
                continue;
            const auto& end     = starts->of(newest).previous_end.value().finalized_proposal;
            auto        decoded = unpack_balances(base.value().accounts, MaximumBaseStateAccounts);
            if (!decoded.has_value()
                || balance_snapshot_root(decoded.value().first, decoded.value().second)
                       != end.state.account_state_root)
                continue;
            accounts = std::move(decoded);
            break;
        }
        if (!accounts.has_value())
            return fail("no kept state matches a signed epoch end with a later sample choice");
        std::printf("using the kept state before epoch %llu\n", static_cast<unsigned long long>(newest));

        Pack::Registry packs(home / "dag" / "packs");
        packs.rescan();
        const HotSectionStore hot(home / "dag" / "hot" / "HotSections.db");
        const Key             key(home / "actors" / "actors");
        const auto            read_section = [&](std::uint64_t number) -> std::optional<Section> {
            const SectionId id(std::to_string(number));
            auto            bytes = packs.read_section(id);
            if (!bytes.has_value())
                bytes = hot.get(id);
            if (!bytes.has_value()) {
                std::printf("section %llu is not here\n", static_cast<unsigned long long>(number));
                return std::nullopt;
            }
            auto section = Json::deserialize<Section>(bytes.value());
            return section.has_value() ? std::optional(std::move(section.value())) : std::nullopt;
        };
        std::optional<std::pair<std::uint64_t, std::unique_ptr<SafetyStore>>> archive;
        const auto read_proofs = [&](std::uint64_t epoch, std::uint64_t height, std::size_t limit)
            -> std::expected<std::vector<FinalityProof>, ConsensusError> {
            if (!archive || archive->first != epoch) {
                archive.emplace(epoch,
                                std::make_unique<SafetyStore>(
                                    home / "consensus" / ("safety-epoch-" + std::to_string(epoch) + ".sqlite")));
                if (const auto opened = archive->second->open_past(); !opened.has_value())
                    return std::unexpected(opened.error());
            }
            return archive->second->load_finality_proofs_after(height, limit);
        };
        if (!prepare_thin_target(folder))
            return fail("make needs a new or empty destination directory");
        std::vector<ThinEpochV1> records;
        std::uint64_t            plain = 0, stored = 0, samples = 0;
        const auto               began = std::chrono::steady_clock::now();
        for (std::uint64_t epoch = 1; epoch < newest; ++epoch) {
            const auto around = starts->around(epoch);
            if (!around.has_value())
                return fail("no later epoch chooses the samples of epoch " + std::to_string(epoch));
            auto record =
                make_thin_epoch(document.value(), around.value(), read_section, std::cref(key), read_proofs);
            if (!record.has_value())
                return fail("epoch " + std::to_string(epoch) + ": "
                            + std::to_string(std::to_underlying(record.error())));
            if (thin_startup_sample_missing(document.value(), around.value(), record.value(), light.value())) {
                const auto evidence =
                    make_thin_startup_evidence(document.value(), around.value(), read_proofs, light.value());
                if (evidence.has_value()) {
                    if (!FileIo::write_atomic(folder / ThinFolderName / ThinStartupEvidenceName, evidence.value())
                             .has_value())
                        return fail("cannot write the startup finality proof");
                    std::printf("The archive proves that startup period %llu had no registered storage\n",
                                static_cast<unsigned long long>(
                                    thin_startup_period(document.value(), around.value()).value()));
                } else {
                    std::printf("The sampled startup period remains unconfirmed\n");
                }
            }
            const auto bytes  = encode_thin_epoch(record.value());
            const auto packed = Compression::compress(bytes.value(), {}, 19);
            if (!FileIo::write_atomic(folder / ThinFolderName / thin_record_name(epoch), packed.value())
                     .has_value())
                return fail("cannot write");
            plain += bytes.value().size();
            stored += packed.value().size();
            samples += record.value().samples.size();
            if (epoch % 10 == 0)
                std::printf("epoch %llu: sections %llu..%llu, %zu whole, %llu summed, sample %zu, %zu bytes\n",
                            static_cast<unsigned long long>(epoch),
                            static_cast<unsigned long long>(record.value().first_section),
                            static_cast<unsigned long long>(record.value().last_section),
                            record.value().transactions.size(),
                            static_cast<unsigned long long>(record.value().summed),
                            record.value().samples.size(),
                            packed.value().size());
            record.value().samples.clear();
            records.push_back(std::move(record.value()));
        }
        const auto before = thin_state_before(records, accounts.value().first, accounts.value().second);
        const auto state =
            before.has_value() ? pack_balances(before.value().balances, before.value().nonces) : std::nullopt;
        if (!state.has_value())
            return fail("the state before the records cannot be made");
        FileIo::write_atomic(folder / ThinFolderName / ThinOriginName,
                             std::string(state.value().begin(), state.value().end()));
        fs::copy_file(document_path, folder / "start.msgpack", fs::copy_options::overwrite_existing);
        fs::copy_file(home / "consensus" / "epoch-history.msgpack",
                      folder / "epoch-history.msgpack",
                      fs::copy_options::overwrite_existing);
        const auto took =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began);
        std::printf("%zu records in %lld s: %llu KB plain, %llu KB stored, state before %zu KB\n",
                    records.size(),
                    static_cast<long long>(took.count()),
                    static_cast<unsigned long long>(plain / 1000),
                    static_cast<unsigned long long>(stored / 1000),
                    state.value().size() / 1000);
        return 0;
    }

    int check(const fs::path& folder, bool check_proof_paths = false) {
        const auto began = std::chrono::steady_clock::now();
        const auto document =
            MessagePack::deserialize<StartDocumentV1>(FileIo::read_all(folder / "start.msgpack").value_or(""));
        const auto starts      = read_starts(folder / "epoch-history.msgpack");
        const auto state_bytes = FileIo::read_all(folder / ThinFolderName / ThinOriginName);
        if (!document.has_value() || !starts.has_value() || !state_bytes.has_value())
            return fail("the folder has no start document, epoch history or state");
        const auto start_hash = hash_start_document(document.value());
        std::printf("start document %s\n", start_hash.c_str());
        const auto pin = pinned_state_checkpoint();
        if (pin.has_value() && pin.value().start_document_hash != start_hash)
            return fail("the start document differs from the release checkpoint");

        const auto      thin       = folder / ThinFolderName;
        std::uint64_t   last_epoch = 0;
        std::error_code error;
        for (fs::directory_iterator entry(thin, error); !error && entry != fs::directory_iterator {};
             entry.increment(error)) {
            const auto       name   = entry->path().filename().string();
            std::string_view number = name;
            if (!number.starts_with("epoch-") || !number.ends_with(".thin"))
                continue;
            number.remove_prefix(6);
            number.remove_suffix(5);
            std::uint64_t epoch  = 0;
            const auto    parsed = std::from_chars(number.data(), number.data() + number.size(), epoch);
            if (parsed.ec != std::errc {} || parsed.ptr != number.data() + number.size() || epoch == 0
                || name != thin_record_name(epoch))
                return fail("invalid record name " + name);
            last_epoch = std::max(last_epoch, epoch);
        }
        if (error)
            return fail("the records directory cannot be read");
        if (last_epoch == 0)
            return fail("no epoch records");
        if (starts->all.size() <= 1 + ThinChoiceDelay || last_epoch > starts->all.size() - 1 - ThinChoiceDelay)
            return fail("the history does not prove a sample choice for epoch " + std::to_string(last_epoch));
        auto verify_through = last_epoch + 1 + ThinChoiceDelay;
        if (pin.has_value()) {
            if (pin.value().epoch >= starts->all.size())
                return fail("the history does not reach the release checkpoint");
            verify_through = std::max(verify_through, pin.value().epoch + 1);
        }

        const auto before =
            unpack_balances(std::vector<std::uint8_t>(state_bytes.value().begin(), state_bytes.value().end()),
                            MaximumBaseStateAccounts);
        auto light = LightClientVerifier::bootstrap(document.value());
        if (!before.has_value() || !light.has_value())
            return fail("the state or the start document does not hold");
        for (std::uint64_t epoch = 2; epoch <= verify_through; ++epoch) {
            const auto& start = starts->of(epoch);
            if (const auto next = light.value().start_epoch(start); !next.has_value())
                return fail("the start of epoch " + std::to_string(epoch)
                            + " does not hold: " + std::to_string(std::to_underlying(next.error())));
            if (pin.has_value() && epoch == pin.value().epoch + 1
                && !verify_state_checkpoint(pin.value(), start_hash, start).has_value())
                return fail("the epoch end differs from the release checkpoint");
        }

        std::optional<std::uint64_t> empty_startup_period;
        const auto                   startup_path   = thin / ThinStartupEvidenceName;
        const auto                   startup_exists = fs::exists(startup_path, error);
        if (error)
            return fail("the startup finality proof cannot be opened");
        if (startup_exists) {
            const auto bytes   = FileIo::read_all(startup_path);
            const auto initial = starts.value().around(1);
            if (!bytes.has_value() || !initial.has_value())
                return fail("the startup finality proof cannot be read");
            empty_startup_period =
                check_thin_startup_evidence(document.value(), initial.value(), bytes.value(), light.value());
            if (!empty_startup_period.has_value())
                return fail("the startup finality proof does not hold");
            if (check_proof_paths) {
                auto changed = MessagePack::deserialize<FinalityProof>(bytes.value());
                if (!changed.has_value() || changed.value().descendants.empty())
                    return fail("the startup finality proof cannot be read again");
                changed.value().descendants.front().batch.parent_time ^= 1;
                if (check_thin_startup_evidence(document.value(),
                                                initial.value(),
                                                MessagePack::serialize(changed.value()),
                                                light.value())
                        .has_value())
                    return fail("a startup proof with a changed first period time was accepted");
            }
        }

        ThinState state { .section  = starts->of(1).bootstrap.first_dag_section - 1,
                          .balances = before.value().first,
                          .nonces   = before.value().second };
        bool      path_checked = false;
        for (std::uint64_t epoch = 1; epoch <= last_epoch; ++epoch) {
            const auto file = FileIo::read_all(thin / thin_record_name(epoch));
            if (!file.has_value())
                return fail("the record of epoch " + std::to_string(epoch) + " is missing or unreadable");
            const auto plain  = Compression::decompress(file.value());
            const auto record = plain.has_value() ? decode_thin_epoch(plain.value())
                                                  : std::unexpected(ConsensusError::DataTooLarge);
            if (!record.has_value())
                return fail("the record of epoch " + std::to_string(epoch) + " cannot be read");
            const auto around = starts->around(epoch);
            if (!around.has_value())
                return fail("the epoch starts for epoch " + std::to_string(epoch) + " are incomplete");
            const auto& history = around.value().next.previous_end.value().finalized_proposal.state.proof_history;
            std::optional<ThinState> state_before;
            std::size_t              sample_index = 0;
            if (check_proof_paths && !path_checked && history.samples != 0 && !history.root.empty()) {
                const auto& samples = record.value().samples;
                const auto  sample  = std::ranges::find_if(samples, [](const auto& entry) {
                    return entry.membership.has_value() && !entry.membership.value().siblings.empty()
                           && !entry.membership.value().siblings.front().empty();
                });
                if (sample != samples.end()) {
                    sample_index = static_cast<std::size_t>(sample - samples.begin());
                    state_before = state;
                }
            }
            const auto proofs_before  = state.samples;
            const auto paused_before  = state.paused;
            const auto missing_before = state.missing;
            const auto startup_before = state.startup_unconfirmed;
            const auto followed =
                follow_thin_epoch(state, record.value(), document.value(), around.value(), light.value());
            if (!followed.has_value())
                return fail("epoch " + std::to_string(epoch)
                            + " does not hold: " + std::to_string(std::to_underlying(followed.error())));
            if (check_proof_paths && history.samples != 0) {
                const auto startup         = state.startup_unconfirmed - startup_before;
                const auto confirmed_empty = empty_startup_period.has_value() ? startup : 0;
                std::printf(
                    "samples epoch=%llu requested=%u candidates=%llu selected=%zu checked=%llu "
                    "paused=%llu empty=%llu missing=%llu startup_unconfirmed=%llu\n",
                    static_cast<unsigned long long>(epoch),
                    history.samples,
                    static_cast<unsigned long long>(thin_candidate_periods(document.value(), around.value())),
                    thin_choice(document.value(), around.value()).size(),
                    static_cast<unsigned long long>(state.samples - proofs_before),
                    static_cast<unsigned long long>(state.paused - paused_before),
                    static_cast<unsigned long long>(confirmed_empty),
                    static_cast<unsigned long long>(state.missing - missing_before - confirmed_empty),
                    static_cast<unsigned long long>(startup - confirmed_empty));
            }
            if (!state_before.has_value())
                continue;

            auto  changed        = record.value();
            auto& path           = changed.samples[sample_index].membership;
            auto& sibling        = path.value().siblings.front().front();
            sibling              = sibling == '0' ? '1' : '0';
            auto       candidate = state_before.value();
            const auto wrong_path =
                follow_thin_epoch(candidate, changed, document.value(), around.value(), light.value());
            if (wrong_path.has_value() || wrong_path.error() != ConsensusError::InvalidProof)
                return fail("the changed proof path did not return InvalidProof");

            path.reset();
            candidate = std::move(state_before.value());
            const auto missing_path =
                follow_thin_epoch(candidate, changed, document.value(), around.value(), light.value());
            if (missing_path.has_value() || missing_path.error() != ConsensusError::InvalidProof)
                return fail("the missing proof path did not return InvalidProof");

            std::printf(
                "PASS: epoch %llu checked the signed proof root and refused the changed and missing paths\n",
                static_cast<unsigned long long>(epoch));
            path_checked = true;
        }
        if (check_proof_paths && !path_checked)
            return fail("no signed proof root with a sample that has a nonempty path");
        const auto took =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
        std::printf(
            "PASS: %s\n",
            fmt::format("{} epochs to section {} in {} ms: {} accounts, {} requests with their signatures, {} "
                        "summed, rewards {}, {} periods paid, {} within pauses; {} proofs checked, {} chosen in a "
                        "pause, {} without a reason",
                        last_epoch,
                        state.section,
                        took.count(),
                        state.balances.size(),
                        state.transactions,
                        state.summed,
                        state.rewarded.to_string(),
                        state.periods,
                        state.skipped,
                        state.samples,
                        state.paused,
                        state.missing - (empty_startup_period.has_value() ? state.startup_unconfirmed : 0))
                .c_str());
        if (state.startup_unconfirmed != 0) {
            if (empty_startup_period.has_value())
                std::printf("Verified startup period %llu had no registered storage (%llu sampled slots)\n",
                            static_cast<unsigned long long>(empty_startup_period.value()),
                            static_cast<unsigned long long>(state.startup_unconfirmed));
            else
                std::printf("Samples without an explanation include %llu unconfirmed startup slots\n",
                            static_cast<unsigned long long>(state.startup_unconfirmed));
        }
        for (const auto& [account, count] : state.proven)
            std::printf("  %s proved its files in %llu of %llu periods\n",
                        account.to_string().c_str(),
                        static_cast<unsigned long long>(count),
                        static_cast<unsigned long long>(state.periods));
        const auto& last_header = starts->of(last_epoch + 1).previous_end.value().finalized_proposal.header;
        std::printf("checkpoint start_document_hash=%s epoch=%llu finalized_header_hash=%s\n",
                    start_hash.c_str(),
                    static_cast<unsigned long long>(last_epoch),
                    hash_header(last_header).c_str());
        return 0;
    }

    // Each lie changes one thing of the true records; a checker that takes one of them proves nothing
    int attack(const fs::path& folder) {
        const auto document =
            MessagePack::deserialize<StartDocumentV1>(FileIo::read_all(folder / "start.msgpack").value_or(""));
        const auto starts = read_starts(folder / "epoch-history.msgpack");
        const auto bytes  = FileIo::read_all(folder / ThinFolderName / ThinOriginName).value_or("");
        const auto before =
            unpack_balances(std::vector<std::uint8_t>(bytes.begin(), bytes.end()), MaximumBaseStateAccounts);
        auto                     light = LightClientVerifier::bootstrap(document.value());
        std::vector<ThinEpochV1> records;
        for (std::uint64_t epoch = 1; epoch < starts->all.size(); ++epoch) {
            const auto file = FileIo::read_all(folder / ThinFolderName / thin_record_name(epoch));
            if (!file.has_value())
                break;
            records.push_back(decode_thin_epoch(Compression::decompress(file.value()).value()).value());
            if (!light.value().start_epoch(starts->of(epoch + 1)).has_value())
                return fail("the epoch history does not hold");
        }
        const ThinState origin { .section  = starts->of(1).bootstrap.first_dag_section - 1,
                                 .balances = before.value().first,
                                 .nonces   = before.value().second };
        // Where the first lie was found, or zero when all records hold
        const auto walk = [&](const std::vector<ThinEpochV1>& chain,
                              const ThinState&                from) -> std::pair<std::uint64_t, int> {
            auto state = from;
            for (std::size_t index = 0; index < chain.size(); ++index) {
                const auto epoch    = index + 1;
                const auto followed = follow_thin_epoch(state,
                                                        chain[index],
                                                        document.value(),
                                                        starts->around(epoch).value(),
                                                        light.value());
                if (!followed.has_value())
                    return { epoch, std::to_underlying(followed.error()) };
            }
            return { 0, 0 };
        };
        if (walk(records, origin).first != 0)
            return fail("the true records do not hold");
        // Honest too: nobody proved anything in a sampled period of the past, and the last period is paid before
        // its time is over. Such a record was refused, and with it every later one
        ThinState late = origin;
        for (std::size_t index = 0; index + 1 < records.size(); ++index)
            if (!follow_thin_epoch(late,
                                   records[index],
                                   document.value(),
                                   starts->around(index + 1).value(),
                                   light.value())
                     .has_value())
                return fail("the true records do not hold one by one");
        late.opened += 1;
        late.periods -= 1;
        late.rewarded = {};
        for (const std::uint64_t unpaid : { 1, 2 }) {
            auto state          = late;
            state.missing       = unpaid;
            const auto followed = follow_thin_epoch(state,
                                                    records.back(),
                                                    document.value(),
                                                    starts->around(records.size()).value(),
                                                    light.value());
            if (followed.has_value() != (unpaid == 1))
                return fail(std::to_string(unpaid) + " sampled periods without a payment, one is possible");
        }
        const auto with = [&](auto test) {
            return static_cast<std::size_t>(std::ranges::find_if(records, test) - records.begin());
        };
        const auto busy     = with([](const auto& record) {
            return record.transactions.size() > 3;
        });
        const auto sampled  = with([](const auto& record) {
            return record.samples.size() >= ThinSamples && record.proven.size() > 3;
        });
        const auto paused   = with([](const auto& record) {
            return !record.pauses.empty();
        });
        const auto transfer = [&](const ThinEpochV1& record) {
            return static_cast<std::size_t>(std::ranges::find_if(record.transactions,
                                                                 [](const auto& transaction) {
                                                                     return transaction.type()
                                                                                == TransactionType::Regular
                                                                            && transaction.amount() > 0;
                                                                 })
                                            - record.transactions.begin());
        };
        if (busy == records.size() || sampled == records.size()
            || transfer(records[busy]) == records[busy].transactions.size())
            return fail("the records have no transfer or no sample to try");
        // A negative sum has no form at all, so a lie that needs one cannot be written
        bool       writable = true;
        const auto sums     = [&writable](ThinEpochV1& record, auto change) {
            auto parts = unpack_balances(record.sums, MaximumBaseStateAccounts).value();
            change(parts.first, parts.second);
            const auto packed = pack_balances(parts.first, parts.second);
            writable          = packed.has_value();
            if (writable)
                record.sums = packed.value();
        };
        // A clever liar leaves no key of an account that signs nothing any more
        const auto only_needed = [](ThinEpochV1& record) {
            std::set<ActorId> signers;
            for (const auto& transaction : record.transactions)
                signers.insert(transaction.sender());
            for (const auto& sample : record.samples)
                signers.insert(sample.proof.sender());
            std::erase_if(record.keys, [&](const auto& key) {
                return !signers.contains(key.first);
            });
        };
        using Records = std::vector<ThinEpochV1>;
        const std::vector<std::pair<std::string, std::function<void(Records&)>>> lies {
            { "a transfer is left out",
              [&](Records& chain) {
                  auto& all = chain[busy].transactions;
                  all.erase(all.begin() + static_cast<std::ptrdiff_t>(transfer(chain[busy])));
              } },
            { "a transfer stands twice",
              [&](Records& chain) {
                  auto& all = chain[busy].transactions;
                  all.insert(all.begin() + static_cast<std::ptrdiff_t>(transfer(chain[busy])),
                             all[transfer(chain[busy])]);
              } },
            { "a transfer goes to another account",
              [&](Records& chain) {
                  auto& one = chain[busy].transactions[transfer(chain[busy])];
                  one.set_receiver(one.sender());
                  one.update_hash();
              } },
            { "a transfer moves more",
              [&](Records& chain) {
                  auto& one = chain[busy].transactions[transfer(chain[busy])];
                  one.set_amount(one.amount() + one.amount());
                  one.update_hash();
              } },
            { "two requests change places",
              [&](Records& chain) {
                  auto& all = chain[busy].transactions;
                  std::swap(all.front(), all.back());
              } },
            { "a transfer is hidden in the rewards",
              [&](Records& chain) {
                  auto&      record = chain[busy];
                  const auto one    = record.transactions[transfer(record)];
                  record.transactions.erase(record.transactions.begin()
                                            + static_cast<std::ptrdiff_t>(transfer(record)));
                  sums(record, [&](auto& money, auto&) {
                      money[{ one.receiver(), ActorId {} }] += one.amount();
                      money[{ one.sender(), ActorId {} }] -= one.amount();
                  });
              } },
            { "a reward grows",
              [&](Records& chain) {
                  sums(chain[2], [](auto& money, auto&) {
                      money.begin()->second += BigNumberFloat::create("1").value();
                  });
              } },
            { "a reward goes to another account",
              [&](Records& chain) {
                  sums(chain[2], [](auto& money, auto&) {
                      const auto part = money.begin()->second;
                      money.erase(money.begin());
                      money.begin()->second += part;
                  });
              } },
            { "a reward in an unknown token",
              [&](Records& chain) {
                  sums(chain[2], [](auto& money, auto&) {
                      money[{ money.begin()->first.first, money.begin()->first.first }] =
                          BigNumberFloat::create("5").value();
                  });
              } },
            { "a request number is lower",
              [&](Records& chain) {
                  sums(chain[2], [](auto&, auto& numbers) {
                      --numbers.begin()->second;
                  });
              } },
            { "a request number is higher",
              [&](Records& chain) {
                  sums(chain[2], [](auto&, auto& numbers) {
                      ++numbers.begin()->second;
                  });
              } },
            { "an account that did nothing has a number",
              [&](Records& chain) {
                  sums(chain[2], [&](auto&, auto& numbers) {
                      numbers[document.value().network_id] = 7;
                  });
              } },
            { "a key of another account",
              [&](Records& chain) {
                  auto& keys = chain[busy].keys;
                  std::swap(keys.front().second, keys.back().second);
              } },
            { "one key too many",
              [&](Records& chain) {
                  chain[2].keys = chain[busy].keys;
              } },
            { "a key is missing",
              [&](Records& chain) {
                  chain[busy].keys.pop_back();
              } },
            { "a pause is left out",
              [&](Records& chain) {
                  chain[paused].pauses.clear();
              } },
            { "a pause that was not",
              [&](Records& chain) {
                  chain[paused + 4].pauses = chain[paused].pauses;
              } },
            { "a pause begins earlier",
              [&](Records& chain) {
                  chain[paused].pauses.back().before.batch.parent_time -= 300'000;
              } },
            { "something stands before the first block",
              [&](Records& chain) {
                  chain.front().pauses.front().before.batch.parent_time = 1;
              } },
            { "a pause stands twice",
              [&](Records& chain) {
                  chain[paused].pauses.push_back(chain[paused].pauses.back());
              } },
            { "one sample more is missing than explained",
              [&](Records& chain) {
                  for (std::size_t index = 0; index < 8; ++index) {
                      chain[index].samples.clear();
                      only_needed(chain[index]);
                  }
              } },
            { "three samples are left out",
              [&](Records& chain) {
                  chain[sampled].samples.clear();
                  chain[sampled + 1].samples.pop_back();
                  only_needed(chain[sampled]);
                  only_needed(chain[sampled + 1]);
              } },
            { "one sample of each second epoch is left out",
              [&](Records& chain) {
                  for (std::size_t index = 4; index < chain.size(); index += 2) {
                      chain[index].samples.pop_back();
                      only_needed(chain[index]);
                  }
              } },
            { "both samples of a late epoch are left out",
              [&](Records& chain) {
                  chain[chain.size() - 3].samples.clear();
                  only_needed(chain[chain.size() - 3]);
              } },
            { "a sample stands twice",
              [&](Records& chain) {
                  chain[sampled].samples.push_back(chain[sampled].samples.back());
              } },
            { "the samples change places",
              [&](Records& chain) {
                  std::swap(chain[sampled].samples.front(), chain[sampled].samples.back());
              } },
            { "a sample of another epoch",
              [&](Records& chain) {
                  chain[sampled].samples.front() = chain[sampled + 1].samples.front();
              } },
            { "the proof of another account",
              [&](Records& chain) {
                  std::swap(chain[sampled].samples.front().proof, chain[sampled].samples.back().proof);
              } },
            { "another proof under the hash of the true one",
              [&](Records& chain) {
                  // The hash is what the signed tree of the epoch holds: a proof made later must not borrow it
                  auto& proof = chain[sampled].samples.front().proof;
                  proof.set_timestamp(proof.timestamp() + 1);
              } },
            { "another settlement under the hash of the true one",
              [&](Records& chain) {
                  auto& settlement = chain[sampled].samples.front().settlement;
                  settlement.set_timestamp(settlement.timestamp() + 1);
              } },
            { "a proof with one byte changed",
              [&](Records& chain) {
                  auto& proof           = chain[sampled].samples.front().proof;
                  auto  meta            = proof.meta().value();
                  meta[meta.size() / 2] = meta[meta.size() / 2] == 'A' ? 'B' : 'A';
                  proof.set_meta(meta);
                  proof.update_hash();
              } },
            { "an account proved more often",
              [&](Records& chain) {
                  chain[sampled].proven.front().second = chain[sampled].periods + 1;
              } },
            { "more periods than the time allows",
              [&](Records& chain) {
                  chain[sampled].periods *= 2;
              } },
            { "a rewarded account proved nothing",
              [&](Records& chain) {
                  chain[sampled].proven.erase(chain[sampled].proven.begin());
              } },
            { "an epoch is missing",
              [&](Records& chain) {
                  chain.erase(chain.begin() + 5);
              } },
            { "two epochs change places",
              [&](Records& chain) {
                  std::swap(chain[5], chain[6]);
              } },
            { "an epoch is shorter",
              [&](Records& chain) {
                  chain[5].last_section -= 20;
              } },
            { "another network",
              [&](Records& chain) {
                  chain[5].network_id = ActorId {};
              } },
        };
        int taken = 0;
        for (const auto& [name, change] : lies) {
            auto chain = records;
            writable   = true;
            change(chain);
            if (!writable) {
                std::printf("%-45s cannot be written\n", name.c_str());
                continue;
            }
            const auto [epoch, error] = walk(chain, origin);
            std::printf("%-45s %s\n",
                        name.c_str(),
                        epoch == 0 ? "TAKEN"
                                   : fmt::format("refused at epoch {} (error {})", epoch, error).c_str());
            taken += epoch == 0 ? 1 : 0;
        }
        // An account that sends nothing in the first epoch: the number of any other one is replaced by its
        // requests
        const auto first = unpack_balances(records.front().sums, MaximumBaseStateAccounts).value().second;
        const auto idle  = std::ranges::find_if(origin.balances, [&](const auto& entry) {
                              return !first.contains(entry.first.first);
                          })->first.first;
        // The state at the start is not signed itself: the end of the first epoch proves it
        for (const bool nonce : { false, true }) {
            auto state = origin;
            if (nonce)
                state.nonces[idle] += 1;
            else
                state.balances.begin()->second += BigNumberFloat::create("1").value();
            const auto [epoch, error] = walk(records, state);
            std::printf("%-45s %s\n",
                        nonce ? "another request number at the start" : "another balance at the start",
                        epoch == 0 ? "TAKEN"
                                   : fmt::format("refused at epoch {} (error {})", epoch, error).c_str());
            taken += epoch == 0 ? 1 : 0;
        }
        std::printf("%s: %d of %zu lies taken\n", taken == 0 ? "PASS" : "FAIL", taken, lies.size() + 2);
        return taken == 0 ? 0 : 1;
    }

    // Keep a count and digest for each section with operations. Holding the texts took 45 GB on a real chain.
    struct Operations {
        std::uint64_t                 section = 0;
        std::uint64_t                 count   = 0;
        std::array<unsigned char, 32> digest { };

        bool operator==(const Operations&) const = default;
    };

    struct Known {
        // In order, from the original sections and the verified records.
        std::vector<Operations>  operations;
        std::uint64_t            first = 0, first_block = 0, tip = 0, blocks = 0, records = 0, older = 0;
        std::optional<Dag::Base> base;
        bool                     only_genesis = false;
        std::string              start_hash;
        // How often each row stands: equal transfers of one block are rows of their own
        std::map<std::string, std::uint64_t> indexed;
        std::string                          error;
    };

    std::string whole(const Transaction& transaction) {
        return Json::serialize(transaction);
    }

    void keep(std::vector<Operations>& operations, std::uint64_t section, const std::set<std::string>& texts) {
        if (texts.empty())
            return;
        Operations               kept { .section = section, .count = texts.size() };
        crypto_generichash_state state;
        crypto_generichash_init(&state, nullptr, 0, kept.digest.size());
        for (const auto& text : texts) {
            const std::uint64_t size = text.size();
            crypto_generichash_update(&state, reinterpret_cast<const unsigned char*>(&size), sizeof(size));
            crypto_generichash_update(&state, reinterpret_cast<const unsigned char*>(text.data()), text.size());
        }
        crypto_generichash_final(&state, kept.digest.data(), kept.digest.size());
        operations.push_back(kept);
    }

    bool read_table(const fs::path&                           file,
                    const std::string&                        query,
                    const std::function<void(sqlite3_stmt*)>& row) {
        sqlite3*      db        = nullptr;
        auto          status    = sqlite3_open_v2(file.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
        sqlite3_stmt* statement = nullptr;
        if (status == SQLITE_OK)
            status = sqlite3_prepare_v2(db, query.c_str(), -1, &statement, nullptr);
        if (status == SQLITE_OK) {
            for (status = sqlite3_step(statement); status == SQLITE_ROW; status = sqlite3_step(statement))
                row(statement);
        }
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return status == SQLITE_DONE;
    }

    Known read_node(const fs::path& home) {
        Known      known;
        const auto failed = [&](std::string reason) {
            known.error = std::move(reason);
            return std::move(known);
        };
        const auto consensus = home / "consensus";
        const auto starts    = read_starts(consensus / "epoch-history.msgpack");
        if (!starts.has_value() || starts->all.empty())
            return failed("no epoch history");
        const auto doc = ShadowConsensus::start_document(consensus, starts->of(1).validators.network_id);
        if (!doc.has_value())
            return failed("no verified start document");
        known.start_hash    = hash_start_document(doc.value());
        const auto& initial = starts->of(1);
        const auto  sets    = start_validator_sets(doc.value());
        if (!sets.has_value() || hash_validator_set(sets.value().first) != hash_validator_set(initial.validators)
            || hash_validator_set(sets.value().second) != hash_validator_set(initial.next_validators)
            || hash_epoch_bootstrap(make_start_bootstrap(doc.value(), sets.value().first))
                   != hash_epoch_bootstrap(initial.bootstrap))
            return failed("the first epoch differs from the start document");
        known.first = initial.bootstrap.first_dag_section;

        const auto      dag       = home / "dag";
        const auto      base_file = dag / "base.msgpack";
        std::error_code error;
        if (fs::exists(base_file, error)) {
            const auto bytes = FileIo::read_all(base_file);
            if (!bytes.has_value())
                return failed("the DAG base cannot be read");
            auto base = MessagePack::deserialize<Dag::Base>(bytes.value());
            if (!base.has_value() || base.value().section >= INT64_MAX || base.value().section < known.first
                || (base.value().prune_from != 0 && base.value().prune_from != known.first))
                return failed("invalid DAG base");
            known.base = std::move(base.value());
        } else if (error) {
            return failed("the DAG base cannot be found");
        }

        Pack::Registry packs(dag / "packs");
        packs.rescan();
        const HotSectionStore hot(dag / "hot" / "HotSections.db");
        if (!hot.is_open())
            return failed("the hot section store cannot be opened");
        const auto raise_tip = [&](const SectionId& section) {
            if (const auto number = section.to_int(); number.has_value() && number.value() >= 0)
                known.tip = std::max(known.tip, static_cast<std::uint64_t>(number.value()));
        };
        if (const auto hot_range = hot.bounds(); hot_range.has_value())
            raise_tip(hot_range.value().second);
        if (const auto packed = packs.coverage(); packed.has_value())
            raise_tip(packed.value().last);
        if (const auto committed = hot.committed_range(); committed.has_value())
            raise_tip(committed.value().second);
        if (const auto stored_range = FileIo::read_all(dag / "range"); stored_range.has_value()) {
            const auto range = Json::deserialize<SectionRange>(stored_range.value());
            if (!range.has_value())
                return failed("invalid DAG range");
            const auto last = SectionId::create(range.value().last);
            if (!last.has_value())
                return failed("invalid section in the DAG range");
            raise_tip(last.value());
        }

        const auto read_section = [&](std::uint64_t number) -> std::expected<Section, std::string> {
            const SectionId id(std::to_string(number));
            auto            bytes = hot.get(id);
            if (!bytes.has_value())
                bytes = packs.read_section(id);
            if (!bytes.has_value()) {
                const auto legacy = FileIo::read_all(dag / "hot" / std::to_string(number));
                if (legacy.has_value())
                    bytes = legacy.value();
            }
            if (!bytes.has_value())
                return std::unexpected("section " + std::to_string(number) + " is missing");
            auto section = Json::deserialize<Section>(bytes.value());
            if (!section.has_value())
                return std::unexpected("section " + std::to_string(number) + " cannot be read");
            return std::move(section.value());
        };

        // A state-started node can have only section zero from before the consensus. Pruning must leave the
        // earlier history in place on a node that had it.
        const bool imported =
            known.base.has_value() && fs::exists(consensus / "state-start.time", error) && !error;
        bool missing_older = false;
        for (std::uint64_t number = 0; number < known.first; ++number) {
            const auto section = read_section(number);
            if (!section.has_value()) {
                if (number == 0 || !imported)
                    return failed(section.error());
                missing_older = true;
                continue;
            }
            ++known.older;
            std::set<std::string> texts;
            for (const auto& transaction : section.value().transactions)
                texts.insert(whole(transaction));
            keep(known.operations, number, texts);
        }
        if (missing_older && known.older != 1)
            return failed("the history before consensus is incomplete");
        known.only_genesis = missing_older;

        known.first_block = known.first;
        if (known.base.has_value()) {
            const auto& base  = known.base.value();
            const auto  found = std::ranges::find_if(starts->all, [&](const auto& epoch) {
                return epoch.bootstrap.first_dag_section == base.section + 1;
            });
            if (found == starts->all.end() || found == starts->all.begin() || !found->previous_end.has_value())
                return failed("the DAG base does not end an epoch");
            const auto base_epoch = static_cast<std::uint64_t>(found - starts->all.begin());
            if (starts->all.size() - base_epoch <= ThinChoiceDelay)
                return failed("the history does not prove a sample choice for the DAG base epoch");

            auto light = LightClientVerifier::bootstrap(doc.value());
            if (!light.has_value())
                return failed("the epoch history cannot be checked");
            const auto pin            = pinned_state_checkpoint();
            auto       verify_through = base_epoch + 1 + ThinChoiceDelay;
            if (pin.has_value()) {
                if (pin.value().epoch >= starts->all.size())
                    return failed("the history does not reach the release checkpoint");
                verify_through = std::max(verify_through, pin.value().epoch + 1);
            }
            for (std::uint64_t epoch = 2; epoch <= verify_through; ++epoch) {
                const auto& start = starts->of(epoch);
                if (!light.value().start_epoch(start).has_value())
                    return failed("invalid signed start of epoch " + std::to_string(epoch));
                if (pin.has_value() && epoch == pin.value().epoch + 1
                    && !verify_state_checkpoint(pin.value(), known.start_hash, start).has_value())
                    return failed("the epoch end differs from the release checkpoint");
            }
            const auto& end      = found->previous_end.value().finalized_proposal;
            const auto  accounts = unpack_balances(base.accounts, MaximumBaseStateAccounts);
            if (!accounts.has_value() || end.header.dag_section != base.section
                || end.header.section_root != base.control
                || balance_snapshot_root(accounts.value().first, accounts.value().second)
                       != end.state.account_state_root)
                return failed("the DAG base differs from the signed epoch state");
            const auto closing = read_section(base.section);
            if (!closing.has_value())
                return failed(closing.error());
            if (base.section > known.tip)
                return failed("the DAG tip is before its base");

            const auto origin_bytes = FileIo::read_all(consensus / ThinFolderName / ThinOriginName);
            const auto origin       = origin_bytes.has_value()
                                          ? unpack_balances(std::vector<std::uint8_t>(origin_bytes.value().begin(),
                                                                                      origin_bytes.value().end()),
                                                            MaximumBaseStateAccounts)
                                          : std::nullopt;
            if (!origin.has_value())
                return failed("the initial state of the records cannot be read");
            ThinState state { .section  = known.first - 1,
                              .balances = origin.value().first,
                              .nonces   = origin.value().second };
            // Hot rows and packs can still contain sections below the base. The records define this range.
            for (std::uint64_t epoch = 1; epoch <= base_epoch; ++epoch) {
                const auto file   = FileIo::read_all(consensus / ThinFolderName / thin_record_name(epoch));
                const auto record = file.has_value()
                                        ? decode_thin_epoch(Compression::decompress(file.value()).value_or(""))
                                        : std::unexpected(ConsensusError::DataUnavailable);
                const auto around = starts->around(epoch);
                if (!record.has_value() || !around.has_value()
                    || !follow_thin_epoch(state, record.value(), doc.value(), around.value(), light.value())
                            .has_value())
                    return failed("the record of epoch " + std::to_string(epoch) + " is missing or invalid");
                ++known.records;
                // follow_thin_epoch verifies that the operations are ordered by section.
                auto                  number = record.value().first_section;
                std::set<std::string> texts;
                for (const auto& transaction : record.value().transactions) {
                    const auto at = static_cast<std::uint64_t>(transaction.section().to_int().value_or(0));
                    if (at != number) {
                        keep(known.operations, number, texts);
                        texts.clear();
                        number = at;
                    }
                    texts.insert(whole(transaction));
                }
                keep(known.operations, number, texts);
            }
            known.first_block = base.section + 1;
        }
        for (auto number = known.first_block; number <= known.tip; ++number) {
            const auto section = read_section(number);
            if (!section.has_value())
                return failed(section.error());
            ++known.blocks;
            std::set<std::string> texts;
            for (const auto& transaction : section.value().transactions)
                if (!only_summed(transaction))
                    texts.insert(whole(transaction));
            keep(known.operations, number, texts);
        }
        const auto text = [](sqlite3_stmt* statement, int column) {
            const auto* bytes = reinterpret_cast<const char*>(sqlite3_column_text(statement, column));
            return std::string(bytes != nullptr ? bytes : "");
        };
        if (!read_table(
                dag / "cache" / "ChainIndex.db",
                "SELECT t.section, hex(s.actor), hex(r.actor), t.type, t.timestamp, t.amount FROM tx_index t "
                "JOIN actors s ON "
                "s.id = t.sender JOIN actors r ON r.id = t.receiver WHERE t.type NOT IN (4, 6, 13, 14, 15, 16, "
                "17, 19, 20, 22)",
                [&](sqlite3_stmt* statement) {
                    std::string row;
                    for (int column = 0; column < 6; ++column)
                        row += text(statement, column) + ' ';
                    ++known.indexed[row];
                }))
            return failed("the chain index cannot be read");
        return known;
    }

    // The same questions to a node with all blocks and to one with records: every operation, every indexed
    // transfer
    int compare(const fs::path& full_home, const fs::path& thin_home) {
        const auto full = read_node(full_home);
        const auto thin = read_node(thin_home);
        for (const auto& [name, node] : { std::pair { "full", &full }, { "thin", &thin } }) {
            if (!node->error.empty())
                return fail(std::string(name) + ": " + node->error);
            unsigned long long operations = 0;
            for (const auto& section : node->operations)
                operations += section.count;
            std::printf(
                "%s: %llu sections before the consensus, %llu blocks from section %llu to %llu, %llu records, "
                "%llu "
                "operations, %zu indexed transfers\n",
                name,
                static_cast<unsigned long long>(node->older),
                static_cast<unsigned long long>(node->blocks),
                static_cast<unsigned long long>(node->first_block),
                static_cast<unsigned long long>(node->tip),
                static_cast<unsigned long long>(node->records),
                operations,
                node->indexed.size());
        }
        if (full.base.has_value() || !thin.base.has_value())
            return fail("compare requires an archive and a node with a DAG base");
        if (full.start_hash != thin.start_hash || full.first != thin.first)
            return fail("the nodes have different start documents");
        if (full.tip < thin.base.value().section)
            return fail("the archive ends before the verified DAG base");

        const auto tip     = std::min(full.tip, thin.tip);
        const auto covered = [&](std::uint64_t number) {
            return number <= tip && (!thin.only_genesis || number == 0 || number >= thin.first);
        };
        std::size_t different = 0, same = 0;
        auto        left = full.operations.begin(), right = thin.operations.begin();
        const auto  here = [&](const Known& node, const auto& at) {
            return at != node.operations.end() && at->section <= tip ? at->section
                                                                     : std::numeric_limits<std::uint64_t>::max();
        };
        while (true) {
            const auto of_full = here(full, left), of_thin = here(thin, right);
            const auto number = std::min(of_full, of_thin);
            if (number == std::numeric_limits<std::uint64_t>::max())
                break;
            if (covered(number)) {
                if (of_full == of_thin && *left == *right)
                    same += left->count;
                else if (++different <= 3)
                    std::printf("section %llu differs: %llu and %llu operations\n",
                                static_cast<unsigned long long>(number),
                                static_cast<unsigned long long>(of_full == number ? left->count : 0),
                                static_cast<unsigned long long>(of_thin == number ? right->count : 0));
            }
            left += of_full == number ? 1 : 0;
            right += of_thin == number ? 1 : 0;
        }
        std::size_t rows_lost = 0, rows_new = 0;
        const auto  row_section = [](const std::string& row) {
            return std::stoull(row.substr(0, row.find(' ')));
        };
        std::uint64_t rows_same = 0;
        for (const auto& [row, count] : full.indexed) {
            const auto found = thin.indexed.find(row);
            const auto here  = found == thin.indexed.end() ? 0 : found->second;
            if (covered(row_section(row))) {
                rows_same += std::min(count, here);
                rows_lost += count > here ? count - here : 0;
                rows_new += here > count ? here - count : 0;
            }
        }
        for (const auto& [row, count] : thin.indexed)
            rows_new += covered(row_section(row)) && !full.indexed.contains(row) ? count : 0;
        const bool equal = different == 0 && rows_lost == 0 && rows_new == 0;
        std::printf("%s: %s\n",
                    equal ? "PASS" : "FAIL",
                    fmt::format("{} operations are the same, {} sections differ; indexed transfers: {} the same, "
                                "{} lost, "
                                "{} too many",
                                same,
                                different,
                                rows_same,
                                rows_lost,
                                rows_new)
                        .c_str());
        if (equal)
            std::printf("verified history: floor=%llu tip=%llu\n",
                        static_cast<unsigned long long>(thin.base.value().section),
                        static_cast<unsigned long long>(tip));
        return equal ? 0 : 1;
    }

    // The first epochs of a folder, for the test in the suite
    int cut(const fs::path& folder, const fs::path& out, std::uint64_t epochs) {
        const auto starts = read_starts(folder / "epoch-history.msgpack");
        if (!starts.has_value() || starts.value().all.size() <= 1 + ThinChoiceDelay || epochs == 0
            || epochs > starts.value().all.size() - 1 - ThinChoiceDelay)
            return fail("the folder has fewer epochs, or the epoch count is zero");
        if (!prepare_thin_target(out))
            return fail("cut needs a new or empty destination directory");
        const auto needed = epochs + 1 + ThinChoiceDelay;
        EpochHistory history(out / "epoch-history.msgpack", starts.value().of(1));
        for (std::uint64_t epoch = 2; epoch <= needed; ++epoch)
            if (!history.append(starts.value().of(epoch)).has_value())
                return fail("the epoch history cannot be written");

        std::error_code error;
        if (!fs::copy_file(folder / "start.msgpack", out / "start.msgpack", error))
            return fail("the start document cannot be copied");
        const auto copy = [&](const std::string& name) {
            return fs::copy_file(folder / ThinFolderName / name, out / ThinFolderName / name, error);
        };
        if (!copy(ThinOriginName))
            return fail("the state before the records cannot be copied");
        for (std::uint64_t epoch = 1; epoch <= epochs; ++epoch)
            if (!copy(thin_record_name(epoch)))
                return fail("the record of epoch " + std::to_string(epoch) + " cannot be copied");
        const auto evidence     = folder / ThinFolderName / ThinStartupEvidenceName;
        const auto has_evidence = fs::exists(evidence, error);
        if (error || (has_evidence && !copy(ThinStartupEvidenceName)))
            return fail("the startup finality proof cannot be copied");
        return 0;
    }

} // namespace

int main(int argc, char* argv[]) {
    if (sodium_init() < 0)
        return 1;
    WireFormat::Scope canonical(WireFormat::Mode::Canonical);
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "make" && argc == 5)
        return make(argv[2], argv[3], argv[4]);
    if (mode == "check" && argc == 3)
        return check(argv[2]);
    if (mode == "check-proof-paths" && argc == 3)
        return check(argv[2], true);
    if (mode == "compare" && argc == 4)
        return compare(argv[2], argv[3]);
    if (mode == "cut" && argc == 5)
        return cut(argv[2], argv[3], std::stoull(argv[4]));
    // The test of the suite: the records hold, and no lie does
    if (mode == "test" && argc == 3) {
#ifndef EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION
        // The epochs come from a network of the two-fault profile: another build derives other participants
        return 77;
#endif
#ifdef EXTRACHAIN_EXPERIMENTAL_PROOF_ROOT
        constexpr std::uint64_t FixtureEpochs = 10;
        constexpr std::uint64_t FirstSigned   = EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH;
        if constexpr (FirstSigned <= FixtureEpochs) {
            const fs::path folder(argv[2]);
            const auto     document =
                MessagePack::deserialize<StartDocumentV1>(FileIo::read_all(folder / "start.msgpack").value_or(""));
            const auto starts = read_starts(folder / "epoch-history.msgpack");
            const auto origin = FileIo::read_all(folder / ThinFolderName / ThinOriginName);
            if (!document.has_value() || !starts.has_value() || !origin.has_value()
                || starts.value().all.size() < FirstSigned + 1 + ThinChoiceDelay)
                return fail("the legacy test fixture is incomplete");

            const auto before =
                unpack_balances(std::vector<std::uint8_t>(origin.value().begin(), origin.value().end()),
                                MaximumBaseStateAccounts);
            auto verifier = LightClientVerifier::bootstrap(document.value());
            if (!before.has_value() || !verifier.has_value())
                return fail("the legacy test fixture has an invalid origin");
            for (std::uint64_t epoch = 2; epoch <= FirstSigned + 1 + ThinChoiceDelay; ++epoch)
                if (!verifier.value().start_epoch(starts.value().of(epoch)).has_value())
                    return fail("the epoch signatures of the legacy test fixture do not hold");

            ThinState state { .section  = starts.value().of(1).bootstrap.first_dag_section - 1,
                              .balances = before.value().first,
                              .nonces   = before.value().second };
            for (std::uint64_t epoch = 1; epoch <= FirstSigned; ++epoch) {
                const auto file = FileIo::read_all(folder / ThinFolderName / thin_record_name(epoch));
                if (!file.has_value())
                    return fail("a record of the legacy test fixture cannot be read");
                const auto plain  = Compression::decompress(file.value());
                const auto record = plain.has_value() ? decode_thin_epoch(plain.value())
                                                      : std::unexpected(ConsensusError::InvalidProof);
                const auto around = starts.value().around(epoch);
                if (!record.has_value() || !around.has_value())
                    return fail("a record of the legacy test fixture cannot be read");
                const auto followed =
                    follow_thin_epoch(state, record.value(), document.value(), around.value(), verifier.value());
                if (epoch < FirstSigned) {
                    if (!followed.has_value())
                        return fail("the legacy test fixture was refused before proof root activation");
                    continue;
                }
                const auto& last = around.value().next.previous_end.value().finalized_proposal;
                if (last.state.proof_history.samples != 0 || !valid_proof_history(last.state.proof_history)
                    || configured_proof_samples(epoch) == 0 || followed.has_value()
                    || followed.error() != ConsensusError::InvalidProof)
                    return fail("the legacy test fixture did not return InvalidProof at proof root activation");
                std::printf(
                    "PASS: legacy fixture refused at epoch %llu because the signed storage proof root is "
                    "missing\n",
                    static_cast<unsigned long long>(epoch));
            }
            return 0;
        }
#endif
        return check(argv[2]) != 0 ? 1 : attack(argv[2]);
    }
    if (mode == "attack" && argc == 3)
        return attack(argv[2]);
    std::printf(
        "usage: %s make <public-data> <start document> <folder> | check <folder> | check-proof-paths <folder> "
        "| attack <folder> | compare "
        "<public-data with all blocks> <public-data with records>\n",
        argv[0]);
    return 64;
}
