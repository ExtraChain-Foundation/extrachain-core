cmake_minimum_required(VERSION 3.19)

if(CMAKE_CURRENT_LIST_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(
    extrachain
    LANGUAGES C CXX
    DESCRIPTION "ExtraChain Core")
endif()

set(CMAKE_INCLUDE_CURRENT_DIR ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(EXTRACHAIN_STATIC_BUILD "Build ExtraChain Core as a static library" OFF)
option(EXTRACHAIN_BUILD_TOOLS "Build ExtraChain operator tools" OFF)

if(EXTRACHAIN_STATIC_BUILD)
  message("Build static ExtraChain")
endif()

# c++ settings
message(
  "Compiler: ${CMAKE_CXX_COMPILER_ID} | front: ${CMAKE_CXX_COMPILER_FRONTEND_VARIANT} | "
  "build: ${CMAKE_BUILD_TYPE}")

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL
                                           "Clang")
  set(CMAKE_CXX_FLAGS
      "${CMAKE_CXX_FLAGS} -Wpedantic -Werror=return-type -Werror=implicit-fallthrough"
  )
  if(UNIX)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fPIC")
  endif(UNIX)
endif()
if(MSVC)
  add_compile_definitions(NOMINMAX)
  # add_compile_options(/W4/analyze)
endif()

set(EXTRACHAIN_CORE_INCLUDES
    ${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_LIST_DIR}/headers
    ${CMAKE_CURRENT_BINARY_DIR}/generated)
option(EXTRACHAIN_BUILD_QT_COMPAT "Build the Qt compatibility layer" OFF)
option(EXTRACHAIN_BUILD_LEGACY_QT_NODE
       "Deprecated alias for EXTRACHAIN_BUILD_QT_COMPAT" OFF)
if(EXTRACHAIN_BUILD_LEGACY_QT_NODE)
  set(EXTRACHAIN_BUILD_QT_COMPAT ON)
endif()

if(EXTRACHAIN_BUILD_QT_COMPAT)
  find_package(
    Qt6
    COMPONENTS Core Network
    REQUIRED)
endif()

find_package(unofficial-sodium CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(Boost CONFIG REQUIRED COMPONENTS system thread json icl)
find_package(fmt CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(unofficial-hash-library CONFIG REQUIRED)
find_package(msgpack-cxx CONFIG REQUIRED)
find_package(blake3 CONFIG REQUIRED)
find_package(simdutf CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(ZLIB REQUIRED)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/ExtraChainEmbeddedContracts.cmake)
extrachain_generate_embedded_contracts(
  ${CMAKE_CURRENT_BINARY_DIR}/generated
  ${CMAKE_CURRENT_LIST_DIR}/contracts/standard)
include(${CMAKE_CURRENT_LIST_DIR}/cmake/ExtraChainConsensusDocuments.cmake)
extrachain_generate_start_documents(
  ${CMAKE_CURRENT_BINARY_DIR}/generated
  ${CMAKE_CURRENT_LIST_DIR}/resources/consensus)

set(EXTRACHAIN_CORE_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/extrachain_version.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/core/types.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/core/byte_array.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/core/container.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/dfs_service.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/dirs_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/load_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/peer_window.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/version_controller.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/historical_collection.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/dfs_utils.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/name_validator.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/collection_template.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/dfs_vector.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/actor.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/actor_id.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/actor_index.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/actor_filter.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/transaction.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/transaction_status.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/transaction_cache.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/transfer_feed.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/private_profile.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/dag.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/dag_cache.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/pack.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/pack_registry.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/hot_section_store.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/dag_migration.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/chain_index.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chain/control_index.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/encryption/encryption_tools.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/encryption/key_private.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/encryption/key_public.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/managers/account_controller.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/core/extrachain_node.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/managers/luminance_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/managers/data_mining_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/managers/file_data_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/managers/token_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/managers/thoth_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/managers/janus_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/extrachain_global.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/address_book.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/network_service.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/network_runtime.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/network_status.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/responder.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/traffic_meter.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/message_body.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/packet_compression.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/isocket_service.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/peer_context.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/peer_meta.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/wire_format.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/network/websocket_service.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/runtime/event.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/runtime/deadline_task.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/runtime/periodic_task.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/runtime/runtime.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/autologinhash.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/bignumber.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/bignumber_float.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/fs_path.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/file_io.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/hash.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/uint128.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/db_connector.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/db_connector_strict.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/db_schema.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/db_iterator.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/exc_utils.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/exc_utils_base64.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/serialization.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/version.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/exc_magic.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/exc_logs.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/exc_logs_filter.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/exc_logs_extra.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/exc_msgpack_describe.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/safeptr.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/compression.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/utils/legacy_compression.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chat/chat_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chat/chat.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chat/chat_folders.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chat/chat_profile.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/chat/message.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/contract_types.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/contract_codec.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/contract_state.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/contract_manager.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/contract_module.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/dfs_contract_storage.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/contract_transaction.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/standard_token.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/wasm_runtime.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/contracts/toolchain_registry.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/relay_transport.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/relay_fetches.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/consensus_engine.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/voting_guard.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/consensus_protocol.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/batch_body.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/intent_store.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/storage_packing.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/storage_checks.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/light_client.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/consensus_service.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/consensus_types.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/peer_authenticator.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/safety_store.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/epoch_history.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/shadow_consensus.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/state_checkpoint.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/validator_set.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/voting_evidence.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/voting_rules.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/vrf.h
    ${CMAKE_CURRENT_LIST_DIR}/headers/consensus/sortition.h
    ${EXTRACHAIN_EMBEDDED_CONTRACTS_HEADER}
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/dfs_service.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/dirs_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/load_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/collection_template.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/version_controller.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/historical_collection.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/dfs_utils.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/catalog_metadata.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/catalog_sync.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/name_validator.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/dfs_vector.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/vector_index.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/vector_snapshot.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/vector_sync.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/vector_descriptor.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/actor_id.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/actor_index.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/transaction.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/transaction_cache.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/transfer_feed.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/private_profile.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/dag.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/dag_admission.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/dag_cache.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/dag_recovery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/pack.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/pack_registry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/hot_section_store.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/dag_migration.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/chain_index.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chain/control_index.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/encryption/encryption_tools.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/encryption/file_cipher.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/encryption/box_session.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/encryption/key_private.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/encryption/key_public.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/managers/account_controller.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/managers/data_mining_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/managers/file_data_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/core/extrachain_node.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/managers/luminance_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/managers/token_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/managers/thoth_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/managers/janus_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/address_book.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/network_service.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/network_runtime.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/network_status.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/responder.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/packet_compression.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/traffic_meter.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/isocket_service.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/peer_identity.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/wire_format.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/network/websocket_service.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/autologinhash.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/bignumber.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/bignumber_float.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/blake3_tree.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/file_io.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/fs_path.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/hash.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/db_connector.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/db_schema.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/db_iterator.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/exc_utils.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/compression.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/legacy_compression.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/utils/version.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/runtime/work_budget.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/runtime/deadline_task.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/runtime/periodic_task.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/runtime/runtime.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chat/chat_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chat/chat.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chat/chat_folders.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chat/chat_profile.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/chat/message.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/wasm_runtime.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/relay_service.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/intent_offers.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/batch_body.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/relay_transport.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/relay_fetches.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/consensus_engine.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/voting_guard.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/consensus_protocol.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/storage_proof.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/storage_index.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/mining_epoch.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/mining_policy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/mining_state.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/stake_state.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/mining_settlement.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/mining_request.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/mining_transaction.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/mining_replay.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/intent_store.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/storage_packing.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/storage_checks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/consensus_service_storage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/light_client.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/balance_journal.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/balance_snapshot.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/base_state.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/thin_history.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/thin_store.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/state_start.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/consensus_service.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/light_state.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/consensus_service_mining.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/consensus_types.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/peer_authenticator.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/safety_store.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/epoch_history.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/shadow_consensus.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/validator_set.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/voting_evidence.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/voting_rules.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/vrf.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/consensus/sortition.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/wasm_policy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/contract_codec.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/contract_state.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/contract_manager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/contract_module.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/standard_token.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/dfs_contract_storage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/toolchain_registry.cpp)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/ExtraChainWamr.cmake)

# C FFI bindings(optional)
option(EXTRACHAIN_BUILD_CBINDINGS "Build C FFI bindings (libextrachainc)" OFF)
option(EXTRACHAIN_BUILD_CBINDINGS_EXAMPLE "Build C FFI example program" OFF)

if(EXTRACHAIN_STATIC_BUILD)
  message("ExtraChain Core: static build")
  add_library(extrachain-core STATIC ${EXTRACHAIN_CORE_SOURCES})
else()
  message("ExtraChain Core: library build")
  add_library(extrachain-core SHARED ${EXTRACHAIN_CORE_SOURCES})
  target_compile_definitions(
    extrachain-core
    PUBLIC EXTRACHAIN_LIBRARY_ACTIVATE
    PRIVATE EXTRACHAIN_LIBRARY)
endif()
add_library(extrachain-runtime ALIAS extrachain-core)

set(EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION "0" CACHE STRING
    "First block end section that commits rules signals to the mining root")
if(NOT EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION MATCHES "^(0|[1-9][0-9]*)$")
  message(FATAL_ERROR "EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION must be a nonnegative decimal integer")
endif()
string(LENGTH "${EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION}" rules_signals_section_length)
if(rules_signals_section_length GREATER 19 OR
   (rules_signals_section_length EQUAL 19 AND
    EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION STRGREATER "9223372036854775807"))
  message(FATAL_ERROR "EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION is outside the DAG section range")
endif()
target_compile_definitions(
  extrachain-core PRIVATE
  EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION=${EXTRACHAIN_RULES_SIGNALS_COMMITMENT_SECTION}ULL)

option(EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION "Require a safe weighted committee on fresh test networks" OFF)
if(EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION)
  target_compile_definitions(extrachain-core PUBLIC EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION)
endif()
option(EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION "Rotate a hot reserve on fresh experimental networks" OFF)
if(EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION)
  if(NOT EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION)
    message(FATAL_ERROR "Reserve rotation requires EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION")
  endif()
  target_compile_definitions(extrachain-core PUBLIC EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION)
endif()

option(EXTRACHAIN_EXPERIMENTAL_PREAPPROVED "Enable preapproved reserve quorums on fresh experimental networks" OFF)
if(EXTRACHAIN_EXPERIMENTAL_PREAPPROVED)
  if(NOT EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION OR NOT EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION)
    message(FATAL_ERROR "Preapproved reserve quorums require reserve rotation and safe rotation")
  endif()
  target_compile_definitions(extrachain-core PUBLIC EXTRACHAIN_EXPERIMENTAL_PREAPPROVED)
endif()

option(EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM "Enable flexible quorums on fresh preapproved experimental networks" OFF)
if(EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM)
  if(NOT EXTRACHAIN_EXPERIMENTAL_PREAPPROVED)
    message(FATAL_ERROR "Flexible quorums require preapproved reserve quorums")
  endif()
  target_compile_definitions(extrachain-core PUBLIC EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM)
endif()

option(EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION "Enable unit-weight committees for two Byzantine faults on fresh experimental networks" OFF)
if(EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION)
  if(NOT EXTRACHAIN_EXPERIMENTAL_SAFE_ROTATION OR NOT EXTRACHAIN_EXPERIMENTAL_RESERVE_ROTATION)
    message(FATAL_ERROR "Two-fault rotation requires safe rotation and reserve rotation")
  endif()
  if(EXTRACHAIN_EXPERIMENTAL_PREAPPROVED OR EXTRACHAIN_EXPERIMENTAL_FLEX_QUORUM)
    message(FATAL_ERROR "Two-fault rotation is incompatible with preapproved and flexible quorums")
  endif()
  target_compile_definitions(extrachain-core PUBLIC EXTRACHAIN_EXPERIMENTAL_TWO_FAULT_ROTATION)
endif()

option(EXTRACHAIN_EXPERIMENTAL_PROOF_ROOT "Sign the history of accepted storage proofs" OFF)
set(EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH "1" CACHE STRING "First consensus epoch with signed storage proof history")
set(EXTRACHAIN_PROOF_SAMPLES "2" CACHE STRING "Storage proof samples per consensus epoch")
if(EXTRACHAIN_EXPERIMENTAL_PROOF_ROOT)
  if(NOT EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH MATCHES "^[1-9][0-9]*$" OR EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH GREATER 999999999999999999)
    message(FATAL_ERROR "EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH must be a positive epoch number")
  endif()
  if(NOT EXTRACHAIN_PROOF_SAMPLES MATCHES "^([1-9]|[1-5][0-9]|6[0-4])$")
    message(FATAL_ERROR "EXTRACHAIN_PROOF_SAMPLES must be between 1 and 64")
  endif()
  target_compile_definitions(extrachain-core PUBLIC
    EXTRACHAIN_EXPERIMENTAL_PROOF_ROOT
    EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH=${EXTRACHAIN_FIRST_PROOF_ROOT_EPOCH}
    EXTRACHAIN_PROOF_SAMPLES=${EXTRACHAIN_PROOF_SAMPLES})
endif()

# A Release build for the test network must not fall back to the production addresses
option(EXTRACHAIN_TEST_NETWORK "Target the test network whatever the build type" OFF)
if(EXTRACHAIN_TEST_NETWORK)
  target_compile_definitions(extrachain-core PUBLIC EXTRACHAIN_TEST_NETWORK)
endif()

# link time optimization
if(EXTRACHAIN_ENABLE_LTO)
  set_property(TARGET extrachain-core PROPERTY POSITION_INDEPENDENT_CODE ON)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT lto_supported OUTPUT error)
  if(lto_supported)
    message(STATUS "LTO enabled")
    set_property(TARGET extrachain-core PROPERTY INTERPROCEDURAL_OPTIMIZATION
                                                 TRUE)
  else()
    message(STATUS "LTO not supported: <${error}>")
  endif(lto_supported)
endif(EXTRACHAIN_ENABLE_LTO)

# git
execute_process(
  COMMAND git -C "${CMAKE_CURRENT_LIST_DIR}" describe --always --tags
  OUTPUT_VARIABLE GIT_COMMIT_CORE
  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
execute_process(
  COMMAND git -C "${CMAKE_CURRENT_LIST_DIR}" symbolic-ref --short HEAD
  OUTPUT_VARIABLE GIT_BRANCH_CORE
  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
string(TIMESTAMP COMPILE_DATE "%m.%d")
add_compile_definitions(
  _CRT_SECURE_NO_WARNINGS
  EXTRACHAIN_CMAKE
  COMPILE_DATE="${COMPILE_DATE}"
  GIT_COMMIT_CORE="${GIT_COMMIT_CORE}"
  GIT_BRANCH_CORE="${GIT_BRANCH_CORE}"
  MAGIC_ENUM_RANGE_MIN=0
  MAGIC_ENUM_RANGE_MAX=256)

option(EXTRACHAIN_ENABLE_PCH "Use precompiled headers for ExtraChain Core" ON)

if(EXTRACHAIN_ENABLE_PCH AND NOT ANDROID)
  target_precompile_headers(extrachain-core PRIVATE
                            ${CMAKE_CURRENT_LIST_DIR}/headers/precompiled.h)
endif()
if(MSVC)
  target_compile_options(extrachain-core PRIVATE /bigobj)
  target_compile_definitions(
    extrachain-core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  if(EXTRACHAIN_ENABLE_PCH AND NOT ANDROID)
    set_source_files_properties(
      ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/dfs_contract_storage.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/toolchain_registry.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/managers/thoth_manager.cpp
      PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
  endif()
endif()
target_include_directories(extrachain-core PUBLIC ${EXTRACHAIN_CORE_INCLUDES})
set_target_properties(
  extrachain-core
  PROPERTIES AUTOMOC OFF
             AUTOUIC OFF
             AUTORCC OFF)

string(REPLACE ";" "\n" EXTRACHAIN_CORE_SOURCE_MANIFEST
               "${EXTRACHAIN_CORE_SOURCES}")
set(EXTRACHAIN_CORE_SOURCE_MANIFEST_FILE
    ${CMAKE_CURRENT_BINARY_DIR}/extrachain-core-sources.txt)
file(GENERATE OUTPUT ${EXTRACHAIN_CORE_SOURCE_MANIFEST_FILE}
     CONTENT "${EXTRACHAIN_CORE_SOURCE_MANIFEST}\n")
add_custom_target(
  extrachain-core-qt-boundary-check
  COMMAND
    ${CMAKE_COMMAND}
    -DCORE_SOURCE_ROOT=${CMAKE_CURRENT_LIST_DIR}
    -DCORE_SOURCE_MANIFEST=${EXTRACHAIN_CORE_SOURCE_MANIFEST_FILE}
    -P ${CMAKE_CURRENT_LIST_DIR}/cmake/CheckCoreQtBoundary.cmake
  VERBATIM)
add_dependencies(extrachain-core extrachain-core-qt-boundary-check)

set(bip3x_BUILD_SHARED_LIBS
    OFF
    CACHE BOOL "")
set(bip3x_BUILD_JNI_BINDINGS
    OFF
    CACHE BOOL "")
set(bip3x_BUILD_C_BINDINGS
    OFF
    CACHE BOOL "")
set(bip3x_BUILD_TESTS
    OFF
    CACHE BOOL "")
set(bip3x_USE_OPENSSL_RANDOM
    OFF
    CACHE BOOL "")

add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../extrachain-3rdparty/bip3x
                 ${CMAKE_CURRENT_BINARY_DIR}/bip3x)

# RandomX 1.2.1 packs the storage units of the consensus. Core uses VM methods outside its C API, so the
# version is fixed in extrachain-3rdparty. The mobile applications neither pack nor check units, and the arm64
# JIT of RandomX does not link into their shared library.
if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(EXTRACHAIN_STORAGE_PACKING_DEFAULT OFF)
else()
  set(EXTRACHAIN_STORAGE_PACKING_DEFAULT ON)
endif()
option(EXTRACHAIN_STORAGE_PACKING "Pack and check the storage units of the consensus with RandomX"
       ${EXTRACHAIN_STORAGE_PACKING_DEFAULT})
if(EXTRACHAIN_STORAGE_PACKING)
  set(EXTRACHAIN_RANDOMX_DIR ${CMAKE_CURRENT_LIST_DIR}/../extrachain-3rdparty/RandomX)
  if(NOT EXISTS ${EXTRACHAIN_RANDOMX_DIR}/src/randomx.h)
    message(FATAL_ERROR "RandomX 1.2.1 is missing from extrachain-3rdparty")
  endif()
  add_subdirectory(${EXTRACHAIN_RANDOMX_DIR} ${CMAKE_CURRENT_BINARY_DIR}/randomx EXCLUDE_FROM_ALL)
  # RandomX marks its assembler sources as C. With the policies of Core, CMake then gives `-x c` to the
  # compiler, so they are compiled as assembler here.
  if(NOT MSVC)
    enable_language(ASM)
    set_source_files_properties(${EXTRACHAIN_RANDOMX_DIR}/src/jit_compiler_x86_static.S
                                ${EXTRACHAIN_RANDOMX_DIR}/src/jit_compiler_a64_static.S
                                ${EXTRACHAIN_RANDOMX_DIR}/src/jit_compiler_rv64_static.S
                                TARGET_DIRECTORY randomx PROPERTIES LANGUAGE ASM)
  endif()
  target_include_directories(extrachain-core
    PRIVATE ${EXTRACHAIN_RANDOMX_DIR}/src)
  target_compile_definitions(extrachain-core PRIVATE EXTRACHAIN_STORAGE_PACKING)
  target_link_libraries(extrachain-core PUBLIC randomx)
endif()

target_include_directories(
  extrachain-core
  PUBLIC ${CMAKE_CURRENT_LIST_DIR}/../extrachain-3rdparty/bip3x/include)

target_link_libraries(
  extrachain-core
  PUBLIC
  unofficial-sodium::sodium
  unofficial::sqlite3::sqlite3
  msgpack-cxx
  fmt::fmt-header-only
  BLAKE3::blake3
  unofficial::hash-library
  magic_enum::magic_enum
  Boost::boost
  Boost::system
  Boost::thread
  Boost::mp11
  Boost::describe
  Boost::json
  Boost::icl
  bip3x
  extrachain-wamr
  $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>
  ZLIB::ZLIB
  PRIVATE simdutf::simdutf)

if(EXTRACHAIN_BUILD_QT_COMPAT)
  set(EXTRACHAIN_QT_SOURCES
      ${CMAKE_CURRENT_LIST_DIR}/headers/managers/extrachain_node.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/network/network_manager.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/dfs/dfs_controller.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/actor_id_adapter.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/bignumber_adapter.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/byte_array_adapter.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/logging_adapter.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/network_status_adapter.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/network_manager_adapter.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/qt_compat_global.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/thread_pool.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/utils_adapter.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/adapters/qt/toolchain_installer.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/metatypes.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/managers/thread_pool.h
      ${CMAKE_CURRENT_LIST_DIR}/headers/utils/variant_model.h
      ${CMAKE_CURRENT_LIST_DIR}/sources/managers/extrachain_node.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/network/network_manager.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/dfs/dfs_controller.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/adapters/qt/actor_id_adapter.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/adapters/qt/byte_array_adapter.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/adapters/qt/network_status_adapter.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/adapters/qt/network_manager_adapter.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/adapters/qt/utils_adapter.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/contracts/toolchain_installer.cpp
      ${CMAKE_CURRENT_LIST_DIR}/sources/utils/variant_model.cpp)
  if(EXTRACHAIN_STATIC_BUILD)
    add_library(extrachain-qt-compat STATIC ${EXTRACHAIN_QT_SOURCES})
  else()
    add_library(extrachain-qt-compat SHARED ${EXTRACHAIN_QT_SOURCES})
    target_compile_definitions(
      extrachain-qt-compat
      PUBLIC EXTRACHAIN_QT_LIBRARY_ACTIVATE
      PRIVATE EXTRACHAIN_QT_LIBRARY)
  endif()
  set_target_properties(
    extrachain-qt-compat
    PROPERTIES AUTOMOC ON
               AUTOUIC ON
               AUTORCC ON)
  target_include_directories(extrachain-qt-compat
                             PUBLIC ${EXTRACHAIN_CORE_INCLUDES})
  target_link_libraries(extrachain-qt-compat PUBLIC extrachain-core Qt6::Core
                                                    Qt6::Network
                                                    fmt::fmt-header-only)
  target_compile_features(extrachain-qt-compat PUBLIC cxx_std_23)
  set_property(TARGET extrachain-qt-compat PROPERTY POSITION_INDEPENDENT_CODE ON)

  add_library(extrachain INTERFACE)
  target_link_libraries(extrachain INTERFACE extrachain-qt-compat)
else()
  add_library(extrachain INTERFACE)
  target_link_libraries(extrachain INTERFACE extrachain-core)
endif()

if(UNIX AND NOT APPLE)
  # WAMR contains an assembly object without a GNU-stack note. Apply the
  # explicit non-executable-stack policy to every final executable that links
  # the static Core library.
  target_link_options(extrachain-core PUBLIC "-Wl,-z,noexecstack")
endif()

if(EXTRACHAIN_BUILD_TOOLS)
  add_executable(extrachain-shadowctl
                 ${CMAKE_CURRENT_LIST_DIR}/tools/shadowctl.cpp)
  target_link_libraries(extrachain-shadowctl PRIVATE extrachain-core)
  target_compile_features(extrachain-shadowctl PRIVATE cxx_std_23)
endif()

# C FFI bindings
if(EXTRACHAIN_BUILD_CBINDINGS)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/Cbindings ${CMAKE_CURRENT_BINARY_DIR}/Cbindings)
endif()

set_property(TARGET extrachain-core PROPERTY POSITION_INDEPENDENT_CODE ON)
