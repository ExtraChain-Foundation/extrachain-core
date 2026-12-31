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

#include "core/extrachain_node.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>

#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>

#if defined(__linux__) && !defined(__ANDROID__)
    #include <malloc.h>
    #include <unistd.h>
#endif

#if defined(__linux__) && !defined(__ANDROID__) && defined(__GLIBC__)
    #include <cstdlib>

namespace {
    // glibc gives threads their own heap arenas, up to eight per core, and keeps the
    // partially used ones. A full node runs about twenty threads that allocate and free
    // short-lived consensus data. On the Ubuntu stand the median node heap after a
    // 30-minute combined run was 176 MiB with the default and 127 MiB with two arenas.
    // An explicit MALLOC_ARENA_MAX from the operator still takes precedence.
    void limit_allocator_arenas() {
        if (std::getenv("MALLOC_ARENA_MAX") == nullptr)
            mallopt(M_ARENA_MAX, 2);
        // glibc raises its mmap threshold to the largest block freed, up to 32 MiB, so batches
        // of up to 16 MiB end up inside the heap and leave holes there that malloc_trim cannot
        // return. A fixed threshold keeps them in mmap. One-hour A/B on the Ubuntu stand with
        // 1 MiB files: free heap 139 -> 56 MiB, node memory median 289 -> 225 MiB, maximum
        // 646 -> 429 MiB. An explicit MALLOC_MMAP_THRESHOLD_ from the operator still wins.
        if (std::getenv("MALLOC_MMAP_THRESHOLD_") == nullptr)
            mallopt(M_MMAP_THRESHOLD, 1024 * 1024);
    }
} // namespace
#endif

#include <msgpack.hpp>
#include <sodium/core.h>

#include "chain/dag.h"
#include "chain/dag_migration.h"
#include "extrachain_version.h"
#include "chain/actor.h"
#include "dfs/dfs_service.h"
#include "chain/actor_index.h"
#include "chain/transaction.h"
#include "encryption/encryption_tools.h"
#include "managers/account_controller.h"
#include "managers/luminance_manager.h"
#include "managers/data_mining_manager.h"
#include "managers/token_manager.h"
#include "managers/thoth_manager.h"
#include "managers/janus_manager.h"
#include "dfs/collection_template.h"
#include "network/network_service.h"
#include "network/peer_identity.h"
#include "network/network_runtime.h"
#include "network/wire_format.h"
#include "network/websocket_service.h"
#include "runtime/deadline_task.h"
#include "runtime/periodic_task.h"
#include "chat/chat_manager.h"
#include "contracts/contract_manager.h"
#include "contracts/contract_codec.h"
#include "contracts/contract_hash.h"
#include "contracts/contract_module.h"
#include "contracts/standard_token.h"
#include "contracts/contract_transaction.h"
#include "contracts/dfs_contract_storage.h"
#include "contracts/toolchain_registry.h"
#include "consensus/consensus_service.h"
#include "utils/exc_utils.h"
#include "utils/msgpack_limits.h"

std::atomic<bool> node_enabled { true };

namespace {
    std::string contract_hash_prefix(std::string_view value) {
        return std::string(value.substr(0, std::min<std::size_t>(value.size(), 12)));
    }

    std::vector<ContractTransitionData> contract_transitions(
        const ExtraChain::Contracts::PreparedContractChange& change,
        bool                                                 inline_checkpoints = false) {
        std::vector<ContractTransitionData> result;
        const auto                          append = [&](const auto&                                          self,
                                const ExtraChain::Contracts::PreparedContractChange& parent) -> void {
            std::size_t child_index = 0;
            for (const auto& effect : parent.output.effects) {
                if (effect.kind != ExtraChain::Contracts::ContractEffectKind::ContractCall) {
                    continue;
                }
                if (child_index >= parent.children.size()) {
                    return;
                }
                const auto& child = parent.children[child_index++];
                const auto& version = child.record.versions.at(child.record.active_version - 1);
                const auto& revision = version.revisions.back();
                result.push_back(ContractTransitionData {
                    .contract_id         = child.record.contract_id,
                    .caller_contract_id  = parent.record.contract_id,
                    .kind                = child.record.kind,
                    .language            = child.record.language,
                    .method              = effect.operation,
                    .arguments_base64    = Utils::to_base64(effect.arguments),
                    .module_hash         = version.module_hash,
                    .previous_state_hash = revision.previous_hash,
                    .state_hash          = revision.state_hash,
                    .effects_hash        = ExtraChain::Contracts::Codec::effect_hash(child.output.effects),
                    .effects_base64 =
                        Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(child.output.effects)),
                    .version                 = version.version,
                    .revision                = revision.revision,
                    .checkpoint              = child.checkpoint,
                    .checkpoint_revision     = revision.checkpoint_revision,
                    .checkpoint_state_base64 = inline_checkpoints && child.checkpoint
                                                   ? std::optional<std::string>(Utils::to_base64(revision.state))
                                                   : std::nullopt,
                });
                self(self, child);
            }
        };
        append(append, change);
        return result;
    }

    std::expected<ExtraChain::Contracts::VerifiedInputs, ExtraChain::Contracts::ContractFailure>
    verify_contract_inputs(Dag*                                         dag,
                           DfsService*                                  dfs,
                           const ExtraChain::Contracts::VerifiedInputs& requested,
                           std::uint64_t                                block) {
        using namespace ExtraChain::Contracts;
        if (dag == nullptr || dfs == nullptr
            || requested.dag.size() + requested.dfs.size() > ContractMaximumProofs) {
            return std::unexpected(ContractFailure {
                .error  = ContractError::TooManyProofs,
                .detail = "Contract proof input is not valid",
            });
        }
        VerifiedInputs                  result;
        std::unordered_set<std::string> dag_ids;
        std::unordered_set<std::string> dfs_ids;
        for (const auto& proof : requested.dag) {
            if (proof.transaction_hash.empty() || proof.section > block
                || !dag_ids.insert(proof.transaction_hash).second
                || !dag->find_transaction(SectionId(proof.section), proof.transaction_hash).has_value()) {
                return std::unexpected(ContractFailure {
                    .error  = ContractError::InvalidProof,
                    .detail = "A DAG proof is not valid",
                });
            }
            const auto confirmations = block - proof.section + 1;
            if (confirmations < std::max<std::uint64_t>(1, proof.confirmations)) {
                return std::unexpected(ContractFailure {
                    .error  = ContractError::InvalidProof,
                    .detail = "A DAG proof does not have enough confirmations",
                });
            }
            result.dag.push_back(DagProof {
                .transaction_hash = proof.transaction_hash,
                .section          = proof.section,
                .confirmations    = confirmations,
            });
        }
        for (const auto& proof : requested.dfs) {
            const auto owner = ActorId::create(proof.owner_id);
            const auto key   = proof.owner_id + ':' + proof.file_id;
            if (!owner.has_value() || proof.file_id.empty() || !dfs_ids.insert(key).second) {
                return std::unexpected(ContractFailure {
                    .error  = ContractError::InvalidProof,
                    .detail = "A DFS proof is not valid",
                });
            }
            const auto row =
                Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dfs->get_db_instance(), *owner, proof.file_id);
            if (!row.has_value() || row->state != Dfs::FileState::Ready
                || (!proof.content_hash.empty() && proof.content_hash != row->hash)) {
                return std::unexpected(ContractFailure {
                    .error  = ContractError::InvalidProof,
                    .detail = "A DFS proof is not ready or has a different hash",
                });
            }
            result.dfs.push_back(DfsProof {
                .file_id      = row->file_id,
                .owner_id     = row->owner_id.to_string(),
                .content_hash = row->hash,
            });
        }
        return result;
    }

    bool verify_dfs_effect_authors(DfsService*                                          dfs,
                                   const ExtraChain::Contracts::PreparedContractChange& change,
                                   const ActorId&                                       sender) {
        for (const auto& effect : change.output.effects) {
            if (effect.kind != ExtraChain::Contracts::ContractEffectKind::DfsWrite
                || effect.operation == "tombstone") {
                continue;
            }
            try {
                if (dfs == nullptr) {
                    return false;
                }
                std::size_t offset = 0;
                auto        handle = msgpack::unpack(reinterpret_cast<const char*>(effect.arguments.data()),
                                              effect.arguments.size(),
                                              offset,
                                              nullptr,
                                              nullptr,
                                              MessagePack::unpack_limits(effect.arguments.size()));
                std::tuple<std::string, std::string, std::string, std::string> binding;
                handle.get().convert(binding);
                const auto  owner   = ActorId::create(effect.target);
                const auto& file_id = std::get<1>(binding);
                if (!owner.has_value()) {
                    return false;
                }
                const auto row =
                    Dfs::Tables::DirsFile::ActorSpace::get_dir_row(dfs->get_db_instance(), owner.value(), file_id);
                if (offset != effect.arguments.size() || !row.has_value() || row->actor_id != sender
                    || row->owner_id != owner.value() || row->state != Dfs::FileState::Ready
                    || row->hash != std::get<2>(binding)) {
                    return false;
                }
            } catch (const std::exception&) {
                return false;
            }
        }
        return std::ranges::all_of(change.children, [&](const auto& child) {
            return verify_dfs_effect_authors(dfs, child, sender);
        });
    }
} // namespace

namespace ExtraChain::Core {
    namespace {
        std::atomic<ExtraChainNode*> active_node { nullptr };
    }

    ExtraChainNode::ExtraChainNode(bool                          is_client_application,
                                   bool                          is_custom_app,
                                   std::uint16_t                 port,
                                   std::optional<RuntimeProfile> runtime_profile,
                                   std::string                   application_version,
                                   std::string                   bind_address)
        : is_client_application_(is_client_application)
        , is_custom_app_(is_custom_app)
        , application_version_(std::move(application_version))
        , bind_address_(std::move(bind_address))
        , ws_port_(port) {
        if (runtime_profile.has_value()) {
            runtime_profile_ = runtime_profile.value();
        } else {
#if defined(__ANDROID__) || defined(__APPLE__)
            runtime_profile_ = is_client_application_ ? RuntimeProfile::MobileLight : RuntimeProfile::FullNode;
#else
            runtime_profile_ = is_client_application_ ? RuntimeProfile::DesktopLight : RuntimeProfile::FullNode;
#endif
        }
#if defined(__linux__) && !defined(__ANDROID__) && defined(__GLIBC__)
        // Before the runtime starts its threads. A light client needs it too: 10 of its 69 MB were free blocks
        // of the arenas
        limit_allocator_arenas();
#endif
        const auto limits = runtime_limits();
        runtime_          = std::make_unique<NetworkRuntime>(RuntimeConfig {
                     .io_threads      = limits.io_workers,
                     .storage_threads = limits.storage_workers,
                     .compute_threads = limits.compute_workers,
        });
        serial_executor_  = std::make_unique<SerialExecutor>(boost::asio::make_strand(runtime_->executor()));
    }

    void ExtraChainNode::process() {
        ExtraChainNode* expected = nullptr;
        if (!active_node.compare_exchange_strong(expected, this)) {
            if (expected == this) {
                return;
            }
            eFatal("Two instances of Node");
        }

        if (sodium_init() < 0) {
            eFatal("Encryption init error");
            node_enabled.store(false);
            return;
        }

        const auto limits = runtime_limits();
        prepare_folders();

        // Must run before the Dag is created, so it reads the converted layout.
        if (DagMigration::needs_migration()) {
            eLog("[Node] Legacy DAG layout detected — migrating");
            auto last_log = std::chrono::steady_clock::time_point {};
            auto res =
                DagMigration::migrate(runtime_profile_ != RuntimeProfile::FullNode,
                                      [&last_log](const DagMigration::Progress& p) {
                                          const auto now = std::chrono::steady_clock::now();
                                          if (now - last_log < std::chrono::seconds(10) && p.stage != "done")
                                              return;
                                          last_log = now;
                                          eLog("[Node] Migration {}: {}/{}", p.stage, p.processed, p.total);
                                      });
            if (!res.has_value()) {
                eCritical("[Node] DAG migration failed: {}", magic_enum::enum_name(res.error()));
                node_enabled.store(false);
                return;
            } else {
                eSuccess("[Node] DAG migration complete");
            }
        }

        actor_index_        = std::make_unique<ActorIndex>(this);
        account_controller_ = std::make_unique<AccountController>(this);
        luminance_manager_  = std::make_unique<LuminanceManager>(this);
        network_service_    = create_network_service();
        dag_                = std::make_unique<Dag>(this);
        consensus_service_  = std::make_unique<ExtraChain::Consensus::ConsensusService>(*this);

        dag_sync_timer_          = DeadlineTask::create(runtime_executor(), [this] {
            dagTimerTick();
        });
        dag_peer_info_timer_     = DeadlineTask::create(runtime_executor(), [this] {
            dagPeerInfoTimerTick();
        });
        const auto periodic_task = [this](std::chrono::milliseconds interval, auto handler) {
            return PeriodicTask::create(runtime_executor(), interval, [this, handler] {
                (this->*handler)();
            });
        };
        reward_timer_ =
            periodic_task(std::chrono::milliseconds(MINING_TIMER_TICK), &ExtraChainNode::timer_reward_request);
        info_timer_       = periodic_task(std::chrono::seconds(10), &ExtraChainNode::timer_info_print);
        light_timer_      = periodic_task(std::chrono::seconds(10), &ExtraChainNode::timer_light_refresh);
        sync_retry_timer_ = PeriodicTask::create(serial_executor(), std::chrono::seconds(2), [this] {
            timer_sync_retry();
        });
        luminance_timer_  = periodic_task(std::chrono::seconds(30), &ExtraChainNode::timer_luminance_autoremove);
        // An import of many holders goes in hundreds of parts, one after the other.
        migration_timer_  = periodic_task(std::chrono::seconds(2), &ExtraChainNode::timer_legacy_migrations);
        dfs_              = create_dfs_service();
        contract_manager_ = std::make_unique<ExtraChain::Contracts::ContractManager>(
            std::make_unique<ExtraChain::Contracts::DfsContractStorage>(dfs_.get(),
                                                                        dag_.get(),
                                                                        consensus_service_.get()),
            ExtraChain::Contracts::ExecutionLimits {},
            ExtraChain::Contracts::RuntimeTuning {
                .max_concurrent_executions = limits.wasm_concurrency,
                .module_cache_entries      = runtime_profile() == RuntimeProfile::MobileLight ? 2U : 8U,
                .module_cache_bytes        = limits.wasm_cache_bytes_per_thread,
            });
        toolchain_registry_  = std::make_unique<ExtraChain::Contracts::ToolchainRegistry>(this);
        auto retry_contracts = [this](const ActorId&, const Dfs::DirRow& row) {
            if (row.folder == Dfs::Basic::TEMPLATE_CONTRACTS) {
                boost::asio::post(serial_executor(), [this] {
                    dag_->retry_contract_transactions();
                });
            }
        };
        core_connections_.emplace_back(dfs_->added_event().subscribe(retry_contracts));
        core_connections_.emplace_back(dfs_->downloaded_event().subscribe(retry_contracts));
        core_connections_.emplace_back(actor_index_->new_actor_saved_event().subscribe([this](ActorId) {
            boost::asio::post(serial_executor(), [this] {
                dag_->retry_contract_transactions();
            });
        }));
        core_connections_.emplace_back(actor_index_->actor_saved_event().subscribe([this](ActorId) {
            boost::asio::post(serial_executor(), [this] {
                dag_->retry_contract_transactions();
            });
        }));
        dmm_           = std::make_unique<DataMiningManager>(this);
        token_manager_ = std::make_unique<TokenManager>(this);
        chat_manager_  = std::make_unique<ChatManager>(this);
        core_connections_.emplace_back(
            dfs_->downloaded_event().subscribe([this](const ActorId& owner_id, const Dfs::DirRow& row) {
                boost::asio::post(serial_executor(), [this, owner_id, row] {
                    if (chat_manager_) {
                        chat_manager_->on_file_downloaded(owner_id, row);
                    }
                });
            }));
        core_connections_.emplace_back(dfs_->vector_row_added_event().subscribe(
            [this](const ActorId& owner_id, const Dfs::DirRow& row, const DbRow& db_row) {
                boost::asio::post(serial_executor(), [this, owner_id, row, db_row] {
                    if (chat_manager_) {
                        chat_manager_->on_vector_row_added(owner_id, row, db_row);
                    }
                });
            }));
        core_connections_.emplace_back(dfs_->vector_row_removed_event().subscribe(
            [this](const ActorId& owner_id, const Dfs::DirRow& row, const DbRow& db_row) {
                boost::asio::post(serial_executor(), [this, owner_id, row, db_row] {
                    if (chat_manager_) {
                        chat_manager_->on_vector_row_removed(owner_id, row, db_row);
                    }
                });
            }));
        thoth_manager_                 = std::make_unique<ThothManager>(this, application_version_);
        auto thoth_registry_downloaded = [this](const ActorId& owner_id, const Dfs::DirRow& row) {
            if (thoth_manager_) {
                thoth_manager_->on_registry_file_downloaded(owner_id, row);
            }
        };
        core_connections_.emplace_back(dfs_->wait_downloaded_event().subscribe(thoth_registry_downloaded));
        core_connections_.emplace_back(dfs_->downloaded_event().subscribe(thoth_registry_downloaded));
        janus_manager_ = std::make_unique<JanusManager>(this);

        // auto address         = "12.12.12.12";
        // auto port            = "1212";

        if (runtime_profile() == RuntimeProfile::FullNode) {
            reward_timer_->start();
            info_timer_->start();
            luminance_timer_->start();
            migration_timer_->start();
        } else {
            light_timer_->start();
            // A client that was mining when it closed mines again
            if (dag_->mode() == DagMode::Full) {
                reward_timer_->start();
            }
        }
        sync_retry_timer_->start();

        connect_signals();

        node_enabled = true;
        dag_->repair_control_chain();
        bool replay_pack_history;
        {
            std::lock_guard lock(dag_->pack_sync_mutex_);
            replay_pack_history = dag_->pack_history_dirty_;
        }
        if (dag_->mode() == DagMode::Full && dag_->chain_index_
            && (replay_pack_history || !dag_->chain_index_->derived_index_ready()))
            dag_->schedule_index_rebuild();
        initialized_event_.publish();
    }

    ExtraChainNode::~ExtraChainNode() {
        node_enabled.store(false);
        stop_runtime_tasks();
        release_core();
        eLog("ExtraChainNode::~ExtraChainNode");
        ExtraChainNode* expected = this;
        active_node.compare_exchange_strong(expected, nullptr);
        if (cleanup_callback_) {
            cleanup_callback_();
        }
    }

    void ExtraChainNode::stop_runtime_tasks() {
        if (actor_index_) {
            actor_index_->stop();
        }
        if (dag_sync_timer_) {
            dag_sync_timer_->cancel();
        }
        if (dag_peer_info_timer_) {
            dag_peer_info_timer_->cancel();
        }
        if (ready_timer_) {
            ready_timer_->cancel();
        }
        if (reward_timer_) {
            reward_timer_->stop();
        }
        if (info_timer_) {
            info_timer_->stop();
        }
        if (luminance_timer_) {
            luminance_timer_->stop();
        }
        if (migration_timer_) {
            migration_timer_->stop();
        }
        if (light_timer_) {
            light_timer_->stop();
        }
        if (sync_retry_timer_) {
            sync_retry_timer_->stop();
        }
    }

    void ExtraChainNode::release_core() {
        if (core_released_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (consensus_service_) {
            consensus_service_->leave();
        }
        node_enabled.store(false, std::memory_order_release);
        core_connections_.clear();
        dag_sync_timer_.reset();
        dag_peer_info_timer_.reset();
        ready_timer_.reset();
        reward_timer_.reset();
        info_timer_.reset();
        luminance_timer_.reset();
        migration_timer_.reset();
        light_timer_.reset();
        sync_retry_timer_.reset();
        if (dmm_)
            dmm_->prepare_shutdown();
        if (consensus_service_) {
            consensus_service_->deactivate();
        }
        if (thoth_manager_) {
            thoth_manager_->prepare_shutdown();
        }
        if (dfs_) {
            dfs_->prepare_shutdown();
        }
        if (network_service_) {
            network_service_->prepare_shutdown();
        }
        if (dag_) {
            dag_->stop();
        }
        if (runtime_) {
            runtime_->stop();
        }

        janus_manager_.reset();
        thoth_manager_.reset();
        chat_manager_.reset();
        token_manager_.reset();
        dmm_.reset();
        toolchain_registry_.reset();
        contract_manager_.reset();
        consensus_service_.reset();
        dfs_.reset();
        dag_.reset();
        network_service_.reset();
        luminance_manager_.reset();
        account_controller_.reset();
        actor_index_.reset();
    }

    void ExtraChainNode::cleanUp() {
        stop_runtime_tasks();
        release_core();
    }

    bool ExtraChainNode::create_new_network(const std::string& login, const std::string& password) {
        if (!AccountController::profiles_list().empty()) {
            eLog("Cannot create a new network: existing profile data found");
            return false;
        }

        eLog("[Node] Create network with login {}", login);
        auto consoleHash = Utils::calculate_hash(login + password);
        auto first       = account_controller_->create_profile(consoleHash, ActorType::DAppMaster);
        actor_index_->set_network_id(first.actors().front().id());
        // m_accountController->getProfile(first.id()).rename_wallet(first.id(), "King of the World");

        // Freshly created network starts at the current storage schema.
        auto settings        = Utils::read_settings();
        settings.dag_version = CURRENT_DAG_VERSION;
        settings.dfs_version = CURRENT_DFS_VERSION;
        Utils::write_settings(settings);

        this->create_new_dag();

        eSuccess("[Node] New network created");
        return true;
    }

    void ExtraChainNode::queue_actor_broadcast(Actor<KeyPublic> actor) {
        if (on_serial_executor()) {
            actors_broadcast_.push_back(std::move(actor));
            return;
        }
        boost::asio::post(serial_executor(), [this, actor = std::move(actor)]() mutable {
            actors_broadcast_.push_back(std::move(actor));
        });
    }

    bool ExtraChainNode::create_new_dag() {
        if (dag_->current_section() >= 0) {
            return false;
        }

        auto actor = account_controller_->system_actor();

        Transaction tx;
        tx.set_sender(actor.id());
        tx.set_receiver(actor.id());
        tx.set_type(TransactionType::Genesis);

        auto prepared_tx = dag_->prepare_transaction(tx, actor, true);
        if (!prepared_tx.has_value()) {
            eCritical("[Node] Can't prepare transaction for new network");
            std::exit(-10);
        }

        dag_->first_saved_section_ = BigNumber(0);
        auto save_result           = dag_->save_transaction(prepared_tx.value());
        if (!save_result) {
            eCritical("[Node] Can't save transaction for new network");
            std::exit(-11);
        }

        dag_->generate_hash();
        dag_->set_status(DagStatus::Ready);

        actor_index_->set_network_id(actor.id());

        return true;
    }

    bool ExtraChainNode::create_usernames_vector() {
        auto vector_template = Dfs::CollectionTemplate::create("Usernames")
                                   .value()
                                   .set_write_policy(Dfs::VectorWritePolicy::ActorNamespace)
                                   .add_fields({ Dfs::Field::String("name") });

        auto system_actor_id = account_controller()->system_actor().id();
        auto template_res    = dfs()->store_template(system_actor_id, vector_template);
        if (!template_res.has_value()) {
            eCritical("Can't create usernames, because {}", template_res.error());
            return false;
        }

        auto first_id = actor_index()->network_id();
        auto vec_res  = dfs()->store_vector(system_actor_id,
                                           system_actor_id,
                                           "Usernames",
                                           template_res->actor_id,
                                           template_res->file_id);
        if (!vec_res.has_value()) {
            return false;
        }

        return true;
    }

    bool ExtraChainNode::create_chat_templates() {
        auto system_actor_id = account_controller()->system_actor().id();
        auto chat_template   = Dfs::CollectionTemplate::create("Chat")
                                   .value()
                                   .set_write_policy(Dfs::VectorWritePolicy::ActorNamespace)
                                   .use_id()
                                   .add_fields({ Dfs::Field::Json("message").not_null() });

        auto chat_result = dfs()->store_template(system_actor_id, chat_template);
        if (!chat_result.has_value()) {
            eCritical("Can't create chat template, because {}", chat_result.error());
            return false;
        } else {
            eLog("Chats template created");
        }

        return true;
    }

    bool ExtraChainNode::create_subscription_template() {
        auto subscription_template = Dfs::CollectionTemplate::create("Subscription")
                                         .value()
                                         .set_write_policy(Dfs::VectorWritePolicy::ActorNamespace)
                                         .add_fields({ Dfs::Field::Integer("type").not_null(),
                                                       Dfs::Field::Integer("date_start").not_null(),
                                                       Dfs::Field::Bool("auto_renew").not_null().between(0, 1),
                                                       Dfs::Field::String("section_id").not_null(),
                                                       Dfs::Field::String("transaction_hash").not_null() });

        auto system_actor_id = account_controller()->system_actor().id();
        auto template_res    = dfs()->store_template(system_actor_id, subscription_template);
        if (!template_res.has_value()) {
            eCritical("Can't create subscription template, because {}", template_res.error());
            return false;
        }

        return true;
    }

    bool ExtraChainNode::create_token_template() {
        auto network_id = actor_index_->network_id();
        auto existing   = Dfs::Tables::DirsFile::ActorSpace::
            search_file_by_folder_and_name(dfs_->get_db_instance(),
                                           network_id,
                                           Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                                           "TokensRegistry");
        if (existing.has_value()) {
            return existing->state == Dfs::FileState::Ready;
        }

        auto tokens_template    = Dfs::CollectionTemplate::create("TokensRegistry")
                                      .value()
                                      .set_write_policy(Dfs::VectorWritePolicy::TokenRegistry)
                                      .add_fields({ Dfs::Field::String("name").not_null().length(3, 20),
                                                    Dfs::Field::String("ticker").not_null().length(2, 5),
                                                    Dfs::Field::String("count").not_null(),
                                                    Dfs::Field::ActorId("owner_id").not_null(),
                                                    Dfs::Field::String("color").not_null(),
                                                    Dfs::Field::String("smart"),
                                                    Dfs::Field::Integer("decimals").not_null().between(0, 18),
                                                    Dfs::Field::String("section_id").not_null(),
                                                    Dfs::Field::String("tx_hash").not_null() });
        tokens_template.primary = Dfs::Field::ActorId("token_id").not_null().unique();

        auto template_res = dfs_->store_template(network_id, tokens_template);
        if (!template_res.has_value()) {
            eCritical("Can't create token cache database, because {}", template_res.error());
            return false;
        }

        return true;
    }

    bool ExtraChainNode::create_token_vector() {
        auto network_id = actor_index()->network_id();
        if (network_id.is_zero()) {
            return false;
        }

        auto search_result = Dfs::Tables::DirsFile::ActorSpace::
            search_file_by_folder_and_name(dfs_->get_db_instance(),
                                           network_id,
                                           Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                                           "TokensRegistry");
        if (!search_result.has_value()) {
            return false;
        }

        auto registry =
            Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(dfs_->get_db_instance(),
                                                                              network_id,
                                                                              Dfs::Basic::TEMPLATE_VECTOR,
                                                                              "TokensRegistry");
        if (!registry.has_value()) {
            registry = dfs_->store_vector(network_id,
                                          network_id,
                                          "TokensRegistry",
                                          network_id,
                                          search_result.value().file_id);
            if (!registry.has_value()) {
                eCritical("Can't create token cache database, because {}", registry.error());
                return false;
            }
        } else if (registry->state != Dfs::FileState::Ready) {
            return false;
        }

        auto existing_native = dfs_->read_vector_row(network_id, registry->file_id, TokenId().to_string());
        if (existing_native.has_value()) {
            const auto& row = existing_native.value();
            return row.contains("owner_id") && row.at("owner_id") == network_id.to_string() && row.contains("name")
                   && row.at("name") == "ExtraCoin" && row.contains("ticker") && row.at("ticker") == "EXC"
                   && row.contains("status") && row.at("status") == "1";
        }

        auto tokens_row = TokenData { .token_id   = TokenId(),
                                      .owner_id   = network_id,
                                      .name       = "ExtraCoin",
                                      .ticker     = "EXC",
                                      .count      = BigNumberFloat(0),
                                      .color      = "#808080",
                                      .smart      = "",
                                      .decimals   = 8,
                                      .section_id = BigNumber(0),
                                      .tx_hash    = "" };

        WireFormat::Scope storage_format(WireFormat::Mode::Canonical);
        auto              registry_row = Utils::to_dbrow(tokens_row);
        // The registry derives these fields from the linked contract transaction.
        // Keep the stored row compatible with the established TokensRegistry schema.
        registry_row.erase("kind");
        registry_row.erase("language");
        auto res = dfs_->add_vector_row(registry.value().actor_id,
                                        registry.value().file_id,
                                        std::move(registry_row),
                                        network_id);
        if (!res) {
            return false;
        }

        return true;
    }

    bool ExtraChainNode::create_subscription_vector(const std::string& file_name) {
        auto network_id = actor_index()->network_id();
        if (network_id.is_zero()) {
            return false;
        }

        auto search_result = Dfs::Tables::DirsFile::ActorSpace::
            search_file_by_folder_and_name(dfs_->get_db_instance(),
                                           network_id,
                                           Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                                           "Subscription");
        if (!search_result.has_value()) {
            return false;
        }

        auto system_actor_id = account_controller()->system_actor().id();
        auto sub_res =
            dfs()->store_vector(system_actor_id, system_actor_id, file_name, network_id, search_result->file_id);
        if (!sub_res.has_value()) {
            return false;
        }

        return true;
    }

    bool ExtraChainNode::create_renames_template() {
        auto system_actor_id = account_controller()->system_actor().id();

        auto chat_template = Dfs::CollectionTemplate::create("Renames").value().use_id().add_fields(
            { Dfs::Field::Json("name").not_null() });

        auto chat_result = dfs()->store_template(system_actor_id, chat_template);
        if (!chat_result.has_value()) {
            eCritical("Can't create renames template, because {}", chat_result.error());
            return false;
        }

        eSuccess("Renames template created");
        return true;
    }

    DfsFileStatus ExtraChainNode::create_renames_vector() {
        auto row = this->dfs()->read_file_status_self("Renames");
        if (row.has_value()) {
            return DfsFileStatus::Existed;
        }

        const auto main_actor_id = this->account_controller()->current_profile().main_id();
        auto       network_id    = this->network_id();
        if (network_id.is_zero()) {
            return DfsFileStatus::CantCreate;
        }

        auto search_result = Dfs::Tables::DirsFile::ActorSpace::
            search_file_by_folder_and_name(dfs_->get_db_instance(),
                                           network_id,
                                           Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                                           "Renames");
        if (!search_result.has_value()) {
            return DfsFileStatus::CantCreate;
        }

        auto security_actor = Dfs::DataSecuritySelf { .my_actor = main_actor_id };
        auto store_chat_res = this->dfs()->store_vector(main_actor_id,
                                                        main_actor_id,
                                                        "Renames",
                                                        network_id,
                                                        search_result->file_id,
                                                        Dfs::DataSecurity::Self,
                                                        security_actor);

        if (!store_chat_res.has_value()) {
            return DfsFileStatus::CantCreate;
        }

        return DfsFileStatus::Created;
    }

    bool ExtraChainNode::create_file_id_template(Dfs::FileIdState with_state) {
        auto        system_actor_id = account_controller_->system_actor().id();
        std::string template_name   = with_state == Dfs::FileIdState::With ? "FilesListState" : "FilesList";
        auto        template_obj    = Dfs::CollectionTemplate::create(template_name).value().use_id();
        template_obj.add_fields({ Dfs::Field::Blob("owner").not_null(), Dfs::Field::Blob("file_id").not_null() });

        if (with_state == Dfs::FileIdState::With) {
            template_obj.add_fields({ Dfs::Field::Integer("state") });
        }

        auto template_res = dfs_->store_template(system_actor_id, template_obj);
        if (!template_res.has_value()) {
            eCritical("Can't create file id template, because {}", template_res.error());
            return false;
        }

        return true;
    }

    bool ExtraChainNode::create_file_id_vector(const std::string& vector_name, Dfs::FileIdState with_state) {
        auto network_id = actor_index_->network_id();
        auto system_id  = account_controller_->system_actor().id();

        if (network_id.is_zero() || system_id.is_zero()) {
            return false;
        }

        auto existing_vector =
            Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(dfs_->get_db_instance(),
                                                                              system_id,
                                                                              Dfs::Basic::TEMPLATE_VECTOR,
                                                                              vector_name);
        if (existing_vector.has_value()) {
            return true;
        }

        auto search_result = Dfs::Tables::DirsFile::ActorSpace::
            search_file_by_folder_and_name(dfs_->get_db_instance(),
                                           network_id,
                                           Dfs::Basic::TEMPLATE_COLLECTION_TEMPLATE,
                                           with_state == Dfs::FileIdState::With ? "FilesListState" : "FilesList");
        if (!search_result.has_value()) {
            return false;
        }

        auto store_res = dfs_->store_vector(system_id, system_id, vector_name, network_id, search_result->file_id);

        if (!store_res.has_value()) {
            eCritical("Can't create file id '{}' vector, because {}", vector_name, store_res.error());
            return false;
        }

        return true;
    }

    DfsFileStatus ExtraChainNode::create_channels_vector() {
        auto system_id = account_controller_->system_actor().id();
        if (system_id.is_zero()) {
            return DfsFileStatus::CantCreate;
        }

        auto existing_vector =
            Dfs::Tables::DirsFile::ActorSpace::search_file_by_folder_and_name(dfs_->get_db_instance(),
                                                                              system_id,
                                                                              Dfs::Basic::TEMPLATE_VECTOR,
                                                                              CHANNELS_VECTOR_NAME);
        if (existing_vector.has_value()) {
            return DfsFileStatus::Existed;
        }

        auto vector_template = Dfs::CollectionTemplate::create(CHANNELS_VECTOR_NAME)
                                   .value()
                                   .set_write_policy(Dfs::VectorWritePolicy::ActorNamespace)
                                   .add_fields({ Dfs::Field::String("name"),
                                                 Dfs::Field::String("owner_id").not_null(),
                                                 Dfs::Field::String("file_id").not_null() });

        auto template_res = dfs()->store_template(system_id, vector_template);
        if (!template_res.has_value()) {
            eCritical("Can't create channels template, because {}", template_res.error());
            return DfsFileStatus::CantCreate;
        }

        auto vec_res = dfs()->store_vector(system_id,
                                           system_id,
                                           CHANNELS_VECTOR_NAME,
                                           template_res->actor_id,
                                           template_res->file_id);
        if (!vec_res.has_value()) {
            return DfsFileStatus::CantCreate;
        }

        return DfsFileStatus::Created;
    }

    bool ExtraChainNode::write_actor_rename(const ActorId& actor_id, const std::string& name) {
        if (this->account_controller()->profile_type() != ProfileType::New) {
            bool res = this->account_controller()->rename_wallet(this->account_controller()->system_actor().id(),
                                                                 actor_id,
                                                                 name);
            return res;
        }

        auto row = this->dfs()->read_file_status_self("Renames");
        if (!row.has_value()) {
            auto res = this->create_renames_vector();

            if (res != DfsFileStatus::Created) {
                return false;
            } else {
                return write_actor_rename(actor_id, name);
            }
        }

        if (row->state != Dfs::FileState::Ready) {
            this->dfs()->add_to_waiting_file(actor_id, row->file_id);
            renames_file_id_waiting_ = row->file_id;
        }

        auto main_id = account_controller_->current_profile().main_id();

        if (name.empty()) {
            // TODO: add remove. Need to search for actor, scan and remove
            // this->dfs()->remove_vector_row(main_id, row->file_id);
            actor_renamed_event_.publish(actor_id, name);
        } else {
            auto  security_actor = Dfs::DataSecuritySelf { .my_actor = main_id };
            DbRow db_row         = { { "id", actor_id.value() }, { "name", name } };

            bool res = this->dfs()->add_vector_row(main_id, row->file_id, db_row, main_id, security_actor);
            if (!res) {
                return false;
            }

            actor_renamed_event_.publish(actor_id, name);
        }

        return true;
    }

    std::vector<std::pair<ActorId, std::string>> ExtraChainNode::read_actor_renames() {
        auto row     = this->dfs()->read_file_status_self("Renames");
        auto main_id = account_controller_->current_profile().main_id();

        if (!row.has_value()) {
            return {};
        }

        if (row->state != Dfs::FileState::Ready) {
            this->dfs()->add_to_waiting_file(main_id, row->file_id);
            renames_file_id_waiting_ = row->file_id;
            return {};
        }

        auto security_actor = Dfs::DataSecuritySelf { .my_actor = main_id };
        auto actors         = this->dfs()->read_vector_rows(main_id, row->file_id, "", security_actor);

        if (!actors.has_value()) {
            return {};
        }

        std::vector<std::pair<ActorId, std::string>> renames;
        for (const auto& row : actors.value()) {
            if (row.find("id") == row.end() || row.find("name") == row.end()) {
                continue;
            }

            auto actor = ActorId::create(row.at("id"));
            if (!actor.has_value()) {
                continue;
            }

            renames.push_back(std::make_pair(actor.value(), row.at("name")));
        }

        return renames;
    }

    void ExtraChainNode::start_peer_sync(const std::string& ip, const std::string& identifier) {
        eLog("[WS] Start sync...");

        if (!actors_broadcast_.empty()) {
            auto actors_broadcast = actors_broadcast_;
            actors_broadcast_.clear();

            for (const auto& actor : actors_broadcast) {
                network()->send_broadcast(actor, MessageType::NewActor);
            }
        }

        Responder responder(network_service_.get());
        responder.add_identifier(identifier);
        actor_index_->request_actors_from(responder);

        if (!actor_index_->is_prepare()) {
            identifiers_after_actors_sync_.insert({ ip, identifier });
            return;
        }

        dag_->start_check();

        dfs_->sync(identifier);
    }

    void ExtraChainNode::activate_consensus() {
        if (!consensus_service_) {
            return;
        }
        if (consensus_service_->waiting_for_start() && !consensus_service_->prepare_pinned_start())
            return;
        if (consensus_service_->state_start_running()) {
            consensus_service_->drive_state_start();
            return;
        }
        if (actor_index_->network_id().is_zero() && dag_->mode() != DagMode::Light) {
            // Before its genesis section the node only learns where the history without proofs ends; the
            // pending activation is then retried as the history grows
            consensus_service_->note_pending_activation();
            return;
        }
        // A node that stopped before the boundary first takes the legacy history up to it.
        // The boundary is known once a first attempt has read the installed documents.
        const auto waiting = [this] {
            const auto boundary = consensus_service_->pending_activation_boundary();
            if (!boundary.has_value() || dag_->current_section() >= SectionId(boundary.value())) {
                return false;
            }
            if (activation_wait_logged_ != boundary) {
                activation_wait_logged_ = boundary;
                eWarning("[Consensus] Shadow activation waits for the legacy history up to section {} (local {})",
                         boundary.value(),
                         dag_->current_section().to_string());
            }
            return true;
        };
        if (waiting()) {
            return;
        }
        auto activated = consensus_service_->activate(actor_index_->network_id());
        if (!activated.has_value() && activated.error() == Consensus::ConsensusError::BootstrapIncomplete) {
            const auto prepared = consensus_service_->prepare_observer_bootstrap(actor_index_->network_id());
            if (prepared.has_value()) {
                activated = consensus_service_->activate(actor_index_->network_id());
            } else {
                activated = std::unexpected(prepared.error());
            }
        }
        if (activated.has_value() || waiting()
            || activation_error_logged_ == std::to_underlying(activated.error())) {
            return;
        }
        activation_error_logged_ = std::to_underlying(activated.error());
        if (consensus_service_->activation_pending()) {
            // The node retries on each watchdog tick, for example after its DAG is Ready again.
            eWarning("[Consensus] Shadow activation is pending: {}", magic_enum::enum_name(activated.error()));
        } else {
            eCritical("[Consensus] Cannot activate shadow certification: {}",
                      magic_enum::enum_name(activated.error()));
        }
    }

    void ExtraChainNode::start() {
        static_cast<void>(node_identifier());
        // On the serial executor, as its retries: the login of the app called this on the screen's thread, and the
        // activation held a phone's screen for 6 s. The network starts after it, on the same executor
        boost::asio::post(serial_executor(), [this] {
            activate_consensus();
        });
        if (!started_) {
            started_     = true;
            ready_timer_ = DeadlineTask::create(serial_executor(), [this] {
                if (network_service_) {
                    network_service_->start_network();
                    // The timer had its first turn 5 s after the launch, and 30 s later when no account was in yet
                    network_service_->connect_network();
                }
                eInfo("Your node successfully started");
                ready_event_.publish();
            });
            ready_timer_->schedule_after(std::chrono::milliseconds(10));
        }

        // DFS download ranks: chat-actor vectors -> 2,
        // main-actor vectors -> 3. The account is already loaded at this point.
        if (!account_controller_->empty()) {
            if (auto chat_actor = account_controller_->chat_actor(); chat_actor.has_value()) {
                dfs_->set_download_rank(chat_actor->get().id(), 2, -1);
            }
            dfs_->set_download_rank(account_controller_->current_profile().main_id(), 3, -1);
        }

        // Priority overrides: large non-critical vectors must not delay the critical path
        // (Thoth/MyChats/chats) — demote them to the tail of the vector phase.
        dfs_->set_download_rank_by_name(network_id(), "Usernames", DfsService::RANK_OTHER_VECTORS);
        dfs_->set_download_rank_by_name(ActorId("46710a2d823c23db9fc2ac01e0f84212a8128373"),
                                        "RaccoonSubscription",
                                        DfsService::RANK_OTHER_VECTORS);

        // Version compatibility: 0.17.0 (temp)
#ifdef IS_APP_UI_CLIENT
        post_storage([this]() {
            auto system_id     = account_controller_->system_actor().id();
            auto main_id       = account_controller_->current_profile().main_id();
            auto data_security = Dfs::DataSecuritySelf { .my_actor = main_id };

            auto dir_rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(dfs_->get_db_instance(), system_id);

            if (!dir_rows.has_value()) {
                return;
            }

            for (const auto& row : dir_rows.value()) {
                auto file_path = Dfs::Path::file_path(system_id, row.file_id);
                if (!file_path.has_value()) {
                    continue;
                }

                auto store = dfs_->store_file(main_id,
                                              main_id,
                                              file_path->native(),
                                              row.folder.has_value() ? row.folder.value() : "",
                                              row.name,
                                              Dfs::DataSecurity::Self,
                                              data_security);

                if (store.has_value()) {
                    auto removed_result = dfs_->remove_stored_file(system_id, row.file_id);
                    if (!removed_result.has_value()) {
                        eCritical("REMOVE ERROR: {}", removed_result.error());
                    }
                }
            }
        });
#endif

        // Version compatibility: 0.19.2 (temp)
#ifdef IS_APP_UI_CLIENT
        post_storage([this]() {
            auto main_id       = account_controller_->current_profile().main_id();
            auto data_security = Dfs::DataSecuritySelf { .my_actor = main_id };

            auto dir_rows = Dfs::Tables::DirsFile::ActorSpace::get_dir_rows(dfs_->get_db_instance(), main_id);

            if (!dir_rows.has_value()) {
                return;
            }

            for (const auto& row : dir_rows.value()) {
                if (row.encryption || row.type != Dfs::FileType::File || row.state != Dfs::FileState::Ready) {
                    continue;
                }

                auto file_path = Dfs::Path::file_path(main_id, row.file_id);
                if (!file_path.has_value()) {
                    continue;
                }

                auto store = dfs_->store_file(main_id,
                                              main_id,
                                              file_path->native(),
                                              row.folder.has_value() ? row.folder.value() : "",
                                              row.name,
                                              Dfs::DataSecurity::Self,
                                              data_security);

                if (store.has_value()) {
                    auto removed_result = dfs_->remove_stored_file(main_id, row.file_id);
                    if (!removed_result.has_value()) {
                        eCritical("REMOVE ERROR: {}", removed_result.error());
                    }
                }
            }
        });
#endif

        // Version compatibility: 0.20.0
        post_storage([]() {
            std::error_code error;
            std::filesystem::remove_all("blocks", error);
        });
        // Version compatibility: 0.26.0
        actor_index_->move_files();
    }

    bool ExtraChainNode::is_client_application() const {
        return is_client_application_;
    }

    RuntimeProfile ExtraChainNode::runtime_profile() const {
        return runtime_profile_;
    }

    RuntimeActivity ExtraChainNode::runtime_activity() const {
        return runtime_activity_.load(std::memory_order_acquire);
    }

    const std::string& ExtraChainNode::bind_address() const noexcept {
        return bind_address_;
    }

    bool ExtraChainNode::info_timer_active() const {
        return info_timer_ && info_timer_->active();
    }

    RuntimeLimits ExtraChainNode::runtime_limits() const {
        const auto activity = runtime_activity();
        switch (runtime_profile_) {
        case RuntimeProfile::MobileLight:
            return {
                .io_workers                      = 1,
                .storage_workers                 = 1,
                .compute_workers                 = 1,
                .peer_limit                      = activity == RuntimeActivity::Background ? 1U : 3U,
                .dfs_downloads                   = activity == RuntimeActivity::Background ? 0U : 3U,
                .pack_sync_window                = 2,
                .cached_transactions             = 1024,
                .sync_transactions               = 64,
                .derived_sections                = 64,
                .admission_prevalidation_workers = 0,
                .wasm_concurrency                = 1,
                .wasm_cache_bytes_per_thread     = 4 * 1024 * 1024,
            };
        case RuntimeProfile::DesktopLight:
            return {
                .io_workers                      = 2,
                .storage_workers                 = 2,
                .compute_workers                 = 2,
                .peer_limit                      = activity == RuntimeActivity::Background ? 2U : 5U,
                .dfs_downloads                   = activity == RuntimeActivity::Background ? 1U : 5U,
                .pack_sync_window                = activity == RuntimeActivity::Background ? 2U : 4U,
                .cached_transactions             = 4096,
                .sync_transactions               = 128,
                .derived_sections                = 128,
                .admission_prevalidation_workers = 0,
                .wasm_concurrency                = 2,
                .wasm_cache_bytes_per_thread     = 8 * 1024 * 1024,
            };
        case RuntimeProfile::FullNode:
            return {
                .io_workers      = 2,
                .storage_workers = 4,
                .compute_workers = 8,
                .peer_limit      = 0,
                // In-flight fragment requests across ALL transfers. 5 was a phone-sized
                // budget on a full node: with 256K fragments that caps replication at
                // ~1.25MB in flight, and a busy stand (dozens of files) crawled at one
                // file per ~12s while the wire sat idle. 32 ≈ 8MB in flight.
                .dfs_downloads                   = 32,
                .pack_sync_window                = 8,
                .cached_transactions             = 16384,
                .sync_transactions               = 256,
                .derived_sections                = 256,
                .admission_prevalidation_workers = 2,
                .wasm_concurrency                = 4,
                .wasm_cache_bytes_per_thread     = 16 * 1024 * 1024,
            };
        }
        return {};
    }

    boost::asio::any_io_executor ExtraChainNode::runtime_executor() {
        if (!runtime_) {
            throw std::logic_error("ExtraChain runtime is not initialized");
        }
        return runtime_->executor();
    }

    boost::asio::any_io_executor ExtraChainNode::storage_executor() {
        if (!runtime_) {
            throw std::logic_error("ExtraChain runtime is not initialized");
        }
        return runtime_->storage_executor();
    }

    boost::asio::any_io_executor ExtraChainNode::compute_executor() {
        if (!runtime_) {
            throw std::logic_error("ExtraChain runtime is not initialized");
        }
        return runtime_->compute_executor();
    }

    boost::asio::any_io_executor ExtraChainNode::serial_executor() {
        if (!runtime_) {
            throw std::logic_error("ExtraChain Core is not initialized");
        }
        return *serial_executor_;
    }

    bool ExtraChainNode::on_serial_executor() const noexcept {
        return serial_executor_ && serial_executor_->running_in_this_thread();
    }

    ExtraChain::Core::NetworkRuntime& ExtraChainNode::network_runtime() {
        if (!runtime_) {
            throw std::logic_error("ExtraChain Core is not initialized");
        }
        return *runtime_;
    }

    ExtraChain::Core::Event<RuntimeActivity>& ExtraChainNode::runtime_activity_event() {
        return runtime_activity_changed_event_;
    }

    Event<>& ExtraChainNode::initialized_event() noexcept {
        return initialized_event_;
    }

    Event<>& ExtraChainNode::ready_event() noexcept {
        return ready_event_;
    }

    Event<const ActorId&, const std::string&>& ExtraChainNode::actor_renamed_event() noexcept {
        return actor_renamed_event_;
    }

    Event<>& ExtraChainNode::actor_renames_loaded_event() noexcept {
        return actor_renames_loaded_event_;
    }

    Event<const ActorId&, const std::string&>& ExtraChainNode::subscription_added_event() noexcept {
        return subscription_added_event_;
    }

    void ExtraChainNode::set_runtime_activity(RuntimeActivity activity) {
        if (!on_serial_executor()) {
            boost::asio::post(*serial_executor_, [this, activity] {
                set_runtime_activity(activity);
            });
            return;
        }
        if (runtime_activity_.exchange(activity, std::memory_order_acq_rel) == activity) {
            return;
        }
        if (runtime_profile() == RuntimeProfile::FullNode) {
            if (activity == RuntimeActivity::Background) {
                if (info_timer_) {
                    info_timer_->stop();
                }
            } else if (info_timer_ && !info_timer_->active()) {
                info_timer_->start();
            }
        } else if (light_timer_) {
            // In the background the client asks for nothing: a snapshot carries every balance of the network
            if (activity == RuntimeActivity::Background) {
                light_timer_->stop();
                if (sync_retry_timer_)
                    sync_retry_timer_->stop();
            } else {
                if (!light_timer_->active())
                    light_timer_->start();
                if (sync_retry_timer_ && !sync_retry_timer_->active())
                    sync_retry_timer_->start();
            }
        }
        if (activity == RuntimeActivity::Background) {
            dagTimerStoping();
        } else if (started_ && dag_) {
            dagTimerStarting(15000);
        }
        runtime_activity_changed_event_.publish(activity);
    }

    Dag* ExtraChainNode::dag() const {
        return dag_.get();
    }

    StateProjectionSnapshot ExtraChainNode::state_projection() const {
        return dag_ == nullptr ? StateProjectionSnapshot {
                                     .status           = StateProjectionStatus::Failed,
                                     .verified_section = SectionId(-1),
                                     .reason           = "dag-unavailable",
                                 }
                               : dag_->state_projection();
    }

    NetworkService* ExtraChainNode::network() const {
        return network_service_.get();
    }

    ExtraChain::Consensus::ConsensusService* ExtraChainNode::consensus() const {
        return consensus_service_.get();
    }

    LuminanceManager* ExtraChainNode::luminance_manager() const {
        return luminance_manager_.get();
    }

    std::expected<Transaction, TransactionError> ExtraChainNode::create_transaction(Transaction tx) {
        if (dag_ == nullptr || !dag_->state_projection_ready()) {
            return std::unexpected(TransactionError::NotReady);
        }
        if (tx.amount() <= 0) {
            eWarning("Can not create tx without amount {}", tx);
            return std::unexpected(TransactionError::ZeroAmount);
        }

        if (tx.is_empty() && !tx.is_burn()) {
            eWarning("Can not create: {}. Transaction is empty", tx);
            return std::unexpected(TransactionError::EmptyTransaction);
        }

        auto actor = account_controller_->current_wallet();
        if (actor.empty()) {
            eWarning("Can not create: {}. There no current user", tx);
            return std::unexpected(TransactionError::NoCurrentUser);
        }

        if (tx.type() == TransactionType::Regular && token_manager_->is_contract_token(tx.token())) {
            auto arguments = token_manager_->transfer_arguments(tx.token(), tx.receiver(), tx.amount());
            if (!arguments.has_value()) {
                return std::unexpected(TransactionError::Unknown);
            }
            const auto contract_id = token_manager_->token_contract(tx.token());
            if (!contract_id.has_value()) {
                return std::unexpected(TransactionError::Unknown);
            }
            auto contract_transaction = submit_contract_call(*contract_id, "transfer", arguments.value());
            if (!contract_transaction.has_value()) {
                eWarning("[TokenManager] Contract token transfer failed: {}", contract_transaction.error().detail);
                return std::unexpected(TransactionError::Unknown);
            }
            return contract_transaction.value();
        }

        eLog("Attempting to create {} from user {}", tx, actor.id().to_string());

        // TODO: local check tx
        // // 1) set prev block id
        // auto lastRealBlock = m_blockchain->read_last_block();
        // if (!lastRealBlock.has_value() || (lastRealBlock.has_value() && lastRealBlock->isEmpty())) {
        //     eWarning("Can not create: {}. There is no last block in blockchain", tx);
        //     return std::unexpected(TransactionError::NoLastBlock);
        // }
        // tx.setPrevBlock(lastRealBlock->id());

        // // 2) check coin availability
        // if (blockchain()->calculate_actor_balance(actor.id(), tx.token()) < tx.amount()) {
        //     eWarning("Can not create: {}. There is not enough coins/tokens in wallet", tx);
        //     return std::unexpected(TransactionError::InsufficientFunds);
        // }

        // 3) sign transaction
        tx.sign(actor);
        eLog("[Transaction] Send {} to {}", tx.amount().to_string(), tx.receiver());

        return tx;
    }

    TokenManager* ExtraChainNode::token_manager() const {
        return token_manager_.get();
    }

    ExtraChain::Contracts::ContractManager* ExtraChainNode::contract_manager() const {
        return contract_manager_.get();
    }

    ExtraChain::Contracts::ToolchainRegistry* ExtraChainNode::toolchain_registry() const {
        return toolchain_registry_.get();
    }

    bool ExtraChainNode::stage_contract_change(std::string                                   transaction_hash,
                                               ExtraChain::Contracts::PreparedContractChange change) {
        std::scoped_lock lock(pending_contracts_mutex_);
        const auto       contract_ids = [](const ExtraChain::Contracts::PreparedContractChange& root) {
            std::unordered_set<std::string> result;
            const auto                      collect = [&](const auto&                                          self,
                                     const ExtraChain::Contracts::PreparedContractChange& current) -> void {
                result.insert(current.record.contract_id);
                for (const auto& child : current.children) {
                    self(self, child);
                }
            };
            collect(collect, root);
            return result;
        };
        const auto changed_contracts = contract_ids(change);
        const auto conflict          = std::ranges::any_of(pending_contracts_, [&](const auto& pending) {
            if (pending.first == transaction_hash) {
                return false;
            }
            const auto pending_contracts = contract_ids(pending.second);
            return std::ranges::any_of(changed_contracts, [&](const auto& contract_id) {
                return pending_contracts.contains(contract_id);
            });
        });
        if (conflict) {
            return false;
        }
        pending_contracts_.insert_or_assign(std::move(transaction_hash), std::move(change));
        return true;
    }

    std::uint64_t ExtraChainNode::contract_section() const {
        if (dag_->mode() == DagMode::Light && consensus_service_) {
            const auto section = consensus_service_->verified_light_section();
            if (section.has_value())
                return section.value();
        }
        return static_cast<std::uint64_t>(dag_->current_section().to_int().value_or(0));
    }

    std::int32_t ExtraChainNode::contract_instruction_limit(
        const Transaction&                                   transaction,
        const ContractTransactionData&                       metadata,
        const ExtraChain::Contracts::PreparedContractChange& change) {
        // The contract can have another state when the committee runs the call, so the local
        // run must fit in half of the limit.
        const auto arguments = Utils::from_base64<std::vector<std::uint8_t>>(metadata.arguments_base64);
        const auto contract  = transaction.receiver().to_string();
        const auto sender    = transaction.sender().to_string();
        const auto block     = contract_section() + 1;
        const auto fits      = [&](std::int32_t instructions) {
            const ExtraChain::Contracts::ExecutionScope scope { .overlay = nullptr, .instructions = instructions };
            const auto&                                 module = change.record.versions.back().module;
            switch (transaction.type()) {
            case TransactionType::ContractDeploy:
                return contract_manager_
                    ->prepare_deploy(contract, sender, change.record.kind, module, arguments.value(), block, scope)
                    .has_value();
            case TransactionType::ContractUpgrade:
                return contract_manager_
                    ->prepare_upgrade(contract, sender, module, arguments.value(), block, scope)
                    .has_value();
            default:
                return contract_manager_
                    ->prepare_call(contract,
                                   sender,
                                   metadata.method,
                                   arguments.value(),
                                   block,
                                   metadata.verified_inputs,
                                   scope)
                    .has_value();
            }
        };
        if (arguments.has_value()) {
            for (const std::int32_t limit : { 250'000, 500'000, 1'000'000, 2'000'000 }) {
                if (fits(limit / 2))
                    return limit;
            }
        }
        return ExtraChain::Contracts::ExecutionLimits {}.instructions;
    }

    std::expected<Transaction, ExtraChain::Contracts::ContractFailure> ExtraChainNode::send_contract_transaction(
        Transaction                                   transaction,
        const Actor<KeyPrivate>&                      signer,
        ExtraChain::Contracts::PreparedContractChange change) {
        using namespace ExtraChain::Contracts;
        if (dag_->mode() == DagMode::Light || (consensus_service_ && consensus_service_->requires_intent_v2())) {
            if (!consensus_service_ || !consensus_service_->requires_intent_v2())
                return std::unexpected(ContractFailure { ContractError::SubmissionNotReady,
                                                        "Shadow contract submission is not active" });
            Consensus::IntentOperation operation;
            switch (transaction.type()) {
            case TransactionType::ContractDeploy:
                operation = Consensus::IntentOperation::ContractDeploy;
                break;
            case TransactionType::ContractCall:
                operation = Consensus::IntentOperation::ContractCall;
                break;
            case TransactionType::ContractUpgrade:
                operation = Consensus::IntentOperation::ContractUpgrade;
                break;
            default:
                return std::unexpected(ContractFailure { ContractError::InvalidArguments,
                                                        "Unsupported contract transaction type" });
            }
            const auto staged = contract_manager_->stage(change, false);
            if (!staged.has_value())
                return std::unexpected(ContractFailure { staged.error().error,
                                                        "Cannot stage contract artifacts: " + staged.error().detail });
            auto metadata = Json::deserialize<ContractTransactionData>(transaction.meta().value_or(""));
            if (!metadata.has_value())
                return std::unexpected(ContractFailure { ContractError::InvalidArguments,
                                                        "Cannot decode contract transaction metadata" });
            metadata.value().instructions = contract_instruction_limit(transaction, metadata.value(), change);
            const auto request_metadata =
                Consensus::contract_intent_request_metadata(Json::serialize(metadata.value()));
            if (!request_metadata.has_value())
                return std::unexpected(ContractFailure {
                    ContractError::InvalidArguments,
                    fmt::format("Cannot encode Shadow contract request (consensus error {})",
                                std::to_underlying(request_metadata.error())),
                });
            if (dag_->mode() == DagMode::Light)
                consensus_service_->watch_light_contract(transaction.receiver());
            const auto submitted = consensus_service_->submit_local_intent_envelope(
                Consensus::TransactionIntentV2 {
                    .network_id = network_id(),
                    .sender     = signer.id(),
                    .receiver   = transaction.receiver(),
                    .token      = transaction.token(),
                    .amount     = transaction.amount().to_string(),
                    .operation  = operation,
                },
                request_metadata.value(),
                signer);
            if (!submitted.has_value()) {
                const auto error = submitted.error();
                const bool waiting = error == Consensus::ConsensusError::NotReady
                                     || error == Consensus::ConsensusError::DataUnavailable;
                return std::unexpected(ContractFailure {
                    waiting ? ContractError::SubmissionNotReady : ContractError::StorageError,
                    fmt::format("{} (consensus error {})",
                                waiting ? "Shadow contract submission is not ready"
                                        : "Cannot submit Shadow contract intent",
                                std::to_underlying(error)),
                });
            }
            // No DAG section or block time is assigned until the committee orders the signed request.
            const auto pending = Consensus::materialize_intent(submitted.value(), 0, 0, {});
            if (!pending.has_value())
                return std::unexpected(ContractFailure {
                    ContractError::StorageError,
                    fmt::format("Cannot materialize admitted Shadow contract intent {} (consensus error {})",
                                Consensus::hash_intent(submitted->intent),
                                std::to_underlying(pending.error())),
                });
            return *pending;
        }
        auto prepared = dag_->prepare_transaction(transaction, signer);
        if (!prepared.has_value()) {
            eWarning("[Contract] Cannot prepare transaction: {}", prepared.error());
            return std::unexpected(ContractFailure {
                prepared.error() == TransactionError::NotReady ? ContractError::SubmissionNotReady
                                                               : ContractError::StorageError,
                "Cannot prepare contract transaction: " + transaction_error_description(prepared.error()),
            });
        }
        if (!stage_contract_change(prepared->hash(), change)) {
            eWarning("[Contract] Another pending transaction changes the same contract");
            return std::unexpected(ContractFailure { ContractError::Conflict,
                                                    "Another pending transaction changes the same contract" });
        }
        auto staged = contract_manager_->stage(change);
        if (!staged.has_value()) {
            finalize_contract_change(prepared->hash(), false);
            eWarning("[Contract] Cannot stage transaction artifacts: {}", staged.error().detail);
            return std::unexpected(staged.error());
        }
        const auto request = Responder(nullptr).with_new_message_id();
        dag_->add_transaction_sended(prepared.value(), request);
        network_service_->send_message(prepared.value(),
                                       MessageType::DagTransaction,
                                       SendMode::Broadcast,
                                       MessageStatus::NoStatus,
                                       request);
        return *prepared;
    }

    void ExtraChainNode::finalize_contract_change(std::string_view transaction_hash, bool approved) {
        std::optional<ExtraChain::Contracts::PreparedContractChange> change;
        {
            std::scoped_lock lock(pending_contracts_mutex_);
            auto             iterator = pending_contracts_.find(std::string(transaction_hash));
            if (iterator == pending_contracts_.end()) {
                return;
            }
            if (approved) {
                change = std::move(iterator->second);
            }
            pending_contracts_.erase(iterator);
        }
        if (!change.has_value()) {
            return;
        }
        auto committed = contract_manager_->commit(std::move(*change), std::string(transaction_hash));
        if (!committed.has_value()) {
            eCritical("[Contract] Cannot commit approved transaction {}: {}",
                      transaction_hash,
                      committed.error().detail);
        }
    }

    TransactionProveError ExtraChainNode::validate_contract_transaction(
        const Transaction&                        transaction,
        bool                                      stage_change,
        ExtraChain::Contracts::ContractExecution* execution) {
        const auto result = validate_contract_transaction_impl(transaction, stage_change, nullptr, execution);
        if (result == TransactionProveError::NoError && execution != nullptr)
            execution->accept(transaction.hash());
        return result;
    }

    TransactionProveError ExtraChainNode::complete_contract_intent(
        Transaction&                              transaction,
        ExtraChain::Contracts::ContractExecution* execution) {
        if (!transaction.consensus_intent().has_value() || !is_contract_transaction(transaction.type())
            || transaction.amount() != 0 || !transaction.token().is_zero() || transaction.receiver().is_zero()
            || transaction.sender() == transaction.receiver())
            return TransactionProveError::InvalidContractPayload;
        const auto sender = actor_index_->read_actor(transaction.sender(), ActorGetType::NoRequest);
        if (!sender.has_value())
            return TransactionProveError::ContractDependencyMissing;
        if (!transaction.verify(sender.value()))
            return TransactionProveError::InvalidSignature;
        auto       completed = transaction;
        const auto result    = run_contract_request(completed, execution);
        if (result == TransactionProveError::ContractCallFailed) {
            const auto request  = Consensus::contract_intent_request_metadata(transaction.meta().value_or(""));
            auto       metadata = Json::deserialize<ContractTransactionData>(request.value_or(std::string {}));
            if (!metadata.has_value())
                return TransactionProveError::InvalidContractPayload;
            metadata->sequence = execution->usage == nullptr ? 0 : execution->usage->transactions;
            completed          = transaction;
            completed.set_type(TransactionType::ContractRejected);
            completed.set_meta(Json::serialize(metadata.value()));
        } else if (result != TransactionProveError::NoError) {
            return result;
        }
        if (!completed.verify(sender.value()))
            return TransactionProveError::InvalidContractPayload;
        completed.update_hash();
        transaction = std::move(completed);
        if (execution != nullptr && transaction.type() == TransactionType::ContractRejected)
            execution->refuse();
        else if (execution != nullptr)
            execution->accept(transaction.hash());
        return TransactionProveError::NoError;
    }

    TransactionProveError ExtraChainNode::run_contract_request(
        Transaction&                              transaction,
        ExtraChain::Contracts::ContractExecution* execution) {
        ContractTransactionData metadata;
        const auto result = validate_contract_transaction_impl(transaction, false, &metadata, execution);
        if (result != TransactionProveError::NoError)
            return result;
        transaction.set_meta(Json::serialize(metadata));
        if (transaction.meta().value().size() > Consensus::MaximumContractMetadataBytes)
            return execution != nullptr ? TransactionProveError::ContractCallFailed
                                        : TransactionProveError::InvalidContractPayload;
        return TransactionProveError::NoError;
    }

    TransactionProveError ExtraChainNode::verify_contract_rejection(
        const Transaction&                        transaction,
        ExtraChain::Contracts::ContractExecution* execution) {
        const auto envelope = Consensus::intent_from_transaction(transaction);
        const auto stored   = transaction.meta().value_or("");
        const auto request  = Consensus::contract_intent_request_metadata(stored);
        auto       metadata = Json::deserialize<ContractTransactionData>(stored);
        if (execution == nullptr || execution->usage == nullptr || !envelope.has_value() || !request.has_value()
            || !metadata.has_value() || execution->usage->full()
            || metadata->sequence != execution->usage->transactions || transaction.amount() != 0
            || !transaction.token().is_zero() || transaction.receiver().is_zero()
            || transaction.sender() == transaction.receiver())
            return TransactionProveError::InvalidContractPayload;
        // The transaction has only the signed request and its position.
        const auto sequence = std::exchange(metadata->sequence, 0);
        if (Json::serialize(metadata.value()) != request.value())
            return TransactionProveError::InvalidContractPayload;
        metadata->sequence = sequence;
        if (Json::serialize(metadata.value()) != stored)
            return TransactionProveError::InvalidContractPayload;
        auto candidate = transaction;
        candidate.set_meta(request.value());
        switch (envelope->intent.operation) {
        case Consensus::IntentOperation::ContractDeploy:
            candidate.set_type(TransactionType::ContractDeploy);
            break;
        case Consensus::IntentOperation::ContractCall:
            candidate.set_type(TransactionType::ContractCall);
            break;
        case Consensus::IntentOperation::ContractUpgrade:
            candidate.set_type(TransactionType::ContractUpgrade);
            break;
        default:
            return TransactionProveError::InvalidContractPayload;
        }
        const auto result = run_contract_request(candidate, execution);
        if (result == TransactionProveError::ContractCallFailed) {
            execution->refuse();
            return TransactionProveError::NoError;
        }
        execution->change.reset();
        return result == TransactionProveError::ContractDependencyMissing
                   ? result
                   : TransactionProveError::InvalidContractPayload;
    }

    TransactionProveError ExtraChainNode::validate_contract_transaction_impl(
        const Transaction&                        transaction,
        bool                                      stage_change,
        ContractTransactionData*                  computed,
        ExtraChain::Contracts::ContractExecution* execution) {
        const bool rebuilding     = computed != nullptr;
        const bool signed_request = transaction.consensus_intent().has_value();
        if (!transaction.meta().has_value())
            return TransactionProveError::InvalidContractPayload;
        auto metadata = Json::deserialize<ContractTransactionData>(transaction.meta().value());
        if (!metadata.has_value() || metadata.value().schema != 4 || metadata.value().kind.empty()
            || metadata.value().kind.size() > 64 || metadata.value().method.empty()
            || metadata.value().method.size() > 64 || metadata.value().module_hash.size() != 64
            || metadata.value().version == 0 || metadata.value().revision == 0
            || (!signed_request && metadata.value().requested_inputs.has_value()))
            return TransactionProveError::InvalidContractPayload;
        const auto instructions = metadata.value().instructions;
        if (signed_request
                ? instructions <= 0 || instructions > ExtraChain::Contracts::ExecutionLimits {}.instructions
                : instructions != 0 || metadata.value().sequence != 0 || execution != nullptr)
            return TransactionProveError::InvalidContractPayload;
        auto* usage = execution == nullptr ? nullptr : execution->usage;
        if (usage != nullptr) {
            if (usage->full())
                return TransactionProveError::InvalidContractPayload;
            if (rebuilding)
                metadata.value().sequence = usage->transactions;
            else if (metadata.value().sequence != usage->transactions)
                return TransactionProveError::InvalidContractPayload;
        }
        if (execution != nullptr) {
            execution->spent = {};
            execution->change.reset();
        }
        const ExtraChain::Contracts::ExecutionScope scope {
            .overlay      = execution == nullptr ? nullptr : execution->overlay,
            .instructions = instructions,
            .spent        = execution == nullptr ? nullptr : &execution->spent,
        };
        // Each node gets this result from the signed request and the ordered state.
        const auto refused = rebuilding && execution != nullptr ? TransactionProveError::ContractCallFailed
                                                                : TransactionProveError::InvalidContractPayload;
        const auto finish = [&](TransactionProveError                           result,
                                ExtraChain::Contracts::PreparedContractChange&& change) {
            if (result != TransactionProveError::NoError)
                return result;
            if (execution != nullptr) {
                if (execution->spent.bytes > ExtraChain::Contracts::ContractBatchUsage::MaximumBytes)
                    return refused;
                execution->change = std::move(change);
            } else if (stage_change && !stage_contract_change(transaction.hash(), std::move(change))) {
                return TransactionProveError::InvalidContractPayload;
            }
            return result;
        };
        if (!rebuilding
            && (metadata.value().state_hash.size() != 64 || metadata.value().effects_hash.size() != 64
                || metadata.value().transitions.size() >= ExtraChain::Contracts::ContractMaximumCalls
                || std::ranges::any_of(metadata.value().transitions,
                                       [](const ContractTransitionData& transition) {
                                           return transition.contract_id.empty()
                                                  || transition.caller_contract_id.empty()
                                                  || transition.kind.empty() || transition.method.empty()
                                                  || transition.method.size() > 64
                                                  || transition.module_hash.size() != 64
                                                  || transition.state_hash.size() != 64
                                                  || transition.effects_hash.size() != 64
                                                  || transition.effects_base64.empty() || transition.version == 0
                                                  || transition.revision == 0;
                                       })
                || metadata.value().checkpoint
                       != (metadata.value().checkpoint_revision == metadata.value().revision)
                || metadata.value().checkpoint_revision == 0
                || metadata.value().checkpoint_revision > metadata.value().revision
                || metadata.value().revision - metadata.value().checkpoint_revision
                       >= ExtraChain::Contracts::ContractCheckpointInterval))
            return TransactionProveError::InvalidContractPayload;

        const auto arguments = Utils::from_base64<std::vector<std::uint8_t>>(metadata.value().arguments_base64);
        const auto encoded_effects = Utils::from_base64<std::vector<std::uint8_t>>(
            rebuilding ? std::string() : metadata.value().effects_base64);
        if (!arguments.has_value() || arguments.value().size() > 512 * 1024 || !encoded_effects.has_value())
            return TransactionProveError::InvalidContractPayload;
        if (!rebuilding) {
            const auto declared_effects = ExtraChain::Contracts::Codec::decode_effects(encoded_effects.value());
            if (!declared_effects.has_value()
                || ExtraChain::Contracts::Codec::effect_hash(declared_effects.value())
                       != metadata.value().effects_hash)
                return TransactionProveError::InvalidContractPayload;
        }

        const auto contract_id = transaction.receiver();
        const auto requested_inputs = metadata.value().requested_inputs.value_or(metadata.value().verified_inputs);
        const auto verified_inputs =
            verify_contract_inputs(dag_.get(),
                                   dfs_.get(),
                                   requested_inputs,
                                   static_cast<std::uint64_t>(transaction.section().to_int().value_or(0)));
        if (!verified_inputs.has_value()
            || (!rebuilding
                && Json::serialize(verified_inputs.value()) != Json::serialize(metadata.value().verified_inputs)))
            return TransactionProveError::InvalidContractPayload;
        const auto preparation_error = [&](const ExtraChain::Contracts::ContractFailure& failure) {
            return failure.error == ExtraChain::Contracts::ContractError::StorageError
                           || failure.error == ExtraChain::Contracts::ContractError::NotFound
                       ? TransactionProveError::ContractDependencyMissing
                       : refused;
        };
        auto read_artifact = [this, &contract_id](const std::string& name, const ActorId& expected_author)
            -> std::expected<std::vector<std::uint8_t>, TransactionProveError> {
            const auto row = dfs_->read_file_status(contract_id, name, Dfs::Basic::TEMPLATE_CONTRACTS);
            if (!row.has_value()) {
                dfs_->refresh_actors({ contract_id });
                return std::unexpected(TransactionProveError::ContractDependencyMissing);
            }
            if (row.value().actor_id != expected_author) {
                return std::unexpected(TransactionProveError::InvalidContractPayload);
            }
            if (row.value().state == Dfs::FileState::Ready) {
                auto content = Dfs::Tables::DirsFile::ActorSpace::get_file_content(contract_id, row.value().file_id);
                if (content.has_value()) {
                    return std::move(content.value());
                }
            }
            dfs_->request_file(contract_id, row.value().file_id);
            return std::unexpected(TransactionProveError::ContractDependencyMissing);
        };

        auto verify_output =
            [&](const ExtraChain::Contracts::PreparedContractChange& change) -> TransactionProveError {
            const auto& output = change.output;
            if (rebuilding) {
                *computed              = metadata.value();
                const auto& version    = change.record.versions.at(change.record.active_version - 1);
                const auto& revision   = version.revisions.back();
                computed->state_hash   = revision.state_hash;
                computed->effects_hash = ExtraChain::Contracts::Codec::effect_hash(output.effects);
                computed->effects_base64 =
                    Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(output.effects));
                computed->checkpoint          = change.checkpoint;
                computed->checkpoint_revision = revision.checkpoint_revision;
                computed->checkpoint_state_base64 =
                    change.checkpoint ? std::optional<std::string>(Utils::to_base64(output.state)) : std::nullopt;
                computed->transitions      = contract_transitions(change, true);
                computed->requested_inputs = requested_inputs;
                computed->verified_inputs  = verified_inputs.value();
                return TransactionProveError::NoError;
            }
            if (ExtraChain::Contracts::content_hash(output.state) != metadata.value().state_hash
                || ExtraChain::Contracts::Codec::encode_effects(output.effects) != encoded_effects.value())
                return TransactionProveError::InvalidContractPayload;
            if (signed_request) {
                if (metadata.value().checkpoint != metadata.value().checkpoint_state_base64.has_value())
                    return TransactionProveError::InvalidContractPayload;
                if (metadata.value().checkpoint_state_base64.has_value()) {
                    const auto state = Utils::from_base64<std::vector<std::uint8_t>>(
                        metadata.value().checkpoint_state_base64.value());
                    if (!state.has_value() || state.value() != output.state)
                        return TransactionProveError::InvalidContractPayload;
                }
                return TransactionProveError::NoError;
            }
            if (metadata.value().checkpoint_state_base64.has_value())
                return TransactionProveError::InvalidContractPayload;
            if (!metadata.value().checkpoint)
                return TransactionProveError::NoError;
            const auto name  = fmt::format("contract-checkpoint-v{:06}-r{:012}-{}.msgpack",
                                          metadata.value().version,
                                          metadata.value().revision,
                                          contract_hash_prefix(metadata.value().state_hash));
            const auto state = read_artifact(name, transaction.sender());
            return !state.has_value()
                       ? state.error()
                       : (state.value() == output.state ? TransactionProveError::NoError
                                                        : TransactionProveError::InvalidContractPayload);
        };

        const auto block = static_cast<std::uint64_t>(transaction.section().to_int().value_or(0));
        if (transaction.type() == TransactionType::ContractDeploy) {
            if (metadata->legacy_migration.has_value()) {
                return TransactionProveError::InvalidContractPayload;
            }
            if (metadata->method != "init" || metadata->version != 1 || metadata->revision != 1
                || !metadata->previous_state_hash.empty()
                || (!rebuilding
                    && (!metadata->checkpoint || metadata->checkpoint_revision != 1
                        || !metadata->transitions.empty()))) {
                return TransactionProveError::InvalidContractPayload;
            }
            if (contract_manager_->inspect(contract_id.to_string(), scope.overlay).has_value()) {
                return refused;
            }
            auto module_name = fmt::format("contract-module-v{:06}-{}.wasm",
                                           metadata->version,
                                           contract_hash_prefix(metadata->module_hash));
            auto module      = read_artifact(module_name, transaction.sender());
            if (!module.has_value()) {
                return module.error();
            }
            if (ExtraChain::Contracts::content_hash(*module) != metadata->module_hash) {
                return TransactionProveError::InvalidContractPayload;
            }
            const auto language = ExtraChain::Contracts::module_language(*module);
            if (metadata->language != language.value_or(std::string())
                || (ExtraChain::Contracts::is_system_token_kind(metadata->kind) && !language.has_value())) {
                return TransactionProveError::InvalidContractPayload;
            }
            if (ExtraChain::Contracts::is_system_token_kind(metadata->kind)) {
                if (!ExtraChain::Contracts::is_standard_token_module(metadata->kind, metadata->module_hash)) {
                    return TransactionProveError::InvalidContractPayload;
                }
            }
            auto change = contract_manager_->prepare_deploy(contract_id.to_string(),
                                                            transaction.sender().to_string(),
                                                            metadata->kind,
                                                            *module,
                                                            *arguments,
                                                            block,
                                                            scope);
            if (!change.has_value())
                return preparation_error(change.error());
            if (!change->checkpoint || !metadata->verified_inputs.dag.empty()
                || !metadata->verified_inputs.dfs.empty()) {
                return TransactionProveError::InvalidContractPayload;
            }
            const auto verified = verify_output(change.value());
            return finish(verified, std::move(change.value()));
        }

        auto record = contract_manager_->inspect(contract_id.to_string(), scope.overlay);
        if (!record.has_value())
            return TransactionProveError::ContractDependencyMissing;
        if (record->kind != metadata->kind || record->language != metadata->language || record->versions.empty())
            return refused;
        const auto& current  = record->versions.at(record->active_version - 1);
        const auto& previous = current.revisions.back();
        if (rebuilding) {
            // The request does not name a state: the call continues the latest one.
            metadata->previous_state_hash = previous.state_hash;
            metadata->revision            = previous.revision + 1;
        }

        if (transaction.type() == TransactionType::ContractCall) {
            const bool is_legacy_import = metadata->method == "import_legacy";
            if (is_legacy_import != metadata->legacy_migration.has_value()) {
                return TransactionProveError::InvalidContractPayload;
            }
            if (is_legacy_import) {
                const auto migration_validation =
                    token_manager_->validate_legacy_import(transaction, *metadata, *arguments);
                if (migration_validation != TransactionProveError::NoError) {
                    return migration_validation;
                }
            }
            const bool checkpoint_due = previous.revision + 1 - previous.checkpoint_revision
                                        >= ExtraChain::Contracts::ContractCheckpointInterval;
            if (metadata->method == "init" || metadata->method == "migrate"
                || metadata->method == "authorize_upgrade" || metadata->version != current.version
                || metadata->revision != previous.revision + 1 || metadata->module_hash != current.module_hash
                || metadata->previous_state_hash != previous.state_hash
                || (!rebuilding
                    && (metadata->checkpoint != checkpoint_due
                        || metadata->checkpoint_revision
                               != (checkpoint_due ? metadata->revision : previous.checkpoint_revision)))) {
                return refused;
            }
            auto change = contract_manager_->prepare_call(contract_id.to_string(),
                                                          transaction.sender().to_string(),
                                                          metadata->method,
                                                          *arguments,
                                                          block,
                                                          *verified_inputs,
                                                          scope);
            if (!change.has_value())
                return preparation_error(change.error());
            if (change->kind == ExtraChain::Contracts::ContractChangeKind::ReadOnly)
                return refused;
            if (!verify_dfs_effect_authors(dfs_.get(), *change, transaction.sender())
                || (!rebuilding
                    && (change->checkpoint != metadata->checkpoint
                        || Json::serialize(contract_transitions(change.value(), signed_request))
                               != Json::serialize(metadata->transitions)))) {
                return TransactionProveError::InvalidContractPayload;
            }
            const auto verified = verify_output(change.value());
            return finish(verified, std::move(change.value()));
        }

        if (metadata->legacy_migration.has_value() || transaction.type() != TransactionType::ContractUpgrade
            || metadata->method != "migrate" || transaction.sender().to_string() != record->owner_id
            || metadata->version != current.version + 1 || metadata->revision != previous.revision + 1
            || metadata->previous_state_hash != previous.state_hash
            || (!rebuilding
                && (!metadata->checkpoint || metadata->checkpoint_revision != metadata->revision
                    || !metadata->transitions.empty()))
            || !metadata->verified_inputs.dag.empty() || !metadata->verified_inputs.dfs.empty()) {
            return refused;
        }
        auto module_name = fmt::format("contract-module-v{:06}-{}.wasm",
                                       metadata->version,
                                       contract_hash_prefix(metadata->module_hash));
        auto module      = read_artifact(module_name, transaction.sender());
        if (!module.has_value()) {
            return module.error();
        }
        if (ExtraChain::Contracts::content_hash(*module) != metadata->module_hash) {
            return TransactionProveError::InvalidContractPayload;
        }
        auto change = contract_manager_->prepare_upgrade(contract_id.to_string(),
                                                         transaction.sender().to_string(),
                                                         *module,
                                                         *arguments,
                                                         block,
                                                         scope);
        if (!change.has_value())
            return preparation_error(change.error());
        if (!change->checkpoint) {
            return TransactionProveError::InvalidContractPayload;
        }
        const auto verified = verify_output(change.value());
        return finish(verified, std::move(change.value()));
    }

    std::expected<Transaction, ExtraChain::Contracts::ContractFailure> ExtraChainNode::submit_contract_deploy(
        std::string                   kind,
        std::span<const std::uint8_t> module,
        std::span<const std::uint8_t> init_arguments) {
        auto signer = account_controller_->current_wallet();
        if (signer.empty()) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidOwner,
                .detail = "No current wallet",
            });
        }
        if (ExtraChain::Contracts::is_system_token_kind(kind)) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidArguments,
                .detail = "The token kind is reserved for a standard token contract",
            });
        }
        auto              block = contract_section() + 1;
        const auto        contract_actor = account_controller_->make_service_actor();
        auto change = contract_manager_->prepare_deploy(contract_actor.id().to_string(),
                                                        signer.id().to_string(),
                                                        std::move(kind),
                                                        module,
                                                        init_arguments,
                                                        block);
        if (!change.has_value()) {
            return std::unexpected(change.error());
        }
        account_controller_->create_service({}, contract_actor);
        const auto&             version  = change->record.versions.back();
        const auto&             revision = version.revisions.back();
        ContractTransactionData metadata {
            .kind                = change->record.kind,
            .language            = change->record.language,
            .method              = "init",
            .arguments_base64    = Utils::to_base64(init_arguments),
            .module_hash         = version.module_hash,
            .previous_state_hash = revision.previous_hash,
            .state_hash          = revision.state_hash,
            .effects_hash        = ExtraChain::Contracts::Codec::effect_hash(change->output.effects),
            .effects_base64 =
                Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(change->output.effects)),
            .version             = version.version,
            .revision            = revision.revision,
            .checkpoint          = change->checkpoint,
            .checkpoint_revision = revision.checkpoint_revision,
            .transitions         = contract_transitions(*change),
        };
        Transaction transaction;
        transaction.set_sender(signer.id());
        transaction.set_receiver(contract_actor.id());
        transaction.set_amount(BigNumberFloat(0));
        transaction.set_token(TokenId());
        transaction.set_type(TransactionType::ContractDeploy);
        transaction.set_meta(Json::serialize(metadata));
        return send_contract_transaction(transaction, signer, std::move(*change));
    }

    std::expected<Transaction, ExtraChain::Contracts::ContractFailure> ExtraChainNode::submit_contract_call(
        const ActorId&                               contract_id,
        std::string_view                             method,
        std::span<const std::uint8_t>                arguments,
        const ExtraChain::Contracts::VerifiedInputs& verified_inputs) {
        auto signer = account_controller_->current_wallet();
        return submit_contract_call(signer, contract_id, method, arguments, verified_inputs);
    }

    std::expected<Transaction, ExtraChain::Contracts::ContractFailure> ExtraChainNode::submit_contract_call(
        const Actor<KeyPrivate>&                     signer,
        const ActorId&                               contract_id,
        std::string_view                             method,
        std::span<const std::uint8_t>                arguments,
        const ExtraChain::Contracts::VerifiedInputs& verified_inputs) {
        if (signer.empty()) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidOwner,
                .detail = "No current wallet",
            });
        }
        if (dag_->mode() == DagMode::Light && consensus_service_)
            consensus_service_->watch_light_contract(contract_id);
        auto block    = contract_section() + 1;
        auto verified = verify_contract_inputs(dag_.get(), dfs_.get(), verified_inputs, block);
        if (!verified.has_value()) {
            return std::unexpected(verified.error());
        }
        auto change = contract_manager_->prepare_call(contract_id.to_string(),
                                                      signer.id().to_string(),
                                                      method,
                                                      arguments,
                                                      block,
                                                      *verified);
        if (!change.has_value()) {
            return std::unexpected(change.error());
        }
        if (!verify_dfs_effect_authors(dfs_.get(), *change, signer.id())) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidProof,
                .detail = "A DFS effect references data from another author",
            });
        }
        if (change->kind == ExtraChain::Contracts::ContractChangeKind::ReadOnly) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidArguments,
                .detail = "The method is read-only; use a contract query",
            });
        }

        const auto&             version  = change->record.versions.at(change->record.active_version - 1);
        const auto&             revision = version.revisions.back();
        ContractTransactionData metadata {
            .kind                = change->record.kind,
            .language            = change->record.language,
            .method              = std::string(method),
            .arguments_base64    = Utils::to_base64(arguments),
            .module_hash         = version.module_hash,
            .previous_state_hash = revision.previous_hash,
            .state_hash          = revision.state_hash,
            .effects_hash        = ExtraChain::Contracts::Codec::effect_hash(change->output.effects),
            .effects_base64 =
                Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(change->output.effects)),
            .version             = version.version,
            .revision            = revision.revision,
            .checkpoint          = change->checkpoint,
            .checkpoint_revision = revision.checkpoint_revision,
            .transitions         = contract_transitions(*change),
            .verified_inputs     = *verified,
        };
        Transaction transaction;
        transaction.set_sender(signer.id());
        transaction.set_receiver(contract_id);
        transaction.set_amount(BigNumberFloat(0));
        transaction.set_token(TokenId());
        transaction.set_type(TransactionType::ContractCall);
        transaction.set_meta(Json::serialize(metadata));
        return send_contract_transaction(transaction, signer, std::move(*change));
    }

    std::expected<Transaction, ExtraChain::Contracts::ContractFailure> ExtraChainNode::submit_legacy_token_import(
        const Actor<KeyPrivate>&        signer,
        const ActorId&                  contract_id,
        std::span<const std::uint8_t>   arguments,
        const LegacyTokenMigrationData& migration) {
        if (signer.empty() || migration.target_contract_id != contract_id.to_string()) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidOwner,
                .detail = "The migration signer or target contract is invalid",
            });
        }
        const auto block  = contract_section() + 1;
        auto       change = contract_manager_->prepare_call(contract_id.to_string(),
                                                      signer.id().to_string(),
                                                      "import_legacy",
                                                      arguments,
                                                      block,
                                                            {});
        if (!change.has_value()) {
            return std::unexpected(change.error());
        }
        if (!verify_dfs_effect_authors(dfs_.get(), *change, signer.id())
            || change->kind == ExtraChain::Contracts::ContractChangeKind::ReadOnly) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidProof,
                .detail = "The legacy import produced invalid effects",
            });
        }

        const auto&             version  = change->record.versions.at(change->record.active_version - 1);
        const auto&             revision = version.revisions.back();
        ContractTransactionData metadata {
            .kind                = change->record.kind,
            .language            = change->record.language,
            .method              = "import_legacy",
            .arguments_base64    = Utils::to_base64(arguments),
            .module_hash         = version.module_hash,
            .previous_state_hash = revision.previous_hash,
            .state_hash          = revision.state_hash,
            .effects_hash        = ExtraChain::Contracts::Codec::effect_hash(change->output.effects),
            .effects_base64 =
                Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(change->output.effects)),
            .version             = version.version,
            .revision            = revision.revision,
            .checkpoint          = change->checkpoint,
            .checkpoint_revision = revision.checkpoint_revision,
            .transitions         = contract_transitions(*change),
            .legacy_migration    = migration,
        };
        Transaction transaction;
        transaction.set_sender(signer.id());
        transaction.set_receiver(contract_id);
        transaction.set_amount(BigNumberFloat(0));
        transaction.set_token(TokenId());
        transaction.set_type(TransactionType::ContractCall);
        transaction.set_meta(Json::serialize(metadata));
        return send_contract_transaction(transaction, signer, std::move(*change));
    }

    std::expected<Transaction, ExtraChain::Contracts::ContractFailure> ExtraChainNode::submit_contract_upgrade(
        const ActorId&                contract_id,
        std::span<const std::uint8_t> module,
        std::span<const std::uint8_t> migration_arguments) {
        auto signer = account_controller_->current_wallet();
        if (signer.empty()) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidOwner,
                .detail = "No current wallet",
            });
        }
        if (dag_->mode() == DagMode::Light && consensus_service_)
            consensus_service_->watch_light_contract(contract_id);
        auto block  = contract_section() + 1;
        auto change = contract_manager_->prepare_upgrade(contract_id.to_string(),
                                                         signer.id().to_string(),
                                                         module,
                                                         migration_arguments,
                                                         block);
        if (!change.has_value()) {
            return std::unexpected(change.error());
        }
        const auto&             version  = change->record.versions.at(change->record.active_version - 1);
        const auto&             revision = version.revisions.back();
        ContractTransactionData metadata {
            .kind                = change->record.kind,
            .language            = change->record.language,
            .method              = "migrate",
            .arguments_base64    = Utils::to_base64(migration_arguments),
            .module_hash         = version.module_hash,
            .previous_state_hash = revision.previous_hash,
            .state_hash          = revision.state_hash,
            .effects_hash        = ExtraChain::Contracts::Codec::effect_hash(change->output.effects),
            .effects_base64 =
                Utils::to_base64(ExtraChain::Contracts::Codec::encode_effects(change->output.effects)),
            .version             = version.version,
            .revision            = revision.revision,
            .checkpoint          = change->checkpoint,
            .checkpoint_revision = revision.checkpoint_revision,
            .transitions         = contract_transitions(*change),
        };
        Transaction transaction;
        transaction.set_sender(signer.id());
        transaction.set_receiver(contract_id);
        transaction.set_amount(BigNumberFloat(0));
        transaction.set_token(TokenId());
        transaction.set_type(TransactionType::ContractUpgrade);
        transaction.set_meta(Json::serialize(metadata));
        return send_contract_transaction(transaction, signer, std::move(*change));
    }

    std::expected<ExtraChain::Contracts::ContractReceipt, ExtraChain::Contracts::ContractFailure> ExtraChainNode::
        query_contract(const ActorId&                contract_id,
                       std::string_view              method,
                       std::span<const std::uint8_t> arguments) {
        auto signer = account_controller_->current_wallet();
        if (signer.empty()) {
            return std::unexpected(ExtraChain::Contracts::ContractFailure {
                .error  = ExtraChain::Contracts::ContractError::InvalidOwner,
                .detail = "No current wallet",
            });
        }
        if (dag_->mode() == DagMode::Light && consensus_service_)
            consensus_service_->watch_light_contract(contract_id);
        auto block = contract_section();
        return contract_manager_->query(contract_id.to_string(),
                                        signer.id().to_string(),
                                        method,
                                        arguments,
                                        block);
    }

    ExtraChain::Contracts::ContractCatalogPage ExtraChainNode::list_contracts(
        const ExtraChain::Contracts::ContractCatalogFilter& filter) {
        if (dag_ != nullptr && dag_->mode() == DagMode::Light && consensus_service_) {
            Responder peers(nullptr);
            for (const auto& identifier : network_service_->active_full_peer_identifiers())
                peers.add_identifier(identifier);
            consensus_service_->ask_light_contracts();
            dag_->request_light(peers);
            return consensus_service_->light_contracts(filter);
        }
        return dag_ == nullptr ? ExtraChain::Contracts::ContractCatalogPage {}
                               : dag_->cache().list_contracts(filter);
    }

    ChatManager* ExtraChainNode::chat_manager() {
        return chat_manager_.get();
    }

    ThothManager* ExtraChainNode::thoth_manager() {
        return thoth_manager_.get();
    }

    JanusManager* ExtraChainNode::janus_manager() {
        return janus_manager_.get();
    }

    std::expected<Transaction, TransactionError> ExtraChainNode::add_subscription(const ActorId&     owner_id,
                                                                                  const std::string& file_id,
                                                                                  int                type,
                                                                                  bool               auto_renew,
                                                                                  const TokenId&     token_id) {
        if (subscription_row_.has_value()) {
            return std::unexpected(TransactionError::SubscriptionRowFull);
        }

        ActorId system_id = account_controller_->system_actor().id();

        Transaction transaction;
        transaction.set_sender(system_id);
        transaction.set_receiver(owner_id);
        transaction.set_amount(BigNumberFloat("500"));
#ifndef NDEBUG
        transaction.set_amount(BigNumberFloat("0.112"));
#endif
        transaction.set_token(token_id); // TODO: get token_id from json
        transaction.set_meta(std::to_string(type));
        transaction.set_type(TransactionType::Repeatable);

        auto res = this->send_transaction(transaction, account_controller_->system_actor());
        if (!res.has_value()) {
            return res;
        }
        // transaction.setHash()

        auto row =
            SubscriptionRow { .owner_id = owner_id, .file_id = file_id, .type = type, .auto_renew = auto_renew };
        subscription_row_ = row;
        return res;
    }

    void ExtraChainNode::selfTxRepeatableAdded(const Transaction& transaction) {
        if (!subscription_row_.has_value()) {
            return;
        }

        ActorId system_id = account_controller_->system_actor().id();
        if (transaction.sender() != system_id) {
            return;
        }

        auto row = subscription_row_.value();

        row.section_id       = transaction.section();
        row.date_start       = transaction.timestamp();
        row.transaction_hash = transaction.hash();

        auto row_map = Utils::to_dbrow(row);

        // temp for old vector
        auto section = row_map["section_id"];
        row_map.erase("section_id");
        row_map.insert({ "block_id", section });

        auto res = dfs()->add_vector_row(row.owner_id, row.file_id, row_map, system_id);

        if (res) {
            subscription_added_event_.publish(row.owner_id, row.file_id);
        }
    }

    std::expected<Transaction, TransactionError> ExtraChainNode::create_transaction(ActorId        receiver,
                                                                                    BigNumberFloat amount,
                                                                                    ActorId        token) {
        auto actor = account_controller_->current_wallet();

        Transaction tx;
        tx.set_sender(actor.id());
        tx.set_receiver(receiver);
        tx.set_amount(amount);
        tx.set_token(token);

        if (actor.empty()) {
            eWarning("Can not create {}. There no current user", tx);
            return std::unexpected(TransactionError::NoCurrentUser);
        }

        return this->create_transaction(tx);
    }

    std::expected<std::string, ImportError> ExtraChainNode::export_profile() {
        if (account_controller_->profile_type() == ProfileType::New) {
            std::ifstream file(account_controller_->profile_seed.filename(), std::ios::binary);
            if (!file) {
                return std::unexpected(ImportError::FileError);
            }
            const std::string content(std::istreambuf_iterator<char>(file), { });
            return Utils::to_base64(content);
        }

        const auto& current_profile = account_controller_->current_profile();

        auto imported_user = ImportedUser { .version       = extrachain_node_version,
                                            .date          = Utils::current_date_ms(),
                                            .system        = current_profile.system().id(),
                                            .main          = current_profile.main()->get().id(),
                                            .actors        = current_profile.actors(),
                                            .imports       = current_profile.imports(),
                                            .wallet_names  = current_profile.wallet_names(),
                                            .creation_date = current_profile.creation_date(),
                                            .modified_date = current_profile.modified_date() };

        auto json = Json::serialize(imported_user);

        auto hash      = current_profile.hash();
        auto encrypted = Cryptography::symmetric_encrypt_password(ByteArray(json).toBytes(), hash);
        if (!encrypted.has_value()) {
            return std::unexpected(ImportError::CryptoError);
        }

        return Utils::to_base64(encrypted.value());
    }

    std::expected<std::string, ImportProfileError> ExtraChainNode::import_profile(const std::string& data,
                                                                                  const std::string& login,
                                                                                  const std::string& password) {
        if (data.empty()) {
            return std::unexpected(ImportProfileError::DataEmpty);
        }

        auto login_password = login + password;
        if (login_password.empty()) {
            return std::unexpected(ImportProfileError::LoginPasswordEmpty);
        }

        auto hash = Utils::calculate_hash(login_password);

        if (data.size() > 16 * 1024 * 1024) {
            return std::unexpected(ImportProfileError::IncorrectJson);
        }
        const auto decoded = Utils::from_base64(data);
        if (!decoded.has_value()) {
            return std::unexpected(ImportProfileError::DecryptError);
        }
        const bool legacy_seed = decoded.value().size() == 48 && !decoded.value().starts_with("ECP2");
        auto       json =
            Cryptography::symmetric_decrypt_password(ByteArray(decoded.value()).toBytes(), hash, legacy_seed);
        if (!json.has_value()) {
            return std::unexpected(ImportProfileError::DecryptError);
        }
        if (json.value().size() == 32) {
            const auto seed = ByteArray(json.value()).toArray<32>();
            if (!account_controller_->import_seed(login, password, seed)) {
                return std::unexpected(ImportProfileError::SaveError);
            }
            return hash;
        }

        auto imported_user = Json::deserialize<ImportedUser>(json.value());
        if (!imported_user.has_value() || imported_user.value().system.is_zero()
            || imported_user.value().main.is_zero()
            || std::ranges::none_of(imported_user.value().actors,
                                    [&](const auto& actor) {
                                        return !actor.empty() && actor.id() == imported_user.value().system;
                                    })
            || std::ranges::none_of(imported_user.value().actors, [&](const auto& actor) {
                   return !actor.empty() && actor.id() == imported_user.value().main;
               })) {
            return std::unexpected(ImportProfileError::IncorrectJson);
        }

        account_controller_->import_old_profile(imported_user.value(), hash);
        return hash;
    }

    std::string get_import_error_message(ImportProfileError error) {
        switch (error) {
        case ImportProfileError::DecryptError:
            return "The username or password entered is incorrect. Please try again";
        case ImportProfileError::DataEmpty:
            return "Import data is empty";
        case ImportProfileError::LoginPasswordEmpty:
            return "Login and password is empty";
        case ImportProfileError::IncorrectJson:
            return "Profile data is invalid";
        case ImportProfileError::SaveError:
            return "Cannot save the imported profile";
        default:
            return "Unknown import error";
        }
    }

    std::expected<std::string, ImportProfileFileError> ExtraChainNode::import_profile_file(
        const std::string& file_path,
        const std::string& login,
        const std::string& password) {
        eLog("Importing profile from file: {}", file_path);

        if (login.empty() || password.empty()) {
            return std::unexpected(ImportProfileFileError::LoginPasswordEmpty);
        }

        std::ifstream file(file_path, std::ios::binary);
        if (!file) {
            eInfo("Import operation failed: unable to open file {}", file_path);
            return std::unexpected(ImportProfileFileError::FileNotFound);
        }

        const std::string file_content { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
        if (file_content.empty()) {
            eInfo("Import operation failed: file is empty");
            return std::unexpected(ImportProfileFileError::FileEmpty);
        }

        auto from_base64 = Utils::from_base64(file_content);
        if (!from_base64.has_value()) {
            eInfo("Import operation failed: base64 decode error");
            return std::unexpected(ImportProfileFileError::Base64DecodeError);
        }

        auto hash_result = import_profile(file_content, login, password);
        if (!hash_result.has_value()) {
            eInfo("Import operation failed: {}", get_import_error_message(hash_result.error()));
            return std::unexpected(ImportProfileFileError::ImportError);
        }

        eInfo("Profile successfully imported!");
        return hash_result.value();
    }

    ActorId ExtraChainNode::network_id() {
        return actor_index_->network_id();
    }

    std::expected<Transaction, TransactionError> ExtraChainNode::create_transaction_from(ActorId        sender,
                                                                                         ActorId        receiver,
                                                                                         BigNumberFloat amount,
                                                                                         ActorId        token) {
        if (sender == ActorId()) { // TODO: remove hack
            sender = account_controller_->current_wallet().id();
        }

        auto actor = account_controller_->current_profile().get_actor(sender);
        if (!actor.has_value()) {
            return std::unexpected(TransactionError::NoSender);
        }
        if (amount <= 0) {
            eWarning("Can not create tx without amount");
            return std::unexpected(TransactionError::ZeroAmount);
        }

        if (receiver.is_zero() && amount > 0) {
            if (!actor->get().empty()) {
                Transaction tx;
                tx.set_sender(actor->get().id());
                tx.set_receiver(receiver);
                tx.set_amount(amount);
                tx.set_token(token);

                eLog("Attempting to create: {} from user {}", tx, actor->get().id());

                tx.sign(actor.value());
                eLog("[Transaction] Send tx {} to {}", tx.amount().to_string(), tx.receiver());
                auto createdTx = this->create_transaction(tx);
                return createdTx;
            }

            return std::unexpected(TransactionError::Unknown);
        }

        if (!actor->get().empty()) {
            eLog("{}", actor->get().id());
            Transaction tx;
            tx.set_sender(actor->get().id());
            tx.set_receiver(receiver);
            tx.set_amount(amount);
            tx.set_token(token);

            //        if (actorIndex->network_id() != nullptr)
            //            if (actor.getId() == BigNumber(*actorIndex->network_id()))
            //                tx.setSenderBalance(BigNumber(0));
            return this->create_transaction(tx);
        } else {
            eWarning("Can not create tx to '{}'. There no current user", receiver);
            return std::unexpected(TransactionError::NoCurrentUser);
        }

        return std::unexpected(TransactionError::Unknown);
    }

    std::expected<Transaction, TransactionError> ExtraChainNode::send_transaction(
        const Transaction&       transaction,
        const Actor<KeyPrivate>& signer) {
        auto submitted = submit_transfer(transaction, signer);
        if (!submitted.has_value()) {
            return std::unexpected(submitted.error());
        }
        return std::move(submitted->transaction);
    }

    std::expected<TransferSubmission, TransactionError> ExtraChainNode::submit_transfer(
        const Transaction&       transaction,
        const Actor<KeyPrivate>& signer) {
        if (transaction.type() == TransactionType::Regular
            && token_manager_->is_contract_token(transaction.token())) {
            auto arguments = token_manager_->transfer_arguments(transaction.token(),
                                                                transaction.receiver(),
                                                                transaction.amount());
            if (!arguments.has_value()) {
                return std::unexpected(TransactionError::Unknown);
            }
            const auto contract_id = token_manager_->token_contract(transaction.token());
            if (!contract_id.has_value()) {
                return std::unexpected(TransactionError::Unknown);
            }
            auto result = submit_contract_call(signer, *contract_id, "transfer", arguments.value());
            if (!result.has_value()) {
                return std::unexpected(TransactionError::Unknown);
            }
            // The committee gives the transaction of a request another hash.
            std::optional<std::string> intent_hash;
            if (result->consensus_intent().has_value())
                intent_hash = result->request_hash();
            return TransferSubmission { .transaction = std::move(result.value()),
                                        .intent_hash = std::move(intent_hash) };
        }
        // Under Shadow finality a transfer is a signed intent: the committee orders it and writes the
        // transaction itself. Callers keep this one entry point for both modes.
        if (transaction.type() == TransactionType::Regular && consensus_service_
            && consensus_service_->requires_intent_v2()) {
            const auto submitted = consensus_service_->submit_local_intent(
                Consensus::TransactionIntentV2 {
                    .network_id = network_id(),
                    .sender     = signer.id(),
                    .receiver   = transaction.receiver(),
                    .token      = transaction.token(),
                    .amount     = transaction.amount().to_string(),
                    .operation  = Consensus::IntentOperation::Transfer,
                },
                transaction.meta().value_or(""),
                signer);
            if (!submitted.has_value()) {
                eWarning("[Shadow] Transfer intent was not accepted: {}", std::to_underlying(submitted.error()));
                // The pool refuses a transfer beyond the balance with the transfers still on their way; a stale
                // light snapshot is asked anew at once, and the caller can try again in a moment
                if (submitted.error() == Consensus::ConsensusError::InsufficientFunds)
                    return std::unexpected(TransactionError::InsufficientFunds);
                return std::unexpected(submitted.error() == Consensus::ConsensusError::NotReady
                                           ? TransactionError::NotReady
                                           : TransactionError::IntentRequired);
            }
            eInfo("[Shadow] Transfer {} to {} submitted as intent {}",
                  transaction.amount().to_string(),
                  transaction.receiver(),
                  submitted.value());
            return TransferSubmission { .transaction = transaction, .intent_hash = submitted.value() };
        }
        auto transaction_result = dag_->send_transaction(transaction, signer);
        if (!transaction_result.has_value()) {
            return std::unexpected(transaction_result.error());
        }
        return TransferSubmission { .transaction = std::move(transaction_result.value()),
                                    .intent_hash = std::nullopt };
    }

    std::string ExtraChainNode::transaction_error_description(const TransactionError& error) {
        switch (error) {
        case TransactionError::Unknown:
            return "Unknown error";
        case TransactionError::ZeroAmount:
            return "Can not create transaction without amount.";
        case TransactionError::EmptyTransaction:
            return "Can not create transaction. Transaction is empty.";
        case TransactionError::NoLastSection:
            return "There is no last block in blockchain.";
        case TransactionError::InsufficientFunds:
            return "Can not create transaction. There is not enough coins/tokens in wallet.";
        case TransactionError::NoCurrentUser:
            return "Can not create transaction. There no current user.";
        case TransactionError::NotReady:
            return "The chain state is not ready.";
        default:
            return "";
        }
    }

    void ExtraChainNode::timer_reward_request() {
        data_mining_manager()->request_reward();
    }

    void ExtraChainNode::restart_consensus() {
        boost::asio::post(serial_executor(), [this] {
            if (!consensus_service_) {
                return;
            }
            consensus_service_->deactivate();
            // The full DAG was cleared: nonces the light client stored would make every later intent a replay.
            // Leaving it, the full state is only dead weight: 70 MB on a phone after a short mining session
            const auto reset = dag_->mode() == DagMode::Full ? consensus_service_->reset_full_state()
                                                              : consensus_service_->drop_full_files();
            if (!reset.has_value()) {
                eWarning("[Consensus] Full state was not reset: {}", magic_enum::enum_name(reset.error()));
            }
            activation_wait_logged_.reset();
            activation_error_logged_.reset();
            activate_consensus();
        });
    }

    namespace {
        // Kept across restarts: without it a client came back light and downloaded the whole chain again
        void remember_mining(bool mining) {
            auto settings = Utils::read_settings();
            if (settings.mining != mining) {
                settings.mining = mining;
                Utils::write_settings(settings);
            }
        }
    } // namespace

    void ExtraChainNode::start_mining() {
        if (dag_->mode() != DagMode::Full) {
            dag_->force_full_mode();
            restart_consensus();
        }
        // Only after the switch: a client stopped halfway comes back light, with nothing of the old state in use
        remember_mining(true);
        data_mining_manager()->set_enabled(true);
        if (reward_timer_) {
            reward_timer_->start();
        }
        eLog("[Mining] Started");
    }

    void ExtraChainNode::stop_mining() {
        remember_mining(false);
        data_mining_manager()->set_enabled(false);
        if (reward_timer_) {
            reward_timer_->stop();
        }
        if (dag_->mode() != DagMode::Light) {
            dag_->force_light_mode();
            restart_consensus();
        }
        eLog("[Mining] Stopped");
    }

    void ExtraChainNode::timer_luminance_autoremove() {
        luminance_manager_->remove_old();
    }

    void ExtraChainNode::timer_legacy_migrations() {
#ifndef IS_APP_CLIENT
        if (dag_->status() == DagStatus::Ready) {
            token_manager_->process_legacy_migrations();
        }
#endif
    }

    // Posted: the consensus service calls this while it holds its own lock, and the request reads its state
    void ExtraChainNode::refresh_light_state() {
        boost::asio::post(serial_executor(), [this] {
            if (dag_ != nullptr && dag_->mode() == DagMode::Light) {
                dag_->start_check();
            }
        });
    }

    void ExtraChainNode::replace_displaced_intents() {
        boost::asio::post(serial_executor(), [this] {
            if (!consensus_service_ || !account_controller_->has_current_profile())
                return;
            consensus_service_->replace_displaced_intents(
                [this](const ActorId& sender) -> std::optional<Actor<KeyPrivate>> {
                    if (!account_controller_->has_current_profile())
                        return std::nullopt;
                    const auto actor = account_controller_->current_profile().get_actor(sender);
                    return actor.has_value() ? std::optional<Actor<KeyPrivate>>(actor.value().get())
                                             : std::nullopt;
                });
        });
    }

    void ExtraChainNode::timer_light_refresh() {
        // A stalled actor sync goes on from another peer
        if (actor_index_) {
            actor_index_->continue_sync();
        }
        if (dag_ == nullptr || !consensus_service_) {
            return;
        }
        if (dag_->mode() == DagMode::Light) {
            replace_displaced_intents();
            if (consensus_service_->light_refresh_due()) {
                dag_->start_check();
            }
            return;
        }
        // A client that mines runs the full DAG without the node watchdog: it retries the waiting documents here
        if (consensus_service_->activation_pending()) {
            boost::asio::post(serial_executor(), [this] {
                if (consensus_service_ && consensus_service_->activation_pending()) {
                    activate_consensus();
                }
            });
        }
    }

    void ExtraChainNode::timer_sync_retry() {
        if (dag_ == nullptr || !consensus_service_) {
            return;
        }
        if (consensus_service_->waiting_for_start()) {
            if (!consensus_service_->prepare_pinned_start())
                return;
            activate_consensus();
            for (const auto& peer : network_service_->active_connection_identifiers()) {
                const auto meta = network_service_->peer_meta_for(peer);
                if (meta.has_value()
                    && (meta->handshake_network_id.is_zero() || meta->handshake_network_id == network_id()))
                    start_peer_sync({}, peer);
            }
            if (dag_->mode() == DagMode::Light)
                dag_->start_check();
            return;
        }
        if (dag_->mode() != DagMode::Light) {
            consensus_service_->retry_stalled_sync();
        } else if (consensus_service_->light_refresh_due()) {
            dag_->start_check();
        }
    }

    void ExtraChainNode::timer_info_print() {
        if (actor_index_) {
            actor_index_->continue_sync();
        }
#ifdef IS_APP_CLIENT
        // A full node of the application build has no DAG watchdog thread, and nothing else rebuilt a lost balance
        // cache or retried a pending activation: its tick runs here
        boost::asio::post(serial_executor(), [this] {
            dagWatchdogTick();
        });
#endif
        // Q_OS_LINUX is a Qt macro, so the Qt-free node build never compiled this call.
#if defined(__linux__) && !defined(__ANDROID__) && defined(__GLIBC__)
        malloc_trim(0);
#endif

        eLog("[Dag] Current: {} section, status: {}, last cache: {}",
             dag_->current_section().to_printable_string(),
             dag_->status(),
             dag_->cache().section().to_printable_string());

#ifndef IS_APP_CLIENT
        // Periodically re-check where we stand against the network. start_check otherwise
        // runs only when a peer connects (or when the actor first-sync ends), so a node
        // that falls behind *after* the mesh has formed never asks again.
        //
        // NOTE: this timer is not a reliable heartbeat on its own — see the DAG-side
        // watchdog in Dag::start(). Measured on a six-node stand: this tick stopped firing
        // after ~30s on four of six nodes while the node itself kept working (network,
        // console and DAG threads all live), and those four then sat at section 1 while
        // the other two reached 177. The watchdog covers that case; this stays because
        // when it does fire it is the cheapest place to check.
        if (dag_->status() == DagStatus::Ready) {
            dag_->start_check();
        }
#endif

#ifndef IS_APP_CLIENT
    // Like malloc_trim above: Q_OS_LINUX never reached the Qt-free node build, so these
    // periodic RSS and container-size lines were missing exactly where they are needed.
    #if defined(__linux__) && !defined(__ANDROID__)
        {
            std::ifstream statm("/proc/self/statm");
            if (statm.is_open()) {
                long pages = 0;
                statm >> pages; // total
                statm >> pages; // RSS
                long rss_mb               = pages * sysconf(_SC_PAGESIZE) / (1024 * 1024);
                long queue_total          = 0;
                long bytes_to_write_total = 0;
                std::size_t read_buffers  = 0;
                {
                    auto conns = *network_service_->connections();
                    for (const auto& s : *conns) {
                        queue_total += s->queue_size();
                        bytes_to_write_total += s->pending_bytes();
                        if (const auto websocket = std::dynamic_pointer_cast<WebSocketService>(s))
                            read_buffers += websocket->read_buffer_bytes();
                    }
                }

                eLog(
                    "[Mem] RSS: {} MB | msg_hash: {} messages: {} forwarded: {} "
                    "snd_tx: {} fail_tx: {} last_tx: {} cached_tx: {} "
                    "conn: {}/{} queue: {} pending_kb: {} read_buf_kb: {} dfs_dl: {}",
                    rss_mb,
                    network_service_->msg_hash_list_size(),
                    network_service_->messages_size(),
                    network_service_->forwarded_messages_size(),
                    dag_->sended_transactions_size(),
                    dag_->failed_transactions_size(),
                    dag_->last_txs_size(),
                    dag_->cached_txs_size(),
                    network_service_->active_connections_count(),
                    network_service_->connections_size(),
                    queue_total,
                    bytes_to_write_total / 1024,
                    read_buffers / 1024,
                    dfs_->load_manager_downloads_size());
        #if defined(__GLIBC__)
                // Live objects against what the allocator keeps: a growing in_use is data the
                // node holds, a growing free part is fragmentation that malloc_trim cannot return.
                const auto heap = mallinfo2();
                eLog("[Mem] heap: in_use {} MB | free {} MB | mmapped {} MB",
                     heap.uordblks / (1024 * 1024),
                     heap.fordblks / (1024 * 1024),
                     heap.hblkhd / (1024 * 1024));
        #endif
            }
        }
    #endif
#endif

        // A light DAG keeps no sections: its current section comes from the balance snapshot
        if (dag_->mode() == DagMode::Full && dag_->current_section() >= SectionId(0)
            && dag_->status() == DagStatus::Ready && !dag_->read_section(dag_->current_section()).has_value()) {
            eCritical("[Dag] No physical section");
        }
    }

    void ExtraChainNode::selfTxInitContractAdded(const Transaction& transaction) {
        token_manager_->final_token_creation(transaction);
    }

    std::string ExtraChainNode::generate_node_identifier() {
        {
            std::scoped_lock lock(node_identity_mutex_);
            auto             settings = Utils::read_settings();
            node_nonce_               = Utils::generate_random_hex(64);
            settings.node_nonce       = node_nonce_;
            settings.node_identifier  = node_nonce_;
            if (!Utils::write_settings(settings)) {
                throw std::runtime_error("Cannot persist the node identity");
            }
            node_identifier_     = node_nonce_;
            node_identity_actor_ = ActorId();
        }
        return node_identifier();
    }

    // Each start wrote the same values again, and one on a full disk ended there: the application stood on its
    // first screen, and a node ran in a circle
    void ExtraChainNode::keep_node_identity() {
        auto settings = Utils::read_settings();
        if (settings.node_nonce == node_nonce_ && settings.node_identifier == node_identifier_) {
            return;
        }
        settings.node_nonce      = node_nonce_;
        settings.node_identifier = node_identifier_;
        if (!Utils::write_settings(settings)) {
            eCritical("[Node] The identity of this node was not written: it lasts until the restart");
        }
    }

    std::string ExtraChainNode::node_identifier() {
        std::scoped_lock lock(node_identity_mutex_);
        if (node_nonce_.empty()) {
            const auto settings = Utils::read_settings();
            node_nonce_         = settings.node_nonce.value_or(Utils::generate_random_hex(64));
            node_identifier_    = settings.node_identifier.value_or(node_nonce_);
            keep_node_identity();
        }
        if (account_controller_ && !account_controller_->empty()) {
            const auto& actor = account_controller_->system_actor();
            if (node_identity_actor_ != actor.id()) {
                const auto identifier = Network::peer_identifier(actor.key().public_key(), node_nonce_);
                if (!identifier.has_value()) {
                    throw std::runtime_error("Invalid node identity nonce");
                }
                node_identifier_     = identifier.value();
                node_identity_actor_ = actor.id();
                keep_node_identity();
            }
        }
        return node_identifier_;
    }

    std::string ExtraChainNode::node_nonce() {
        static_cast<void>(node_identifier());
        std::scoped_lock lock(node_identity_mutex_);
        return node_nonce_;
    }

    void ExtraChainNode::notification_token(std::string os, std::string actor_id, std::string token) {
        if (os.empty() || actor_id.empty() || token.empty())
            return;
        auto network_id = actor_index_->network_id();
        if (network_id.is_zero())
            return;
        auto first = actor_index_->read_actor_old(network_id);
        if (first.empty())
            return;
        auto& mainKey   = account_controller_->system_actor().key();
        auto& publicKey = first.key().public_key();

        // std::map<std::string, std::string> map = { { "actor", actor_id },
        //                                            { "token", mainKey.encrypt(token,
        //                                            publicKey)
        //                                            }, { "os", mainKey.encrypt(os, publicKey)
        //                                            } };

        // TODONEW emit sendMsg(Serialization::serializeMap(map), Messages::GeneralRequest::Notification);
    }

    void ExtraChainNode::connect_actor_index() {
        // connect(m_actorIndex, &ActorIndex::sendMessage, m_resolveManager, &ResolveManager::registrateMsg);
    }

    void ExtraChainNode::connect_dfs() {
    }

    void ExtraChainNode::connect_signals() {
        connect_actor_index();
        connect_dfs();

        core_connections_.emplace_back(dag_->timer_start_event().subscribe([this](int delay_ms) {
            dagTimerStarting(delay_ms);
        }));
        core_connections_.emplace_back(dag_->timer_stop_event().subscribe([this] {
            dagTimerStoping();
        }));

        core_connections_.emplace_back(network_service_->socket_activated_event().subscribe(
            [this](const std::string& ip, const std::string& identifier) {
                if (!consensus_service_ || !consensus_service_->waiting_for_start())
                    start_peer_sync(ip, identifier);
            }));

        core_connections_.emplace_back(network_service_->socket_ready_event().subscribe([this]() {
            dfs_->sendSizeRequestMsg(account_controller_->system_actor().id());
        }));

        core_connections_.emplace_back(actor_index_->first_sync_ended_event().subscribe([this]() {
            boost::asio::post(serial_executor(), [this] {
                (void)chat_manager_->activate();
                dag_->start_check();
                for (const auto& [ip, identifier] : identifiers_after_actors_sync_) {
                    dfs_->sync(identifier);
                }
            });
        }));

        core_connections_.emplace_back(
            dfs_->wait_downloaded_event().subscribe([this](const ActorId&, const Dfs::DirRow& dir_row) {
                if (dir_row.file_id == renames_file_id_waiting_) {
                    actor_renames_loaded_event_.publish();

                    for (const auto& [actor_id, name] : renames_todo_) {
                        this->write_actor_rename(actor_id, name);
                    }
                }
            }));
    }

    void ExtraChainNode::prepare_folders() {
        eLog("Preparing folders");
        eLog("Working directory: {}", std::filesystem::current_path().string());

        // Version compatibility: 0.15.0
        std::error_code error;
        if (std::filesystem::exists("keystore")) {
            std::filesystem::rename("keystore", Profiles::folder, error);
            if (error) {
                eWarning("Cannot migrate keystore folder: {}", error.message());
            }
        }

        for (const auto& folder :
             { Profiles::folder, ChainConst::TMP_FOLDER, ChainConst::DAG_FOLDER, ChainConst::ACTORS_FOLDER }) {
            error.clear();
            std::filesystem::create_directories(folder, error);
            if (error) {
                throw std::filesystem::filesystem_error("Cannot create ExtraChain data folder", folder, error);
            }
        }

        static_cast<void>(this->node_identifier());
    }

    void ExtraChainNode::calculateBlockCount() {
        // ActorId              actorId = m_accountController->system_actor().id();
        // DfsP::RequestDfsSize msg { .actorId = actorId };

        // m_networkManager->send_message(msg,
        //                                MessageType::RequestBlockCount,
        //                                SendMode::Neighbours,
        //                                MessageStatus::Request);
    }

    AccountController* ExtraChainNode::account_controller() const {
        return account_controller_.get();
    }

    ActorIndex* ExtraChainNode::actor_index() const {
        return actor_index_.get();
    }

    DfsService* ExtraChainNode::dfs() const {
        return dfs_.get();
    }

    DfsService* ExtraChainNode::dfs_service() const {
        return dfs_.get();
    }

    DataMiningManager* ExtraChainNode::data_mining_manager() const {
        return dmm_.get();
    }

    std::expected<void, LoadError> ExtraChainNode::login(const std::string& login, const std::string& password) {
        return account_controller_->load(Utils::calculate_hash(login + password));
    }

    std::expected<void, LoadError> ExtraChainNode::login(const std::string& hash) {
        return account_controller_->load(hash);
    }

    void ExtraChainNode::logout() {
        account_controller_->clear();
    }

    void ExtraChainNode::set_cleanup_callback(std::function<void()> callback) {
        cleanup_callback_ = callback;
    }

    std::unique_ptr<DfsService> ExtraChainNode::create_dfs_service() {
        return std::make_unique<DfsService>(this);
    }

    std::unique_ptr<NetworkService> ExtraChainNode::create_network_service() {
        return std::make_unique<NetworkService>(this, *runtime_, ws_port_);
    }

    std::uint16_t ExtraChainNode::configured_port() const noexcept {
        return ws_port_;
    }

    void ExtraChainNode::dagTimerStarting(int ms) {
        // eLog("[Dag] Timer start, {} ms", ms);
        if (runtime_activity() == RuntimeActivity::Background) {
            return;
        }
        if (dag_sync_timer_) {
            dag_sync_timer_->schedule_after(std::chrono::milliseconds(ms));
        }
    }

    void ExtraChainNode::dagTimerStoping() {
        // eLog("[Dag] Timer stop");
        if (dag_sync_timer_) {
            dag_sync_timer_->cancel();
        }
    }

    void ExtraChainNode::dagTimerTick() {
        if (dag_ != nullptr) {
            dag_->timer_tick();
        }
    }

    void ExtraChainNode::schedule_dag_peer_info_collection(std::chrono::milliseconds delay) {
        if (dag_peer_info_timer_) {
            dag_peer_info_timer_->schedule_after(delay);
        }
    }

    void ExtraChainNode::cancel_dag_peer_info_collection() {
        if (dag_peer_info_timer_) {
            dag_peer_info_timer_->cancel();
        }
    }

    void ExtraChainNode::dagPeerInfoTimerTick() {
        if (dag_ != nullptr) {
            dag_->continue_with_collected_peer_info();
        }
    }

    void ExtraChainNode::dagWatchdogTick() {
        if (dag_ != nullptr) {
            dag_->watchdog_tick();
        }
        // Installed Shadow documents that could not start yet: retry as the history grows.
        if (consensus_service_ && consensus_service_->activation_pending()) {
            activate_consensus();
        }
        if (consensus_service_) {
            replace_displaced_intents();
            consensus_service_->resend_local_intents();
        }
    }

    void ExtraChainNode::dagSyncCheck() {
        if (dag_ != nullptr) {
            dag_->sync_check();
        }
    }

} // namespace ExtraChain::Core
