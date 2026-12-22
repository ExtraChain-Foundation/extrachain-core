/*
 * ExtraChain Core
 * Copyright (C) 2025 ExtraChain Foundation <official@extrachain.io>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "contracts/wasm_runtime.h"

#include "contracts/contract_hash.h"
#include "contracts/contract_state.h"
#include "wasm_policy.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <limits>
#include <vector>

#include <wasm_export.h>

namespace ExtraChain::Contracts {
    namespace {

        constexpr std::size_t ErrorBufferBytes = 256;

        struct CallContext {
            std::span<const std::uint8_t> input;
            ContractStateAccess          *state         = nullptr;
            bool                          request_taken = false;
        };

        CallContext *call_context(wasm_exec_env_t environment) {
            return static_cast<CallContext *>(wasm_runtime_get_user_data(environment));
        }

        void trap(wasm_exec_env_t environment, const std::string &message) {
            wasm_runtime_set_exception(wasm_runtime_get_module_inst(environment), message.c_str());
        }

        // The module allocates the request buffer itself. A host allocation would need a WAMR
        // heap in linear memory, which the AssemblyScript allocator can overwrite. A module
        // takes the request once: the instruction budget does not count the copy.
        void request_input(wasm_exec_env_t environment, std::uint8_t *buffer, std::uint32_t length) {
            auto *context = call_context(environment);
            if (context == nullptr || length != context->input.size()) {
                trap(environment, "Contract request buffer is invalid");
                return;
            }
            if (context->request_taken) {
                trap(environment, "Contract request was already taken");
                return;
            }
            context->request_taken = true;
            std::memcpy(buffer, context->input.data(), length);
        }

        std::int32_t state_get(wasm_exec_env_t     environment,
                               const std::uint8_t *key,
                               std::uint32_t       key_length,
                               std::uint8_t       *value,
                               std::uint32_t       capacity) {
            auto *context = call_context(environment);
            if (context == nullptr || context->state == nullptr) {
                trap(environment, "Contract state is not available");
                return -1;
            }
            const auto found = context->state->get({ key, key_length });
            if (!found.has_value()) {
                trap(environment, found.error());
                return -1;
            }
            if (!found.value().has_value())
                return -1;
            const auto stored = found.value().value();
            if (stored.size() <= capacity)
                std::memcpy(value, stored.data(), stored.size());
            return static_cast<std::int32_t>(stored.size());
        }

        void state_set(wasm_exec_env_t     environment,
                       const std::uint8_t *key,
                       std::uint32_t       key_length,
                       const std::uint8_t *value,
                       std::uint32_t       value_length) {
            auto *context = call_context(environment);
            if (context == nullptr || context->state == nullptr) {
                trap(environment, "Contract state is not available");
                return;
            }
            const auto written = context->state->set({ key, key_length }, { value, value_length });
            if (!written.has_value())
                trap(environment, written.error());
        }

        NativeSymbol HostFunctions[] = {
            { "exc_request", reinterpret_cast<void *>(request_input), "(*~)", nullptr },
            { "exc_state_get", reinterpret_cast<void *>(state_get), "(*~*~)i", nullptr },
            { "exc_state_set", reinterpret_cast<void *>(state_set), "(*~*~)", nullptr },
        };

        class RuntimeHost final {
        public:
            RuntimeHost()
                : ready_(wasm_runtime_init()) {
                if (ready_) {
                    wasm_runtime_set_default_running_mode(Mode_Interp);
                    wasm_runtime_set_log_level(WASM_LOG_LEVEL_ERROR);
                    if (!wasm_runtime_register_natives("env",
                                                       HostFunctions,
                                                       static_cast<std::uint32_t>(std::size(HostFunctions)))) {
                        wasm_runtime_destroy();
                        ready_ = false;
                    }
                }
            }

            ~RuntimeHost() {
                if (ready_)
                    wasm_runtime_destroy();
            }

            [[nodiscard]] bool ready() const {
                return ready_;
            }

        private:
            bool ready_ = false;
        };

        RuntimeHost &runtime_host() {
            static RuntimeHost host;
            return host;
        }

        class ThreadEnvironment final {
        public:
            ThreadEnvironment()
                : ready_(wasm_runtime_init_thread_env()) {
            }

            ~ThreadEnvironment() {
                if (ready_) {
                    wasm_runtime_destroy_thread_env();
                }
            }

            [[nodiscard]] bool ready() const {
                return ready_;
            }

        private:
            bool ready_ = false;
        };

        bool read_leb(std::span<const std::uint8_t> bytes, std::size_t &at, std::uint32_t &value) {
            std::uint64_t decoded = 0;
            for (unsigned shift = 0; shift < 35 && at < bytes.size(); shift += 7) {
                const auto current = bytes[at++];
                decoded |= static_cast<std::uint64_t>(current & 0x7f) << shift;
                if ((current & 0x80) == 0) {
                    value = static_cast<std::uint32_t>(decoded);
                    return decoded <= std::numeric_limits<std::uint32_t>::max();
                }
            }
            return false;
        }

        void write_leb(std::vector<std::uint8_t> &out, std::uint32_t value) {
            do {
                const auto low = static_cast<std::uint8_t>(value & 0x7f);
                value >>= 7;
                out.push_back(value != 0 ? low | 0x80 : low);
            } while (value != 0);
        }

        constexpr std::string_view StartExport = "__exc_start";

        // WAMR runs the start function of a module while it instantiates it, on an environment without a limit of
        // instructions: an endless one held every leader for good. Here it becomes an export, called under the
        // limit of the call. A module that cannot be read is left to the loader
        std::vector<std::uint8_t> start_as_export(std::span<const std::uint8_t> module) {
            struct Section {
                std::uint8_t id;
                std::size_t  whole, body, end;
            };
            std::vector<Section>         sections;
            std::optional<std::uint32_t> start;
            std::vector<std::uint8_t>    original(module.begin(), module.end());
            for (std::size_t at = 8; at < module.size();) {
                Section       section { .id = module[at], .whole = at, .body = 0, .end = 0 };
                std::uint32_t size = 0;
                ++at;
                if (!read_leb(module, at, size) || size > module.size() - at)
                    return original;
                section.body = at;
                section.end  = at + size;
                at           = section.end;
                if (section.id == 8) {
                    std::size_t   position = section.body;
                    std::uint32_t function = 0;
                    if (start.has_value() || !read_leb(module, position, function) || position != section.end)
                        return original;
                    start = function;
                }
                sections.push_back(section);
            }
            if (!start.has_value())
                return original;
            std::vector<std::uint8_t> entry;
            write_leb(entry, static_cast<std::uint32_t>(StartExport.size()));
            entry.insert(entry.end(), StartExport.begin(), StartExport.end());
            entry.push_back(0);
            write_leb(entry, start.value());
            std::vector<std::uint8_t> result(module.begin(), module.begin() + 8);
            bool                      exported = false;
            for (const auto &section : sections) {
                if (section.id == 8)
                    continue;
                if (section.id != 7) {
                    result.insert(result.end(),
                                  module.begin() + static_cast<std::ptrdiff_t>(section.whole),
                                  module.begin() + static_cast<std::ptrdiff_t>(section.end));
                    continue;
                }
                std::size_t   position = section.body;
                std::uint32_t count    = 0;
                if (exported || !read_leb(module, position, count) || position > section.end)
                    return original;
                std::vector<std::uint8_t> body;
                write_leb(body, count + 1);
                body.insert(body.end(),
                            module.begin() + static_cast<std::ptrdiff_t>(position),
                            module.begin() + static_cast<std::ptrdiff_t>(section.end));
                body.insert(body.end(), entry.begin(), entry.end());
                result.push_back(7);
                write_leb(result, static_cast<std::uint32_t>(body.size()));
                result.insert(result.end(), body.begin(), body.end());
                exported = true;
            }
            // Without exports there is no entry point either, and the call is refused before anything runs
            return result;
        }

        struct CachedModule final {
            std::string               hash;
            std::size_t               source_size = 0;
            std::vector<std::uint8_t> bytes;
            wasm_module_t             module = nullptr;
            std::uint64_t             used   = 0;

            ~CachedModule() {
                if (module != nullptr)
                    wasm_runtime_unload(module);
            }
        };

        class ThreadModuleCache final {
        public:
            void configure(std::size_t max_entries, std::size_t max_bytes) {
                const auto entries = std::max<std::size_t>(1, max_entries);
                const auto bytes   = std::max<std::size_t>(1, max_bytes);
                if (entries == max_entries_ && bytes == max_bytes_)
                    return;
                max_entries_ = entries;
                max_bytes_   = bytes;
                trim();
            }

            wasm_module_t find(std::size_t byte_count, std::string_view hash) {
                for (auto &entry : entries_) {
                    // WAMR rewrites its backing bytes when it loads a module.
                    if (entry->hash == hash && entry->source_size == byte_count) {
                        entry->used = ++clock_;
                        return entry->module;
                    }
                }
                return nullptr;
            }

            wasm_module_t load(std::span<const std::uint8_t> bytes,
                               std::string                   hash,
                               char                         *error,
                               std::size_t                   error_size) {
                auto entry  = std::make_unique<CachedModule>();
                entry->hash = std::move(hash);
                entry->source_size = bytes.size();
                entry->bytes       = start_as_export(bytes);
                entry->module = wasm_runtime_load(entry->bytes.data(),
                                                  static_cast<std::uint32_t>(entry->bytes.size()),
                                                  error,
                                                  static_cast<std::uint32_t>(error_size));
                if (entry->module == nullptr)
                    return nullptr;
                entry->used       = ++clock_;
                const auto module = entry->module;
                entries_.push_back(std::move(entry));
                trim();
                return module;
            }

        private:
            [[nodiscard]] std::size_t bytes() const {
                std::size_t result = 0;
                for (const auto &entry : entries_)
                    result += entry->bytes.size();
                return result;
            }

            void trim() {
                while (entries_.size() > max_entries_ || bytes() > max_bytes_) {
                    auto oldest = std::min_element(entries_.begin(),
                                                   entries_.end(),
                                                   [](const auto &left, const auto &right) {
                                                       return left->used < right->used;
                                                   });
                    if (oldest == entries_.end())
                        break;
                    entries_.erase(oldest);
                }
            }

            std::vector<std::unique_ptr<CachedModule>> entries_;
            std::uint64_t                              clock_       = 0;
            std::size_t                                max_entries_ = 8;
            std::size_t                                max_bytes_   = 16 * 1024 * 1024;
        };

        ThreadEnvironment &thread_environment() {
            thread_local ThreadEnvironment environment;
            return environment;
        }

        ThreadModuleCache &thread_module_cache() {
            thread_local ThreadModuleCache cache;
            return cache;
        }

        ExecutionFailure failure(ExecutionError error, const char *detail) {
            return { error, detail != nullptr ? detail : "Unknown WAMR error" };
        }

        ExecutionError execution_error(const char *detail) {
            if (detail != nullptr
                && (std::strstr(detail, "instruction limit") != nullptr
                    || std::strstr(detail, "instruction count") != nullptr)) {
                return ExecutionError::InstructionLimit;
            }
            return ExecutionError::ExecutionFailed;
        }

        class ExecutionSlot final {
        public:
            explicit ExecutionSlot(std::counting_semaphore<64> &semaphore)
                : slots_(semaphore) {
                slots_.acquire();
            }

            ~ExecutionSlot() {
                slots_.release();
            }

            ExecutionSlot(const ExecutionSlot &)            = delete;
            ExecutionSlot &operator=(const ExecutionSlot &) = delete;

        private:
            std::counting_semaphore<64> &slots_;
        };

    } // namespace

    WasmRuntime::WasmRuntime(ExecutionLimits limits, RuntimeTuning tuning)
        : limits_(limits)
        , tuning_(tuning)
        , execution_slots_(
              static_cast<std::ptrdiff_t>(std::clamp<std::size_t>(tuning.max_concurrent_executions, 1, 64)))
        , available_(runtime_host().ready()) {
    }

    WasmRuntime::~WasmRuntime() = default;

    bool WasmRuntime::available() const {
        return available_;
    }

    std::expected<ExecutionResult, ExecutionFailure> WasmRuntime::invoke(
        std::span<const std::uint8_t> module_bytes,
        std::span<const std::uint8_t> input) const {
        return invoke(module_bytes, {}, input);
    }

    std::expected<ExecutionResult, ExecutionFailure> WasmRuntime::invoke(
        std::span<const std::uint8_t> module_bytes,
        std::string_view              module_hash,
        std::span<const std::uint8_t> input,
        ContractStateAccess          *state,
        std::int32_t                  instructions) const {
        if (!available_ || !runtime_host().ready()) {
            return std::unexpected(failure(ExecutionError::RuntimeUnavailable, "WAMR is not initialized"));
        }
        if (module_bytes.size() > limits_.module_bytes) {
            return std::unexpected(failure(ExecutionError::ModuleTooLarge, "Contract module exceeds the limit"));
        }
        if (input.size() > limits_.input_bytes) {
            return std::unexpected(failure(ExecutionError::InputTooLarge, "Contract input exceeds the limit"));
        }
        if (module_bytes.size() > std::numeric_limits<std::uint32_t>::max()
            || input.size() > std::numeric_limits<std::uint32_t>::max()) {
            return std::unexpected(failure(ExecutionError::InputTooLarge, "Contract input cannot be addressed"));
        }

        const auto policy_result =
            Internal::validate_wasm_policy(module_bytes, limits_.linear_memory_bytes / (64 * 1024));
        if (policy_result == Internal::WasmPolicyResult::FloatingPoint) {
            return std::unexpected(
                failure(ExecutionError::InvalidModule, "Contract modules cannot use floating-point values"));
        }
        if (policy_result == Internal::WasmPolicyResult::Invalid) {
            return std::unexpected(failure(ExecutionError::InvalidModule,
                                           "Contract module is malformed or exceeds its memory limit"));
        }

        ExecutionSlot execution_slot(execution_slots_);

        if (!thread_environment().ready()) {
            return std::unexpected(
                failure(ExecutionError::RuntimeUnavailable, "Cannot initialize the WAMR thread environment"));
        }

        std::array<char, ErrorBufferBytes> error_buffer {};
        auto                              &module_cache = thread_module_cache();
        module_cache.configure(tuning_.module_cache_entries,
                               std::max(tuning_.module_cache_bytes, module_bytes.size()));
        auto computed_hash = content_hash(module_bytes);
        if (!module_hash.empty() && computed_hash != module_hash) {
            return std::unexpected(
                failure(ExecutionError::InvalidModule, "Contract module hash does not match its bytes"));
        }
        wasm_module_t module = module_cache.find(module_bytes.size(), computed_hash);
        if (module == nullptr) {
            module = module_cache.load(module_bytes,
                                       std::move(computed_hash),
                                       error_buffer.data(),
                                       error_buffer.size());
        }
        if (module == nullptr) {
            return std::unexpected(failure(ExecutionError::InvalidModule, error_buffer.data()));
        }

        InstantiationArgs arguments {
            .default_stack_size     = limits_.stack_bytes,
            .host_managed_heap_size = 0,
            .max_memory_pages       = limits_.linear_memory_bytes / (64 * 1024),
        };
        wasm_module_inst_t instance =
            wasm_runtime_instantiate_ex(module, &arguments, error_buffer.data(), error_buffer.size());
        if (instance == nullptr) {
            return std::unexpected(failure(ExecutionError::InstantiateFailed, error_buffer.data()));
        }
        wasm_runtime_set_bounds_checks(instance, true);

        wasm_exec_env_t environment = wasm_runtime_create_exec_env(instance, limits_.stack_bytes);
        if (environment == nullptr) {
            wasm_runtime_deinstantiate(instance);
            return std::unexpected(
                failure(ExecutionError::InstantiateFailed, "Cannot create the contract execution environment"));
        }
        wasm_runtime_set_instruction_count_limit(environment,
                                                 instructions > 0 ? std::min(instructions, limits_.instructions)
                                                                  : limits_.instructions);
        CallContext context { .input = input, .state = state };
        wasm_runtime_set_user_data(environment, &context);

        auto finish = [&]() {
            wasm_runtime_destroy_exec_env(environment);
            wasm_runtime_deinstantiate(instance);
        };

        wasm_function_inst_t invoke_function = wasm_runtime_lookup_function(instance, "exc_invoke");
        wasm_function_inst_t length_function = wasm_runtime_lookup_function(instance, "exc_result_len");
        if (invoke_function == nullptr || length_function == nullptr) {
            finish();
            return std::unexpected(
                failure(ExecutionError::MissingEntryPoint, "Contract must export exc_invoke and exc_result_len"));
        }

        if (wasm_func_get_param_count(invoke_function, instance) != 1
            || wasm_func_get_result_count(invoke_function, instance) != 1
            || wasm_func_get_param_count(length_function, instance) != 0
            || wasm_func_get_result_count(length_function, instance) != 1) {
            finish();
            return std::unexpected(
                failure(ExecutionError::InvalidEntryPoint, "Contract entry points have an invalid signature"));
        }
        std::array<wasm_valkind_t, 1> invoke_parameter_types {};
        std::array<wasm_valkind_t, 1> invoke_result_types {};
        std::array<wasm_valkind_t, 1> length_result_types {};
        wasm_func_get_param_types(invoke_function, instance, invoke_parameter_types.data());
        wasm_func_get_result_types(invoke_function, instance, invoke_result_types.data());
        wasm_func_get_result_types(length_function, instance, length_result_types.data());
        if (invoke_parameter_types[0] != WASM_I32 || invoke_result_types[0] != WASM_I32
            || length_result_types[0] != WASM_I32) {
            finish();
            return std::unexpected(
                failure(ExecutionError::InvalidEntryPoint, "Contract entry points must use i32 values"));
        }

        if (wasm_function_inst_t start_function = wasm_runtime_lookup_function(instance, StartExport.data());
            start_function != nullptr) {
            if (wasm_func_get_param_count(start_function, instance) != 0
                || wasm_func_get_result_count(start_function, instance) != 0) {
                finish();
                return std::unexpected(
                    failure(ExecutionError::InvalidModule, "The start function has an invalid signature"));
            }
            if (!wasm_runtime_call_wasm_a(environment, start_function, 0, nullptr, 0, nullptr)) {
                const char *exception = wasm_runtime_get_exception(instance);
                auto        error     = failure(execution_error(exception), exception);
                finish();
                return std::unexpected(std::move(error));
            }
        }

        wasm_val_t invoke_result {};
        invoke_result.kind = WASM_I32;
        wasm_val_t invoke_argument {};
        invoke_argument.kind   = WASM_I32;
        invoke_argument.of.i32 = static_cast<std::int32_t>(input.size());
        if (!wasm_runtime_call_wasm_a(environment, invoke_function, 1, &invoke_result, 1, &invoke_argument)) {
            const char *exception = wasm_runtime_get_exception(instance);
            auto        error     = failure(execution_error(exception), exception);
            finish();
            return std::unexpected(std::move(error));
        }

        wasm_val_t length_result {};
        length_result.kind = WASM_I32;
        if (!wasm_runtime_call_wasm_a(environment, length_function, 1, &length_result, 0, nullptr)) {
            const char *exception = wasm_runtime_get_exception(instance);
            auto        error     = failure(execution_error(exception), exception);
            finish();
            return std::unexpected(std::move(error));
        }

        const auto output_offset = static_cast<std::uint32_t>(invoke_result.of.i32);
        const auto output_size   = static_cast<std::uint32_t>(length_result.of.i32);
        if (output_size > limits_.result_bytes) {
            finish();
            return std::unexpected(failure(ExecutionError::ResultTooLarge, "Contract result exceeds the limit"));
        }
        if (output_size != 0 && !wasm_runtime_validate_app_addr(instance, output_offset, output_size)) {
            finish();
            return std::unexpected(
                failure(ExecutionError::InvalidResult, "Contract returned an invalid memory range"));
        }

        ExecutionResult result;
        if (output_size != 0) {
            auto *output = static_cast<std::uint8_t *>(wasm_runtime_addr_app_to_native(instance, output_offset));
            result.output.assign(output, output + output_size);
        }

        finish();
        return result;
    }

} // namespace ExtraChain::Contracts
