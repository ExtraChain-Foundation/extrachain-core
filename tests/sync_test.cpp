/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

// Deterministic synchronization tests. No live networking — each test drives the
// real sync code paths directly so it is reproducible and fast:
//   * pack-sync data path  : Registry::read_raw -> install_raw (what
//                            network_pack_request / network_pack_data_response do)
//   * wire format          : Legacy(hex) vs Canonical(decimal) round-trips, the
//                            mechanism that keeps new<->legacy peers interoperable
//   * migration            : a legacy hex section -> decimal on disk, with the
//                            transaction signature still verifying afterwards

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>
#include <sqlite3.h>

#include "chain/actor.h"
#include "chain/dag.h" // Section
#include "chain/dag_migration.h"
#include "chain/hot_section_store.h"
#include "chain/pack.h"
#include "chain/pack_registry.h"
#include "chain/transaction.h"
#include "chat/chat.h"
#include "dfs/name_validator.h"
#include "dfs/dfs_vector.h"
#include "encryption/encryption_tools.h"
#include "network/isocket_service.h"
#include "network/message_body.h"
#include "network/wire_format.h"
#include "utils/bignumber.h"
#include "utils/bignumber_float.h"
#include "utils/compression.h"
#include "utils/db_connector.h"
#include "utils/exc_logs.h"
#include "utils/exc_utils.h"
#include "utils/file_io.h"
#include "test_support.h"

namespace {

    // Build a server-side registry holding `pack_count` packs of `per_pack` sections,
    // section ids contiguous from 0. Section payload is a small JSON-ish blob whose
    // content is deterministic per id.
    std::filesystem::path make_server_packs(const std::filesystem::path &dir, int pack_count, int per_pack) {
        std::filesystem::remove_all(dir);
        Pack::Registry reg(dir);
        for (int p = 0; p < pack_count; ++p) {
            std::map<SectionId, std::string> sections;
            for (int i = 0; i < per_pack; ++i) {
                int sid = p * per_pack + i;
                sections.emplace(SectionId(sid), "sec-" + std::to_string(sid));
            }
            auto w = reg.create_pack(static_cast<Pack::PackId>(p), sections);
            if (!w.has_value())
                return {};
        }
        return dir;
    }

} // namespace

class SyncTest {
public:
    void actorIdUsesCanonicalCoreRepresentation() {
        const ActorId actor_id("abc");
        TEST_REQUIRE_EQ(actor_id.to_string().size(), ActorId::SIZE);
        TEST_REQUIRE(actor_id.to_string().ends_with("abc"));
        TEST_REQUIRE(!ActorId::create(std::string(ActorId::SIZE + 1, 'a')).has_value());
        TEST_REQUIRE(!ActorId::create("ABC").has_value());
        TEST_REQUIRE(ActorId(std::string(ActorId::SIZE + 1, 'a')).is_zero());
        TEST_REQUIRE(ActorId("ABC").is_zero());
    }

    void hashModuleKeepsBlake3WireValue() {
        constexpr auto Expected = "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85";
        TEST_REQUIRE_EQ(Utils::calculate_hash(std::string("abc")), std::string(Expected));
        TEST_REQUIRE_EQ(Utils::calculate_hash_bytes("abc", 3), std::string(Expected));

        const auto root = std::filesystem::temp_directory_path() / "extrachain-hash-module-test";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        const auto file_path = root / "content";
        std::ofstream(file_path, std::ios::binary) << "abc";

        const auto path = FsPath::create(file_path.string());
        TEST_REQUIRE(path.has_value());
        const auto file_hash = Utils::calculate_hash_file(*path);
        TEST_REQUIRE(file_hash.has_value());
        TEST_REQUIRE_EQ(*file_hash, std::string(Expected));

        const auto missing_path = FsPath::create((root / "missing").string());
        TEST_REQUIRE(missing_path.has_value());
        const auto missing_hash = Utils::calculate_hash_file(*missing_path);
        TEST_REQUIRE(!missing_hash.has_value());
        TEST_REQUIRE_EQ(missing_hash.error(), Utils::FileHashError::FileNotFound);
        std::filesystem::remove_all(root);
    }

    void actorJsonKeepsCompactStorageFormat() {
        PublicKey public_key {};
        public_key[0] = 1;

        Actor<KeyPublic> actor;
        const auto       actor_id =
            ActorId::create(Utils::calculate_hash(ByteArray(public_key).toString(), Utils::HashAlgorithm::Blake3)
                                .substr(0, ActorId::SIZE));
        TEST_REQUIRE(actor_id.has_value());
        actor.set_id(actor_id.value());
        actor.set_type(ActorType::Service);
        actor.set_public_key(public_key);

        const auto Expected =
            "[\"" + actor.id().to_string() + R"(",2,"AQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"])";
        const auto encoded = actor.toJson();
        TEST_REQUIRE_EQ(encoded, std::string(Expected));

        const auto restored = Actor<KeyPublic>::fromJson(encoded);
        TEST_REQUIRE_EQ(restored.id(), actor.id());
        TEST_REQUIRE_EQ(restored.type(), actor.type());
        TEST_REQUIRE_EQ(restored.key().public_key(), actor.key().public_key());

        PrivateKey private_key {};
        private_key[0] = 2;
        Actor<KeyPrivate> private_actor;
        private_actor.set_id(actor.id());
        private_actor.set_type(actor.type());
        private_actor.set_secret_key(private_key, public_key);
        const auto restored_private = Actor<KeyPrivate>::fromJson(private_actor.toJson());
        TEST_REQUIRE_EQ(restored_private.id(), private_actor.id());
        TEST_REQUIRE_EQ(restored_private.key().public_key(), public_key);
        TEST_REQUIRE_EQ(restored_private.key().secret_key(), private_key);

        TEST_REQUIRE(Actor<KeyPublic>::fromJson("").empty());
        TEST_REQUIRE(Actor<KeyPublic>::fromJson("not-json").empty());
        TEST_REQUIRE(!Json::deserialize<PublicKey>(std::string(R"("%%invalid%%")")).has_value());
        TEST_REQUIRE(!Json::deserialize<PublicKey>(std::string(R"("AQ")")).has_value());
        TEST_REQUIRE(
            Actor<KeyPublic>::fromJson(R"(["abc",8,"AQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"])").empty());
        TEST_REQUIRE(Actor<KeyPublic>::fromJson(R"(["abc",2,"AQ"])").empty());
    }

    void transactionAdmissionClosesAtCacheBoundary() {
        TEST_REQUIRE(transaction_section_is_open(SectionId(14), SectionId(0)));
        TEST_REQUIRE(!transaction_section_is_open(SectionId(15), SectionId(0)));
        TEST_REQUIRE(!transaction_section_is_open(SectionId(30), SectionId(15)));
        TEST_REQUIRE(transaction_section_is_open(SectionId(30), SectionId(16)));
        TEST_REQUIRE(transaction_section_is_open(SectionId(30), SectionId(45)));
        TEST_REQUIRE(!transaction_section_is_open(SectionId(30), SectionId(46)));
    }

    void controlHashUsesOnlyClosedIntervals() {
        TEST_REQUIRE_EQ(control_interval_end(SectionId(0)), SectionId(0));
        TEST_REQUIRE_EQ(control_interval_end(SectionId(1)), SectionId(20));
        TEST_REQUIRE_EQ(control_interval_end(SectionId(21)), SectionId(40));

        TEST_REQUIRE(control_interval_is_closed(SectionId(0), SectionId(0), SectionId(0)));
        TEST_REQUIRE(!control_interval_is_closed(SectionId(1), SectionId(19), SectionId(19)));
        TEST_REQUIRE(!control_interval_is_closed(SectionId(1), SectionId(20), SectionId(19)));
        TEST_REQUIRE(control_interval_is_closed(SectionId(1), SectionId(20), SectionId(20)));
        TEST_REQUIRE(!control_interval_is_closed(SectionId(21), SectionId(40), SectionId(39)));
        TEST_REQUIRE(control_interval_is_closed(SectionId(21), SectionId(40), SectionId(40)));
    }

    void vectorRevisionOrderIsIndependentOfDeliveryOrder() {
        const DbRow older { { "timestamp", "100" }, { "value", "old" } };
        const DbRow newer { { "timestamp", "101" }, { "value", "new" } };
        TEST_REQUIRE(DfsVector::compare_row_revisions(older, newer) < 0);
        TEST_REQUIRE(DfsVector::compare_row_revisions(newer, older) > 0);

        const DbRow same_a { { "timestamp", "101" }, { "value", "A" }, { "status", "1" } };
        const DbRow same_b { { "status", "1" }, { "value", "B" }, { "timestamp", "101" } };
        const auto  forward = DfsVector::compare_row_revisions(same_a, same_b);
        const auto  reverse = DfsVector::compare_row_revisions(same_b, same_a);
        TEST_REQUIRE(forward != 0);
        TEST_REQUIRE_EQ(forward, -reverse);

        const DbRow same_a_reordered { { "value", "A" }, { "status", "1" }, { "timestamp", "101" } };
        TEST_REQUIRE_EQ(DfsVector::compare_row_revisions(same_a, same_a_reordered), 0);
    }

    void dagBatchCapabilityIsOptional() {
        SocketService::HandshakeMessage current {
            .network_id   = "network",
            .version      = "0.25.0",
            .identifier   = "node-a",
            .dag_version  = CURRENT_DAG_VERSION,
            .node_version = "0.26.0",
            .capabilities = std::set<std::string> { std::string(DAG_TX_BATCH_CAPABILITY) },
        };
        auto encoded = Json::serialize(current);
        auto decoded = Json::deserialize<SocketService::HandshakeMessage>(encoded);
        TEST_REQUIRE(decoded.has_value());
        TEST_REQUIRE(decoded.value().capabilities.has_value());
        TEST_REQUIRE(decoded.value().capabilities.value().contains(std::string(DAG_TX_BATCH_CAPABILITY)));

        current.capabilities = std::nullopt;
        encoded              = Json::serialize(current);
        decoded              = Json::deserialize<SocketService::HandshakeMessage>(encoded);
        TEST_REQUIRE(decoded.has_value());
        TEST_REQUIRE(!decoded.value().capabilities.has_value());
    }

    void dagTransactionBatchRoundTrips() {
        Transaction first;
        first.set_section(SectionId(21));
        first.set_amount(BigNumberFloat("1"));
        first.set_type(TransactionType::Reward);

        Transaction second;
        second.set_section(SectionId(22));
        second.set_amount(BigNumberFloat("2"));
        second.set_type(TransactionType::Reward);

        const DagTransactionBatch batch { .transactions = { first, second } };
        const auto                encoded = MessagePack::serialize(batch);
        const auto                decoded = MessagePack::deserialize<DagTransactionBatch>(encoded);
        TEST_REQUIRE(decoded.has_value());
        TEST_REQUIRE_EQ(decoded.value().transactions.size(), std::size_t(2));
        TEST_REQUIRE_EQ(decoded.value().transactions[0].section(), SectionId(21));
        TEST_REQUIRE_EQ(decoded.value().transactions[1].section(), SectionId(22));
    }

    // ----- Pack-sync data path ------------------------------------------------

    // The exact transfer a syncing node performs: server serialises each pack
    // with read_raw(); the client validates+installs it with install_raw(), then
    // must be able to read every section back identically.
    void packSyncTransfersAllSections() {
        auto server_dir = std::filesystem::temp_directory_path() / "exc_sync_server";
        auto client_dir = std::filesystem::temp_directory_path() / "exc_sync_client";
        std::filesystem::remove_all(client_dir);

        const int packs = 3, per_pack = 100;
        TEST_REQUIRE(!make_server_packs(server_dir, packs, per_pack).empty());

        Pack::Registry server(server_dir);
        server.rescan();
        Pack::Registry client(client_dir, 1);

        // Client learns which packs exist (network_pack_list_response uses spans()).
        auto spans = server.spans();
        TEST_REQUIRE_EQ(spans.size(), static_cast<std::size_t>(packs));

        // Transfer each missing pack: read_raw on server -> install_raw on client.
        for (const auto &s : spans) {
            auto raw = server.read_raw(s.id);
            TEST_REQUIRE_MESSAGE(raw.has_value(), "server read_raw failed");
            auto inst = client.install_raw(s.id, *raw);
            TEST_REQUIRE_MESSAGE(inst.has_value(), "client install_raw failed");
        }

        // Client now holds the full history and reads it identically.
        for (int sid = 0; sid < packs * per_pack; ++sid) {
            auto got = client.read_section(SectionId(sid));
            TEST_REQUIRE_MESSAGE(got.has_value(), std::string("client missing section ") + std::to_string(sid));
            TEST_REQUIRE_EQ(*got, std::string("sec-") + std::to_string(sid));
        }

        auto reopened = client.read_section(SectionId(0));
        TEST_REQUIRE(reopened.has_value());
        TEST_REQUIRE_EQ(*reopened, std::string("sec-0"));

        Pack::Registry zero_sized_cache(client_dir, 0);
        zero_sized_cache.rescan();
        TEST_REQUIRE(zero_sized_cache.read_section(SectionId(0)).has_value());
        TEST_REQUIRE(zero_sized_cache.read_section(SectionId(per_pack)).has_value());
        TEST_REQUIRE(zero_sized_cache.read_section(SectionId(0)).has_value());

        // Coverage matches the server.
        auto cov = client.coverage();
        TEST_REQUIRE(cov.has_value());
        TEST_REQUIRE_EQ(cov->first, SectionId(0));
        TEST_REQUIRE_EQ(cov->last, SectionId(packs * per_pack - 1));

        std::filesystem::remove_all(server_dir);
        std::filesystem::remove_all(client_dir);
    }

    // install_raw must reject a corrupt payload (it validates by opening) and a
    // payload whose embedded id disagrees with the requested id — a peer must not
    // be able to poison the local store.
    void packSyncRejectsBadPayloads() {
        auto server_dir = std::filesystem::temp_directory_path() / "exc_sync_bad_server";
        auto client_dir = std::filesystem::temp_directory_path() / "exc_sync_bad_client";
        TEST_REQUIRE(!make_server_packs(server_dir, 1, 50).empty());

        Pack::Registry server(server_dir);
        server.rescan();
        Pack::Registry client(client_dir);

        auto raw = server.read_raw(0);
        TEST_REQUIRE(raw.has_value());

        // Corrupt the bytes -> checksum/format check must fail, nothing installed.
        std::string corrupt = *raw;
        corrupt[corrupt.size() / 2] ^= 0xFF;
        TEST_REQUIRE(!client.install_raw(0, corrupt).has_value());
        TEST_REQUIRE(!client.read_section(SectionId(0)).has_value());

        // Valid bytes but wrong id -> rejected (embedded id != requested id).
        TEST_REQUIRE(!client.install_raw(999, *raw).has_value());

        // A caller can apply chain-level checks before the pack becomes visible.
        TEST_REQUIRE(!client
                          .install_raw(0,
                                       *raw,
                                       [](const Pack::Reader &) {
                                           return false;
                                       })
                          .has_value());
        TEST_REQUIRE(!client.read_section(SectionId(0)).has_value());

        // The honest install still works afterwards.
        TEST_REQUIRE(client.install_raw(0, *raw).has_value());
        TEST_REQUIRE(client.read_section(SectionId(0)).has_value());

        std::filesystem::remove_all(server_dir);
        std::filesystem::remove_all(client_dir);
    }

    void packSyncInstallsOutOfOrderChunks() {
        auto server_dir = std::filesystem::temp_directory_path() / "exc_sync_window_server";
        auto client_dir = std::filesystem::temp_directory_path() / "exc_sync_window_client";
        std::filesystem::remove_all(client_dir);
        TEST_REQUIRE(!make_server_packs(server_dir, 1, 2000).empty());

        Pack::Registry server(server_dir);
        server.rescan();
        Pack::Registry client(client_dir);
        auto           raw = server.read_raw(0);
        TEST_REQUIRE(raw.has_value());

        const std::size_t chunk_size = std::max<std::size_t>(1, (raw->size() + 3) / 4);
        auto              first_size = std::min(chunk_size, raw->size());
        TEST_REQUIRE(client.install_chunk(0, 0, std::string_view(*raw).substr(0, first_size), false).has_value());

        std::vector<std::size_t> offsets;
        for (std::size_t offset = chunk_size; offset < raw->size(); offset += chunk_size) {
            offsets.push_back(offset);
        }
        std::ranges::reverse(offsets);
        for (const auto offset : offsets) {
            auto size = std::min(chunk_size, raw->size() - offset);
            TEST_REQUIRE(
                client.install_chunk(0, offset, std::string_view(*raw).substr(offset, size), false).has_value());
        }
        TEST_REQUIRE(client.install_chunk(0, raw->size(), {}, true).has_value());
        TEST_REQUIRE_EQ(client.read_section(SectionId(0)), std::optional<std::string>("sec-0"));
        TEST_REQUIRE_EQ(client.read_section(SectionId(1999)), std::optional<std::string>("sec-1999"));

        std::filesystem::remove_all(server_dir);
        std::filesystem::remove_all(client_dir);
    }

    void packWriterRejectsOversizedSectionRange() {
        const auto path = std::filesystem::temp_directory_path() / "exc_oversized_range.pack";
        std::filesystem::remove(path);

        std::map<SectionId, std::string> sections;
        for (std::size_t section = 0; section <= Pack::SECTIONS_PER_PACK; ++section) {
            sections.emplace(SectionId(static_cast<long long>(section)), "section");
        }

        const auto result = Pack::write(path, 0, sections);
        TEST_REQUIRE(!result.has_value());
        TEST_REQUIRE_EQ(result.error(), Pack::Error::InvalidFormat);
        TEST_REQUIRE(!std::filesystem::exists(path));
    }

    void packWriterSupportsLargeHistory() {
        const auto path    = std::filesystem::temp_directory_path() / "exc_large_history.pack";
        const auto payload = [](const SectionId &id) {
            return id.to_string() + std::string(28 * 1024, 'x');
        };
        std::size_t reads = 0;
        TEST_REQUIRE(Pack::write(path,
                                 0,
                                 SectionId(0),
                                 SectionId(9999),
                                 [&](const SectionId &id) -> std::optional<std::string> {
                                     TEST_REQUIRE_EQ(id, SectionId(reads));
                                     ++reads;
                                     return payload(id);
                                 })
                         .has_value());
        TEST_REQUIRE_EQ(reads, Pack::SECTIONS_PER_PACK);
        const auto reader = Pack::Reader::open(path);
        TEST_REQUIRE(reader.has_value());
        for (std::size_t first = 0; first < Pack::SECTIONS_PER_PACK; first += Pack::SECTIONS_PER_FRAME) {
            const auto last = std::min(first + Pack::SECTIONS_PER_FRAME, Pack::SECTIONS_PER_PACK) - 1;
            const auto rows = reader.value().read_range(SectionId(first), SectionId(last));
            TEST_REQUIRE_EQ(rows.size(), last - first + 1);
            for (const auto &[id, bytes] : rows)
                TEST_REQUIRE_EQ(bytes, payload(id));
        }
        TEST_REQUIRE(reader.value().read_range(SectionId(0), SectionId(9999)).empty());
        TEST_REQUIRE_EQ(reader.value().read(SectionId(9999)),
                        std::optional<std::string>(payload(SectionId(9999))));
        const auto missing = Pack::write(path,
                                         0,
                                         SectionId(0),
                                         SectionId(40),
                                         [&](const SectionId &id) -> std::optional<std::string> {
                                             if (id == SectionId(35))
                                                 return std::nullopt;
                                             return payload(id);
                                         });
        TEST_REQUIRE(!missing.has_value());
        TEST_REQUIRE_EQ(missing.error(), Pack::Error::ReadFailed);
        const auto unchanged = Pack::Reader::open(path);
        TEST_REQUIRE(unchanged.has_value());
        TEST_REQUIRE_EQ(unchanged.value().count(), Pack::SECTIONS_PER_PACK);
        const auto oversized =
            Pack::write(path, 0, SectionId(0), SectionId(0), [](const SectionId &) -> std::optional<std::string> {
                return std::string(64 * 1024 * 1024, 'x');
            });
        TEST_REQUIRE(!oversized.has_value());
        TEST_REQUIRE_EQ(oversized.error(), Pack::Error::InvalidFormat);
        std::filesystem::remove(path);
    }

    void hotSectionStorePersistsAndPrunesRevisions() {
        const auto dir  = std::filesystem::temp_directory_path() / "exc_hot_section_store";
        const auto path = dir / "HotSections.db";
        std::filesystem::remove_all(dir);

        {
            HotSectionStore store(path);
            TEST_REQUIRE(store.is_open());
            TEST_REQUIRE(store.put(SectionId(10), "section-10-v1"));
            TEST_REQUIRE(store.put_many({ { SectionId(11), "section-11" }, { SectionId(12), "section-12" } }));
            TEST_REQUIRE(store.put(SectionId(10), "section-10-v2"));
            TEST_REQUIRE(store.commit_batch({ { SectionId(20), "section-20" }, { SectionId(21), "section-21" } },
                                            std::pair { SectionId(10), SectionId(21) }));
            const std::optional<std::pair<SectionId, SectionId>> expected_committed_range =
                std::pair { SectionId(10), SectionId(21) };
            TEST_REQUIRE_EQ(store.committed_range(), expected_committed_range);
            TEST_REQUIRE(!store.commit_batch({ { SectionId(-1), "invalid" }, { SectionId(22), "section-22" } },
                                             std::pair { SectionId(10), SectionId(22) }));
            TEST_REQUIRE(!store.contains(SectionId(22)));
            TEST_REQUIRE_EQ(store.committed_range(), expected_committed_range);
            TEST_REQUIRE_EQ(store.get(SectionId(10)), std::optional<std::string>("section-10-v2"));

            const auto range = store.read_range(SectionId(10), SectionId(11));
            TEST_REQUIRE_EQ(range.size(), static_cast<std::size_t>(2));
            TEST_REQUIRE_EQ(range.at(SectionId(11)), std::string("section-11"));
            const std::optional<std::pair<SectionId, SectionId>> expected_bounds =
                std::pair { SectionId(10), SectionId(21) };
            TEST_REQUIRE_EQ(store.bounds(), expected_bounds);

            TEST_REQUIRE(store.erase_range(SectionId(10), SectionId(10)));
            TEST_REQUIRE(!store.contains(SectionId(10)));
            TEST_REQUIRE(store.erase_from(SectionId(12)));
            TEST_REQUIRE(!store.contains(SectionId(12)));
            const std::optional<std::pair<SectionId, SectionId>> expected_rewound_range =
                std::pair { SectionId(10), SectionId(12) };
            TEST_REQUIRE_EQ(store.committed_range(), expected_rewound_range);
        }

        {
            HotSectionStore reopened(path);
            TEST_REQUIRE_EQ(reopened.get(SectionId(11)), std::optional<std::string>("section-11"));
            const std::optional<std::pair<SectionId, SectionId>> expected_committed_range =
                std::pair { SectionId(10), SectionId(12) };
            TEST_REQUIRE_EQ(reopened.committed_range(), expected_committed_range);
            TEST_REQUIRE(reopened.clear());
            TEST_REQUIRE(!reopened.contains(SectionId(11)));
            TEST_REQUIRE(!reopened.bounds().has_value());
            TEST_REQUIRE(!reopened.committed_range().has_value());

            // Large payloads are framed on disk and read back unchanged; a payload that
            // starts with the frame magic itself still round-trips.
            std::string large = "{\"transactions\":[";
            while (large.size() < 256 * 1024)
                large += "{\"data\":\"a2V5LXZhbHVlLXBheWxvYWQ=\"},";
            large += "{}]}";
            const std::string magic("\x28\xb5\x2f\xfd tiny", 9);
            TEST_REQUIRE(reopened.commit_batch({ { SectionId(30), large }, { SectionId(31), magic } }, std::nullopt));
            TEST_REQUIRE(reopened.put(SectionId(32), "small"));
            TEST_REQUIRE(reopened.contains(SectionId(30)));
            TEST_REQUIRE_EQ(reopened.get(SectionId(30)), std::optional<std::string>(large));
            TEST_REQUIRE_EQ(reopened.get(SectionId(31)), std::optional<std::string>(magic));
            const auto framed = reopened.read_range(SectionId(30), SectionId(32));
            TEST_REQUIRE_EQ(framed.size(), static_cast<std::size_t>(3));
            TEST_REQUIRE_EQ(framed.at(SectionId(30)), large);
            TEST_REQUIRE_EQ(framed.at(SectionId(31)), magic);
            TEST_REQUIRE_EQ(framed.at(SectionId(32)), std::string("small"));
        }

        {
            sqlite3 *raw = nullptr;
            TEST_REQUIRE_EQ(sqlite3_open(path.string().c_str(), &raw), SQLITE_OK);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
            sqlite3_stmt *statement = nullptr;
            TEST_REQUIRE_EQ(sqlite3_prepare_v2(database.get(),
                                               "SELECT section,length(payload),hex(substr(payload,1,4)) "
                                               "FROM sections ORDER BY section",
                                               -1,
                                               &statement,
                                               nullptr),
                            SQLITE_OK);
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(statement, sqlite3_finalize);
            const auto row = [&](int section, bool framed) {
                TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_ROW);
                TEST_REQUIRE_EQ(sqlite3_column_int(query.get(), 0), section);
                const auto prefix =
                    std::string(reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 2)));
                TEST_REQUIRE_EQ(prefix == "28B52FFD", framed);
                return sqlite3_column_int(query.get(), 1);
            };
            TEST_REQUIRE(row(30, true) < 16 * 1024);
            TEST_REQUIRE(row(31, true) > 0);
            TEST_REQUIRE_EQ(row(32, false), 5);
            TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_DONE);
        }

        std::filesystem::remove_all(dir);
    }

    void hotSectionStoreCompactsMiningMetadata() {
        const auto dir  = std::filesystem::temp_directory_path() / "exc_hot_section_compact";
        const auto path = dir / "HotSections.db";
        std::filesystem::remove_all(dir);

        std::mt19937 generator(42);
        std::string  block(4096, '\0');
        for (auto &byte : block)
            byte = static_cast<char>(generator() & 0xFF);
        const auto metadata = Utils::to_base64(block + 'X' + block + 'Y' + block);
        const auto short_tail = Utils::to_base64(block + 'X' + block + 'Y' + block + "ZQ");
        const auto proof      = R"({"transactions":[{"type":15,"meta":")" + metadata + R"("},{"type":16,"meta":")"
                                + short_tail + R"("}],"tail":"é"})";
        const auto normal   = R"({"transactions":[{"type":1,"meta":")" + metadata + R"("}]})";
        auto       bad_bits   = metadata;
        bad_bits.back()       = '_';
        auto ignored_space    = short_tail;
        ignored_space[64]     = ' ';
        const auto malformed  = R"({"transactions":[{"type":15,"meta":")" + bad_bits + R"("},{"type":16,"meta":")"
                                + metadata + '=' + R"("},{"type":15,"meta":")" + ignored_space + R"("}]})";
        const auto missing    = R"({"transactions":[{"type":15},{"type":1,"meta":")" + metadata + R"("}]})";
        const std::string magic =
            "\x89"
            "EXCHOT\x01";
        const auto old_frame = Compression::compress(proof);
        TEST_REQUIRE(old_frame.has_value());
        {
            HotSectionStore store(path);
            TEST_REQUIRE(store.is_open());
            TEST_REQUIRE(store.put(SectionId(1), proof));
            TEST_REQUIRE(store.put_many({ { SectionId(2), proof },
                                          { SectionId(3), normal },
                                          { SectionId(4), magic },
                                          { SectionId(5), malformed },
                                          { SectionId(6), missing } }));
        }
        {
            sqlite3 *raw = nullptr;
            TEST_REQUIRE_EQ(sqlite3_open(path.string().c_str(), &raw), SQLITE_OK);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
            sqlite3_stmt                                      *statement = nullptr;
            TEST_REQUIRE_EQ(sqlite3_prepare_v2(database.get(),
                                               "SELECT payload FROM sections ORDER BY section",
                                               -1,
                                               &statement,
                                               nullptr),
                            SQLITE_OK);
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(statement, sqlite3_finalize);
            for (int section = 1; section <= 6; ++section) {
                TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_ROW);
                const auto            *data = static_cast<const char *>(sqlite3_column_blob(query.get(), 0));
                const std::string_view stored(data,
                                              static_cast<std::size_t>(sqlite3_column_bytes(query.get(), 0)));
                TEST_REQUIRE_EQ(stored.starts_with(magic), section <= 2);
                if (section <= 2)
                    TEST_REQUIRE(stored.size() < old_frame.value().size());
            }
            TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_DONE);
            query.reset();
            TEST_REQUIRE_EQ(sqlite3_exec(database.get(),
                                         "INSERT INTO sections SELECT 7,substr(payload,1,8) "
                                         "FROM sections WHERE section=1",
                                         nullptr,
                                         nullptr,
                                         nullptr),
                            SQLITE_OK);
        }
        {
            HotSectionStore reopened(path);
            TEST_REQUIRE_EQ(reopened.get(SectionId(1)), std::optional<std::string>(proof));
            TEST_REQUIRE_EQ(reopened.get(SectionId(2)), std::optional<std::string>(proof));
            TEST_REQUIRE_EQ(reopened.get(SectionId(3)), std::optional<std::string>(normal));
            TEST_REQUIRE_EQ(reopened.get(SectionId(4)), std::optional<std::string>(magic));
            TEST_REQUIRE_EQ(reopened.get(SectionId(5)), std::optional<std::string>(malformed));
            TEST_REQUIRE_EQ(reopened.get(SectionId(6)), std::optional<std::string>(missing));
            TEST_REQUIRE(!reopened.get(SectionId(7)).has_value());
            const auto range = reopened.read_range(SectionId(1), SectionId(7));
            TEST_REQUIRE_EQ(range.size(), std::size_t(6));
            TEST_REQUIRE_EQ(range.at(SectionId(2)), proof);
        }
        {
            const auto pack_path = dir / "mining.pack";
            TEST_REQUIRE(
                Pack::write(pack_path, 0, { { SectionId(1), proof }, { SectionId(2), normal } }).has_value());
            const auto pack = Pack::Reader::open(pack_path);
            TEST_REQUIRE(pack.has_value());
            TEST_REQUIRE_EQ(pack.value().read(SectionId(1)), std::optional<std::string>(proof));
            TEST_REQUIRE_EQ(pack.value().read(SectionId(2)), std::optional<std::string>(normal));
        }
        std::filesystem::remove_all(dir);
    }

    void hotSectionStoreMigratesLargeRows() {
        const auto dir  = std::filesystem::temp_directory_path() / "exc_hot_section_rowid";
        const auto path = dir / "HotSections.db";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directory(dir);
        const auto open_database = [&]() {
            sqlite3 *raw = nullptr;
            TEST_REQUIRE_EQ(sqlite3_open(path.string().c_str(), &raw), SQLITE_OK);
            return std::unique_ptr<sqlite3, decltype(&sqlite3_close)>(raw, sqlite3_close);
        };
        {
            auto database = open_database();
            TEST_REQUIRE_EQ(
                sqlite3_exec(
                    database.get(),
                    "CREATE TABLE sections(section INTEGER PRIMARY KEY,payload BLOB NOT NULL) WITHOUT ROWID;"
                    "INSERT INTO sections VALUES(10,zeroblob(1048576)),(11,X'00ff00');"
                    "CREATE TABLE chain_meta(key TEXT PRIMARY KEY,value INTEGER NOT NULL) WITHOUT ROWID;"
                    "INSERT INTO chain_meta VALUES('committed_first',10),('committed_last',11);"
                    "CREATE TABLE sections_rowid(sentinel INTEGER);INSERT INTO sections_rowid VALUES(42);",
                    nullptr,
                    nullptr,
                    nullptr),
                SQLITE_OK);
        }
        {
            HotSectionStore blocked(path);
            TEST_REQUIRE(!blocked.is_open());
        }
        {
            auto          database = open_database();
            sqlite3_stmt *raw      = nullptr;
            TEST_REQUIRE_EQ(sqlite3_prepare_v2(database.get(),
                                               "SELECT count(*),sum(length(payload)) FROM sections",
                                               -1,
                                               &raw,
                                               nullptr),
                            SQLITE_OK);
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(raw, sqlite3_finalize);
            TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_ROW);
            TEST_REQUIRE_EQ(sqlite3_column_int(query.get(), 0), 2);
            TEST_REQUIRE_EQ(sqlite3_column_int(query.get(), 1), 1048579);
            query.reset();
            TEST_REQUIRE_EQ(sqlite3_exec(database.get(), "DROP TABLE sections_rowid", nullptr, nullptr, nullptr),
                            SQLITE_OK);
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            HotSectionStore store(path);
            TEST_REQUIRE(store.is_open());
            TEST_REQUIRE_EQ(store.get(SectionId(10)), std::optional<std::string>(std::string(1048576, '\0')));
            TEST_REQUIRE_EQ(store.get(SectionId(11)), std::optional<std::string>(std::string("\0\xff\0", 3)));
            const std::optional<std::pair<SectionId, SectionId>> expected =
                std::pair { SectionId(10), SectionId(11) };
            TEST_REQUIRE_EQ(store.committed_range(), expected);
            TEST_REQUIRE(!store.get(SectionId(12)).has_value());
        }
        {
            auto          database = open_database();
            sqlite3_stmt *raw      = nullptr;
            TEST_REQUIRE_EQ(sqlite3_prepare_v2(database.get(),
                                               "SELECT rowid FROM sections ORDER BY section",
                                               -1,
                                               &raw,
                                               nullptr),
                            SQLITE_OK);
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(raw, sqlite3_finalize);
            TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_ROW);
            TEST_REQUIRE_EQ(sqlite3_column_int(query.get(), 0), 10);
            TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_ROW);
            TEST_REQUIRE_EQ(sqlite3_column_int(query.get(), 0), 11);
            TEST_REQUIRE_EQ(sqlite3_step(query.get()), SQLITE_DONE);
        }
        std::filesystem::remove_all(dir);
    }

    // ----- Wire format (legacy interop) --------------------------------------

    // A number must round-trip through msgpack under each scope, and the two
    // encodings must differ for a value that is ambiguous between bases — proving
    // the format is chosen explicitly (by scope), never sniffed from content.
    void wireFormatRoundTrip() {
        BigNumber n(255); // decimal "255", hex "ff"

        std::string decimal_wire, hex_wire;
        {
            WireFormat::Scope s(WireFormat::Mode::Canonical);
            decimal_wire = MessagePack::serialize(n);
        }
        {
            WireFormat::Scope s(WireFormat::Mode::Legacy);
            hex_wire = MessagePack::serialize(n);
        }
        TEST_REQUIRE(decimal_wire != hex_wire); // "255" vs "ff"

        // Decode each under the matching scope -> original value.
        {
            WireFormat::Scope s(WireFormat::Mode::Canonical);
            auto              back = MessagePack::deserialize<BigNumber>(decimal_wire);
            TEST_REQUIRE(back.has_value());
            TEST_REQUIRE_EQ(back->to_string(), std::string("255"));
        }
        {
            WireFormat::Scope s(WireFormat::Mode::Legacy);
            auto              back = MessagePack::deserialize<BigNumber>(hex_wire);
            TEST_REQUIRE(back.has_value());
            TEST_REQUIRE_EQ(back->to_string(), std::string("255"));
        }
    }

    // The ambiguity the fix removes: a legacy peer's hex "100" means 256. Decoding
    // it under the Legacy scope yields 256; the strict-decimal constructor would
    // read the same characters as 100. This is exactly why receive handlers parse
    // under WireFormat::wire().
    void wireFormatLegacyHexIsUnambiguous() {
        BigNumber   v(256);
        std::string hex_wire;
        {
            WireFormat::Scope s(WireFormat::Mode::Legacy);
            hex_wire = MessagePack::serialize(v);
        }

        WireFormat::Scope s(WireFormat::Mode::Legacy);
        auto              decoded = MessagePack::deserialize<BigNumber>(hex_wire);
        TEST_REQUIRE(decoded.has_value());
        TEST_REQUIRE_EQ(decoded->to_string(), std::string("256"));

        // And the strict decimal constructor never sniffs hex.
        TEST_REQUIRE_EQ(BigNumber("100").to_string(), std::string("100"));
        TEST_REQUIRE_EQ(BigNumber::from_hex("100").to_string(), std::string("256"));
    }

    // Existing desktop and mobile clients select the display or input base
    // explicitly. These overloads must not change the canonical decimal default.
    void numeralBaseCompatibility() {
        const BigNumber integer("100");
        TEST_REQUIRE_EQ(integer.to_string(), std::string("100"));
        TEST_REQUIRE_EQ(integer.to_string(NumeralBase::Dec), std::string("100"));
        TEST_REQUIRE_EQ(integer.to_string(NumeralBase::Hex), std::string("64"));
        TEST_REQUIRE_EQ(BigNumber("100", NumeralBase::Hex).to_string(), std::string("256"));

        auto numeric_hex = BigNumber::create("100", NumeralBase::Hex);
        TEST_REQUIRE(numeric_hex.has_value());
        TEST_REQUIRE_EQ(numeric_hex->to_string(), std::string("256"));
        TEST_REQUIRE(!BigNumber::create("10g", NumeralBase::Hex).has_value());

        const BigNumberFloat decimal("1.25", NumeralBase::Dec);
        TEST_REQUIRE_EQ(decimal.to_string(NumeralBase::Dec), std::string("1.25"));

        auto float_hex = BigNumberFloat::create("a.5", NumeralBase::Hex);
        TEST_REQUIRE(float_hex.has_value());
        TEST_REQUIRE_EQ(float_hex->to_string(), std::string("10.5"));
        TEST_REQUIRE(!BigNumberFloat::create("a.5.1", NumeralBase::Hex).has_value());

        for (const auto mode : { WireFormat::Mode::Canonical, WireFormat::Mode::Legacy }) {
            WireFormat::Scope scope(mode);
            for (const std::string invalid : { "inf", "nan", "-inf", "1.2.3", "garbage" }) {
                const auto wire = MessagePack::serialize(invalid);
                TEST_REQUIRE(!MessagePack::deserialize<BigNumber>(wire).has_value());
                TEST_REQUIRE(!MessagePack::deserialize<BigNumberFloat>(wire).has_value());
                const auto json = Json::serialize(invalid);
                TEST_REQUIRE(!Json::deserialize<BigNumber>(json).has_value());
                TEST_REQUIRE(!Json::deserialize<BigNumberFloat>(json).has_value());
            }
        }
        TEST_REQUIRE(!BigNumberFloat::create("invalid").has_value());
        TEST_REQUIRE(!BigNumberFloat::create("nan").has_value());

        TEST_REQUIRE_EQ(BigNumber("12345").to_printable_string(), std::string("12345"));
        TEST_REQUIRE_EQ(BigNumber("1234567").to_printable_string(), std::string("1 234 567"));
        TEST_REQUIRE_EQ(BigNumber("-1234567").to_printable_string(), std::string("-1 234 567"));
    }

    void encryptionRoundTripsWithoutIntermediateFormats() {
        const Bytes data { 'E', 'x', 't', 'r', 'a', 'C', 'h', 'a', 'i', 'n' };
        const auto  key = Cryptography::keygen();

        for (const bool nonce_from_key : { false, true }) {
            auto encrypted = Cryptography::symmetric_encrypt(data, key, nonce_from_key);
            TEST_REQUIRE(encrypted.has_value());
            const auto expected_overhead =
                crypto_secretbox_MACBYTES + (nonce_from_key ? 0 : crypto_secretbox_NONCEBYTES);
            TEST_REQUIRE_EQ(encrypted->size(), data.size() + expected_overhead);

            auto decrypted = Cryptography::symmetric_decrypt(*encrypted, key, nonce_from_key);
            TEST_REQUIRE(decrypted.has_value());
            TEST_REQUIRE_EQ(*decrypted, data);

            encrypted->back() ^= 0x01;
            TEST_REQUIRE(!Cryptography::symmetric_decrypt(*encrypted, key, nonce_from_key).has_value());
        }

        const auto [sender_private, sender_public]     = Cryptography::asymmetric_create_pair();
        const auto [receiver_private, receiver_public] = Cryptography::asymmetric_create_pair();
        auto encrypted = Cryptography::asymmetric_encrypt(data, sender_private, receiver_public);
        TEST_REQUIRE(encrypted.has_value());
        TEST_REQUIRE_EQ(encrypted->size(), data.size() + Cryptography::MIN_ENCRYPTED_SIZE_ASYMMETRIC);

        auto decrypted = Cryptography::asymmetric_decrypt(*encrypted, receiver_private, sender_public);
        TEST_REQUIRE(decrypted.has_value());
        TEST_REQUIRE_EQ(*decrypted, data);

        auto self_encrypted = Cryptography::asymmetric_encrypt_self(data, sender_private, sender_public);
        TEST_REQUIRE(self_encrypted.has_value());
        auto self_decrypted =
            Cryptography::asymmetric_decrypt_self(*self_encrypted, sender_private, sender_public);
        TEST_REQUIRE(self_decrypted.has_value());
        TEST_REQUIRE_EQ(*self_decrypted, data);
    }

    void dfsNameValidationMatchesCrossPlatformRules() {
        TEST_REQUIRE(NameValidator::validate("normal-file.txt").has_value());
        TEST_REQUIRE(NameValidator::validate("привет.txt").has_value());

        auto reserved = NameValidator::validate("cOm1.txt");
        TEST_REQUIRE(!reserved.has_value());
        TEST_REQUIRE_EQ(reserved.error().code, NameValidator::ErrorCode::ReservedName);

        TEST_REQUIRE(NameValidator::validate(".hidden").has_value());

        auto leading_space = NameValidator::validate(" file.txt");
        TEST_REQUIRE(!leading_space.has_value());
        TEST_REQUIRE_EQ(leading_space.error().code, NameValidator::ErrorCode::LeadingDotSpace);

        auto trailing_space = NameValidator::validate("file.txt ");
        TEST_REQUIRE(!trailing_space.has_value());
        TEST_REQUIRE_EQ(trailing_space.error().code, NameValidator::ErrorCode::TrailingDotSpace);

        TEST_REQUIRE(PathValidator::validate("C:\\folder\\file.txt").has_value());
        TEST_REQUIRE(!PathValidator::validate("folder//file.txt").has_value());
    }

    void networkMessageEnvelopeRoundTrip() {
        const SocketService::HandshakeMessage legacy_handshake;
        TEST_REQUIRE_EQ(legacy_handshake.socket_mode, SocketMode::Full);
        TEST_REQUIRE_EQ(legacy_handshake.dfs_mode, DfsMode::Full);

        const ActorId sender("1");
        auto          message = make_init_message("payload",
                                         SendMode::Focused,
                                         MessageType::Custom,
                                         MessageStatus::Request,
                                         sender,
                                         "123456789012345",
                                         "node-a");
        message.nodes_identifiers_to_ignore.emplace("node-b");

        const auto serialized = message.serialize();
        auto       decoded    = MessagePack::deserialize<MessageBody>(serialized);
        TEST_REQUIRE(decoded.has_value());
        TEST_REQUIRE_EQ(decoded->send_type, message.send_type);
        TEST_REQUIRE_EQ(decoded->message_type, message.message_type);
        TEST_REQUIRE_EQ(decoded->status, message.status);
        TEST_REQUIRE_EQ(decoded->message_id, message.message_id);
        TEST_REQUIRE_EQ(decoded->sender_id, message.sender_id);
        TEST_REQUIRE_EQ(decoded->data, message.data);
        TEST_REQUIRE_EQ(decoded->nodes_identifiers_to_ignore, message.nodes_identifiers_to_ignore);
        TEST_REQUIRE_EQ(decoded->calculate_hash(), message.calculate_hash());
        TEST_REQUIRE_EQ(MessagePack::deserialize<MessageBody>(std::string()).error(),
                        MessagePack::DeserializeError::EmptyData);
        TEST_REQUIRE_EQ(MessagePack::deserialize<MessageBody>(std::string("invalid")).error(),
                        MessagePack::DeserializeError::DeserializationFailed);
        TEST_REQUIRE_EQ(MessagePack::deserialize<MessageBody>(serialized, serialized.size() - 1).error(),
                        MessagePack::DeserializeError::DeserializationFailed);

        std::unordered_set<std::string> generated_ids;
        for (std::size_t index = 0; index < 1024; ++index) {
            const auto id = generate_message_id("same-body");
            TEST_REQUIRE_EQ(id.size(), std::size_t(15));
            TEST_REQUIRE(generated_ids.insert(id).second);
        }

        bool invalid_response_id_rejected = false;
        try {
            static_cast<void>(make_init_message("payload",
                                                SendMode::Focused,
                                                MessageType::Custom,
                                                MessageStatus::Response,
                                                sender,
                                                "short",
                                                "node-a"));
        } catch (const std::invalid_argument &) {
            invalid_response_id_rejected = true;
        }
        TEST_REQUIRE(invalid_response_id_rejected);

        invalid_response_id_rejected = false;
        try {
            static_cast<void>(make_init_message("payload",
                                                SendMode::Focused,
                                                MessageType::Custom,
                                                MessageStatus::Response,
                                                sender,
                                                "12345678901234g",
                                                "node-a"));
        } catch (const std::invalid_argument &) {
            invalid_response_id_rejected = true;
        }
        TEST_REQUIRE(invalid_response_id_rejected);
    }

    void chatFolderSerializationRoundTrip() {
        const Chat::ChatFolder folder { .id              = "work",
                                        .name            = "Work",
                                        .emoji           = "briefcase",
                                        .chat_ids        = { "owner-a:file-a", "owner-b:file-b" },
                                        .pinned_chat_ids = { "owner-b:file-b" },
                                        .include_types =
                                            std::vector<Chat::ChatType> { Chat::Dialogue, Chat::Group },
                                        .excluded_chat_ids = { "owner-c:file-c" },
                                        .unread_only       = true,
                                        .muted             = false,
                                        .color             = "blue",
                                        .order             = 3 };

        const auto serialized = Json::serialize(folder);
        auto       decoded    = Json::deserialize<Chat::ChatFolder>(serialized);
        TEST_REQUIRE(decoded.has_value());
        TEST_REQUIRE_EQ(decoded->id, folder.id);
        TEST_REQUIRE_EQ(decoded->name, folder.name);
        TEST_REQUIRE_EQ(decoded->chat_ids, folder.chat_ids);
        TEST_REQUIRE_EQ(decoded->pinned_chat_ids, folder.pinned_chat_ids);
        TEST_REQUIRE_EQ(decoded->include_types, folder.include_types);
        TEST_REQUIRE_EQ(decoded->excluded_chat_ids, folder.excluded_chat_ids);
        TEST_REQUIRE_EQ(decoded->order, folder.order);
    }

    // ----- Migration round-trip ----------------------------------------------

    // A legacy (hex) section on disk, converted the way DagMigration does
    // (deserialize under Legacy -> serialize under Canonical), must end up decimal
    // AND keep its transaction's signature valid. Signatures are computed over the
    // hex hash, so a correct hex<->decimal migration preserves them.
    void migrationPreservesValuesAndSignature() {
        Actor<KeyPrivate> signer;
        signer.create(ActorType::User);
        auto signer_pub = signer.to_public();

        Transaction tx;
        tx.set_section(SectionId(256)); // all-digit in hex ("100") — the tricky case
        tx.set_type(TransactionType::Regular);
        tx.set_sender(signer.id());
        tx.set_receiver(signer.id());
        tx.set_token(ActorId());
        tx.set_amount(BigNumberFloat("100"));
        tx.set_timestamp(1774951775152ULL);
        TEST_REQUIRE_MESSAGE(tx.sign(signer), "sign failed");
        TEST_REQUIRE_MESSAGE(tx.verify(signer_pub), "fresh signature must verify");

        Section section { .id = SectionId(256), .transactions = { tx } };

        // Legacy on-disk form: hex-encoded numeric fields.
        std::string legacy_json;
        {
            WireFormat::Scope s(WireFormat::Mode::Legacy);
            legacy_json = Json::serialize(section);
        }
        // It really is hex: the amount 100 appears as "64".
        TEST_REQUIRE(legacy_json.find("\"64\"") != std::string::npos);

        // Migration step: read as legacy, write as canonical.
        std::string canonical_json;
        {
            WireFormat::Scope s(WireFormat::Mode::Legacy);
            auto              parsed = Json::deserialize<Section>(legacy_json);
            TEST_REQUIRE_MESSAGE(parsed.has_value(), "legacy section must parse under Legacy scope");
            WireFormat::Scope c(WireFormat::Mode::Canonical);
            canonical_json = Json::serialize(*parsed);
        }
        // Now decimal on disk: amount is "100", not "64".
        TEST_REQUIRE(canonical_json.find("\"100\"") != std::string::npos);
        TEST_REQUIRE(canonical_json.find("\"64\"") == std::string::npos);

        // Read back the migrated section the way the running node does (Canonical)
        // and confirm values + signature survived the hex->decimal conversion.
        WireFormat::Scope read_scope(WireFormat::Mode::Canonical);
        auto              migrated = Json::deserialize<Section>(canonical_json);
        TEST_REQUIRE_MESSAGE(migrated.has_value(), "migrated section must parse under Canonical scope");
        TEST_REQUIRE_EQ(migrated->transactions.size(), static_cast<std::size_t>(1));

        const Transaction &mtx = *migrated->transactions.begin();
        TEST_REQUIRE_EQ(mtx.amount().to_string(), std::string("100"));
        TEST_REQUIRE_MESSAGE(mtx.verify(signer_pub), "signature must still verify after migration");
    }

    // A legacy dag/ folder: sections [0, last] in hex shards, without the files of `gaps`
    // (a legacy node stores no file for a section without transactions).
    static void write_legacy_dag(const std::filesystem::path &root, int last, const std::vector<int> &gaps) {
        namespace fs = std::filesystem;
        WireFormat::Scope legacy(WireFormat::Mode::Legacy);
        for (int id = 0; id <= last; ++id) {
            if (std::ranges::find(gaps, id) != gaps.end())
                continue;
            Transaction tx;
            tx.set_section(SectionId(id));
            tx.set_type(TransactionType::Regular);
            tx.set_amount(BigNumberFloat("100"));
            tx.set_timestamp(1774951775152ULL + id);
            const auto shard = root / "dag" / fmt::format("{:x}", id / 10000);
            fs::create_directories(shard);
            std::ofstream(shard / fmt::format("{:x}", id), std::ios::binary)
                << Json::serialize(Section { .id = SectionId(id), .transactions = { tx } });
        }
        std::ofstream(root / "dag" / "range", std::ios::binary)
            << Json::serialize(SectionRange { .first       = "0",
                                              .last        = fmt::format("{:x}", last),
                                              .last_cached = fmt::format("{:x}", last - 15) });
        fs::create_directories(root / "dag" / "cache");
        DbConnector balances((root / "dag" / "cache" / "BalanceCache.db").string());
        balances.open();
        balances.query("CREATE TABLE IF NOT EXISTS balance_cache(actor_id TEXT, token_id TEXT, balance TEXT)");
        balances.query("INSERT INTO balance_cache VALUES('a', 't', 'ff')");
    }

    static std::optional<Section> packed_section(const std::filesystem::path &packs, int id) {
        Pack::Registry registry(packs);
        registry.rescan();
        const auto payload = registry.read_section(SectionId(id));
        if (!payload.has_value())
            return std::nullopt;
        WireFormat::Scope canonical(WireFormat::Mode::Canonical);
        auto              section = Json::deserialize<Section>(payload.value());
        return section.has_value() ? std::optional<Section>(section.value()) : std::nullopt;
    }

    static std::string balance_of(const std::filesystem::path &root) {
        DbConnector balances((root / "dag" / "cache" / "BalanceCache.db").string());
        balances.open(false);
        const auto rows = balances.select("SELECT balance FROM balance_cache");
        return rows.empty() ? std::string() : rows.front().at("balance");
    }

    // Sealed ranges become packs in place, gaps become empty sections, the tail lands in
    // the hot store and the legacy shards are gone; no copy of the history is left.
    void migrationPacksLegacyShardsInPlace() {
        namespace fs             = std::filesystem;
        const auto original_path = fs::current_path();
        const auto root          = fs::temp_directory_path() / "exc_inplace_migration";
        fs::remove_all(root);
        fs::create_directories(root);
        const int last = 10000 + HOT_PACK_LAG + 20;
        write_legacy_dag(root, last, { 7, 9999, 10005 });
        std::ofstream(root / "dag" / "0" / "notes.tar.gz") << "operator archive";
        std::ofstream(root / "dag" / "0" / "._5") << "macOS metadata";
        fs::current_path(root);

        TEST_REQUIRE(DagMigration::needs_migration());
        const auto migrated = DagMigration::migrate(false);
        const bool pending  = DagMigration::needs_migration();
        const auto settings = Utils::read_settings();
        fs::current_path(original_path);

        TEST_REQUIRE_MESSAGE(migrated.has_value(), "in-place migration must succeed");
        TEST_REQUIRE(!pending);
        TEST_REQUIRE_EQ(settings.dag_version.value_or(0), CURRENT_DAG_VERSION);
        TEST_REQUIRE(fs::exists(root / "dag" / "packs" / "0.pack"));
        TEST_REQUIRE(!fs::exists(root / "dag" / "packs" / "1.pack"));
        TEST_REQUIRE(!fs::exists(root / "dag" / "0"));
        TEST_REQUIRE(!fs::exists(root / "dag" / "1"));
        TEST_REQUIRE(!fs::exists(root / "dag" / "legacy-migration"));
        TEST_REQUIRE(fs::exists(root / "dag" / "legacy-extra" / "0" / "notes.tar.gz"));
        TEST_REQUIRE(!fs::exists(root / "dag" / "legacy-extra" / "0" / "._5"));
        for (const auto &entry : fs::directory_iterator(root / "dag"))
            TEST_REQUIRE(!entry.path().filename().string().starts_with(".retired-"));

        const auto section = packed_section(root / "dag" / "packs", 4096);
        TEST_REQUIRE(section.has_value());
        TEST_REQUIRE_EQ(section->transactions.size(), static_cast<std::size_t>(1));
        TEST_REQUIRE(section->transactions.begin()->section() == SectionId(4096));
        TEST_REQUIRE(section->transactions.begin()->amount() == BigNumberFloat("100"));
        const auto gap = packed_section(root / "dag" / "packs", 7);
        TEST_REQUIRE(gap.has_value());
        TEST_REQUIRE(gap->transactions.empty());

        {
            HotSectionStore hot(root / "dag" / "hot" / "HotSections.db");
            TEST_REQUIRE(hot.get(SectionId(10000)).has_value());
            TEST_REQUIRE(hot.get(SectionId(last)).has_value());
            TEST_REQUIRE(!hot.get(SectionId(10005)).has_value());
            const auto committed = hot.committed_range();
            TEST_REQUIRE(committed.has_value());
            TEST_REQUIRE(committed->second == SectionId(last));
        }

        const auto range = FileIo::read_all(root / "dag" / "range");
        TEST_REQUIRE(range.has_value());
        const auto decimal = Json::deserialize<SectionRange>(range.value());
        TEST_REQUIRE(decimal.has_value());
        TEST_REQUIRE_EQ(decimal->last, std::to_string(last));
        TEST_REQUIRE_EQ(balance_of(root), std::string("255"));

        fs::remove_all(root);
    }

    // A stop can leave a torn pack, a renamed shard that was not deleted yet, and the state
    // file after the balance cache was converted. A rerun repairs all three and does not
    // read the decimal balances as hex again.
    void migrationResumesAfterStop() {
        namespace fs             = std::filesystem;
        const auto original_path = fs::current_path();
        const auto root          = fs::temp_directory_path() / "exc_inplace_migration_resume";
        fs::remove_all(root);
        fs::create_directories(root);
        const int last = 10000 + HOT_PACK_LAG + 20;
        write_legacy_dag(root, last, {});
        fs::current_path(root);

        const auto first = DagMigration::migrate(false);
        TEST_REQUIRE_MESSAGE(first.has_value(), "first run must succeed");
        const auto range = FileIo::read_all(root / "dag" / "range");
        TEST_REQUIRE(range.has_value());

        write_legacy_dag(root, 9999, {});
        std::ofstream(root / "dag" / "legacy-migration", std::ios::trunc) << "{\"range\":" << range.value() << "}";
        std::ofstream(root / "dag" / "range", std::ios::trunc) << range.value();
        std::ofstream(root / "dag" / "packs" / "0.pack", std::ios::trunc) << "torn";
        fs::create_directories(root / "dag" / ".retired-5");
        std::ofstream(root / "dag" / ".retired-5" / "c350") << "{}";
        {
            DbConnector balances((root / "dag" / "cache" / "BalanceCache.db").string());
            balances.open(false);
            balances.query("DELETE FROM balance_cache WHERE balance = 'ff'");
        }

        TEST_REQUIRE(DagMigration::needs_migration());
        const auto resumed = DagMigration::migrate(false);
        const bool pending = DagMigration::needs_migration();
        fs::current_path(original_path);

        TEST_REQUIRE_MESSAGE(resumed.has_value(), "rerun after a stop must succeed");
        TEST_REQUIRE(!pending);
        TEST_REQUIRE(!fs::exists(root / "dag" / ".retired-5"));
        TEST_REQUIRE(!fs::exists(root / "dag" / "0"));
        TEST_REQUIRE(packed_section(root / "dag" / "packs", 9999).has_value());
        TEST_REQUIRE_EQ(balance_of(root), std::string("255"));

        fs::remove_all(root);
    }

    // A Light node keeps a sparse history, so nothing is sealed and gaps stay absent.
    void migrationKeepsLightHistoryHot() {
        namespace fs             = std::filesystem;
        const auto original_path = fs::current_path();
        const auto root          = fs::temp_directory_path() / "exc_inplace_migration_light";
        fs::remove_all(root);
        fs::create_directories(root);
        const int last = 10000 + HOT_PACK_LAG + 20;
        write_legacy_dag(root, last, { 7 });
        fs::current_path(root);

        const auto migrated = DagMigration::migrate(true);
        fs::current_path(original_path);

        TEST_REQUIRE_MESSAGE(migrated.has_value(), "Light migration must succeed");
        TEST_REQUIRE(!fs::exists(root / "dag" / "packs" / "0.pack"));
        TEST_REQUIRE(!fs::exists(root / "dag" / "0"));
        {
            HotSectionStore hot(root / "dag" / "hot" / "HotSections.db");
            TEST_REQUIRE(hot.get(SectionId(6)).has_value());
            TEST_REQUIRE(!hot.get(SectionId(7)).has_value());
            TEST_REQUIRE(hot.get(SectionId(last)).has_value());
        }

        fs::remove_all(root);
    }
};

int main() {
    SyncTest            tests;
    TestSupport::Runner runner;
    runner.run("actor ID canonical representation", [&] {
        tests.actorIdUsesCanonicalCoreRepresentation();
    });
    runner.run("BLAKE3 wire value", [&] {
        tests.hashModuleKeepsBlake3WireValue();
    });
    runner.run("actor compact JSON", [&] {
        tests.actorJsonKeepsCompactStorageFormat();
    });
    runner.run("transaction admission cache boundary", [&] {
        tests.transactionAdmissionClosesAtCacheBoundary();
    });
    runner.run("closed control hash intervals", [&] {
        tests.controlHashUsesOnlyClosedIntervals();
    });
    runner.run("vector revision delivery order", [&] {
        tests.vectorRevisionOrderIsIndependentOfDeliveryOrder();
    });
    runner.run("optional DAG batch capability", [&] {
        tests.dagBatchCapabilityIsOptional();
    });
    runner.run("DAG transaction batch round trip", [&] {
        tests.dagTransactionBatchRoundTrips();
    });
    runner.run("pack sync transfer", [&] {
        tests.packSyncTransfersAllSections();
    });
    runner.run("pack sync bad payload rejection", [&] {
        tests.packSyncRejectsBadPayloads();
    });
    runner.run("pack sync out-of-order chunks", [&] {
        tests.packSyncInstallsOutOfOrderChunks();
    });
    runner.run("oversized pack section range", [&] {
        tests.packWriterRejectsOversizedSectionRange();
    });
    runner.run("large packed history", [&] {
        tests.packWriterSupportsLargeHistory();
    });
    runner.run("hot section store revisions", [&] {
        tests.hotSectionStorePersistsAndPrunesRevisions();
    });
    runner.run("mining metadata hot store and pack", [&] {
        tests.hotSectionStoreCompactsMiningMetadata();
    });
    runner.run("hot section large-row migration", [&] {
        tests.hotSectionStoreMigratesLargeRows();
    });
    runner.run("wire format round trip", [&] {
        tests.wireFormatRoundTrip();
    });
    runner.run("legacy hex ambiguity", [&] {
        tests.wireFormatLegacyHexIsUnambiguous();
    });
    runner.run("numeral base compatibility", [&] {
        tests.numeralBaseCompatibility();
    });
    runner.run("encryption round trip", [&] {
        tests.encryptionRoundTripsWithoutIntermediateFormats();
    });
    runner.run("DFS name validation", [&] {
        tests.dfsNameValidationMatchesCrossPlatformRules();
    });
    runner.run("network message envelope", [&] {
        tests.networkMessageEnvelopeRoundTrip();
    });
    runner.run("chat folder serialization", [&] {
        tests.chatFolderSerializationRoundTrip();
    });
    runner.run("migration value and signature", [&] {
        tests.migrationPreservesValuesAndSignature();
    });
    runner.run("migration packs legacy shards in place", [&] {
        tests.migrationPacksLegacyShardsInPlace();
    });
    runner.run("migration resumes after a stop", [&] {
        tests.migrationResumesAfterStop();
    });
    runner.run("migration keeps Light history hot", [&] {
        tests.migrationKeepsLightHistoryHot();
    });
    return runner.result();
}
