#include "chain/actor_index.h"
#include "chain/dag.h"
#include "core/extrachain_node.h"
#include "dag_admission_fixture.h"
#include "managers/account_controller.h"
#include "network/network_service.h"
#include "test_support.h"
#include "utils/db_connector.h"
#include "utils/legacy_compression.h"
#include <chrono>
#include <future>
#include <thread>

namespace {
    class Peer final : public SocketService {
    public:
        explicit Peer(PeerContext &context)
            : SocketService(context) {
            identifier_ = std::string(64, 'a');
            activated_  = true;
            peer_meta_  = PeerMeta { };
        }
        bool is_active() const override {
            return activated_.load();
        }
        std::string protocol_string() const override {
            return "test";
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
        void send_message(std::span<const std::uint8_t> bytes, Priority) override {
            if (bytes.size() <= crypto_sign_BYTES)
                return;
            const auto body = MessagePack::deserialize<MessageBody>(
                std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size() - crypto_sign_BYTES));
            if (body.has_value() && body.value().status == MessageStatus::Request) {
                if (body.value().message_type == MessageType::DagPackList) {
                    ++pack_requests_;
                }
                if (body.value().message_type == MessageType::DagLightData) {
                    ++light_requests_;
                }
            }
            if (body.has_value() && body.value().message_type == MessageType::DagSyncLastInfo
                && body.value().status == MessageStatus::Response) {
                const auto info = MessagePack::deserialize<DagLastInfo>(body.value().data);
                TEST_REQUIRE(info.has_value());
                std::lock_guard lock(mutex_);
                last_info_ = info.value();
                return;
            }
            if (body.has_value() && body.value().message_type == MessageType::DagFileSections
                && body.value().status == MessageStatus::Response) {
                ++file_responses_;
                return;
            }
            if (body.has_value() && body.value().message_type == MessageType::DagFileSections) {
                const auto range = MessagePack::deserialize<SectionRange>(body.value().data);
                TEST_REQUIRE(range.has_value());
                const auto base =
                    WireFormat::wire() == WireFormat::Mode::Legacy ? NumeralBase::Hex : NumeralBase::Dec;
                std::lock_guard lock(mutex_);
                last_request_ = body.value().message_id;
                range_        = { SectionId::create(range.value().first, base).value(),
                                  SectionId::create(range.value().last, base).value() };
            }
        }
        std::string last_request() {
            std::lock_guard lock(mutex_);
            return last_request_;
        }
        void enable_pack_sync() {
            peer_meta_.dag_version = CURRENT_DAG_VERSION;
        }
        std::pair<SectionId, SectionId> range() {
            std::lock_guard lock(mutex_);
            return range_;
        }
        unsigned file_responses() const {
            return file_responses_.load();
        }
        unsigned pack_requests() const {
            return pack_requests_.load();
        }
        unsigned light_requests() const {
            return light_requests_.load();
        }
        std::optional<DagLastInfo> last_info() {
            std::lock_guard lock(mutex_);
            return last_info_;
        }

    private:
        std::mutex  mutex_;
        std::string last_request_;
        std::pair<SectionId, SectionId> range_;
        std::optional<DagLastInfo>      last_info_;
        std::atomic<unsigned>           file_responses_ { 0 };
        std::atomic<unsigned>           pack_requests_ { 0 };
        std::atomic<unsigned>           light_requests_ { 0 };
    };

    // A Full node that fell behind gets the missing tail from a Light peer that keeps it,
    // a Light peer reports its range, and a Light node does not take its snapshot from a Light peer.
    void check_light_source(Dag                              &dag,
                            Peer                             &peer,
                            ExtraChain::Core::ExtraChainNode &node,
                            const Actor<KeyPrivate>          &owner,
                            const Actor<KeyPrivate>          &token) {
        const auto light_info = [](const SectionId &first) {
            return DagLastInfo { .last_section_id         = SectionId(40),
                                 .last_control_section_id = SectionId(-1),
                                 .last_control_hash       = std::string(),
                                 .zero_date               = 0,
                                 .status                  = DagStatus::Ready,
                                 .mode                    = DagMode::Light,
                                 .first_section_id        = first };
        };
        const auto wait_ready = [&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (dag.status() != DagStatus::Ready && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            TEST_REQUIRE_EQ(dag.status(), DagStatus::Ready);
        };
        Responder response(node.network());
        response.add_identifier(peer.identifier());
        peer.enable_pack_sync();

        // The Light peer does not keep section 21, so it is not a source. The sync decision
        // returns the node to Ready, so no request after that means none was made.
        dag.start_sync();
        dag.network_status_sync_response(light_info(SectionId(30)), response);
        wait_ready();
        TEST_REQUIRE(peer.last_request().empty());

        // The Light peer keeps sections 10..40: file sections 21..40, no pack sync.
        dag.start_sync();
        dag.network_status_sync_response(light_info(SectionId(10)), response);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (peer.last_request().empty() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        TEST_REQUIRE(!peer.last_request().empty());
        TEST_REQUIRE_EQ(peer.range().first, SectionId(21));
        TEST_REQUIRE_EQ(peer.range().second, SectionId(40));
        TEST_REQUIRE_EQ(peer.pack_requests(), 0u);

        // Each previous-section reference of Light peer data must name a known transaction.
        const auto transaction = [&](int amount, unsigned stamp, int section, std::set<std::string> previous) {
            Transaction tx;
            tx.set_type(TransactionType::Conversion);
            tx.set_sender(owner.id());
            tx.set_receiver(owner.id());
            tx.set_token(token.id());
            tx.set_meta(owner.id().to_string());
            tx.set_section(SectionId(section));
            tx.set_amount(BigNumberFloat(amount));
            tx.set_timestamp(stamp);
            tx.set_prev_hashs(previous);
            TEST_REQUIRE(tx.sign(owner));
            return tx;
        };
        const auto first  = transaction(2, 1, 21, {});
        const auto broken = transaction(1, 2, 22, { std::string(64, 'f') });
        const auto linked = transaction(1, 2, 22, { first.hash() });
        const auto links  = [](const std::vector<Section> &sections) {
            std::map<SectionId, std::pair<std::set<std::string>, std::set<std::string>>> result;
            for (const auto &section : sections) {
                result.emplace(section.id, std::pair { section.hashs(), section.prev_hashs() });
            }
            return result;
        };
        const Section first_section { .id = SectionId(21), .transactions = { first } };
        TEST_REQUIRE(DagAdmissionTestFixture::resolves_previous_sections(dag,
                                                                         links({ first_section,
                                                                                 Section { .id = SectionId(22),
                                                                                           .transactions = {
                                                                                               linked } } })));
        TEST_REQUIRE(!DagAdmissionTestFixture::resolves_previous_sections(dag,
                                                                          links({ first_section,
                                                                                  Section { .id = SectionId(22),
                                                                                            .transactions = {
                                                                                                broken } } })));
        // Section 20 is local and has no transaction, so a reference from section 21 cannot resolve.
        TEST_REQUIRE(!DagAdmissionTestFixture::resolves_previous_sections(dag,
                                                                          links({ Section {
                                                                              .id           = SectionId(21),
                                                                              .transactions = { linked } } })));

        Responder source(node.network());
        source.add_identifier(peer.identifier());
        source.set_message_id(peer.last_request());
        const auto deliver = [&](const Section &last) {
            WireFormat::Scope canonical(WireFormat::Mode::Canonical);
            FileSectionsSync  packet { .to = SectionId(40), .sections = {}, .last_section = SectionId(40) };
            packet.sections.push_back({ SectionId(21), Json::serialize(first_section) });
            packet.sections.push_back({ SectionId(22), Json::serialize(last) });
            for (SectionId id(23); id <= SectionId(40); ++id) {
                packet.sections.push_back({ id, Json::serialize(Section { .id = id }) });
            }
            const auto compressed = LegacyCompression::compress(MessagePack::serialize(packet));
            TEST_REQUIRE(compressed.has_value());
            dag.network_file_sections_response(compressed.value(), source);
        };
        deliver(Section { .id = SectionId(22), .transactions = { broken } });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        TEST_REQUIRE(!dag.read_section(SectionId(21)).has_value());
        deliver(Section { .id = SectionId(22), .transactions = { linked } });
        const auto stored_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!dag.read_section(SectionId(22)).has_value()
               && std::chrono::steady_clock::now() < stored_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        TEST_REQUIRE(dag.read_section(SectionId(22)).value().transactions.contains(linked));
        TEST_REQUIRE(dag.read_section(SectionId(21)).value().transactions.contains(first));
        wait_ready();

        // A Light node reports its tip and first kept section, without a control.
        dag.set_mode(DagMode::Light);
        DagAdmissionTestFixture::set_first_saved_section(dag, SectionId(10));
        DagAdmissionTestFixture::leave_sync(dag);
        dag.network_status_sync_request(response);
        const auto reported = peer.last_info();
        TEST_REQUIRE(reported.has_value());
        TEST_REQUIRE_EQ(reported->mode, DagMode::Light);
        TEST_REQUIRE_EQ(reported->first_section_id, SectionId(10));
        TEST_REQUIRE_EQ(reported->last_section_id, dag.current_section());
        TEST_REQUIRE_EQ(reported->last_control_section_id, SectionId(-1));
        TEST_REQUIRE(reported->last_control_hash.empty());

        // A Light node takes its snapshot only from a Full peer.
        dag.start_sync();
        dag.network_status_sync_response(light_info(SectionId(10)), response);
        wait_ready();
        TEST_REQUIRE_EQ(peer.light_requests(), 0u);
    }
} // namespace

int main(int argc, char** argv) {
    const auto original = std::filesystem::current_path();
    const auto home =
        std::filesystem::temp_directory_path() / ("extrachain-history-sync-" + Utils::generate_random_hex(8));
    std::filesystem::create_directories(home);
    std::filesystem::current_path(home);
    Actor<KeyPrivate> owner;
    Actor<KeyPrivate> token;
    owner.create(ActorType::User);
    token.create(ActorType::User);
    auto node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, true, 0);
    node->process();
    Logger::instance().set_debug(true);
    node->account_controller()->create_profile("history-sync", ActorType::User, owner);
    TEST_REQUIRE(node->actor_index()->save_actor(token.to_public()).has_value());
    node->actor_index()->set_network_id(owner.id());
    auto &dag = *node->dag();
    dag.set_mode(DagMode::Full);
    Transaction initial;
    initial.set_type(TransactionType::Balance);
    initial.set_sender(owner.id());
    initial.set_receiver(owner.id());
    initial.set_token(owner.id());
    initial.set_section(SectionId(1));
    initial.set_amount(BigNumberFloat(5));
    TEST_REQUIRE(initial.sign(owner));
    TEST_REQUIRE(dag.save_transaction(initial));
    TEST_REQUIRE(
        dag.cache().write_cached_balances({ { { owner.id(), owner.id() }, BigNumberFloat(5) } }, SectionId(20)));
    dag.set_current_section(SectionId(20));
    dag.set_status(DagStatus::Ready);
    auto peer = std::make_shared<Peer>(*node->network());
    node->network()->connections()->insert(peer);
    const std::string_view scenario = argc == 2 ? std::string_view(argv[1]) : std::string_view();
    if (scenario == "packs") {
        // A pack that fails its check stops the round, and in the same epoch neither it nor a later pack is asked
        // again: a phone behind by an epoch could not check the next one and downloaded every later pack for nothing
        peer->enable_pack_sync();
        Responder response(node->network());
        response.add_identifier(peer->identifier());
        const auto info = [](Pack::PackId id) {
            return PackInfo { .pack_id       = id,
                              .first_section = SectionId(id * Pack::SECTIONS_PER_PACK),
                              .last_section  = SectionId((id + 1) * Pack::SECTIONS_PER_PACK - 1) };
        };
        const PackList list { .packs = { info(7), info(8), info(9) } };
        // Nobody asked this peer for its packs
        dag.network_pack_list_response(list, response);
        TEST_REQUIRE(!DagAdmissionTestFixture::pack_queue(dag).first.has_value());
        DagAdmissionTestFixture::answer_packs(dag, list, response);
        auto queue = DagAdmissionTestFixture::pack_queue(dag);
        TEST_REQUIRE(queue.first == std::optional<Pack::PackId>(7));
        TEST_REQUIRE_EQ(queue.second.size(), std::size_t(2));
        dag.network_pack_data_response(PackData { .pack_id = 7, .offset = 0, .total_size = 4, .bytes = "junk" },
                                       response);
        queue = DagAdmissionTestFixture::pack_queue(dag);
        TEST_REQUIRE(!queue.first.has_value() && queue.second.empty());
        DagAdmissionTestFixture::answer_packs(dag, list, response);
        queue = DagAdmissionTestFixture::pack_queue(dag);
        TEST_REQUIRE(!queue.first.has_value() && queue.second.empty());
        // An earlier pack is still asked for
        DagAdmissionTestFixture::answer_packs(dag, PackList { .packs = { info(6), info(7) } }, response);
        TEST_REQUIRE(DagAdmissionTestFixture::pack_queue(dag).first == std::optional<Pack::PackId>(6));
        node->cleanUp();
        peer.reset();
        node.reset();
        std::filesystem::current_path(original);
        std::filesystem::remove_all(home);
        std::puts("PASS");
        return 0;
    }
    if (scenario == "control-requests") {
        // The request of a peer for a missing control, or its false claim that a control is wrong, made a node
        // erase all controls from there to its tip and build them again in the handler of the message
        for (SectionId id(0); id <= SectionId(200); ++id) {
            if (!dag.read_section(id).has_value()) {
                TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, Section { .id = id }));
            }
        }
        DagAdmissionTestFixture::start_chain_at_genesis(dag);
        dag.set_current_section(SectionId(200));
        TEST_REQUIRE(dag.cache().write_cached_balances({ { { owner.id(), owner.id() }, BigNumberFloat(5) } },
                                                       SectionId(200)));
        TEST_REQUIRE(dag.generate_hash_from_section(SectionId(0), Force::Active, Force::None).has_value());
        const auto control = [&](int id) {
            return dag.read_control(SectionId(id)).value_or(DagControl {}).control;
        };
        const auto right = control(100);
        TEST_REQUIRE_EQ(right.size(), std::size_t(64));
        // Stays only while nobody builds the controls up to the tip again
        const std::string mark(64, '0');
        TEST_REQUIRE(DagAdmissionTestFixture::write_control(dag, SectionId(160), mark));
        const auto settle = [&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            std::promise<void> done;
            node->post_storage([&] {
                done.set_value();
            });
            done.get_future().wait();
        };
        const auto wait_right = [&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (control(100) != right && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            settle();
            TEST_REQUIRE_EQ(control(100), right);
            TEST_REQUIRE_EQ(control(160), mark);
        };
        peer->enable_pack_sync();
        Responder response(node->network());
        response.add_identifier(peer->identifier());

        // A gap is filled
        TEST_REQUIRE(DagAdmissionTestFixture::remove_control(dag, SectionId(80)));
        TEST_REQUIRE(DagAdmissionTestFixture::remove_control(dag, SectionId(100)));
        dag.network_request_control_section({ .from = SectionId(40), .to = SectionId(140) }, response);
        wait_right();
        TEST_REQUIRE(!control(80).empty());

        // Two peers agree with the local sections: the controls are right, or only the wrong one changes
        const auto confirm = [&] {
            TEST_REQUIRE(DagAdmissionTestFixture::expect_repair(dag, response, SectionId(81), SectionId(100)));
            FileSectionsSync  packet { .to = SectionId(100), .last_section = SectionId(200) };
            WireFormat::Scope canonical(WireFormat::Mode::Canonical);
            for (SectionId id(81); id <= SectionId(100); ++id) {
                packet.sections.push_back({ id, Json::serialize(dag.read_section(id).value()) });
            }
            const auto compressed = LegacyCompression::compress(MessagePack::serialize(packet));
            TEST_REQUIRE(compressed.has_value());
            dag.network_file_sections_response(compressed.value(), response);
        };
        confirm();
        wait_right();
        TEST_REQUIRE(DagAdmissionTestFixture::write_control(dag, SectionId(100), mark));
        confirm();
        wait_right();

        // The start and the end of a sync fill the gaps too, and leave the rest
        const auto first_gap = control(60);
        TEST_REQUIRE(DagAdmissionTestFixture::remove_control(dag, SectionId(60)));
        TEST_REQUIRE(DagAdmissionTestFixture::remove_control(dag, SectionId(100)));
        TEST_REQUIRE(DagAdmissionTestFixture::remove_control(dag, SectionId(120)));
        DagAdmissionTestFixture::control_index(dag).put(SectionId(60), mark);
        DagAdmissionTestFixture::repair_control_chain(dag);
        TEST_REQUIRE_EQ(control(60), first_gap);
        TEST_REQUIRE_EQ(dag.read_section(SectionId(60)).value().control.value_or(""), first_gap);
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::control_index(dag).row_count(), std::uint64_t(11));
        wait_right();

        // The controls of a history that this node does not keep cannot be built
        TEST_REQUIRE(DagAdmissionTestFixture::remove_control(dag, SectionId(40)));
        DagAdmissionTestFixture::set_first_saved_section(dag, SectionId(61));
        dag.network_request_control_section({ .from = SectionId(20), .to = SectionId(60) }, response);
        wait_right();
        TEST_REQUIRE(control(40).empty());

        node->cleanUp();
        peer.reset();
        node.reset();
        std::filesystem::current_path(original);
        std::filesystem::remove_all(home);
        std::puts("PASS");
        return 0;
    }
    if (scenario == "controls" || scenario == "tip" || scenario == "light") {
        const bool tip = scenario == "tip";
        if (scenario == "controls") {
            peer->enable_pack_sync();
        }
        Transaction genesis;
        genesis.set_type(TransactionType::Genesis);
        genesis.set_sender(owner.id());
        genesis.set_receiver(owner.id());
        genesis.set_token(owner.id());
        genesis.set_section(SectionId(0));
        TEST_REQUIRE(genesis.sign(owner));
        TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag,
                                                                Section { .id           = SectionId(0),
                                                                          .transactions = { genesis } }));
        for (SectionId id(0); id <= SectionId(20); ++id) {
            if (!dag.read_section(id).has_value()) {
                TEST_REQUIRE(DagAdmissionTestFixture::store_raw_section(dag, Section { .id = id }));
            }
        }
        TEST_REQUIRE(dag.generate_hash_from_section(SectionId(0), Force::Active, Force::None).has_value());
        const auto expected = dag.read_control(SectionId(20)).value().control;
        const auto balances = dag.cache().read_cached_balances();
        if (scenario == "light") {
            check_light_source(dag, *peer, *node, owner, token);
        } else if (tip) {
            dag.start_sync();
            Responder response(node->network());
            response.add_identifier(peer->identifier());
            dag.network_status_sync_response({ SectionId(21), SectionId(20), expected, 0, DagStatus::Ready },
                                             response);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (peer->last_request().empty() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            TEST_REQUIRE(!peer->last_request().empty());
            TEST_REQUIRE_EQ(peer->range().first, SectionId(21));
            TEST_REQUIRE_EQ(peer->range().second, SectionId(21));
        } else {
            TEST_REQUIRE(DagAdmissionTestFixture::write_control(dag, SectionId(20), std::string(64, '0')));
            Responder response(node->network());
            response.add_identifier(peer->identifier());
            TEST_REQUIRE(DagAdmissionTestFixture::expect_repair(dag, response, SectionId(1), SectionId(20)));
            FileSectionsSync packet { .to = SectionId(20), .last_section = SectionId(20) };
            {
                WireFormat::Scope canonical(WireFormat::Mode::Canonical);
                for (SectionId id(1); id <= SectionId(20); ++id) {
                    auto section    = dag.read_section(id).value();
                    section.control = std::string(64, 'f');
                    packet.sections.push_back({ id, Json::serialize(section) });
                }
                const auto compressed = LegacyCompression::compress(MessagePack::serialize(packet));
                TEST_REQUIRE(compressed.has_value());
                dag.network_file_sections_response(compressed.value(), response);
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (dag.read_control(SectionId(20)).value_or(DagControl {}).control != expected
                   && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            TEST_REQUIRE_EQ(dag.read_control(SectionId(20)).value().control, expected);
        }
        // The light scenario accepts new transactions, so only the other scenarios keep the balances.
        if (scenario != "light") {
            TEST_REQUIRE_EQ(dag.cache().read_cached_balances(), balances);
        }
        TEST_REQUIRE(dag.read_section(SectionId(1)).value().transactions.contains(initial));
        node->cleanUp();
        peer.reset();
        node.reset();
        std::filesystem::current_path(original);
        std::filesystem::remove_all(home);
        std::puts("PASS");
        return 0;
    }
    dag.start_sync();
    Responder peer_response(node->network());
    peer_response.add_identifier(peer->identifier());
    dag.network_status_sync_response({ SectionId(40), SectionId(-1), "", 0, DagStatus::Ready }, peer_response);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (peer->last_request().empty() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_REQUIRE(!peer->last_request().empty());
    peer_response.set_message_id(peer->last_request());
    const auto transaction = [&](int amount, unsigned stamp, int section = 21) {
        Transaction tx;
        tx.set_type(TransactionType::Conversion);
        tx.set_sender(owner.id());
        tx.set_receiver(owner.id());
        tx.set_token(token.id());
        tx.set_meta(owner.id().to_string());
        tx.set_section(SectionId(section));
        tx.set_amount(BigNumberFloat(amount));
        tx.set_timestamp(stamp);
        TEST_REQUIRE(tx.sign(owner));
        return tx;
    };
    const auto deliver = [&](const std::vector<Section> &sections, bool complete = true) {
        WireFormat::Scope legacy(WireFormat::Mode::Legacy);
        FileSectionsSync  packet { .to = SectionId(40), .sections = { }, .last_section = SectionId(100) };
        if (complete) {
            const auto range = peer->range();
            for (auto index = range.first; index <= range.second; index += 1) {
                if (std::ranges::any_of(sections, [&](const auto &section) {
                        return section.id == index;
                    }))
                    continue;
                const auto stored  = dag.read_section(index);
                const auto section = stored.has_value() ? stored.value() : Section { .id = index };
                packet.sections.push_back({ index, Json::serialize(section) });
            }
        }
        for (const auto &section : sections) {
            packet.sections.push_back({ section.id, Json::serialize(section) });
        }
        auto compressed = LegacyCompression::compress(MessagePack::serialize(packet));
        TEST_REQUIRE(compressed.has_value());
        dag.network_file_sections_response(compressed.value(), peer_response);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    };
    const auto valid             = transaction(2, 1);
    deliver({ Section { .id = SectionId(21), .transactions = { valid } } }, false);
    TEST_REQUIRE(!dag.read_section(SectionId(21)).has_value());
    auto       invalid_signature = valid;
    invalid_signature.set_amount(BigNumberFloat(1));
    deliver({ Section { .id = SectionId(21), .transactions = { invalid_signature } } });
    TEST_REQUIRE(!dag.read_section(SectionId(21)).has_value());
    deliver({ Section { .id = SectionId(21), .transactions = { valid } },
              Section { .id = SectionId(22), .transactions = { transaction(4, 2, 22) } } });
    TEST_REQUIRE(!dag.read_section(SectionId(21)).has_value());
    TEST_REQUIRE(!dag.read_section(SectionId(22)).has_value());
    auto altered_initial = initial;
    altered_initial.set_amount(BigNumberFloat(100));
    TEST_REQUIRE(altered_initial.sign(owner));
    deliver({ Section { .id = SectionId(1), .transactions = { altered_initial } },
              Section { .id = SectionId(21), .transactions = { valid } } });
    TEST_REQUIRE(dag.read_section(SectionId(1)).value().transactions.contains(initial));
    TEST_REQUIRE(!dag.read_section(SectionId(21)).has_value());
    Transaction forged_genesis;
    forged_genesis.set_type(TransactionType::Genesis);
    forged_genesis.set_sender(token.id());
    forged_genesis.set_receiver(token.id());
    forged_genesis.set_section(SectionId(0));
    forged_genesis.set_amount(BigNumberFloat(0));
    TEST_REQUIRE(forged_genesis.sign(token));
    TEST_REQUIRE(dag.prove_transaction(forged_genesis, { }) == TransactionProveError::InvalidSignature);
    // An existing network's first section holds an empty balance of the zero actor; a credit to it stays invalid
    auto zero_balance = initial;
    zero_balance.set_receiver(ActorId());
    zero_balance.set_amount(BigNumberFloat(0));
    TEST_REQUIRE(zero_balance.sign(owner));
    TEST_REQUIRE(dag.prove_transaction(zero_balance, { }) == TransactionProveError::NoError);
    zero_balance.set_amount(BigNumberFloat(1));
    TEST_REQUIRE(zero_balance.sign(owner));
    TEST_REQUIRE(dag.prove_transaction(zero_balance, { }) == TransactionProveError::ReceiverZero);
    deliver({ Section { .id = SectionId(0), .transactions = { forged_genesis } },
              Section { .id = SectionId(21), .transactions = { valid } } });
    TEST_REQUIRE(!dag.read_section(SectionId(0)).has_value());
    TEST_REQUIRE(!dag.read_section(SectionId(21)).has_value());
    deliver({ Section { .id = SectionId(22), .transactions = { valid } } });
    TEST_REQUIRE(!dag.read_section(SectionId(22)).has_value());
    deliver({ Section { .id = SectionId(21), .transactions = { valid } },
              Section { .id = SectionId(21), .transactions = { valid } } });
    TEST_REQUIRE(!dag.read_section(SectionId(21)).has_value());
    deliver({ Section { .id = SectionId(21), .transactions = { valid } } });
    const auto stored = dag.read_section(SectionId(21));
    TEST_REQUIRE(stored.has_value() && stored.value().transactions.contains(valid));
    TEST_REQUIRE(dag.read_section(SectionId(1)).value().transactions.contains(initial));
    {
        // A response the requester would reject for its size is not built, and the same range
        // is refused afterwards without reading it; a range that fits is still served.
        const auto served = [&](const SectionId& from, const SectionId& to) {
            const auto before = peer->file_responses();
            dag.network_request_file_sections(from, to, peer_response);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (peer->file_responses() == before && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return peer->file_responses() > before;
        };
        const auto one_section = Json::serialize(dag.read_section(SectionId(21)).value()).size();
        DagAdmissionTestFixture::limit_file_sync_response(dag, one_section + 1);
        TEST_REQUIRE(!served(SectionId(1), SectionId(21)));
        DagAdmissionTestFixture::limit_file_sync_response(dag, std::nullopt);
        TEST_REQUIRE(!served(SectionId(1), SectionId(21)));
        TEST_REQUIRE(served(SectionId(21), SectionId(21)));
        TEST_REQUIRE(served(SectionId(1), SectionId(20)));

        // The requester asks for about 32 MiB at once, within [20, 2100] sections, and for a
        // quarter of the range after a section sync timed out.
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::file_sync_batch(dag), 2100);
        DagAdmissionTestFixture::fit_file_sync_batch(dag, 100, 64 * 1024 * 1024);
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::file_sync_batch(dag), 50);
        DagAdmissionTestFixture::fit_file_sync_batch(dag, 2100, 2100 * 1024);
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::file_sync_batch(dag), 2100);
        DagAdmissionTestFixture::fit_file_sync_batch(dag, 10, 1024 * 1024 * 1024);
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::file_sync_batch(dag), 20);
        DagAdmissionTestFixture::fit_file_sync_batch(dag, 2100, 2100 * 1024);
        DagAdmissionTestFixture::time_out_section_sync(dag, peer->identifier());
        TEST_REQUIRE_EQ(DagAdmissionTestFixture::file_sync_batch(dag), 525);
    }
    dag.stop();
    dag.set_status(DagStatus::Ready);
    dag.set_current_section(SectionId(120));
    dag.cache().check_and_update_cache_thread(dag.current_section());
    const auto cached_before = dag.cache().read_cached_balances();
    TEST_REQUIRE(cached_before.first >= SectionId(20));
    DbConnector cache_probe(ChainConst::BALANCE_CACHE);
    TEST_REQUIRE(cache_probe.open());
    const auto data_version = [&] {
        const auto rows = cache_probe.select("PRAGMA data_version");
        TEST_REQUIRE_EQ(rows.size(), std::size_t(1));
        return rows.front().at("data_version");
    };
    const auto version_before = data_version();
    peer->enable_pack_sync();
    for (int repeat = 0; repeat < 3; ++repeat) {
        DagAdmissionTestFixture::answer_packs(dag, PackList {}, peer_response);
        TEST_REQUIRE_EQ(dag.status(), DagStatus::Ready);
        TEST_REQUIRE_EQ(dag.cache().read_cached_balances(), cached_before);
        TEST_REQUIRE_EQ(data_version(), version_before);
    }
    TEST_REQUIRE(DagAdmissionTestFixture::installed_pack(dag, dag.current_section() + 20));
    DagAdmissionTestFixture::answer_packs(dag, PackList {}, peer_response);
    TEST_REQUIRE(DagAdmissionTestFixture::pack_history_dirty(dag));
    TEST_REQUIRE(std::filesystem::exists(ChainConst::PACK_REPLAY_REQUIRED));
    TEST_REQUIRE_EQ(data_version(), version_before);
    dag.set_current_section(dag.current_section() + 20);
    DagAdmissionTestFixture::answer_packs(dag, PackList {}, peer_response);
    TEST_REQUIRE(!DagAdmissionTestFixture::pack_history_dirty(dag));
    TEST_REQUIRE(!std::filesystem::exists(ChainConst::PACK_REPLAY_REQUIRED));
    TEST_REQUIRE(data_version() != version_before);
    TEST_REQUIRE_EQ(dag.cache().read_cached_balances().second, cached_before.second);
    const auto version_after = data_version();
    DagAdmissionTestFixture::answer_packs(dag, PackList {}, peer_response);
    TEST_REQUIRE_EQ(data_version(), version_after);
    cache_probe.close();
    TEST_REQUIRE(DagAdmissionTestFixture::installed_pack(dag, dag.current_section()));
    const auto cache_before_failed_reset = dag.cache().read_cached_balances();
    TEST_REQUIRE(cache_probe.open());
    TEST_REQUIRE(
        cache_probe.query("CREATE TRIGGER reject_cache_reset BEFORE DELETE ON balance_cache "
                          "BEGIN SELECT RAISE(ABORT, 'reset blocked'); END"));
    cache_probe.close();
    node->cleanUp();
    peer.reset();
    node.reset();
    node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    TEST_REQUIRE(DagAdmissionTestFixture::pack_history_dirty(*node->dag()));
    TEST_REQUIRE(std::filesystem::exists(ChainConst::PACK_REPLAY_REQUIRED));
    TEST_REQUIRE_EQ(node->dag()->cache().read_cached_balances(), cache_before_failed_reset);
    TEST_REQUIRE(cache_probe.open());
    TEST_REQUIRE(cache_probe.query("DROP TRIGGER reject_cache_reset"));
    cache_probe.close();
    node->cleanUp();
    node.reset();
    node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    TEST_REQUIRE_EQ(node->dag()->cache().section(), SectionId(-1));
    TEST_REQUIRE(!DagAdmissionTestFixture::pack_history_dirty(*node->dag()));
    TEST_REQUIRE(!std::filesystem::exists(ChainConst::PACK_REPLAY_REQUIRED));
    TEST_REQUIRE(node->dag()->cache().read_cached_balances().second.empty());
    node->dag()->cache().check_and_update_cache_thread(node->dag()->current_section());
    TEST_REQUIRE_EQ(node->dag()->cache().read_cached_balances().second, cached_before.second);
    const auto recovered_cache = node->dag()->cache().read_cached_balances();
    TEST_REQUIRE(recovered_cache.first >= SectionId(0));
    node->cleanUp();
    node.reset();
    node = std::make_unique<ExtraChain::Core::ExtraChainNode>(false, false, 0);
    node->process();
    TEST_REQUIRE_EQ(node->dag()->cache().read_cached_balances(), recovered_cache);
    TEST_REQUIRE(!std::filesystem::exists(ChainConst::PACK_REPLAY_REQUIRED));
    node->cleanUp();
    node.reset();
    std::filesystem::current_path(original);
    std::filesystem::remove_all(home);
    std::puts("PASS");
}
