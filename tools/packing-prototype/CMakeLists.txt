cmake_minimum_required(VERSION 3.20)
project(extrachain-packing-prototype LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(PACKING_RANDOMX_DIR "" CACHE PATH "Source folder of RandomX 1.2.1")
set(PACKING_BLAKE3_DIR "" CACHE PATH "Source folder of BLAKE3 1.8.2")
if(NOT EXISTS "${PACKING_RANDOMX_DIR}/src/randomx.h")
    message(FATAL_ERROR "Set PACKING_RANDOMX_DIR to the RandomX source folder")
endif()
if(NOT EXISTS "${PACKING_BLAKE3_DIR}/c/blake3.h")
    message(FATAL_ERROR "Set PACKING_BLAKE3_DIR to the BLAKE3 source folder")
endif()

find_package(Threads REQUIRED)
add_subdirectory("${PACKING_RANDOMX_DIR}" randomx EXCLUDE_FROM_ALL)
add_subdirectory("${PACKING_BLAKE3_DIR}/c" blake3 EXCLUDE_FROM_ALL)

set(CORE_DIR "${CMAKE_CURRENT_LIST_DIR}/../..")
add_library(extrachain-packing STATIC src/packing.cpp "${CORE_DIR}/sources/utils/blake3_tree.cpp")
target_include_directories(extrachain-packing
    PUBLIC include "${CORE_DIR}/headers"
    PRIVATE "${PACKING_RANDOMX_DIR}/src" "${PACKING_BLAKE3_DIR}/c")
target_link_libraries(extrachain-packing PUBLIC randomx BLAKE3::blake3 Threads::Threads)

add_executable(packing-bench src/bench.cpp)
target_link_libraries(packing-bench PRIVATE extrachain-packing)

enable_testing()
add_executable(packing-tests tests/packing_tests.cpp)
target_link_libraries(packing-tests PRIVATE extrachain-packing)
add_test(NAME packing COMMAND packing-tests)
add_test(NAME packing-fast COMMAND packing-tests --fast)
set_tests_properties(packing PROPERTIES TIMEOUT 300)
set_tests_properties(packing-fast PROPERTIES TIMEOUT 900)
