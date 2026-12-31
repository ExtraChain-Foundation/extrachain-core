// Makes the thinned records of a stopped full node and checks them as a stranger would.
//   extrachain-thin-history make <public-data of a stopped node> <start document> <folder>
//   extrachain-thin-history check <folder>
// `check` reads the folder only: the start document, the epoch history, the state at the start and the records.
// The consensus folder of a node that thins its history is such a folder.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>

#include <sodium.h>
#include <sqlite3.h>

#include "chain/dag.h"
#include "chain/hot_section_store.h"
#include "chain/pack_registry.h"
#include "consensus/balance_snapshot.h"
#include "consensus/base_state.h"
#include "consensus/epoch_history.h"
#include "consensus/light_client.h"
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
        // The period of the group that stays whole, once the group is over
        [[nodiscard]] std::uint64_t sample(const StartDocumentV1& document, std::uint64_t epoch) const {
            const auto first = thin_group(epoch) * ThinSampleEpochs + 1;
            const auto after = first + ThinSampleEpochs;
            return after > all.size() ? UINT64_MAX : thin_sample_period(document, of(first), of(after));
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

    int make(const fs::path& home, const fs::path& document_path, const fs::path& folder) {
        const auto document =
            MessagePack::deserialize<StartDocumentV1>(FileIo::read_all(document_path).value_or(""));
        const auto starts = read_starts(home / "consensus" / "epoch-history.msgpack");
        if (!document.has_value() || !starts.has_value() || starts->all.size() < 3)
            return fail("the start document or the epoch history cannot be read");
        auto light = LightClientVerifier::bootstrap(document.value());
        if (!light.has_value())
            return fail("the start document does not hold");
        for (std::size_t index = 1; index < starts->all.size(); ++index)
            if (const auto next = light.value().start_epoch(starts->all[index]); !next.has_value())
                return fail("the start of epoch " + std::to_string(index + 1)
                            + " does not hold: " + std::to_string(std::to_underlying(next.error())));
        std::printf("%zu epoch starts hold from the start document\n", starts->all.size());

        // The newest kept state gives the way back to the state before the first record
        std::uint64_t newest = 0;
        for (const auto& entry : fs::directory_iterator(home / "consensus")) {
            const auto name = entry.path().filename().string();
            if (name.starts_with("base-state-"))
                newest = std::max<std::uint64_t>(newest, std::stoull(name.substr(11)));
        }
        if (newest < 2 || newest > starts->all.size())
            return fail("no kept state");
        const auto base_bytes =
            FileIo::read_all(home / "consensus" / ("base-state-" + std::to_string(newest) + ".msgpack"));
        const auto base = decode_base_state(base_bytes.value_or(""));
        const auto accounts =
            base.has_value() ? unpack_balances(base.value().accounts, MaximumBaseStateAccounts) : std::nullopt;
        if (!accounts.has_value())
            return fail("the kept state cannot be read");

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
        fs::create_directories(folder / ThinFolderName);
        std::vector<ThinEpochV1> records;
        std::uint64_t            plain = 0, stored = 0, samples = 0;
        const auto               began = std::chrono::steady_clock::now();
        for (std::uint64_t epoch = 1; epoch < newest; ++epoch) {
            const auto& start  = starts->of(epoch + 1);
            const auto  first  = starts->of(epoch).bootstrap.first_dag_section;
            auto        record = make_thin_epoch(document.value(),
                                          start,
                                          first,
                                          starts->sample(document.value(), epoch),
                                          read_section,
                                          std::cref(key));
            if (!record.has_value())
                return fail("epoch " + std::to_string(epoch) + ": "
                            + std::to_string(std::to_underlying(record.error())));
            const auto bytes  = encode_thin_epoch(record.value());
            const auto packed = Compression::compress(bytes.value(), {}, 19);
            if (!FileIo::write_atomic(folder / ThinFolderName / thin_record_name(epoch), packed.value())
                     .has_value())
                return fail("cannot write");
            plain += bytes.value().size();
            stored += packed.value().size();
            samples += record.value().sample.size();
            if (epoch % 10 == 0 || !record.value().sample.empty())
                std::printf("epoch %llu: sections %llu..%llu, %zu whole, %llu summed, sample %zu, %zu bytes\n",
                            static_cast<unsigned long long>(epoch),
                            static_cast<unsigned long long>(record.value().first_section),
                            static_cast<unsigned long long>(record.value().last_section),
                            record.value().transactions.size(),
                            static_cast<unsigned long long>(record.value().summed),
                            record.value().sample.size(),
                            packed.value().size());
            record.value().sample.clear();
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

    int check(const fs::path& folder) {
        const auto began = std::chrono::steady_clock::now();
        const auto document =
            MessagePack::deserialize<StartDocumentV1>(FileIo::read_all(folder / "start.msgpack").value_or(""));
        const auto starts      = read_starts(folder / "epoch-history.msgpack");
        const auto state_bytes = FileIo::read_all(folder / ThinFolderName / ThinOriginName);
        if (!document.has_value() || !starts.has_value() || !state_bytes.has_value())
            return fail("the folder has no start document, epoch history or state");
        std::printf("start document %s\n", hash_start_document(document.value()).c_str());
        const auto before =
            unpack_balances(std::vector<std::uint8_t>(state_bytes.value().begin(), state_bytes.value().end()),
                            MaximumBaseStateAccounts);
        auto light = LightClientVerifier::bootstrap(document.value());
        if (!before.has_value() || !light.has_value())
            return fail("the state or the start document does not hold");
        ThinState     state { .section  = starts->of(1).bootstrap.first_dag_section - 1,
                              .balances = before.value().first,
                              .nonces   = before.value().second };
        std::uint64_t epoch = 1;
        for (; epoch < starts->all.size(); ++epoch) {
            const auto& start = starts->of(epoch + 1);
            const auto  file  = FileIo::read_all(folder / ThinFolderName / thin_record_name(epoch));
            if (!file.has_value())
                break;
            const auto plain  = Compression::decompress(file.value());
            const auto record = plain.has_value() ? decode_thin_epoch(plain.value())
                                                  : std::unexpected(ConsensusError::DataTooLarge);
            if (!record.has_value())
                return fail("the record of epoch " + std::to_string(epoch) + " cannot be read");
            if (const auto next = light.value().start_epoch(start); !next.has_value())
                return fail("the participants of epoch " + std::to_string(epoch) + " did not sign its end");
            const auto followed = follow_thin_epoch(state,
                                                    record.value(),
                                                    document.value(),
                                                    start,
                                                    starts->sample(document.value(), epoch),
                                                    light.value());
            if (!followed.has_value())
                return fail("epoch " + std::to_string(epoch)
                            + " does not hold: " + std::to_string(std::to_underlying(followed.error())));
        }
        const auto took =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
        std::printf(
            "PASS: %llu epochs to section %llu in %lld ms: %zu accounts, %llu requests with their signatures, "
            "%llu summed, rewards %s, whole periods %llu\n",
            static_cast<unsigned long long>(epoch - 1),
            static_cast<unsigned long long>(state.section),
            static_cast<long long>(took.count()),
            state.balances.size(),
            static_cast<unsigned long long>(state.transactions),
            static_cast<unsigned long long>(state.summed),
            state.rewarded.to_string().c_str(),
            static_cast<unsigned long long>(state.samples));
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
                                                        starts->of(epoch + 1),
                                                        starts->sample(document.value(), epoch),
                                                        light.value());
                if (!followed.has_value())
                    return { epoch, std::to_underlying(followed.error()) };
            }
            return { 0, 0 };
        };
        if (walk(records, origin).first != 0)
            return fail("the true records do not hold");
        const auto with = [&](auto test) {
            return static_cast<std::size_t>(std::ranges::find_if(records, test) - records.begin());
        };
        const auto busy     = with([](const auto& record) {
            return record.transactions.size() > 3;
        });
        const auto sampled  = with([](const auto& record) {
            return record.sample.size() > 3;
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
            return fail("the records have no transfer or no whole period to try");
        const auto sums = [](ThinEpochV1& record, auto change) {
            auto parts = unpack_balances(record.sums, MaximumBaseStateAccounts).value();
            change(parts.first, parts.second);
            record.sums = pack_balances(parts.first, parts.second).value();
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
            { "a proof of the whole period is missing",
              [&](Records& chain) {
                  chain[sampled].sample.erase(chain[sampled].sample.begin());
              } },
            { "a proof of the whole period stands twice",
              [&](Records& chain) {
                  chain[sampled].sample.insert(chain[sampled].sample.begin(), chain[sampled].sample.front());
              } },
            { "the whole period is another one",
              [&](Records& chain) {
                  const auto other = std::ranges::find_if(chain.begin() + static_cast<std::ptrdiff_t>(sampled) + 1,
                                                          chain.end(),
                                                          [](const auto& record) {
                                                              return !record.sample.empty();
                                                          });
                  std::swap(chain[sampled].sample, other->sample);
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
                  chain[5].network_id = chain[busy].transactions[transfer(chain[busy])].sender();
              } },
        };
        int taken = 0;
        for (const auto& [name, change] : lies) {
            auto chain = records;
            change(chain);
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
    if (mode == "attack" && argc == 3)
        return attack(argv[2]);
    std::printf("usage: %s make <public-data> <start document> <folder> | check <folder> | attack <folder>\n",
                argv[0]);
    return 64;
}
