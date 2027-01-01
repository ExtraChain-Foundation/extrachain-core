cmake_minimum_required(VERSION 3.21)

# Tests use the same deterministic dependency manifest as the library root.
set(VCPKG_MANIFEST_DIR "${CMAKE_CURRENT_LIST_DIR}/.." CACHE PATH "ExtraChain vcpkg manifest directory")

file(STRINGS "../extrachain_version.h" EXTRACHAIN_VERSION_LINE REGEX "extrachain_version =")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" EXTRACHAIN_VERSION "${EXTRACHAIN_VERSION_LINE}")
project(extrachain-tests LANGUAGES C CXX VERSION ${EXTRACHAIN_VERSION})

enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME committee-audit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_committee_audit.py)
add_test(NAME shadow-vector-audit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shadow_vector_audit.py)
add_test(NAME shadow-wave-audit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shadow_wave_audit_test.py)
add_test(NAME shadow-verification COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_shadow_verify.py)

set(EXTRACHAIN_STATIC_BUILD true)
option(EXTRACHAIN_BUILD_QT_COMPAT_TESTS "Build tests for the optional Qt compatibility library" OFF)
set(EXTRACHAIN_BUILD_QT_COMPAT ${EXTRACHAIN_BUILD_QT_COMPAT_TESTS} CACHE BOOL "" FORCE)
include(../CMakeLists.txt)
# A test node finds its peers from its test: it must not dial the seed hosts of the main or the test network
target_compile_definitions(extrachain-core PUBLIC EXTRACHAIN_NO_SEEDS)

function(add_core_test_executable target)
    add_executable(${target} ${ARGN})
    target_link_libraries(${target} PRIVATE extrachain-core)
    set_property(TARGET ${target} PROPERTY POSITION_INDEPENDENT_CODE ON)
endfunction()

option(EXTRACHAIN_BUILD_LEGACY_TESTS "Build the obsolete monolithic test target" OFF)
if(EXTRACHAIN_BUILD_LEGACY_TESTS)
    add_core_test_executable(extrachain-tests test.cpp)
endif()

# Self-contained synchronization tests (pack-sync data path, wire-format
# legacy/canonical round-trip, hex->decimal migration round-trip). Kept in a
# separate target so it builds and runs independently of test.cpp.
add_core_test_executable(extrachain-sync-tests sync_test.cpp)

# Load generator: spins up a real node and floods it with reward transactions to
# fill the DAG with many sections (hot -> packs). Usage: extrachain-gen-sections [N]
add_core_test_executable(extrachain-gen-sections gen_sections.cpp)

# Replays the real pack-sync transfer (read_raw -> install_raw) from a generated
# data dir into a fresh store and verifies every packed section round-trips.
# Usage: extrachain-sync-check <server-data-dir> [client-dir]
add_core_test_executable(extrachain-sync-check sync_check.cpp)

# Minimal real node runner for live multi-process sync tests.
#   extrachain-node-run serve <home>
#   extrachain-node-run join  <home> <peer-ip> <target-section>
add_core_test_executable(extrachain-node-run node_run.cpp)
add_core_test_executable(extrachain-control-bench control_bench.cpp)
add_core_test_executable(extrachain-ci-unit ci_unit.cpp)
add_core_test_executable(extrachain-control-index-tail control_index_tail.cpp)
add_test(NAME control-index-tail COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/control_index_tail.py $<TARGET_FILE:extrachain-control-index-tail>)
set_tests_properties(control-index-tail PROPERTIES TIMEOUT 300)
add_core_test_executable(extrachain-sqlite-connection-lifecycle sqlite_connection_lifecycle.cpp)
add_test(NAME sqlite-connection-lifecycle COMMAND extrachain-sqlite-connection-lifecycle)
set_tests_properties(sqlite-connection-lifecycle PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-audit-admission audit_admission.cpp)
add_core_test_executable(extrachain-transaction-results transaction_results.cpp)
add_core_test_executable(extrachain-history-sync history_sync.cpp)
add_core_test_executable(extrachain-contract-catalog contract_catalog.cpp)
add_core_test_executable(extrachain-light-contract-snapshot light_contract_snapshot.cpp)
add_test(NAME light-contract-snapshot COMMAND extrachain-light-contract-snapshot)
set_tests_properties(light-contract-snapshot PROPERTIES TIMEOUT 60
    ENVIRONMENT "ASAN_OPTIONS=detect_leaks=$<IF:$<PLATFORM_ID:Darwin>,0,1>:halt_on_error=1:detect_stack_use_after_return=0")

add_core_test_executable(extrachain-pack-history pack_history.cpp)
add_core_test_executable(extrachain-dag-history-batch dag_history_batch.cpp)
add_test(NAME dag-history-batch COMMAND extrachain-dag-history-batch)
set_tests_properties(dag-history-batch PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-chain-index-restart chain_index_restart.cpp)
add_test(NAME chain-index-restart COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/chain_index_restart.py $<TARGET_FILE:extrachain-chain-index-restart>)
set_tests_properties(chain-index-restart PROPERTIES TIMEOUT 90)
add_core_test_executable(extrachain-chain-index-tail chain_index_tail.cpp)
add_test(NAME chain-index-tail COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/chain_index_tail.py $<TARGET_FILE:extrachain-chain-index-tail>)
set_tests_properties(chain-index-tail PROPERTIES TIMEOUT 300)
add_core_test_executable(extrachain-chain-index-order chain_index_order.cpp)
add_test(NAME chain-index-order COMMAND extrachain-chain-index-order)
set_tests_properties(chain-index-order PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-balance-cache-pass balance_cache_pass.cpp)
add_test(NAME balance-cache-pass COMMAND extrachain-balance-cache-pass)
set_tests_properties(balance-cache-pass PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-legacy-history-anchor legacy_history_anchor.cpp)
add_test(NAME legacy-history-anchor COMMAND extrachain-legacy-history-anchor)
add_core_test_executable(extrachain-epoch-open-rule epoch_open_rule.cpp)
add_test(NAME epoch-open-rule COMMAND extrachain-epoch-open-rule)
add_test(NAME history-sync COMMAND extrachain-history-sync)
add_test(NAME control-only-repair COMMAND extrachain-history-sync controls)
add_test(NAME control-requests COMMAND extrachain-history-sync control-requests)
add_test(NAME sync-one-section-behind COMMAND extrachain-history-sync tip)
add_test(NAME sync-from-light-peer COMMAND extrachain-history-sync light)
add_test(NAME failed-pack-waits COMMAND extrachain-history-sync packs)
set_tests_properties(control-only-repair sync-one-section-behind sync-from-light-peer failed-pack-waits PROPERTIES TIMEOUT 15)
set_tests_properties(history-sync PROPERTIES TIMEOUT 30)
add_test(NAME contract-catalog COMMAND extrachain-contract-catalog)
set_tests_properties(contract-catalog PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-toolchain-registry toolchain_registry.cpp)
add_test(NAME toolchain-registry COMMAND extrachain-toolchain-registry)
set_tests_properties(toolchain-registry PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-token-migration-index token_migration_index.cpp)
add_test(NAME token-migration-index COMMAND extrachain-token-migration-index)
set_tests_properties(token-migration-index PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-legacy-token-import legacy_token_import.cpp)
add_test(NAME legacy-token-import COMMAND extrachain-legacy-token-import)
set_tests_properties(legacy-token-import PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-pack-yield pack_yield.cpp)
add_test(NAME pack-yield COMMAND extrachain-pack-yield)
set_tests_properties(pack-yield PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-pack-on-finality pack_on_finality.cpp)
add_test(NAME pack-on-finality COMMAND extrachain-pack-on-finality)
set_tests_properties(pack-on-finality PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-pack-install-history pack_install_history.cpp)
add_core_test_executable(extrachain-pack-reader-memory pack_reader_memory.cpp)
add_test(NAME pack-reader-memory COMMAND extrachain-pack-reader-memory)
set_tests_properties(pack-reader-memory PROPERTIES TIMEOUT 60)
add_test(NAME pack-install-history COMMAND extrachain-pack-install-history)
set_tests_properties(pack-install-history PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-pack-hot-copies pack_hot_copies.cpp)
add_test(NAME pack-hot-copies COMMAND extrachain-pack-hot-copies)
set_tests_properties(pack-hot-copies PROPERTIES TIMEOUT 120)
add_test(NAME transaction-results COMMAND extrachain-transaction-results)
set_tests_properties(transaction-results PROPERTIES TIMEOUT 30)
add_test(NAME audit-admission COMMAND extrachain-audit-admission)
set_tests_properties(audit-admission PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-dfs-downloads dfs_downloads.cpp)
foreach(case IN ITEMS slow-peer wrong-content only-wrong-content refused-write absent-vectors damaged-copy
        holder-elsewhere early-holder restart lost-copy wanted-link)
    add_test(NAME dfs-downloads-${case} COMMAND extrachain-dfs-downloads ${case})
    set_tests_properties(dfs-downloads-${case} PROPERTIES TIMEOUT 120)
endforeach()
add_core_test_executable(extrachain-hostile-input hostile_input.cpp)
foreach(case IN ITEMS
        account-type closed-admission conflicting-row damaged-pack encrypted-remove endless-start file-name-text foreign-invite
        known-token long-amount long-name moved-digit older-export owner-of-a-key random-ids request-encodings request-text second-wallet unasked-accounts
        unknown-account)
    add_test(NAME hostile-${case} COMMAND extrachain-hostile-input ${case})
    set_tests_properties(hostile-${case} PROPERTIES TIMEOUT 120)
endforeach()
add_core_test_executable(extrachain-vector-index-migration vector_index_migration.cpp)
add_core_test_executable(extrachain-work-budget work_budget.cpp)
add_test(NAME work-budget COMMAND extrachain-work-budget)
add_core_test_executable(extrachain-broadcast-budget broadcast_budget.cpp)
add_test(NAME broadcast-budget COMMAND extrachain-broadcast-budget)
add_core_test_executable(extrachain-vector-ingress vector_ingress.cpp)
add_test(NAME vector-ingress COMMAND extrachain-vector-ingress)
set_tests_properties(vector-ingress PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-vector-descriptor vector_descriptor.cpp)
add_test(NAME vector-descriptor COMMAND extrachain-vector-descriptor)
set_tests_properties(vector-descriptor PROPERTIES TIMEOUT 20)
add_core_test_executable(extrachain-messagepack-budget messagepack_budget.cpp)
add_test(NAME messagepack-budget COMMAND extrachain-messagepack-budget)
add_core_test_executable(extrachain-vector-snapshot vector_snapshot.cpp)
add_core_test_executable(extrachain-vector-sync-limits vector_sync_limits.cpp)
add_test(NAME vector-sync-limits COMMAND extrachain-vector-sync-limits)
set_tests_properties(vector-sync-limits PROPERTIES TIMEOUT 30)
add_test(NAME vector-snapshot COMMAND extrachain-vector-snapshot)
set_tests_properties(vector-snapshot PROPERTIES TIMEOUT 30)
add_test(NAME vector-index-migration COMMAND extrachain-vector-index-migration)
set_tests_properties(vector-index-migration PROPERTIES TIMEOUT 15)
add_core_test_executable(extrachain-vector-index vector_index.cpp)
add_test(NAME vector-index COMMAND extrachain-vector-index)
set_tests_properties(vector-index PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-websocket-queue websocket_queue.cpp)
add_test(NAME websocket-queue COMMAND extrachain-websocket-queue)
set_tests_properties(websocket-queue PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-first-connection first_connection.cpp)
add_test(NAME first-connection COMMAND extrachain-first-connection)
set_tests_properties(first-connection PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-dfs-vector-authors dfs_vector_authors.cpp)
add_test(NAME dfs-vector-authors COMMAND extrachain-dfs-vector-authors)
set_tests_properties(dfs-vector-authors PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-dfs-state-questions dfs_state_questions.cpp)
add_test(NAME dfs-state-questions COMMAND extrachain-dfs-state-questions)
set_tests_properties(dfs-state-questions PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-dfs-export-file dfs_export_file.cpp)
add_test(NAME dfs-export-file COMMAND extrachain-dfs-export-file)
set_tests_properties(dfs-export-file PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-light-changes light_changes.cpp)
add_test(NAME light-changes COMMAND extrachain-light-changes)
set_tests_properties(light-changes PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-state-root-cache state_root_cache.cpp)
add_test(NAME state-root-cache COMMAND extrachain-state-root-cache)
set_tests_properties(state-root-cache PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-base-state base_state_test.cpp)
add_test(NAME base-state COMMAND extrachain-base-state)
set_tests_properties(base-state PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-transfer-feed transfer_feed.cpp)
add_test(NAME transfer-feed COMMAND extrachain-transfer-feed)
set_tests_properties(transfer-feed PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-light-balance-lag light_balance_lag.cpp)
add_test(NAME light-balance-lag COMMAND extrachain-light-balance-lag)
set_tests_properties(light-balance-lag PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-packet-compression packet_compression.cpp)
add_test(NAME packet-compression COMMAND extrachain-packet-compression)
set_tests_properties(packet-compression PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-peer-identity peer_identity.cpp)
add_test(NAME peer-identity COMMAND extrachain-peer-identity)
set_tests_properties(peer-identity PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-handshake-limits handshake_limits.cpp)
add_test(NAME handshake-limits COMMAND extrachain-handshake-limits)
set_tests_properties(handshake-limits PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-address-book address_book.cpp)
add_test(NAME address-book COMMAND extrachain-address-book)
set_tests_properties(address-book PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-seed-profile-tests seed_profile.cpp)
add_test(NAME seed-profile COMMAND extrachain-seed-profile-tests)
set_tests_properties(seed-profile PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-file-cipher-tests file_cipher.cpp)
add_test(NAME file-cipher COMMAND extrachain-file-cipher-tests)
set_tests_properties(file-cipher PROPERTIES TIMEOUT 120)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set_tests_properties(seed-profile PROPERTIES TIMEOUT 120)
endif()
add_core_test_executable(extrachain-thoth-token-tests thoth_tokens.cpp)
add_test(NAME thoth-tokens COMMAND extrachain-thoth-token-tests)
set_tests_properties(thoth-tokens PROPERTIES TIMEOUT 30)
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_core_test_executable(extrachain-migration-response-bounds migration_response_bounds.cpp)
    add_test(NAME migration-response-bounds COMMAND extrachain-migration-response-bounds)
    set_tests_properties(migration-response-bounds PROPERTIES TIMEOUT 30)
endif()
add_core_test_executable(extrachain-dag-audit dag_audit.cpp)
add_core_test_executable(extrachain-state-checkpoint state_checkpoint.cpp)
add_test(NAME state-checkpoint COMMAND extrachain-state-checkpoint)
set_tests_properties(state-checkpoint PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-thin-history thin_history_tool.cpp)
# The first ten epochs of the test network of December 2026
add_test(NAME thin-history COMMAND extrachain-thin-history test ${CMAKE_CURRENT_SOURCE_DIR}/data/thin-history)
set_tests_properties(thin-history PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
add_core_test_executable(extrachain-chain-compare chain_compare.cpp)
add_core_test_executable(extrachain-amount-rt amount_roundtrip.cpp)
add_core_test_executable(extrachain-native-balance native_balance.cpp)
add_core_test_executable(extrachain-token-registry token_registry.cpp)
add_core_test_executable(extrachain-dag-recovery dag_recovery.cpp)
add_core_test_executable(extrachain-runtime-tests runtime/runtime_test.cpp)
add_core_test_executable(extrachain-consensus-tests consensus_test.cpp)
add_core_test_executable(extrachain-consensus-protocol-tests consensus_protocol_test.cpp)
add_core_test_executable(extrachain-consensus-network-tests consensus_network_test.cpp light_balance_snapshot_runtime.cpp)
add_core_test_executable(extrachain-shadow-epoch-tests shadow_epoch_test.cpp)
target_compile_definitions(extrachain-shadow-epoch-tests PRIVATE
    EXTRACHAIN_TEST_START_DOCUMENT="${CMAKE_CURRENT_SOURCE_DIR}/../resources/consensus/test-network/start.msgpack")
add_core_test_executable(extrachain-shadow-bootstrap-tests shadow_bootstrap_test.cpp)
add_core_test_executable(extrachain-shadow-bundle shadow_bundle.cpp)
add_core_test_executable(extrachain-consensus-benchmark consensus_benchmark.cpp)
add_core_test_executable(extrachain-light-client-cost light_client_cost.cpp)
add_core_test_executable(extrachain-envelope-tests envelope_test.cpp)
add_core_test_executable(extrachain-signature-tests signature_test.cpp)
add_core_test_executable(extrachain-crypto-tests encryption_test.cpp)
add_core_test_executable(extrachain-msgpack-budget-tests msgpack_budget.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_definitions(extrachain-msgpack-budget-tests PRIVATE EXTRACHAIN_TEST_TRACK_MALLOC=1)
    target_link_options(extrachain-msgpack-budget-tests PRIVATE "LINKER:--wrap=malloc")
endif()
add_test(NAME msgpack-budget COMMAND extrachain-msgpack-budget-tests)
set_tests_properties(msgpack-budget PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-catalog-metadata catalog_metadata.cpp)
add_test(NAME catalog-metadata COMMAND extrachain-catalog-metadata)
set_tests_properties(catalog-metadata PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-chat-authorization chat_authorization.cpp)
add_test(NAME chat-authorization COMMAND extrachain-chat-authorization)
set_tests_properties(chat-authorization PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-dfs-vector-tests dfs_vector_test.cpp)
add_core_test_executable(extrachain-catalog-root catalog_root.cpp)
add_test(NAME catalog-root COMMAND extrachain-catalog-root)
set_tests_properties(catalog-root PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-dfs-peer-window dfs_peer_window.cpp)
add_test(NAME dfs-peer-window COMMAND extrachain-dfs-peer-window)
set_tests_properties(dfs-peer-window PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-catalog-held-vectors catalog_held_vectors.cpp)
add_test(NAME catalog-held-vectors COMMAND extrachain-catalog-held-vectors)
set_tests_properties(catalog-held-vectors PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-dfs-sync-tests dfs_sync_test.cpp)
add_core_test_executable(extrachain-dfs-vector-bench dfs_vector_bench.cpp)

if(EXTRACHAIN_BUILD_QT_COMPAT_TESTS)
    add_executable(extrachain-qt-compat-tests qt_compat_test.cpp)
    target_link_libraries(extrachain-qt-compat-tests PRIVATE extrachain-qt-compat extrachain)
    set_property(TARGET extrachain-qt-compat-tests PROPERTY POSITION_INDEPENDENT_CODE ON)
endif()

add_core_test_executable(extrachain-relay-tests relay_test.cpp)
add_core_test_executable(extrachain-contract-storage-tests contract_storage.cpp)
add_core_test_executable(extrachain-contract-depth-replay-tests contract_depth_replay.cpp)
add_core_test_executable(extrachain-dfs-recovery-tests dfs_recovery.cpp)
add_core_test_executable(extrachain-dfs-source-tests dfs_source_recovery.cpp)
add_core_test_executable(extrachain-dfs-vector-replication dfs_vector_replication.cpp)
add_test(NAME dfs-complete-file-recovery COMMAND extrachain-dfs-source-tests metadata)
add_test(NAME dfs-catalog-restart COMMAND extrachain-dfs-source-tests restart)
add_test(NAME dfs-source-backoff COMMAND extrachain-dfs-source-tests backoff)
add_test(NAME dfs-fragment-batch COMMAND extrachain-dfs-source-tests batch)
set_tests_properties(dfs-fragment-batch PROPERTIES TIMEOUT 30)
add_test(NAME dfs-completion-notice COMMAND extrachain-dfs-source-tests completion)
add_test(NAME dfs-completion-before-catalog COMMAND extrachain-dfs-source-tests notice-before-catalog)
set_tests_properties(dfs-completion-notice dfs-completion-before-catalog PROPERTIES TIMEOUT 30)
add_test(NAME dfs-cooldown-reprobe COMMAND extrachain-dfs-source-tests reprobe)
add_test(NAME dfs-hopeless-backoff COMMAND extrachain-dfs-source-tests hopeless)
add_test(NAME dfs-background-wait COMMAND extrachain-dfs-source-tests background)
add_test(NAME dfs-legacy-vector COMMAND extrachain-dfs-source-tests legacy)
add_test(NAME dfs-restart-wait COMMAND extrachain-dfs-source-tests restart-wait)
set_tests_properties(dfs-hopeless-backoff PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-network-priority network_priority.cpp)
add_test(NAME network-priority COMMAND extrachain-network-priority)
set_tests_properties(network-priority PROPERTIES TIMEOUT 30)
add_test(NAME dfs-vector-converge COMMAND extrachain-dfs-vector-replication converge)
add_test(NAME dfs-vector-delta COMMAND extrachain-dfs-vector-replication delta)
add_test(NAME dfs-vector-failover COMMAND extrachain-dfs-vector-replication failover)
set_tests_properties(dfs-vector-failover PROPERTIES TIMEOUT 30)
set_tests_properties(dfs-vector-delta PROPERTIES TIMEOUT 180)
add_test(NAME dfs-vector-proof-rejection COMMAND extrachain-dfs-vector-replication tamper)
add_test(NAME dfs-vector-metadata-rejection COMMAND extrachain-dfs-vector-replication metadata)
set_tests_properties(dfs-vector-metadata-rejection PROPERTIES TIMEOUT 30)
add_test(NAME dfs-vector-rows-rejection COMMAND extrachain-dfs-vector-replication rows)
set_tests_properties(dfs-vector-rows-rejection PROPERTIES TIMEOUT 30)
add_test(NAME dfs-vector-absent COMMAND extrachain-dfs-vector-replication absent)
set_tests_properties(dfs-vector-absent PROPERTIES TIMEOUT 30)
add_test(NAME dfs-vector-lacking COMMAND extrachain-dfs-vector-replication lacking)
set_tests_properties(dfs-vector-lacking PROPERTIES TIMEOUT 40)
set_tests_properties(dfs-vector-proof-rejection PROPERTIES TIMEOUT 30)
add_test(NAME dfs-vector-staged COMMAND extrachain-dfs-vector-replication staged)
add_test(NAME dfs-vector-bounded COMMAND extrachain-dfs-vector-replication bounded)
add_test(NAME dfs-vector-stale COMMAND extrachain-dfs-vector-replication stale)
set_tests_properties(dfs-vector-stale PROPERTIES TIMEOUT 60)
set_tests_properties(dfs-complete-file-recovery dfs-catalog-restart dfs-source-backoff dfs-cooldown-reprobe
                     PROPERTIES TIMEOUT 30)
add_test(NAME dfs-recovery COMMAND extrachain-dfs-recovery-tests)
add_test(NAME contract-storage COMMAND extrachain-contract-storage-tests)
add_test(NAME contract-depth-replay COMMAND extrachain-contract-depth-replay-tests
         ${CMAKE_CURRENT_LIST_DIR}/contracts/depth-fixture.wasm)
set_tests_properties(contract-depth-replay PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "ASAN_OPTIONS=detect_leaks=$<IF:$<PLATFORM_ID:Darwin>,0,1>:halt_on_error=1:detect_stack_use_after_return=0"
)
add_test(NAME relay COMMAND extrachain-relay-tests)
if(EXTRACHAIN_BUILD_CBINDINGS)
    add_test(NAME cbindings-lifecycle COMMAND ${Python3_EXECUTABLE}
             ${CMAKE_CURRENT_LIST_DIR}/cbindings_lifecycle.py $<TARGET_FILE:extrachainc>)
    add_test(NAME cbindings-dfs-json COMMAND ${Python3_EXECUTABLE}
             ${CMAKE_CURRENT_LIST_DIR}/cbindings_dfs_json.py $<TARGET_FILE:extrachainc>)
    set_tests_properties(cbindings-dfs-json PROPERTIES TIMEOUT 30)
    add_test(NAME cbindings-profile-backup COMMAND ${Python3_EXECUTABLE}
             ${CMAKE_CURRENT_LIST_DIR}/cbindings_profile_backup.py $<TARGET_FILE:extrachainc>)
    set_tests_properties(cbindings-profile-backup PROPERTIES TIMEOUT 30)
endif()
if(EXTRACHAIN_BUILD_LEGACY_TESTS)
    add_test(NAME legacy-monolith COMMAND extrachain-tests)
endif()
add_test(NAME core-unit COMMAND extrachain-ci-unit)
add_test(NAME amount-roundtrip COMMAND extrachain-amount-rt)
add_test(NAME sync-roundtrip COMMAND extrachain-sync-tests)
add_test(NAME native-balance COMMAND extrachain-native-balance)
add_test(NAME token-registry COMMAND extrachain-token-registry)
add_test(NAME dag-recovery COMMAND extrachain-dag-recovery)
add_test(NAME envelope COMMAND extrachain-envelope-tests)
add_test(NAME signature COMMAND extrachain-signature-tests)
set_tests_properties(signature PROPERTIES TIMEOUT 30)
add_test(NAME crypto COMMAND extrachain-crypto-tests)
add_test(NAME dfs-vector COMMAND extrachain-dfs-vector-tests)
add_test(NAME dfs-sync COMMAND extrachain-dfs-sync-tests)
add_test(NAME runtime COMMAND extrachain-runtime-tests)
add_test(NAME consensus COMMAND extrachain-consensus-tests)
add_test(NAME consensus-protocol COMMAND extrachain-consensus-protocol-tests)
add_test(NAME consensus-network COMMAND extrachain-consensus-network-tests)
add_test(NAME shadow-epoch COMMAND extrachain-shadow-epoch-tests)
add_test(NAME shadow-bootstrap COMMAND extrachain-shadow-bootstrap-tests)
if(EXTRACHAIN_BUILD_QT_COMPAT_TESTS)
    add_test(NAME qt-compat COMMAND extrachain-qt-compat-tests)
endif()
set(EXTRACHAIN_TEST_NAMES contract-depth-replay relay core-unit amount-roundtrip sync-roundtrip native-balance token-registry dag-recovery runtime consensus consensus-protocol consensus-network shadow-epoch)
if(EXTRACHAIN_BUILD_LEGACY_TESTS)
    list(APPEND EXTRACHAIN_TEST_NAMES legacy-monolith)
endif()
if(EXTRACHAIN_BUILD_QT_COMPAT_TESTS)
    list(APPEND EXTRACHAIN_TEST_NAMES qt-compat)
endif()
set_tests_properties(${EXTRACHAIN_TEST_NAMES} PROPERTIES
    ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:unofficial::sqlite3::sqlite3>"
    TIMEOUT 120
)
if(EXTRACHAIN_BUILD_QT_COMPAT_TESTS)
    set_tests_properties(qt-compat PROPERTIES
        ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>;PATH=path_list_prepend:$<TARGET_FILE_DIR:unofficial::sqlite3::sqlite3>"
    )
endif()

set(EXTRACHAIN_HEADER_CHECKS
    chain/actor.h
    chain/dag.h
    chain/dag_recovery.h
    chain/pack.h
    chain/pack_registry.h
    chain/transaction_status.h
    chat/chat_manager.h
    contracts/contract_manager.h
    contracts/wasm_runtime.h
    consensus/consensus_engine.h
    consensus/voting_guard.h
    consensus/relay_transport.h
    consensus/relay_fetches.h
    consensus/consensus_protocol.h
    consensus/intent_store.h
    consensus/light_client.h
    consensus/consensus_service.h
    consensus/consensus_types.h
    consensus/peer_authenticator.h
    consensus/safety_store.h
    consensus/epoch_history.h
    consensus/shadow_consensus.h
    consensus/validator_set.h
    consensus/voting_evidence.h
    consensus/voting_rules.h
    core/extrachain_node.h
    dfs/dfs_service.h
    network/message_body.h
    network/responder.h
    network/network_runtime.h
    network/peer_context.h
    runtime/event.h
    utils/exc_logs.h
    utils/exc_utils_base64.h
    utils/hash.h
    utils/serialization.h
    utils/version.h
)
list(APPEND EXTRACHAIN_HEADER_CHECKS
    chain/dag_cache.h
    contracts/dfs_contract_storage.h
    dfs/dfs_utils.h
    dfs/load_manager.h
    encryption/box_session.h
    network/isocket_service.h
    network/network_service.h
    network/peer_meta.h
    runtime/runtime.h
    utils/bignumber.h
    utils/bignumber_float.h
    utils/exc_magic.h
)
set(EXTRACHAIN_HEADER_CHECK_TARGETS)
foreach(header IN LISTS EXTRACHAIN_HEADER_CHECKS)
    string(REPLACE "/" "_" check_name "${header}")
    string(REPLACE "." "_" check_name "${check_name}")
    set(check_source "${CMAKE_CURRENT_BINARY_DIR}/header-check-${check_name}.cpp")
    file(GENERATE OUTPUT "${check_source}" CONTENT "#include \"${header}\"\n")
    add_library("header-check-${check_name}" OBJECT EXCLUDE_FROM_ALL "${check_source}")
    target_link_libraries("header-check-${check_name}" PRIVATE extrachain)
    list(APPEND EXTRACHAIN_HEADER_CHECK_TARGETS "header-check-${check_name}")
endforeach()

if(EXTRACHAIN_BUILD_QT_COMPAT_TESTS)
    set(EXTRACHAIN_QT_HEADER_CHECKS
        dfs/dfs_controller.h
        managers/extrachain_node.h
        network/network_manager.h
    )
    foreach(header IN LISTS EXTRACHAIN_QT_HEADER_CHECKS)
        string(REPLACE "/" "_" check_name "${header}")
        string(REPLACE "." "_" check_name "${check_name}")
        set(check_source "${CMAKE_CURRENT_BINARY_DIR}/header-check-${check_name}.cpp")
        file(GENERATE OUTPUT "${check_source}" CONTENT "#include \"${header}\"\n")
        add_library("header-check-${check_name}" OBJECT EXCLUDE_FROM_ALL "${check_source}")
        target_link_libraries("header-check-${check_name}" PRIVATE extrachain-qt-compat)
        list(APPEND EXTRACHAIN_HEADER_CHECK_TARGETS "header-check-${check_name}")
    endforeach()
endif()
add_custom_target(extrachain-header-checks DEPENDS ${EXTRACHAIN_HEADER_CHECK_TARGETS})

file(GLOB_RECURSE EXTRACHAIN_NO_QT_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/*.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/*.h"
)
list(REMOVE_ITEM EXTRACHAIN_NO_QT_TEST_SOURCES "${CMAKE_CURRENT_LIST_DIR}/qt_compat_test.cpp")
string(REPLACE ";" "\n" EXTRACHAIN_NO_QT_TEST_MANIFEST "${EXTRACHAIN_NO_QT_TEST_SOURCES}")
set(EXTRACHAIN_NO_QT_TEST_MANIFEST_FILE "${CMAKE_CURRENT_BINARY_DIR}/extrachain-no-qt-tests.txt")
file(GENERATE OUTPUT "${EXTRACHAIN_NO_QT_TEST_MANIFEST_FILE}" CONTENT "${EXTRACHAIN_NO_QT_TEST_MANIFEST}\n")
add_custom_target(extrachain-tests-qt-boundary-check ALL
    COMMAND ${CMAKE_COMMAND}
        -DCORE_SOURCE_ROOT=${CMAKE_CURRENT_LIST_DIR}/..
        -DCORE_SOURCE_MANIFEST=${EXTRACHAIN_NO_QT_TEST_MANIFEST_FILE}
        -P ${CMAKE_CURRENT_LIST_DIR}/../cmake/CheckCoreQtBoundary.cmake
    VERBATIM
)

add_core_test_executable(extrachain-catalog-ingress catalog_ingress.cpp)
add_test(NAME catalog-ingress COMMAND extrachain-catalog-ingress)
set_tests_properties(catalog-ingress PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-catalog-pages catalog_pages.cpp)
add_test(NAME catalog-pages COMMAND extrachain-catalog-pages)
set_tests_properties(catalog-pages PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-legacy-catalog legacy_catalog.cpp)
add_test(NAME legacy-catalog COMMAND extrachain-legacy-catalog)
set_tests_properties(legacy-catalog PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-legacy-vector-client legacy_vector_client.cpp)
add_test(NAME legacy-vector-client COMMAND extrachain-legacy-vector-client)
set_tests_properties(legacy-vector-client PROPERTIES TIMEOUT 60)

add_core_test_executable(extrachain-catalog-protocol catalog_protocol.cpp)
add_test(NAME catalog-protocol COMMAND extrachain-catalog-protocol)
set_tests_properties(catalog-protocol PROPERTIES TIMEOUT 60)

add_core_test_executable(extrachain-vector-signatures vector_signatures.cpp)
add_test(NAME vector-signatures COMMAND extrachain-vector-signatures)
set_tests_properties(vector-signatures PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-vector-policy vector_policy.cpp)
add_test(NAME vector-policy COMMAND extrachain-vector-policy)
set_tests_properties(vector-policy PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-historical-collection historical_collection.cpp)
add_test(NAME historical-collection COMMAND extrachain-historical-collection)
set_tests_properties(historical-collection PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-historical-protocol historical_protocol.cpp)
add_test(NAME historical-protocol COMMAND extrachain-historical-protocol)
set_tests_properties(historical-protocol PROPERTIES TIMEOUT 60)

add_test(NAME shadow-history-audit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shadow_history_audit.py)

add_core_test_executable(extrachain-merkle-stream merkle_stream.cpp)
add_test(NAME merkle-stream COMMAND extrachain-merkle-stream)
set_tests_properties(merkle-stream PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-storage-proof storage_proof.cpp)
add_test(NAME storage-proof COMMAND extrachain-storage-proof)
set_tests_properties(storage-proof PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-blake3-tree blake3_tree.cpp)
add_test(NAME blake3-tree COMMAND extrachain-blake3-tree)
set_tests_properties(blake3-tree PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-storage-index storage_index.cpp)
add_test(NAME storage-index COMMAND extrachain-storage-index)
set_tests_properties(storage-index PROPERTIES TIMEOUT 30)

add_test(NAME funded-sync COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/funded_sync.py
    $<TARGET_FILE:extrachain-gen-sections> $<TARGET_FILE:extrachain-node-run>
    $<IF:$<CONFIG:Debug>,120,90>)
set_tests_properties(funded-sync PROPERTIES TIMEOUT 360 RUN_SERIAL TRUE)

add_core_test_executable(extrachain-mining-restart mining_restart.cpp)
add_test(NAME mining-restart COMMAND extrachain-mining-restart)
set_tests_properties(mining-restart PROPERTIES TIMEOUT 60)

add_core_test_executable(extrachain-actor-buckets actor_buckets.cpp)
add_test(NAME actor-buckets COMMAND extrachain-actor-buckets)
add_core_test_executable(extrachain-actor-sync actor_sync.cpp)
add_test(NAME actor-sync COMMAND extrachain-actor-sync)
set_tests_properties(actor-sync PROPERTIES TIMEOUT 60)

add_test(NAME gateway-entry COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gateway_entry.py
    $<TARGET_FILE:extrachain-gen-sections> $<TARGET_FILE:extrachain-node-run>)
set_tests_properties(gateway-entry PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE)

# The stand script needs the date and the shell of Linux
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME shadow-epochs-live COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shadow_epochs_live.py
        $<TARGET_FILE_DIR:extrachain-node-run>)
    set_tests_properties(shadow-epochs-live PROPERTIES TIMEOUT 700 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
endif ()

add_core_test_executable(extrachain-mining-epoch mining_epoch.cpp)
add_core_test_executable(extrachain-mining-format mining_format.cpp)
add_test(NAME mining-format COMMAND extrachain-mining-format)
set_tests_properties(mining-format PROPERTIES TIMEOUT 30)
add_test(NAME mining-epoch COMMAND extrachain-mining-epoch)
set_tests_properties(mining-epoch PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-consensus-state-replay consensus_state_replay.cpp)
add_test(NAME consensus-state-replay COMMAND extrachain-consensus-state-replay)
set_tests_properties(consensus-state-replay PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-consensus-pacemaker consensus_pacemaker.cpp)
add_test(NAME consensus-pacemaker COMMAND extrachain-consensus-pacemaker)
set_tests_properties(consensus-pacemaker PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-nonce-fork consensus_nonce_fork.cpp)
add_test(NAME consensus-nonce-fork COMMAND extrachain-consensus-nonce-fork)
set_tests_properties(consensus-nonce-fork PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-displaced-transfer consensus_displaced_transfer.cpp)
add_test(NAME consensus-displaced-transfer COMMAND extrachain-consensus-displaced-transfer)
set_tests_properties(consensus-displaced-transfer PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-fork consensus_fork.cpp)
add_test(NAME consensus-fork COMMAND extrachain-consensus-fork)
set_tests_properties(consensus-fork PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-consensus-certified-sync consensus_certified_sync.cpp)
add_test(NAME consensus-certified-sync COMMAND extrachain-consensus-certified-sync)
set_tests_properties(consensus-certified-sync PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-late-finality consensus_late_finality.cpp)
add_test(NAME consensus-late-finality COMMAND extrachain-consensus-late-finality)
set_tests_properties(consensus-late-finality PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-own-proposal-time consensus_own_proposal_time.cpp)
add_test(NAME consensus-own-proposal-time COMMAND extrachain-consensus-own-proposal-time)
set_tests_properties(consensus-own-proposal-time PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-vote-window consensus_vote_window.cpp)
add_test(NAME consensus-vote-window COMMAND extrachain-consensus-vote-window)
set_tests_properties(consensus-vote-window PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-consensus-proposal-limit consensus_proposal_limit.cpp)
add_test(NAME consensus-proposal-limit COMMAND extrachain-consensus-proposal-limit)
set_tests_properties(consensus-proposal-limit PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-stale-timer consensus_stale_timer.cpp)
add_test(NAME consensus-stale-timer COMMAND extrachain-consensus-stale-timer)
set_tests_properties(consensus-stale-timer PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-late-batch consensus_late_batch.cpp)
add_test(NAME consensus-late-batch COMMAND extrachain-consensus-late-batch)
set_tests_properties(consensus-late-batch PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-mining-request-wait consensus_mining_request_wait.cpp)
add_test(NAME consensus-mining-request-wait COMMAND extrachain-consensus-mining-request-wait)
set_tests_properties(consensus-mining-request-wait PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-consensus-first-block consensus_first_block.cpp)
add_core_test_executable(extrachain-consensus-foreign-files consensus_foreign_files.cpp)
add_test(NAME consensus-foreign-files COMMAND extrachain-consensus-foreign-files)
set_tests_properties(consensus-foreign-files PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-epoch-compaction consensus_epoch_compaction.cpp)
add_test(NAME consensus-epoch-compaction COMMAND extrachain-consensus-epoch-compaction)
set_tests_properties(consensus-epoch-compaction PROPERTIES TIMEOUT 60)
add_test(NAME consensus-first-block COMMAND extrachain-consensus-first-block)
set_tests_properties(consensus-first-block PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-simulation consensus_simulation.cpp)
add_test(NAME consensus-simulation COMMAND extrachain-consensus-simulation)
set_tests_properties(consensus-simulation PROPERTIES TIMEOUT 300)
add_core_test_executable(extrachain-contract-queue contract_queue.cpp)
add_test(NAME contract-queue COMMAND extrachain-contract-queue)
set_tests_properties(contract-queue PROPERTIES TIMEOUT 120)
add_core_test_executable(extrachain-uint128 uint128.cpp)
add_test(NAME uint128 COMMAND extrachain-uint128)
set_tests_properties(uint128 PROPERTIES TIMEOUT 30)
add_core_test_executable(extrachain-network-redial network_redial.cpp)
add_test(NAME network-redial COMMAND extrachain-network-redial)
set_tests_properties(network-redial PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-epoch-history epoch_history.cpp)
add_test(NAME epoch-history COMMAND extrachain-epoch-history)
set_tests_properties(epoch-history PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-relay-fetches relay_fetches.cpp)
add_test(NAME relay-fetches COMMAND extrachain-relay-fetches)
set_tests_properties(relay-fetches PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-relay-offers consensus_relay_offers.cpp)
add_test(NAME relay-offers COMMAND extrachain-relay-offers)
set_tests_properties(relay-offers PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-intent-offers consensus_intent_offers.cpp)
add_test(NAME intent-offers COMMAND extrachain-intent-offers)
set_tests_properties(intent-offers PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-batch-body consensus_batch_body.cpp)
add_test(NAME consensus-batch-body COMMAND extrachain-consensus-batch-body)
set_tests_properties(consensus-batch-body PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-shadow-late-activation shadow_late_activation.cpp)
add_test(NAME shadow-late-activation COMMAND extrachain-shadow-late-activation)
set_tests_properties(shadow-late-activation PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-consensus-block-time consensus_block_time.cpp)
add_test(NAME consensus-block-time COMMAND extrachain-consensus-block-time)
set_tests_properties(consensus-block-time PROPERTIES TIMEOUT 60)

add_core_test_executable(extrachain-mining-witness mining_witness.cpp)
add_core_test_executable(extrachain-mining-policy mining_policy.cpp)
add_core_test_executable(extrachain-consensus-vrf consensus_vrf.cpp)
add_core_test_executable(extrachain-consensus-sortition consensus_sortition.cpp)
add_core_test_executable(extrachain-consensus-quorum consensus_quorum.cpp)
add_core_test_executable(extrachain-storage-checks storage_checks.cpp)
add_core_test_executable(extrachain-mining-request mining_request.cpp)
add_test(NAME mining-request COMMAND extrachain-mining-request)
set_tests_properties(mining-request PROPERTIES TIMEOUT 30)
add_test(NAME mining-policy COMMAND extrachain-mining-policy)
add_test(NAME consensus-vrf COMMAND extrachain-consensus-vrf)
set_tests_properties(consensus-vrf PROPERTIES TIMEOUT 30)
add_test(NAME consensus-sortition COMMAND extrachain-consensus-sortition)
set_tests_properties(consensus-sortition PROPERTIES TIMEOUT 120)
add_test(NAME consensus-quorum COMMAND extrachain-consensus-quorum)
set_tests_properties(consensus-quorum PROPERTIES TIMEOUT 60)
add_test(NAME storage-checks COMMAND extrachain-storage-checks)
set_tests_properties(storage-checks PROPERTIES TIMEOUT 120)
if(EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION)
    add_core_test_executable(extrachain-reserve-rotation reserve_rotation.cpp)
    add_test(NAME reserve-rotation COMMAND extrachain-reserve-rotation)
endif()
if(EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION)
    add_core_test_executable(extrachain-experimental-start experimental_start.cpp)
    add_test(NAME experimental-start COMMAND extrachain-experimental-start "${EXTRACHAIN_EXPERIMENTAL_START_DOCUMENT}")
    set_tests_properties(experimental-start PROPERTIES SKIP_RETURN_CODE 77)
    add_core_test_executable(extrachain-voting-guard voting_guard.cpp)
    add_test(NAME voting-guard COMMAND extrachain-voting-guard)
    set_tests_properties(voting-guard PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_core_test_executable(extrachain-safe-epoch-rotation safe_epoch_rotation.cpp)
    add_test(NAME safe-epoch-rotation COMMAND extrachain-safe-epoch-rotation)
endif()
if(NOT "${EXTRACHAIN_START_DOCUMENT_HASH}" STREQUAL "")
    add_core_test_executable(extrachain-pinned-start pinned_start.cpp)
    add_test(NAME pinned-start COMMAND extrachain-pinned-start)
    set_tests_properties(pinned-start PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()
if(EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION)
    add_core_test_executable(extrachain-two-fault-rotation two_fault_rotation.cpp)
    add_test(NAME two-fault-rotation COMMAND extrachain-two-fault-rotation)
    set_tests_properties(two-fault-rotation PROPERTIES TIMEOUT 120)
endif()
add_core_test_executable(extrachain-rules-versions rules_versions.cpp)
add_test(NAME rules-versions COMMAND extrachain-rules-versions)
set_tests_properties(rules-versions PROPERTIES TIMEOUT 60)
add_core_test_executable(extrachain-long-horizon long_horizon.cpp)
# The stake, activity and storage rules over 30 days of block time; EXC_LONG_HORIZON_YEARS=10 for a nightly run
add_test(NAME long-horizon COMMAND extrachain-long-horizon)
set_tests_properties(long-horizon PROPERTIES TIMEOUT 600)
add_core_test_executable(extrachain-stake-entry stake_entry.cpp)
add_test(NAME stake-entry COMMAND extrachain-stake-entry)
add_core_test_executable(extrachain-stake-without-packing stake_without_packing.cpp)
add_test(NAME stake-without-packing COMMAND extrachain-stake-without-packing)
set_tests_properties(stake-without-packing PROPERTIES TIMEOUT 60)
set_tests_properties(mining-policy PROPERTIES TIMEOUT 30)
add_test(NAME mining-witness COMMAND extrachain-mining-witness)
set_tests_properties(mining-witness PROPERTIES TIMEOUT 30)

add_core_test_executable(extrachain-consensus-mining-runtime consensus_mining_runtime.cpp)
add_test(NAME consensus-mining-runtime COMMAND extrachain-consensus-mining-runtime)
set_tests_properties(consensus-mining-runtime PROPERTIES TIMEOUT 60)
