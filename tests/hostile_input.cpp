// One hostile input a run. Usage: extrachain-hostile-input <name>
#include "chain/actor_index.h"
#include "chain/dag.h"
#include "chain/private_profile.h"
#include "consensus/consensus_service.h"
#include "contracts/wasm_runtime.h"
#include "core/extrachain_node.h"
#include "dfs/catalog_sync.h"
#include "dfs/dfs_service.h"
#include "managers/account_controller.h"
#include "network/isocket_service.h"
#include "network/network_service.h"
#include "open_consensus_support.h"
#include "test_support.h"
#include "utils/db_schema.h"
#include "utils/file_io.h"

#include <functional>
#include <map>

using namespace ExtraChain::Consensus;
using namespace std::chrono_literals;

namespace ExtraChain::Consensus {
    class ConsensusStateTestFixture {
    public:
        static auto accept_remote(ConsensusService& service, const IntentEnvelope& envelope) {
            std::lock_guard lock(service.mutex_);
            return service.accept_intent(envelope, false);
        }
    };
} // namespace ExtraChain::Consensus

class DagAdmissionTestFixture {
public:
    // The seal is a flag in memory: a node that starts with an active consensus has it clear
    static void as_after_a_restart(Dag& dag) {
        dag.shadow_transition_sealed_.store(false);
    }
};

namespace {
    using CoreNode = ExtraChain::Core::ExtraChainNode;

    struct Home {
        std::filesystem::path original = std::filesystem::current_path();
        std::filesystem::path folder;

        Home() {
            folder = std::filesystem::temp_directory_path()
                     / ("extrachain-hostile-input-" + Utils::generate_random_hex(12));
            std::filesystem::create_directories(folder);
            std::filesystem::current_path(folder);
        }

        ~Home() {
            std::filesystem::current_path(original);
            std::error_code error;
            std::filesystem::remove_all(folder, error);
        }
    };

    Actor<KeyPrivate> user() {
        Actor<KeyPrivate> actor;
        actor.create(ActorType::User);
        return actor;
    }

    // A node with a profile that takes no part in the network
    struct Quiet {
        Home                      home;
        std::unique_ptr<CoreNode> node  = std::make_unique<CoreNode>(false, true, 0);
        Actor<KeyPrivate>         owner = user();

        Quiet() {
            node->process();
            node->account_controller()->create_profile("hostile", ActorType::User, owner);
        }
    };

    // A full node with an active consensus, as after a restart
    struct Active {
        Home                      home;
        std::unique_ptr<CoreNode> node  = std::make_unique<CoreNode>(false, false, 0);
        Actor<KeyPrivate>         actor = user();
        Actor<KeyPrivate>         network;

        explicit Active(bool validator) {
            node->process();
            auto& dag = *node->dag();
            dag.set_mode(DagMode::Full);
            node->account_controller()->create_profile("hostile", ActorType::User, actor);
            constexpr std::uint64_t boundary   = ShadowSectionInterval;
            constexpr std::uint64_t activation = 2 * ShadowSectionInterval;
            for (std::uint64_t section = 0; section <= boundary; ++section) {
                Transaction reward;
                reward.set_sender(actor.id());
                reward.set_receiver(actor.id());
                reward.set_token(actor.id());
                reward.set_type(TransactionType::Reward);
                reward.set_amount(BigNumberFloat("1"));
                reward.set_section(SectionId(section));
                reward.set_timestamp(section + 1);
                TEST_REQUIRE(reward.sign(actor));
                TEST_REQUIRE(dag.save_transaction(reward));
            }
            dag.flush_admission();
            dag.set_status(DagStatus::Ready);
            network.create(ActorType::Service);
            std::vector<OpenConsensus::Participant> participants;
            for (std::size_t index = 0; index < 7; ++index) {
                participants.push_back(OpenConsensus::random_participant(network.id(),
                                                                         index == 0 && validator
                                                                             ? node->node_identifier()
                                                                             : "other-" + std::to_string(index)));
            }
            OpenConsensus::install(home.folder / "consensus",
                                   OpenConsensus::make_start(network.id(),
                                                             participants,
                                                             activation,
                                                             std::string(64, 'a')),
                                   validator ? &participants.front() : nullptr);
            node->actor_index()->set_network_id(network.id());
            if (validator) {
                static_cast<void>(dag.prepare_shadow_activation(SectionId(boundary)));
            }
            node->activate_consensus();
            if (validator) {
                DagAdmissionTestFixture::as_after_a_restart(dag);
            }
        }

        ~Active() {
            node->cleanUp();
        }

        [[nodiscard]] TransactionIntentV2 transfer() const {
            return { .network_id           = network.id(),
                     .sender               = actor.id(),
                     .receiver             = network.id(),
                     .token                = actor.id(),
                     .amount               = "1",
                     .operation            = IntentOperation::Transfer,
                     .account_nonce        = 1,
                     .expires_after_height = 10'000 };
        }
    };

    std::string packet(const Actor<KeyPrivate>& by, MessageType type, const std::string& data) {
        auto       body      = make_init_message(data,
                                      SendMode::Focused,
                                      type,
                                      MessageStatus::Response,
                                      by.id(),
                                      "",
                                      std::string(64, 'e'));
        const auto signature = by.key().sign(ByteArray(body.calculate_hash()).toBytes()).value();
        return body.serialize() + ByteArray(signature).toString();
    }

    template <class T>
    std::string on_the_wire(const T& value) {
        WireFormat::Scope scope(WireFormat::wire());
        return MessagePack::serialize(value);
    }

    void closed_admission() {
        Active active(true);
        auto&  dag = *active.node->dag();
        TEST_REQUIRE(active.node->consensus()->active());
        const auto receiver = user();
        TEST_REQUIRE(active.node->actor_index()->save_actor(receiver.to_public()).has_value());
        const auto  section = dag.current_section() + SectionId(10);
        Transaction transaction;
        transaction.set_sender(active.actor.id());
        transaction.set_receiver(receiver.id());
        transaction.set_token(active.actor.id());
        transaction.set_type(TransactionType::Regular);
        transaction.set_amount(BigNumberFloat("1"));
        transaction.set_section(section);
        transaction.set_timestamp(Utils::current_date_ms());
        TEST_REQUIRE(transaction.sign(active.actor));
        std::atomic_int answer { 0 };
        dag.submit_network_transaction(transaction,
                                       Responder(),
                                       [&](std::expected<void, TransactionProveError> result, bool) {
                                           answer = result.has_value() ? 1 : 2;
                                       });
        for (int attempt = 0; attempt < 500 && answer == 0; ++attempt) {
            std::this_thread::sleep_for(20ms);
        }
        dag.flush_admission();
        TEST_REQUIRE_EQ(answer.load(), 2);
        TEST_REQUIRE(!dag.read_section(section).has_value());
    }

    // The root of the accounts cannot depend on which of them this node has heard of
    void unknown_account() {
        Active      active(false);
        auto&       dag      = *active.node->dag();
        const auto  stranger = user();
        const auto  section  = dag.current_section() + SectionId(1);
        Transaction reward;
        reward.set_sender(stranger.id());
        reward.set_receiver(stranger.id());
        reward.set_token(active.actor.id());
        reward.set_type(TransactionType::Reward);
        reward.set_amount(BigNumberFloat("2"));
        reward.set_section(section);
        reward.set_timestamp(Utils::current_date_ms());
        TEST_REQUIRE(reward.sign(stranger));
        TEST_REQUIRE(dag.save_transaction(reward));
        dag.flush_admission();
        TEST_REQUIRE(!active.node->actor_index()->exists(stranger.id()));
        const auto                        balances = dag.calculate_every_balance(section);
        const auto                        known    = dag.calculate_actors_balance({ active.actor.id() }, section);
        const std::pair<ActorId, TokenId> own { active.actor.id(), active.actor.id() };
        TEST_REQUIRE_EQ(balances.at({ stranger.id(), active.actor.id() }), BigNumberFloat("2"));
        TEST_REQUIRE_EQ(balances.at(own), known.at(own));
        TEST_REQUIRE_EQ(dag.calculate_every_balance(section - SectionId(1))
                            .contains({ stranger.id(), active.actor.id() }),
                        false);
    }

    void damaged_pack() {
        Active active(false);
        auto&  dag = *active.node->dag();
        TEST_REQUIRE(!dag.is_unreadable(SectionId(Pack::SECTIONS_PER_PACK - 1)));
        std::filesystem::create_directories(ChainConst::DAG_PACKS_FOLDER);
        std::ofstream(std::filesystem::path(ChainConst::DAG_PACKS_FOLDER) / "0.pack", std::ios::binary)
            << "half a pack";
        // The live copy of a section still serves
        TEST_REQUIRE(!dag.is_unreadable(SectionId(1)));
        TEST_REQUIRE(dag.is_unreadable(SectionId(Pack::SECTIONS_PER_PACK - 1)));
        TEST_REQUIRE(!dag.is_unreadable(SectionId(Pack::SECTIONS_PER_PACK)));
    }

    void request_text() {
        Active            active(false);
        const std::string metadata = "\xff\xfe";
        const auto        made     = make_intent(active.transfer(), metadata, active.actor);
        TEST_REQUIRE(!made.has_value()
                     || !ConsensusStateTestFixture::accept_remote(*active.node->consensus(),
                                                                  IntentEnvelope { made.value(), metadata })
                             .has_value());
    }

    void request_encodings() {
        Active     active(false);
        const auto made = make_intent(active.transfer(), "", active.actor).value();
        // The same bytes in the other alphabet and with the padding
        auto other = made;
        std::ranges::replace(other.signature, '-', '+');
        std::ranges::replace(other.signature, '_', '/');
        other.signature += "==";
        TEST_REQUIRE_EQ(hash_intent(other), hash_intent(made));
        TEST_REQUIRE(
            !ConsensusStateTestFixture::accept_remote(*active.node->consensus(), IntentEnvelope { other, "" })
                 .has_value());
        IntentStore store(active.home.folder / "requests.sqlite");
        TEST_REQUIRE(store.open().has_value());
        static_cast<void>(store.put({ other, "" }));
        TEST_REQUIRE(store
                         .commit_finalized({ { IntentEnvelope { made, "" },
                                               IntentReceipt { .intent_hash      = hash_intent(made),
                                                               .status           = IntentStatus::Finalized,
                                                               .consensus_height = 5 } } },
                                           AppliedCheckpoint { .height = 5, .header_hash = std::string(64, 'b') })
                         .has_value());
    }

    void account_type() {
        Quiet      quiet;
        auto&      index    = *quiet.node->actor_index();
        const auto attacker = user();
        const auto victim   = user();
        TEST_REQUIRE(index.save_actor(attacker.to_public()).has_value());
        auto altered = victim.to_public();
        altered.set_type(static_cast<ActorType>(77));
        quiet.node->network()->message_received(packet(attacker, MessageType::Actor, on_the_wire(altered)),
                                                "127.0.0.1",
                                                std::string(64, 'a'));
        static_cast<void>(index.save_actor(victim.to_public()));
        const auto kept = index.read_actor(victim.id(), ActorGetType::NoRequest);
        TEST_REQUIRE(kept.has_value() && kept.value().has_valid_id());
    }

    void unasked_accounts() {
        Quiet      quiet;
        auto&      index    = *quiet.node->actor_index();
        const auto attacker = user();
        TEST_REQUIRE(index.save_actor(attacker.to_public()).has_value());
        std::vector<Actor<KeyPublic>> many;
        for (int count = 0; count < 1000; ++count) {
            many.push_back(user().to_public());
        }
        quiet.node->network()->message_received(packet(attacker, MessageType::Actors, on_the_wire(many)),
                                                "127.0.0.1",
                                                std::string(64, 'a'));
        TEST_REQUIRE(std::ranges::none_of(many, [&](const auto& actor) {
            return index.exists(actor.id());
        }));
    }

    void long_amount() {
        TEST_REQUIRE(!BigNumberFloat::create(std::string(200'000, 'f') + ".1", NumeralBase::Hex).has_value());
        TEST_REQUIRE(!BigNumberFloat::create("1e999999999", NumeralBase::Dec).has_value());
        TEST_REQUIRE(BigNumberFloat::create("123456789012345678901234567890.5", NumeralBase::Dec).has_value());
    }

    void random_ids() {
        std::set<std::string> ids;
        for (int count = 0; count < 200'000; ++count) {
            ids.insert(Utils::generate_random_hex(20));
        }
        // With a 32-bit seed some 5 of them met
        TEST_REQUIRE_EQ(ids.size(), std::size_t(200'000));
        TEST_REQUIRE_EQ(Utils::generate_random_hex(7).size(), std::size_t(7));
    }

    void long_name() {
        // std::regex ran out of stack here
        TEST_REQUIRE(!SqlValidator::validate_identifier(std::string(120'000, 'a')).has_value());
        TEST_REQUIRE(SqlValidator::validate_identifier("metadata_revision").has_value());
    }

    void endless_start() {
        // (module (func (loop br 0)) (start 0)) with the two exports of a contract
        const std::vector<std::uint8_t> module {
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60, 0x00, 0x00, 0x60, 0x01,
            0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x04, 0x03, 0x00, 0x01, 0x02, 0x05, 0x04, 0x01,
            0x01, 0x01, 0x01, 0x07, 0x1f, 0x02, 0x0a, 'e',  'x',  'c',  '_',  'i',  'n',  'v',  'o',  'k',
            'e',  0x00, 0x01, 0x0e, 'e',  'x',  'c',  '_',  'r',  'e',  's',  'u',  'l',  't',  '_',  'l',
            'e',  'n',  0x00, 0x02, 0x08, 0x01, 0x00, 0x0a, 0x13, 0x03, 0x07, 0x00, 0x03, 0x40, 0x0c, 0x00,
            0x0b, 0x0b, 0x04, 0x00, 0x41, 0x00, 0x0b, 0x04, 0x00, 0x41, 0x00, 0x0b
        };
        ExtraChain::Contracts::WasmRuntime runtime;
        TEST_REQUIRE(!runtime.invoke(module, std::vector<std::uint8_t> { 1 }).has_value());
    }

    void file_name_text() {
        Quiet quiet;
        auto& dfs = *quiet.node->dfs();
        TEST_REQUIRE(dfs.store_dictionary(quiet.owner.id(), quiet.owner.id(), "Good").has_value());
        Dfs::DirRow row;
        row.owner_id = row.actor_id = quiet.owner.id();
        row.file_id                 = Utils::calculate_hash("file");
        row.hash                    = Utils::calculate_hash("content");
        row.name                    = "a\xff";
        row.type                    = Dfs::FileType::File;
        row.metadata_revision       = 100;
        row.created = row.last_modified = 100;
        row.size                        = 1;
        row.state                       = Dfs::FileState::Known;
        row.sign                        = quiet.owner.key().sign(row.calculate_hash(quiet.owner.id())).value();
        TEST_REQUIRE(!dfs.accept_catalog_rows({ row }).front().has_value());
        TEST_REQUIRE(
            Dfs::read_catalog_page(dfs.get_db_instance(), { .owners = { quiet.owner.id() } }).has_value());
    }

    void foreign_invite() {
        Quiet      quiet;
        auto&      dfs      = *quiet.node->dfs();
        const auto attacker = user();
        TEST_REQUIRE(quiet.node->actor_index()->save_actor(attacker.to_public()).has_value());
        const auto database = dfs.get_db_instance();
        const auto file = dfs.store_dictionary(quiet.owner.id(), quiet.owner.id(), "MyChatsInfo").value().file_id;
        // A row of the network before the catalog had revisions
        TEST_REQUIRE(database->query("UPDATE ActorsFiles SET metadata_revision=0, template_hash='' WHERE file_id='"
                                     + file + "'"));
        Dfs::DirRow row;
        row.owner_id          = quiet.owner.id();
        row.actor_id          = attacker.id();
        row.file_id           = file;
        row.hash              = Utils::calculate_hash("other");
        row.name              = "x";
        row.folder            = ":DApp:Chat:Invite";
        row.encryption        = true;
        row.type              = Dfs::FileType::File;
        row.metadata_revision = 1;
        row.size              = 1;
        row.state             = Dfs::FileState::Known;
        row.sign              = attacker.key().sign(row.calculate_hash(quiet.owner.id())).value();
        static_cast<void>(dfs.accept_catalog_rows({ row }));
        TEST_REQUIRE_EQ(Dfs::Tables::DirsFile::ActorSpace::get_dir_row(database, quiet.owner.id(), file)
                            .value()
                            .actor_id,
                        quiet.owner.id());
    }

    void second_wallet() {
        Home home;
        auto node = std::make_unique<CoreNode>(false, true, 0);
        node->process();
        node->account_controller()->create_profile("wallets", ActorType::User);
        const auto first  = node->account_controller()->create_wallet(ActorId(), "first").id();
        const auto second = node->account_controller()->create_wallet(ActorId(), "second").id();
        TEST_REQUIRE(first != second);
        const auto profile =
            std::filesystem::path(Profiles::folder)
            / (node->account_controller()->system_actor().id().to_string() + std::string(Profiles::format));
        const auto service = node->account_controller()->create_service().id();
        node.reset();
        TEST_REQUIRE(SeedProfile::load(profile.stem().string(), "wallets").has_value());

        node = std::make_unique<CoreNode>(false, true, 0);
        node->process();
        TEST_REQUIRE(node->login("wallets").has_value());
        const auto accounts = node->account_controller()->accounts_ids();
        for (const auto& id : { first, second }) {
            TEST_REQUIRE(std::ranges::find(accounts, id) != accounts.end());
        }
        TEST_REQUIRE(!service.is_zero());
    }

    void encrypted_remove() {
        Quiet    quiet;
        auto&    dfs = *quiet.node->dfs();
        KeyBytes raw {};
        raw.fill(7);
        const auto key = Dfs::DataSecurityData(Dfs::DataSecurityKey { .key = raw });
        const auto file =
            dfs.store_dictionary(quiet.owner.id(), quiet.owner.id(), "Chat", Dfs::DataSecurity::Key, key)
                .value()
                .file_id;
        TEST_REQUIRE(dfs.dictionary_set_value(quiet.owner.id(), file, "m1", "hello", quiet.owner.id(), key));
        TEST_REQUIRE(dfs.dictionary_remove_value(quiet.owner.id(), file, "m1", quiet.owner.id()));
    }

    struct SharedDictionary {
        Quiet             quiet;
        Actor<KeyPrivate> stranger = user();
        std::string       file;

        SharedDictionary() {
            TEST_REQUIRE(quiet.node->actor_index()->save_actor(stranger.to_public()).has_value());
            file =
                quiet.node->dfs()->store_dictionary(quiet.owner.id(), quiet.owner.id(), "Shared").value().file_id;
        }

        [[nodiscard]] DfsVector vector() const {
            return quiet.node->dfs()->make_vector(quiet.owner.id(), file).value().second;
        }

        [[nodiscard]] static DbRow row(DfsVector&               vector,
                                       const Actor<KeyPrivate>& author,
                                       const std::string&       key,
                                       const std::string&       value,
                                       std::uint64_t            timestamp) {
            DbRow result { { "id", key },
                           { "value", value },
                           { "actor", author.id().to_string() },
                           { "status", "1" },
                           { "timestamp", std::to_string(timestamp) } };
            result["sign"] = ByteArray(author.key().sign(vector.calculate_hash(result).first).value()).toString();
            return result;
        }

        [[nodiscard]] std::optional<std::string> value(const std::string& key) const {
            return quiet.node->dfs()->read_dictionary(quiet.owner.id(), file, key);
        }
    };

    // A stranger wrote a key first, dated for the end of time: the owner of the dictionary still has the last word
    void owner_of_a_key() {
        SharedDictionary shared;
        auto             vector = shared.vector();
        const auto       held   = SharedDictionary::row(vector,
                                                shared.stranger,
                                                "avatar",
                                                "stranger",
                                                std::numeric_limits<std::int64_t>::max());
        TEST_REQUIRE(vector.local_add(held, true).has_value());
        TEST_REQUIRE_EQ(shared.value("avatar").value(), std::string("stranger"));
        const auto& owner = shared.quiet.owner.id();
        TEST_REQUIRE(shared.quiet.node->dfs()->dictionary_set_value(owner, shared.file, "avatar", "owner", owner));
        TEST_REQUIRE_EQ(shared.value("avatar").value(), std::string("owner"));
        static_cast<void>(vector.local_add(held, true));
        TEST_REQUIRE_EQ(shared.value("avatar").value(), std::string("owner"));
    }

    // One row that cannot go in does not hold the others of its page
    void conflicting_row() {
        SharedDictionary shared;
        auto             vector = shared.vector();
        const auto&      owner  = shared.quiet.owner.id();
        TEST_REQUIRE(shared.quiet.node->dfs()->dictionary_set_value(owner, shared.file, "taken", "owner", owner));
        auto package    = vector.generate_content_package_empty().value();
        package.content = {
            SharedDictionary::row(vector, shared.stranger, "first", "1", 1000),
            SharedDictionary::row(vector, shared.stranger, "taken", "stranger", Utils::current_date_ms() + 60'000),
            SharedDictionary::row(vector, shared.stranger, "zlast", "3", 1000),
        };
        TEST_REQUIRE(vector.handle_package(package));
        TEST_REQUIRE_EQ(shared.value("first").value(), std::string("1"));
        TEST_REQUIRE_EQ(shared.value("taken").value(), std::string("owner"));
        TEST_REQUIRE_EQ(shared.value("zlast").value(), std::string("3"));
    }

    // An export from before a wallet was made comes back over the profile that has it
    void older_export() {
        Home home;
        auto node = std::make_unique<CoreNode>(false, true, 0);
        node->process();
        const auto system = user();
        const auto main   = user();
        const auto wallet = user();
        auto       here   = PrivateProfile::create(system, main, "password", node.get());
        here.add_wallet(wallet);
        const ImportedUser old { .system        = system.id(),
                                 .main          = main.id(),
                                 .actors        = { system, main },
                                 .imports       = {},
                                 .wallet_names  = {},
                                 .creation_date = 1,
                                 .modified_date = 1 };
        static_cast<void>(PrivateProfile::import(old, "password", node.get()));
        const auto merged = PrivateProfile::load(system.id(), "password", node.get());
        TEST_REQUIRE_EQ(merged.actors().size(), std::size_t(3));
        TEST_REQUIRE(merged.get_actor(wallet.id()).has_value());

        static_cast<void>(PrivateProfile::import(old, "another password", node.get()));
        std::size_t kept = 0;
        for (const auto& entry : std::filesystem::directory_iterator(Profiles::folder)) {
            kept += entry.path().filename().string().find(".before-import-") != std::string::npos ? 1 : 0;
        }
        TEST_REQUIRE_EQ(kept, std::size_t(1));
    }

    void moved_digit() {
        Home home;
        auto node = std::make_unique<CoreNode>(false, false, 0);
        node->process();
        TEST_REQUIRE(node->create_new_network("hostile", "hostile"));
        const auto sender   = user();
        const auto receiver = user();
        for (const auto* actor : { &sender, &receiver }) {
            TEST_REQUIRE(node->actor_index()->save_actor(actor->to_public()).has_value());
        }
        const auto  time = std::to_string(Utils::current_date_ms());
        Transaction transaction;
        transaction.set_sender(sender.id());
        transaction.set_receiver(receiver.id());
        transaction.set_token(sender.id());
        transaction.set_type(TransactionType::Regular);
        transaction.set_section(node->dag()->current_section() + SectionId(1));
        transaction.set_amount(BigNumberFloat("100"));
        transaction.set_timestamp(std::stoull(time));
        TEST_REQUIRE(transaction.sign(sender));
        // The text under the hash has no borders between its fields
        auto altered = transaction;
        altered.set_amount(BigNumberFloat("64" + time.substr(0, 1), NumeralBase::Hex));
        altered.set_timestamp(std::stoull(time.substr(1)));
        TEST_REQUIRE_EQ(altered.calculate_hash_hex(), transaction.calculate_hash_hex());
        TEST_REQUIRE(altered.verify(sender.to_public()));
        TEST_REQUIRE_EQ(node->dag()->prove_transaction(altered, {}), TransactionProveError::WrongHash);
    }

    void known_token() {
        Home home;
        auto node = std::make_unique<CoreNode>(false, false, 0);
        node->process();
        TEST_REQUIRE(node->create_new_network("hostile", "hostile"));
        const auto stranger = user();
        TEST_REQUIRE(node->actor_index()->save_actor(stranger.to_public()).has_value());
        Transaction transaction;
        transaction.set_sender(stranger.id());
        transaction.set_receiver(node->account_controller()->system_actor().id());
        transaction.set_token(TokenId(ChainConst::ROCC_TOKEN_ID));
        transaction.set_type(TransactionType::InitContract);
        transaction.set_amount(BigNumberFloat("900000000000"));
        transaction.set_section(node->dag()->current_section() + SectionId(1));
        transaction.set_timestamp(Utils::current_date_ms());
        TEST_REQUIRE(transaction.sign(stranger));
        TEST_REQUIRE_EQ(node->dag()->prove_transaction(transaction, {}), TransactionProveError::InvalidTokenCount);
    }
} // namespace

int main(int argc, char* argv[]) {
    const std::map<std::string, std::function<void()>, std::less<>> all {
        { "account-type", account_type },
        { "closed-admission", closed_admission },
        { "conflicting-row", conflicting_row },
        { "damaged-pack", damaged_pack },
        { "encrypted-remove", encrypted_remove },
        { "endless-start", endless_start },
        { "file-name-text", file_name_text },
        { "foreign-invite", foreign_invite },
        { "known-token", known_token },
        { "long-amount", long_amount },
        { "long-name", long_name },
        { "moved-digit", moved_digit },
        { "older-export", older_export },
        { "owner-of-a-key", owner_of_a_key },
        { "request-encodings", request_encodings },
        { "random-ids", random_ids },
        { "request-text", request_text },
        { "second-wallet", second_wallet },
        { "unasked-accounts", unasked_accounts },
        { "unknown-account", unknown_account },
    };
    TEST_REQUIRE_EQ(argc, 2);
    TEST_REQUIRE(all.contains(std::string_view(argv[1])));
    all.find(std::string_view(argv[1]))->second();
    std::cout << argv[1] << " PASSED" << std::endl;
    return 0;
}
