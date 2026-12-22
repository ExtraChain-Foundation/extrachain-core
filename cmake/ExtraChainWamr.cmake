set(WAMR_ROOT_DIR "${CMAKE_CURRENT_LIST_DIR}/../../extrachain-3rdparty/WAMR")

if(NOT EXISTS "${WAMR_ROOT_DIR}/core/iwasm/include/wasm_export.h")
    message(FATAL_ERROR "WAMR 2.4.5 is missing from extrachain-3rdparty")
endif()

if(ANDROID)
    set(WAMR_BUILD_PLATFORM android)
    # Android may reject the guard-page signal setup used by WAMR hardware
    # bounds checks. Keep interpreter bounds checks enabled in software.
    set(WAMR_DISABLE_HW_BOUND_CHECK 1)
elseif(WIN32)
    set(WAMR_BUILD_PLATFORM windows)
elseif(APPLE)
    set(WAMR_BUILD_PLATFORM darwin)
else()
    set(WAMR_BUILD_PLATFORM linux)
endif()

# For its stack guard pages WAMR touches each page of the stack of a thread that runs a contract: 8 MB for each
# such thread. The interpreter checks the stack in software then, with the same error
set(WAMR_DISABLE_STACK_HW_BOUND_CHECK 1)

set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_FAST_INTERP 0)
set(WAMR_BUILD_INSTRUCTION_METERING 1)
set(WAMR_CONFIGURABLE_BOUNDS_CHECKS 1)
set(WAMR_BUILD_AOT 0)
set(WAMR_BUILD_JIT 0)
set(WAMR_BUILD_FAST_JIT 0)
set(WAMR_BUILD_LIBC_BUILTIN 0)
set(WAMR_BUILD_LIBC_WASI 0)
set(WAMR_BUILD_LIBC_UVWASI 0)
set(WAMR_BUILD_MULTI_MODULE 0)
set(WAMR_BUILD_LIB_PTHREAD 0)
set(WAMR_BUILD_LIB_WASI_THREADS 0)
set(WAMR_BUILD_SHARED_MEMORY 0)
set(WAMR_BUILD_BULK_MEMORY 0)
set(WAMR_BUILD_REF_TYPES 0)
set(WAMR_BUILD_SIMD 0)
set(WAMR_BUILD_GC 0)

include("${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")

add_library(extrachain-wamr STATIC ${WAMR_RUNTIME_LIB_SOURCE})
# Wasm cells and linear memory do not guarantee host scalar alignment.
target_compile_definitions(extrachain-wamr PRIVATE WASM_CPU_SUPPORTS_UNALIGNED_ADDR_ACCESS=0)
# The stack check compares the address of a local variable with the end of the stack, and AddressSanitizer can keep
# that variable in a stack of its own: each contract failed then with "native stack overflow"
if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[a-z,]*address")
    target_compile_options(extrachain-wamr PRIVATE -fsanitize-address-use-after-return=never)
endif()
target_include_directories(extrachain-wamr PUBLIC "${WAMR_ROOT_DIR}/core/iwasm/include")
set_target_properties(extrachain-wamr PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON)

find_package(Threads REQUIRED)
target_link_libraries(extrachain-wamr PUBLIC Threads::Threads)

if(UNIX AND NOT APPLE)
    target_link_libraries(extrachain-wamr PUBLIC m dl)
endif()
