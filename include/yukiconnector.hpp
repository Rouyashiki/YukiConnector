// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#ifndef YUKICONNECTOR_HPP_
#define YUKICONNECTOR_HPP_

#if __cplusplus < 201703L
#error "YukiConnector requires C++17"
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

#if defined(__linux__) || defined(__ANDROID__)
#include <sched.h>
#endif

#include "yukiconnector.h"

#if YUKICONNECTOR_HAS_LINKER
#include "yukilinker.hpp"
#endif
#if YUKICONNECTOR_HAS_PLT && !defined(YUKICONNECTOR_NO_PLT_CPP_STL)
#include "yukiplt.hpp"
#endif
#if YUKICONNECTOR_HAS_IHOOK
#include "yukiihook.hpp"
#if YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86
#include <unwind.h>
#endif
#endif

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC visibility push(hidden)
#endif

struct dl_phdr_info;

namespace yukiconnector {

// Materialize system symbols inside the loader's enumeration callback so
// dlclose cannot invalidate borrowed PHDR or dynamic-table data.
// The operation must not enter the private-image registry under this lock.
template <class Iterate, class Operation>
[[nodiscard]] int with_system_image_scope(Iterate iterate, Operation&& operation) noexcept {
  static_assert(noexcept(operation()));
  static_assert(std::is_same_v<decltype(operation()), int>);
  struct Context {
    std::remove_reference_t<Operation>* fn;
    int error = ENOENT;
    bool visited = false;
  } context{std::addressof(operation)};
  const int result = iterate(
      [](struct dl_phdr_info*, size_t, void* raw) noexcept -> int {
        auto& state = *static_cast<Context*>(raw);
        state.visited = true;
        state.error = (*state.fn)();
        return 1;
      },
      &context);
  return !context.visited && result < 0 ? (errno ? errno : EIO) : context.error;
}

enum class Status : int32_t {
  kOk = YUKICONNECTOR_C_OK,
  kInvalidArgument = YUKICONNECTOR_C_INVALID_ARGUMENT,
  kNullPointer = YUKICONNECTOR_C_NULL_POINTER,
  kAlreadyActive = YUKICONNECTOR_C_ALREADY_ACTIVE,
  kNotActive = YUKICONNECTOR_C_NOT_ACTIVE,
  kNotFound = YUKICONNECTOR_C_NOT_FOUND,
  kAlreadyHooked = YUKICONNECTOR_C_ALREADY_HOOKED,
  kBusy = YUKICONNECTOR_C_BUSY,
  kOutOfMemory = YUKICONNECTOR_C_OUT_OF_MEMORY,
  kPermissionDenied = YUKICONNECTOR_C_PERMISSION_DENIED,
  kUnsupported = YUKICONNECTOR_C_UNSUPPORTED,
  kPatchRejected = YUKICONNECTOR_C_PATCH_REJECTED,
  kIndeterminate = YUKICONNECTOR_C_INDETERMINATE,
  kForkInProgress = YUKICONNECTOR_C_FORK_IN_PROGRESS,
  kForkChildUnavailable = YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE,
  kFeatureDisabled = YUKICONNECTOR_C_FEATURE_DISABLED,
  kBufferTooSmall = YUKICONNECTOR_C_BUFFER_TOO_SMALL,
};

enum class ErrorSource : uint32_t {
  kNone = YUKICONNECTOR_C_SOURCE_NONE,
  kConnector = YUKICONNECTOR_C_SOURCE_CONNECTOR,
  kLinker = YUKICONNECTOR_C_SOURCE_LINKER,
  kPlt = YUKICONNECTOR_C_SOURCE_PLT,
  kIhook = YUKICONNECTOR_C_SOURCE_IHOOK,
};

enum class Feature : uint32_t {
  kLinker = YUKICONNECTOR_C_FEATURE_LINKER,
  kPlt = YUKICONNECTOR_C_FEATURE_PLT,
  kIhook = YUKICONNECTOR_C_FEATURE_IHOOK,
  kRuleDriver = YUKICONNECTOR_C_FEATURE_RULE_DRIVER,
  kObserverMux = YUKICONNECTOR_C_FEATURE_OBSERVER_MUX,
  kForkCoordinator = YUKICONNECTOR_C_FEATURE_FORK_COORDINATOR,
  kPltClosure = YUKICONNECTOR_C_FEATURE_PLT_CLOSURE,
  kHybridHook = YUKICONNECTOR_C_FEATURE_HYBRID_HOOK,
  kStealthSession = YUKICONNECTOR_C_FEATURE_STEALTH_SESSION,
  kUnwindBridge = YUKICONNECTOR_C_FEATURE_UNWIND_BRIDGE,
};

[[nodiscard]] inline uint32_t abi_version() noexcept { return yukiconnector_c_abi_version(); }

[[nodiscard]] inline bool has_feature(uint32_t feature) noexcept {
  return yukiconnector_c_has_feature(feature) != 0;
}

[[nodiscard]] inline bool has_feature(Feature feature) noexcept {
  return yukiconnector_c_has_feature(static_cast<uint32_t>(feature)) != 0;
}

[[nodiscard]] inline const char* status_name(Status status) noexcept {
  return yukiconnector_c_status_name(static_cast<int32_t>(status));
}

struct ErrorInfo {
  Status status = Status::kOk;
  ErrorSource source = ErrorSource::kNone;
  int32_t raw_code = 0;
  int32_t sys_errno = 0;
  uint32_t stage = 0;

  [[nodiscard]] constexpr bool ok() const noexcept { return status == Status::kOk; }
  [[nodiscard]] explicit constexpr operator bool() const noexcept { return ok(); }

  static ErrorInfo from_c(const yukiconnector_c_error_info& c) noexcept {
    ErrorInfo out;
    out.status = static_cast<Status>(c.status);
    out.source = static_cast<ErrorSource>(c.source);
    out.raw_code = c.raw_code;
    out.sys_errno = c.sys_errno;
    out.stage = c.stage;
    return out;
  }
};

template <typename T>
struct Result {
  T value{};
  ErrorInfo error{};

  [[nodiscard]] constexpr bool ok() const noexcept { return error.ok(); }
  [[nodiscard]] explicit constexpr operator bool() const noexcept { return ok(); }
};

namespace detail {

template <typename T>
using IsFnPtr =
    std::bool_constant<std::is_pointer_v<T> && std::is_function_v<std::remove_pointer_t<T>>>;

template <typename A, typename B>
inline constexpr bool kSameFnSignatureIgnoreNoexceptV =
    std::conjunction_v<IsFnPtr<A>, IsFnPtr<B>,
                       std::disjunction<std::is_convertible<A, B>, std::is_convertible<B, A>>>;

template <typename Fn>
[[nodiscard]] void* fn_to_void(Fn fn) noexcept {
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(fn));
}

template <typename Op>
[[nodiscard]] inline ErrorInfo retry_transient(Op&& op) noexcept {
  ErrorInfo err{};
  for (unsigned attempt = 0U; attempt < 16U; ++attempt) {
    err = op();
    if (err.status != Status::kBusy && err.status != Status::kForkInProgress) {
      return err;
    }
#if defined(__linux__) || defined(__ANDROID__)
    (void)sched_yield();
#endif
  }
  return err;
}

}  // namespace detail

#if YUKICONNECTOR_HAS_IHOOK
[[nodiscard]] inline Result<yukiihook::Hook> inline_install(
    void* target, void* replacement, const yukiihook::InstallOptions& options = {}) noexcept {
  Result<yukiihook::Hook> out;
  yukiihook_c_install_options c_opts{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options, &c_opts, &c_override, &c_diag);
  void* orig = nullptr;
  yukiihook_c_hook* handle = nullptr;
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_inline_install(target, replacement, &c_opts, &orig, &handle, &c_err);
  if (options.diagnostics != nullptr) {
    *options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  if (handle != nullptr) out.value = yukiihook::Hook::adopt(handle, orig);
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

template <typename TargetFn, typename ReplFn, typename SlotFn,
          std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, ReplFn> &&
                               detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, SlotFn>,
                           int> = 0>
[[nodiscard]] inline Result<yukiihook::Hook> inline_install(
    TargetFn target, ReplFn replacement, yukiihook::OriginalSlot<SlotFn>* original_slot,
    const yukiihook::InstallOptions& options = {}) noexcept {
  if (original_slot == nullptr) {
    return {{},
            {Status::kNullPointer, ErrorSource::kIhook, YUKIIHOOK_C_NULL_POINTER, 0,
             YUKIIHOOK_C_STAGE_VALIDATE}};
  }
  yukiihook::InstallOptions resolved = options;
  if (resolved.pre_publish_trampoline_slot == nullptr) {
    resolved.pre_publish_trampoline_slot = original_slot->output_address();
  }
  auto res = inline_install(detail::fn_to_void(target), detail::fn_to_void(replacement), resolved);
  if (res.value.original() != nullptr) {
    original_slot->store(
        reinterpret_cast<SlotFn>(reinterpret_cast<uintptr_t>(res.value.original())));
  }
  return res;
}

[[nodiscard]] inline Result<yukiihook::Hook> inline_install_closure(
    void* target, void* replacement, void* user_data = nullptr,
    const yukiihook::InstallOptions& options = {}) noexcept {
  Result<yukiihook::Hook> out;
  yukiihook_c_install_options c_opts{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options, &c_opts, &c_override, &c_diag);
  void* orig = nullptr;
  yukiihook_c_hook* handle = nullptr;
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_inline_install_closure(target, replacement, user_data, &c_opts, &orig,
                                               &handle, &c_err);
  if (options.diagnostics != nullptr) {
    *options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  if (handle != nullptr) out.value = yukiihook::Hook::adopt(handle, orig);
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

template <typename TargetFn, typename ReplFn,
          std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, ReplFn>, int> = 0>
[[nodiscard]] inline Result<yukiihook::Hook> inline_install_closure(
    TargetFn target, ReplFn replacement, void* user_data = nullptr,
    const yukiihook::InstallOptions& options = {}) noexcept {
  return inline_install_closure(detail::fn_to_void(target), detail::fn_to_void(replacement),
                                user_data, options);
}

[[nodiscard]] inline Result<yukiihook::ChainNode> inline_chain_add(
    void* target, void* replacement, void* user_data = nullptr,
    const yukiihook::InstallOptions& options = {}) noexcept {
  Result<yukiihook::ChainNode> out;
  yukiihook_c_install_options c_opts{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options, &c_opts, &c_override, &c_diag);
  void* next_fn = nullptr;
  yukiihook_c_chain_node* node = nullptr;
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_inline_chain_add(target, replacement, user_data, &c_opts, &next_fn, &node,
                                         &c_err);
  if (options.diagnostics != nullptr) {
    *options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  if (node != nullptr) out.value = yukiihook::ChainNode::adopt(node, next_fn);
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

template <typename TargetFn, typename ReplFn,
          std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, ReplFn>, int> = 0>
[[nodiscard]] inline Result<yukiihook::ChainNode> inline_chain_add(
    TargetFn target, ReplFn replacement, void* user_data = nullptr,
    const yukiihook::InstallOptions& options = {}) noexcept {
  return inline_chain_add(detail::fn_to_void(target), detail::fn_to_void(replacement), user_data,
                          options);
}

template <typename TargetFn, typename ReplFn, typename SlotFn,
          std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, ReplFn> &&
                               detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, SlotFn>,
                           int> = 0>
[[nodiscard]] inline Result<yukiihook::ChainNode> inline_chain_add(
    TargetFn target, ReplFn replacement, yukiihook::OriginalSlot<SlotFn>* next_slot,
    void* user_data = nullptr, const yukiihook::InstallOptions& options = {}) noexcept {
  if (next_slot == nullptr) {
    return {{},
            {Status::kNullPointer, ErrorSource::kIhook, YUKIIHOOK_C_NULL_POINTER, 0,
             YUKIIHOOK_C_STAGE_VALIDATE}};
  }
  yukiihook::InstallOptions resolved = options;
  if (resolved.pre_publish_trampoline_slot == nullptr) {
    resolved.pre_publish_trampoline_slot = next_slot->output_address();
  }
  auto res = inline_chain_add(detail::fn_to_void(target), detail::fn_to_void(replacement),
                              user_data, resolved);
  if (res.value.original() != nullptr) {
    next_slot->store(reinterpret_cast<SlotFn>(reinterpret_cast<uintptr_t>(res.value.original())));
  }
  return res;
}

[[nodiscard]] inline Result<void*> inline_chain_hook(
    void* target, void* replacement, const yukiihook::InstallOptions& options = {}) noexcept {
  Result<void*> out;
  yukiihook_c_install_options c_opts{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options, &c_opts, &c_override, &c_diag);
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_inline_chain_hook(target, replacement, &c_opts, &out.value, &c_err);
  if (options.diagnostics != nullptr) {
    *options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

template <typename TargetFn, typename ReplFn, typename SlotFn,
          std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, ReplFn> &&
                               detail::kSameFnSignatureIgnoreNoexceptV<TargetFn, SlotFn>,
                           int> = 0>
[[nodiscard]] inline ErrorInfo inline_chain_hook(
    TargetFn target, ReplFn replacement, yukiihook::OriginalSlot<SlotFn>* next_slot,
    const yukiihook::InstallOptions& options = {}) noexcept {
  if (next_slot == nullptr) {
    return {Status::kNullPointer, ErrorSource::kIhook, YUKIIHOOK_C_NULL_POINTER, 0,
            YUKIIHOOK_C_STAGE_VALIDATE};
  }
  yukiihook::InstallOptions resolved = options;
  if (resolved.pre_publish_trampoline_slot == nullptr) {
    resolved.pre_publish_trampoline_slot = next_slot->output_address();
  }
  auto res =
      inline_chain_hook(detail::fn_to_void(target), detail::fn_to_void(replacement), resolved);
  if (res.ok() && res.value != nullptr) {
    next_slot->store(reinterpret_cast<SlotFn>(reinterpret_cast<uintptr_t>(res.value)));
  }
  return res.error;
}

[[nodiscard]] inline ErrorInfo inline_chain_unhook(
    void* target, void* replacement,
    yukiihook::UnhookMode unhook_mode = yukiihook::UnhookMode::kRestoreBytes) noexcept {
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_inline_chain_unhook(target, replacement, static_cast<uint32_t>(unhook_mode),
                                            &c_err);
  return ErrorInfo::from_c(c_err);
}

[[nodiscard]] inline bool inline_drain_and_check_idle(bool single_threaded = false) noexcept {
  return yukiconnector_c_inline_drain_and_check_idle(single_threaded ? 1 : 0) != 0;
}

[[nodiscard]] inline Result<yukiihook::Listener> inline_attach(
    void* target, const yukiihook::InvocationListener& listener,
    const yukiihook::InstallOptions& options = {}) noexcept {
  Result<yukiihook::Listener> out;
  yukiihook_c_install_options c_opts{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options, &c_opts, &c_override, &c_diag);
  yukiihook_c_invocation_listener c_listener{};
  c_listener.struct_size = sizeof(c_listener);
  c_listener.flags = listener.flags;
  c_listener.on_enter = listener.on_enter;
  c_listener.on_leave = listener.on_leave;
  c_listener.user_data = listener.user_data;
  c_listener.target_tid = listener.target_tid;
  c_listener.reserved = 0U;
  yukiihook_c_listener* handle = nullptr;
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_inline_attach(target, &c_listener, &c_opts, &handle, &c_err);
  if (options.diagnostics != nullptr) {
    *options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  if (handle != nullptr) out.value = yukiihook::Listener::adopt(handle);
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

template <typename Fn,
          std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                           int> = 0>
[[nodiscard]] inline Result<yukiihook::Listener> inline_attach(
    Fn target, const yukiihook::InvocationListener& listener,
    const yukiihook::InstallOptions& options = {}) noexcept {
  return inline_attach(detail::fn_to_void(target), listener, options);
}

[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_install(
    const char* lib_name, const char* sym_name, void* replacement,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  Result<yukiihook::SymbolHook> out;
  yukiihook::detail::SymCallbackRelay* relay = nullptr;
  if (options.callback != nullptr) {
    relay = yukiihook::detail::SymCallbackRelay::create(options.callback, options.user_data,
                                                        options.auto_rehook);
    if (relay == nullptr) {
      out.error = {Status::kOutOfMemory, ErrorSource::kIhook, YUKIIHOOK_C_OUT_OF_MEMORY, 0, 0};
      return out;
    }
  }
  yukiihook_c_install_options c_install{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options.install_options, &c_install, &c_override, &c_diag);

  yukiihook_c_symbol_hook_options c_sym{};
  yukiihook_c_symbol_hook_options_init(&c_sym);
  c_sym.flags = (options.use_chain ? yukiihook::SymbolHookFlags::kChain : 0U) |
                (options.auto_rehook ? yukiihook::SymbolHookFlags::kAutoRehook : 0U);
  c_sym.install_options = &c_install;
  c_sym.callback = relay != nullptr ? &yukiihook::detail::SymCallbackRelay::thunk : nullptr;
  c_sym.user_data = relay;
  c_sym.sym_version = options.sym_version;
  c_sym.resolve_flags = options.resolve_flags;

  void* orig = nullptr;
  yukiihook_c_symbol_hook* handle = nullptr;
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_symbol_install(lib_name, sym_name, replacement, &c_sym, &orig, &handle,
                                       &c_err);
  if (options.install_options.diagnostics != nullptr) {
    *options.install_options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  if (handle != nullptr) {
    out.value = yukiihook::SymbolHook::adopt(handle, orig, relay);
  } else {
    yukiihook::detail::SymCallbackRelay::disarm_and_release(relay);
  }
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

template <typename ReplFn, typename SlotFn,
          std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<ReplFn, SlotFn>, int> = 0>
[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_install(
    const char* lib_name, const char* sym_name, ReplFn replacement,
    yukiihook::OriginalSlot<SlotFn>* original_slot,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  if (original_slot == nullptr) {
    return {{},
            {Status::kNullPointer, ErrorSource::kIhook, YUKIIHOOK_C_NULL_POINTER, 0,
             YUKIIHOOK_C_STAGE_VALIDATE}};
  }
  yukiihook::SymbolHookOptions resolved = options;
  if (resolved.install_options.pre_publish_trampoline_slot == nullptr) {
    resolved.install_options.pre_publish_trampoline_slot = original_slot->output_address();
  }
  auto res = symbol_install(lib_name, sym_name, detail::fn_to_void(replacement), resolved);
  if (res.value.original() != nullptr) {
    original_slot->store(
        reinterpret_cast<SlotFn>(reinterpret_cast<uintptr_t>(res.value.original())));
  }
  return res;
}

[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_install_closure(
    const char* lib_name, const char* sym_name, void* replacement, void* hook_user_data = nullptr,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  Result<yukiihook::SymbolHook> out;
  yukiihook::detail::SymCallbackRelay* relay = nullptr;
  if (options.callback != nullptr) {
    relay = yukiihook::detail::SymCallbackRelay::create(options.callback, options.user_data,
                                                        options.auto_rehook);
    if (relay == nullptr) {
      out.error = {Status::kOutOfMemory, ErrorSource::kIhook, YUKIIHOOK_C_OUT_OF_MEMORY, 0, 0};
      return out;
    }
  }
  yukiihook_c_install_options c_install{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options.install_options, &c_install, &c_override, &c_diag);

  yukiihook_c_symbol_hook_options c_sym{};
  yukiihook_c_symbol_hook_options_init(&c_sym);
  c_sym.flags = (options.use_chain ? yukiihook::SymbolHookFlags::kChain : 0U) |
                (options.auto_rehook ? yukiihook::SymbolHookFlags::kAutoRehook : 0U);
  c_sym.install_options = &c_install;
  c_sym.callback = relay != nullptr ? &yukiihook::detail::SymCallbackRelay::thunk : nullptr;
  c_sym.user_data = relay;
  c_sym.sym_version = options.sym_version;
  c_sym.resolve_flags = options.resolve_flags;

  void* orig = nullptr;
  yukiihook_c_symbol_hook* handle = nullptr;
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_symbol_install_closure(lib_name, sym_name, replacement, hook_user_data,
                                               &c_sym, &orig, &handle, &c_err);
  if (options.install_options.diagnostics != nullptr) {
    *options.install_options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  if (handle != nullptr) {
    out.value = yukiihook::SymbolHook::adopt(handle, orig, relay);
  } else {
    yukiihook::detail::SymCallbackRelay::disarm_and_release(relay);
  }
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

template <typename Fn,
          std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                           int> = 0>
[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_install_closure(
    const char* lib_name, const char* sym_name, Fn replacement, void* hook_user_data = nullptr,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  return symbol_install_closure(lib_name, sym_name, detail::fn_to_void(replacement), hook_user_data,
                                options);
}

[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_chain_add(
    const char* lib_name, const char* sym_name, void* replacement, void* hook_user_data = nullptr,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  yukiihook::SymbolHookOptions chain_opts = options;
  chain_opts.use_chain = true;
  return hook_user_data != nullptr
             ? symbol_install_closure(lib_name, sym_name, replacement, hook_user_data, chain_opts)
             : symbol_install(lib_name, sym_name, replacement, chain_opts);
}

template <typename Fn,
          std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                           int> = 0>
[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_chain_add(
    const char* lib_name, const char* sym_name, Fn replacement, void* hook_user_data = nullptr,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  return symbol_chain_add(lib_name, sym_name, detail::fn_to_void(replacement), hook_user_data,
                          options);
}

template <typename ReplFn, typename SlotFn,
          std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<ReplFn, SlotFn>, int> = 0>
[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_chain_add(
    const char* lib_name, const char* sym_name, ReplFn replacement,
    yukiihook::OriginalSlot<SlotFn>* next_slot, void* hook_user_data = nullptr,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  if (next_slot == nullptr) {
    return {{},
            {Status::kNullPointer, ErrorSource::kIhook, YUKIIHOOK_C_NULL_POINTER, 0,
             YUKIIHOOK_C_STAGE_VALIDATE}};
  }
  yukiihook::SymbolHookOptions resolved = options;
  if (resolved.install_options.pre_publish_trampoline_slot == nullptr) {
    resolved.install_options.pre_publish_trampoline_slot = next_slot->output_address();
  }
  auto res = symbol_chain_add(lib_name, sym_name, detail::fn_to_void(replacement), hook_user_data,
                              resolved);
  if (res.value.original() != nullptr) {
    next_slot->store(reinterpret_cast<SlotFn>(reinterpret_cast<uintptr_t>(res.value.original())));
  }
  return res;
}

[[nodiscard]] inline Result<yukiihook::SymbolHook> symbol_attach(
    const char* lib_name, const char* sym_name, const yukiihook::InvocationListener& listener,
    const yukiihook::SymbolHookOptions& options = {}) noexcept {
  Result<yukiihook::SymbolHook> out;
  yukiihook::detail::SymCallbackRelay* relay = nullptr;
  if (options.callback != nullptr) {
    relay = yukiihook::detail::SymCallbackRelay::create(options.callback, options.user_data,
                                                        options.auto_rehook);
    if (relay == nullptr) {
      out.error = {Status::kOutOfMemory, ErrorSource::kIhook, YUKIIHOOK_C_OUT_OF_MEMORY, 0, 0};
      return out;
    }
  }
  yukiihook_c_install_options c_install{};
  yukiihook_c_patch_backend c_override{};
  yukiihook_c_install_diagnostics c_diag{};
  yukiihook::detail::fill_c_options(options.install_options, &c_install, &c_override, &c_diag);

  yukiihook_c_symbol_hook_options c_sym{};
  yukiihook_c_symbol_hook_options_init(&c_sym);
  c_sym.flags = options.auto_rehook ? yukiihook::SymbolHookFlags::kAutoRehook : 0U;
  c_sym.install_options = &c_install;
  c_sym.callback = relay != nullptr ? &yukiihook::detail::SymCallbackRelay::thunk : nullptr;
  c_sym.user_data = relay;
  c_sym.sym_version = options.sym_version;
  c_sym.resolve_flags = options.resolve_flags;

  yukiihook_c_invocation_listener c_listener{};
  c_listener.struct_size = sizeof(c_listener);
  c_listener.flags = listener.flags;
  c_listener.on_enter = listener.on_enter;
  c_listener.on_leave = listener.on_leave;
  c_listener.user_data = listener.user_data;
  c_listener.target_tid = listener.target_tid;
  c_listener.reserved = 0U;

  yukiihook_c_symbol_hook* handle = nullptr;
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_symbol_attach(lib_name, sym_name, &c_listener, &c_sym, &handle, &c_err);
  if (options.install_options.diagnostics != nullptr) {
    *options.install_options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
  }
  if (handle != nullptr) {
    out.value = yukiihook::SymbolHook::adopt(handle, nullptr, relay);
  } else {
    yukiihook::detail::SymCallbackRelay::disarm_and_release(relay);
  }
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

[[nodiscard]] inline Result<yukiihook_c_symbol_info> resolve_image_symbol(
    const yukiihook_c_image_view& view, const char* sym_name, const char* sym_version = nullptr,
    uint32_t flags = YUKIIHOOK_C_RESOLVE_DYNSYM) noexcept {
  Result<yukiihook_c_symbol_info> out;
  out.value.struct_size = sizeof(out.value);
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_resolve_image_symbol(&view, sym_name, sym_version, flags, &out.value,
                                             &c_err);
  out.error = ErrorInfo::from_c(c_err);
  return out;
}

[[nodiscard]] inline ErrorInfo enumerate_image_symbols(
    const yukiihook_c_image_view& view, yukiihook_c_symbol_visit_fn visitor,
    void* user_data = nullptr, uint32_t resolve_flags = YUKIIHOOK_C_RESOLVE_DYNSYM) noexcept {
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_enumerate_image_symbols(&view, resolve_flags, visitor, user_data, &c_err);
  return ErrorInfo::from_c(c_err);
}

template <typename Fn,
          std::enable_if_t<!std::is_convertible_v<std::decay_t<Fn>, yukiihook_c_symbol_visit_fn>,
                           int> = 0>
[[nodiscard]] inline ErrorInfo enumerate_image_symbols(
    const yukiihook_c_image_view& view, Fn&& visitor,
    uint32_t resolve_flags = YUKIIHOOK_C_RESOLVE_DYNSYM) noexcept {
  static_assert(std::is_nothrow_invocable_r_v<bool, Fn&, const yukiihook_c_symbol_info&,
                                              const char*, const char*>,
                "enumerate_image_symbols visitor must be noexcept and return bool");
  struct Thunk {
    std::remove_reference_t<Fn>* fn;
  } ctx{std::addressof(visitor)};
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_enumerate_image_symbols(
      &view, resolve_flags,
      [](const yukiihook_c_symbol_info* info, const char* name, const char* ver,
         void* raw) noexcept -> int {
        auto* c = static_cast<Thunk*>(raw);
        // Match the implicit conversion checked by is_nothrow_invocable_r.
        const bool visit_next =
            (*c->fn)(*info, name != nullptr ? name : "", ver != nullptr ? ver : "");
        return visit_next ? 0 : 1;
      },
      &ctx, &c_err);
  return ErrorInfo::from_c(c_err);
}

#if YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86
// Register a system-loaded module's hidden static unwinder before publishing hooks through which
// its C++ exceptions may propagate. A successful registration pins that image for the lifetime of
// the SDK instance (no unregister operation is provided); private YukiLinker images return
// Status::kNotFound.
[[nodiscard]] inline ErrorInfo register_unwind_provider(
    const yukiihook_c_unwind_provider& provider) noexcept {
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_register_unwind_provider(&provider, &c_err);
  return ErrorInfo::from_c(c_err);
}

[[nodiscard]] inline ErrorInfo register_unwind_provider() noexcept {
  const yukiihook_c_unwind_provider provider{sizeof(yukiihook_c_unwind_provider),
                                             YUKIIHOOK_C_UNWIND_PROVIDER_VERSION,
                                             &_Unwind_GetIP,
                                             &_Unwind_SetGR,
                                             &_Unwind_SetIP,
                                             &_Unwind_Resume};
  return register_unwind_provider(provider);
}
#endif
#endif  // YUKICONNECTOR_HAS_IHOOK

#if YUKICONNECTOR_HAS_PLT
class RuleDriverView {
 public:
  explicit constexpr RuleDriverView(yukiconnector_c_rule_driver* drv = nullptr) noexcept
      : drv_(drv) {}

  [[nodiscard]] constexpr bool valid() const noexcept { return drv_ != nullptr; }
  [[nodiscard]] constexpr yukiconnector_c_rule_driver* raw() const noexcept { return drv_; }

  [[nodiscard]] yukiplt_c_rules* raw_rules() noexcept {
    return yukiconnector_c_rule_driver_borrow_rules(drv_);
  }
  [[nodiscard]] const yukiplt_c_rules* raw_rules() const noexcept {
    return yukiconnector_c_rule_driver_borrow_rules_const(drv_);
  }

  [[nodiscard]] Result<uint64_t> add_rule(const yukiplt_c_image_selector& image_sel,
                                          const yukiplt_c_selector& sel, void* replacement,
                                          void** originals = nullptr,
                                          size_t originals_capacity = 0U) const noexcept {
    Result<uint64_t> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_add_rule(drv_, &image_sel, &sel, replacement, originals,
                                               originals_capacity, &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  [[nodiscard]] Result<uint64_t> add_function_rule(const yukiplt_c_image_selector& image_sel,
                                                   const yukiplt_c_function_selector& fn_sel,
                                                   void* replacement, void** originals = nullptr,
                                                   size_t originals_capacity = 0U) const noexcept {
    Result<uint64_t> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_add_function_rule(
        drv_, &image_sel, &fn_sel, replacement, originals, originals_capacity, &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  template <typename Fn,
            std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                             int> = 0>
  [[nodiscard]] Result<uint64_t> add_function_rule(const yukiplt_c_image_selector& image_sel,
                                                   const yukiplt_c_function_selector& fn_sel,
                                                   Fn replacement, void** originals = nullptr,
                                                   size_t originals_capacity = 0U) const noexcept {
    return add_function_rule(image_sel, fn_sel, detail::fn_to_void(replacement), originals,
                             originals_capacity);
  }

  [[nodiscard]] ErrorInfo remove_rule(uint64_t rule_id) const noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_remove_rule(drv_, rule_id, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo refresh() const noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_refresh(drv_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo release_image(const yukiplt_c_image& image) const noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_release_image(drv_, &image, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] Result<size_t> prune_history() const noexcept {
    Result<size_t> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_prune_history(drv_, &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

#if YUKICONNECTOR_HAS_IHOOK
  [[nodiscard]] Status track_slot(const yukiihook_c_slot_interceptor* slot,
                                  uint64_t rule_id = 0ULL) const noexcept {
    return static_cast<Status>(yukiconnector_c_rule_driver_track_slot(drv_, slot, rule_id));
  }

  [[nodiscard]] Status untrack_slot(const yukiihook_c_slot_interceptor* slot) const noexcept {
    return static_cast<Status>(yukiconnector_c_rule_driver_untrack_slot(drv_, slot));
  }

  [[nodiscard]] Result<uint64_t> add_closure_rule(
      const yukiplt_c_image_selector& image_sel, const yukiplt_c_function_selector& fn_sel,
      void* replacement, void* user_data = nullptr,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM,
      size_t max_bindings = 64U) const noexcept {
    Result<uint64_t> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_add_closure_rule(drv_, &image_sel, &fn_sel, replacement,
                                                       user_data, slot_flags, max_bindings,
                                                       &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  template <typename Fn,
            std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                             int> = 0>
  [[nodiscard]] Result<uint64_t> add_closure_rule(
      const yukiplt_c_image_selector& image_sel, const yukiplt_c_function_selector& fn_sel,
      Fn replacement, void* user_data = nullptr,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM,
      size_t max_bindings = 64U) const noexcept {
    return add_closure_rule(image_sel, fn_sel, detail::fn_to_void(replacement), user_data,
                            slot_flags, max_bindings);
  }
#endif

 private:
  yukiconnector_c_rule_driver* drv_ = nullptr;
};

class RuleDriver {
 public:
  RuleDriver() noexcept = default;
  RuleDriver(const RuleDriver&) = delete;
  RuleDriver& operator=(const RuleDriver&) = delete;

  RuleDriver(RuleDriver&& other) noexcept : drv_(other.drv_) { other.drv_ = nullptr; }
  RuleDriver& operator=(RuleDriver&& other) noexcept {
    if (this != &other) {
      (void)detail::retry_transient([this]() noexcept { return shutdown(); });
      drv_ = other.drv_;
      other.drv_ = nullptr;
    }
    return *this;
  }

  ~RuleDriver() {
    (void)detail::retry_transient([this]() noexcept { return shutdown(); });
  }

  [[nodiscard]] ErrorInfo init() noexcept {
    if (drv_ != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_rule_driver_create(&drv_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo shutdown() noexcept {
    if (drv_ == nullptr) return {};
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    const int32_t rc = yukiconnector_c_rule_driver_destroy(drv_, &c_err);
    if (rc == YUKICONNECTOR_C_OK || rc == YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE) {
      drv_ = nullptr;
    }
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] bool active() const noexcept { return drv_ != nullptr; }
  [[nodiscard]] RuleDriverView view() noexcept { return RuleDriverView(drv_); }
  [[nodiscard]] yukiplt_c_rules* raw_rules() noexcept {
    return yukiconnector_c_rule_driver_borrow_rules(drv_);
  }
  [[nodiscard]] const yukiplt_c_rules* raw_rules() const noexcept {
    return yukiconnector_c_rule_driver_borrow_rules_const(drv_);
  }

 private:
  yukiconnector_c_rule_driver* drv_ = nullptr;
};
#endif  // YUKICONNECTOR_HAS_PLT

struct Config {
  uint32_t flags = YUKICONNECTOR_C_MANAGE_DEFAULT;
  uint32_t fork_timeout_ms = 0U;

#if YUKICONNECTOR_HAS_LINKER
  yukilinker_c_runtime* external_linker = nullptr;
  const yukilinker_c_host_services* linker_services = nullptr;
  yukilinker_c_image_observer_services host_observer{};
#endif

#if YUKICONNECTOR_HAS_IHOOK
  const yukiihook_c_patch_backend* patch_backend = nullptr;
#endif

  const yukiconnector_c_fork_dispatcher* fork_dispatcher = nullptr;
};

class Runtime {
 public:
  Runtime() noexcept = default;
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  Runtime(Runtime&& other) noexcept : rt_(other.rt_) { other.rt_ = nullptr; }
  Runtime& operator=(Runtime&& other) noexcept {
    if (this != &other) {
      (void)detail::retry_transient([this]() noexcept { return shutdown(); });
      rt_ = other.rt_;
      other.rt_ = nullptr;
    }
    return *this;
  }

  ~Runtime() {
    (void)detail::retry_transient([this]() noexcept { return shutdown(); });
  }

  [[nodiscard]] ErrorInfo init(const Config& cfg = {}) noexcept {
    if (rt_ != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_config c_cfg{};
    yukiconnector_c_config_init(&c_cfg);
    c_cfg.flags = cfg.flags;
    c_cfg.fork_timeout_ms = cfg.fork_timeout_ms;
#if YUKICONNECTOR_HAS_LINKER
    c_cfg.external_linker = cfg.external_linker;
    c_cfg.linker_services = cfg.linker_services;
    c_cfg.host_observer = cfg.host_observer;
#endif
#if YUKICONNECTOR_HAS_IHOOK
    c_cfg.patch_backend = cfg.patch_backend;
#endif
    c_cfg.fork_dispatcher = cfg.fork_dispatcher;

    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_create(&c_cfg, &rt_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo shutdown() noexcept {
    if (rt_ == nullptr) return {};
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    const int32_t rc = yukiconnector_c_destroy(rt_, &c_err);
    if (rc == YUKICONNECTOR_C_OK) {
      rt_ = nullptr;
    }
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] bool active() const noexcept { return rt_ != nullptr; }
  [[nodiscard]] yukiconnector_c_runtime* raw() const noexcept { return rt_; }

  [[nodiscard]] ErrorInfo prepare_fork() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_prepare_fork(rt_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo after_fork_parent() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_after_fork_parent(rt_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo after_fork_child() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_after_fork_child(rt_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo enable_atfork(
      const yukiconnector_c_fork_dispatcher* fork_dispatcher = nullptr) noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_enable_atfork(rt_, fork_dispatcher, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo disable_atfork() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_disable_atfork(rt_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo fork_ready() const noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_fork_ready(rt_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

#if YUKICONNECTOR_HAS_LINKER
  [[nodiscard]] ErrorInfo attach_linker(
      yukilinker_c_runtime* linker,
      const yukilinker_c_image_observer_services* host_observer = nullptr) noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_attach_linker(rt_, linker, host_observer, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo detach_linker() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_detach_linker(rt_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] yukilinker_c_runtime* raw_linker() const noexcept {
    return yukiconnector_c_borrow_linker(rt_);
  }

  [[nodiscard]] bool owns_linker() const noexcept {
    return yukiconnector_c_is_owning_linker(rt_) != 0;
  }

  [[nodiscard]] Result<yukilinker_c_handle> open_private_path(const char* path,
                                                              uint32_t flags = RTLD_NOW,
                                                              bool file_backed = false) noexcept {
    Result<yukilinker_c_handle> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_open_private_path(rt_, path, flags, file_backed ? 1U : 0U, &out.value,
                                            &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  [[nodiscard]] Result<yukilinker_c_handle> open_private_fd(int fd, const char* origin = nullptr,
                                                            uint32_t flags = RTLD_NOW,
                                                            bool file_backed = false) noexcept {
    Result<yukilinker_c_handle> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_open_private_fd(rt_, fd, origin, flags, file_backed ? 1U : 0U, &out.value,
                                          &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  [[nodiscard]] Result<bool> close_module(yukilinker_c_handle handle) noexcept {
    Result<bool> out;
    uint32_t unmapped = 0U;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_close_module(rt_, handle, &unmapped, &c_err);
    out.value = (unmapped != 0U);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  [[nodiscard]] Result<void*> resolve_symbol(const char* lib_name, const char* sym_name,
                                             const char* sym_version = nullptr,
                                             size_t* out_size = nullptr) noexcept {
    Result<void*> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_resolve_symbol(rt_, lib_name, sym_name, sym_version, &out.value, out_size,
                                         &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }
#endif

#if YUKICONNECTOR_HAS_PLT
  [[nodiscard]] RuleDriverView rules() noexcept {
    return RuleDriverView(yukiconnector_c_borrow_rule_driver(rt_));
  }

  [[nodiscard]] yukiplt_c_rules* raw_plt_rules() noexcept {
    return yukiconnector_c_borrow_plt_rules(rt_);
  }

  [[nodiscard]] const yukiplt_c_rules* raw_plt_rules() const noexcept {
    return yukiconnector_c_borrow_plt_rules_const(rt_);
  }
#endif

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_PLT
  [[nodiscard]] Result<yukiplt_c_image> plt_image_from_handle(yukilinker_c_handle handle) noexcept {
    Result<yukiplt_c_image> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_image_from_handle(rt_, handle, &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  [[nodiscard]] Result<yukiplt_c_image> plt_image_from_id(yukilinker_c_image_id image_id) noexcept {
    Result<yukiplt_c_image> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_image_from_id(rt_, image_id, &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }
#endif

#if YUKICONNECTOR_HAS_IHOOK
  template <typename... Args>
  [[nodiscard]] auto hook_inline(Args&&... args) const noexcept
      -> decltype(inline_install(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return inline_install(std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[nodiscard]] auto hook_inline_closure(Args&&... args) const noexcept
      -> decltype(inline_install_closure(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return inline_install_closure(std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[nodiscard]] auto chain_inline(Args&&... args) const noexcept
      -> decltype(inline_chain_add(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return inline_chain_add(std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[nodiscard]] auto attach_inline(Args&&... args) const noexcept
      -> decltype(inline_attach(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return inline_attach(std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[nodiscard]] auto hook_symbol(Args&&... args) const noexcept
      -> decltype(symbol_install(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return symbol_install(std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[nodiscard]] auto hook_symbol_closure(Args&&... args) const noexcept
      -> decltype(symbol_install_closure(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return symbol_install_closure(std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[nodiscard]] auto chain_symbol(Args&&... args) const noexcept
      -> decltype(symbol_chain_add(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return symbol_chain_add(std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[nodiscard]] auto attach_symbol(Args&&... args) const noexcept
      -> decltype(symbol_attach(std::forward<Args>(args)...)) {
    if (!active()) {
      return {{}, {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0}};
    }
    return symbol_attach(std::forward<Args>(args)...);
  }

#if YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86
  [[nodiscard]] ErrorInfo register_unwind_provider(
      const yukiihook_c_unwind_provider& provider) const noexcept {
    if (!active()) {
      return {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0};
    }
    return ::yukiconnector::register_unwind_provider(provider);
  }

  [[nodiscard]] ErrorInfo register_unwind_provider() const noexcept {
    if (!active()) {
      return {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0};
    }
    return ::yukiconnector::register_unwind_provider();
  }
#endif
#endif

 private:
  yukiconnector_c_runtime* rt_ = nullptr;
};

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK
class LinkerIhookBridge {
 public:
  LinkerIhookBridge() noexcept = default;
  LinkerIhookBridge(const LinkerIhookBridge&) = delete;
  LinkerIhookBridge& operator=(const LinkerIhookBridge&) = delete;

  LinkerIhookBridge(LinkerIhookBridge&& other) noexcept : bridge_(other.bridge_) {
    other.bridge_ = nullptr;
  }
  LinkerIhookBridge& operator=(LinkerIhookBridge&& other) noexcept {
    if (this != &other) {
      (void)detail::retry_transient([this]() noexcept { return unbind(); });
      bridge_ = other.bridge_;
      other.bridge_ = nullptr;
    }
    return *this;
  }

  ~LinkerIhookBridge() {
    (void)detail::retry_transient([this]() noexcept { return unbind(); });
  }

  [[nodiscard]] ErrorInfo bind(yukilinker_c_runtime* linker,
                               bool register_observer = true) noexcept {
    if (bridge_ != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_linker_ihook_bind(linker, register_observer ? 1 : 0, &bridge_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo after_fork_child() noexcept {
    if (bridge_ == nullptr) {
      return {Status::kNotActive, ErrorSource::kConnector, YUKICONNECTOR_C_NOT_ACTIVE, 0, 0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_linker_ihook_after_fork_child(bridge_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo unbind() noexcept {
    if (bridge_ == nullptr) return {};
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    const int32_t rc = yukiconnector_c_linker_ihook_unbind(bridge_, &c_err);
    if (rc == YUKICONNECTOR_C_OK || rc == YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE) {
      bridge_ = nullptr;
    }
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] bool active() const noexcept { return bridge_ != nullptr; }

 private:
  yukiconnector_c_linker_ihook_bridge* bridge_ = nullptr;
};
#endif  // YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
[[nodiscard]] inline Result<yukiihook_c_image_view> view_from_plt_image(
    const yukiplt_c_image& image, const char* name = nullptr,
    uint32_t flags = YUKIIHOOK_C_IMAGE_FLAG_SYSTEM) noexcept {
  Result<yukiihook_c_image_view> out;
  out.value.struct_size = sizeof(out.value);
  const int32_t rc = yukiconnector_c_view_from_plt_image(&image, name, flags, &out.value);
  out.error = {static_cast<Status>(rc),
               rc == YUKICONNECTOR_C_OK ? ErrorSource::kNone : ErrorSource::kConnector, rc, 0, 0};
  return out;
}

class PltClosureHook {
 public:
  PltClosureHook() noexcept = default;
  PltClosureHook(const PltClosureHook&) = delete;
  PltClosureHook& operator=(const PltClosureHook&) = delete;

  ~PltClosureHook() {
    const ErrorInfo err = detail::retry_transient([this]() noexcept { return uninstall(); });
    if (!err.ok() && (state_.plt_handle.token != 0ULL || state_.slot != nullptr)) {
      yukiconnector_c_plt_abandon_closure(&state_);
    }
  }

  [[nodiscard]] ErrorInfo install(const yukiplt_c_image& image,
                                  const yukiplt_c_function_selector& selector, void* replacement,
                                  void* user_data = nullptr,
                                  uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_install_closure(&state_, &image, &selector, replacement, user_data,
                                              slot_flags, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  template <typename Fn,
            std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                             int> = 0>
  [[nodiscard]] ErrorInfo install(const yukiplt_c_image& image,
                                  const yukiplt_c_function_selector& selector, Fn replacement,
                                  void* user_data = nullptr,
                                  uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    return install(image, selector, detail::fn_to_void(replacement), user_data, slot_flags);
  }

  [[nodiscard]] ErrorInfo install_named(
      const yukiplt_c_named_image& named_image, const yukiplt_c_function_selector& selector,
      void* replacement, void* user_data = nullptr,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_install_closure_named(&state_, &named_image, &selector, replacement,
                                                    user_data, slot_flags, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  template <typename Fn,
            std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                             int> = 0>
  [[nodiscard]] ErrorInfo install_named(
      const yukiplt_c_named_image& named_image, const yukiplt_c_function_selector& selector,
      Fn replacement, void* user_data = nullptr,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    return install_named(named_image, selector, detail::fn_to_void(replacement), user_data,
                         slot_flags);
  }

  [[nodiscard]] ErrorInfo install_soname(
      const char* soname, const char* symbol, void* replacement, void* user_data = nullptr,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_install_closure_soname(&state_, soname, symbol, replacement,
                                                     user_data, slot_flags, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  template <typename Fn,
            std::enable_if_t<std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>,
                             int> = 0>
  [[nodiscard]] ErrorInfo install_soname(
      const char* soname, const char* symbol, Fn replacement, void* user_data = nullptr,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    return install_soname(soname, symbol, detail::fn_to_void(replacement), user_data, slot_flags);
  }

  template <typename Fn = void*>
  [[nodiscard]] Fn load_original() const noexcept {
    return reinterpret_cast<Fn>(
        reinterpret_cast<uintptr_t>(yukiconnector_c_plt_closure_load_original(&state_)));
  }

  [[nodiscard]] ErrorInfo uninstall() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_uninstall_closure(&state_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  void abandon() noexcept {
    yukiconnector_c_plt_abandon_closure(&state_);
    abandoned_ = true;
  }

  [[nodiscard]] bool active() const noexcept {
    return __atomic_load_n(&state_.active, __ATOMIC_ACQUIRE) != 0;
  }
  [[nodiscard]] const yukiihook_c_slot_interceptor* slot() const noexcept { return state_.slot; }
  [[nodiscard]] yukiplt_c_error last_plt_error() const noexcept { return state_.last_plt_error; }

 private:
  yukiconnector_c_plt_closure_hook state_{};
  bool abandoned_ = false;
};

class PltChain {
 public:
  PltChain() noexcept = default;
  PltChain(const PltChain&) = delete;
  PltChain& operator=(const PltChain&) = delete;

  ~PltChain() {
    const ErrorInfo err = detail::retry_transient([this]() noexcept { return destroy(); });
    if (!err.ok() && (state_.plt_handle.token != 0ULL || state_.slot != nullptr)) {
      yukiconnector_c_plt_chain_abandon(&state_);
    }
  }

  [[nodiscard]] ErrorInfo create(const yukiplt_c_image& image,
                                 const yukiplt_c_function_selector& selector,
                                 uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_chain_create(&state_, &image, &selector, slot_flags, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo create_named(
      const yukiplt_c_named_image& named_image, const yukiplt_c_function_selector& selector,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_chain_create_named(&state_, &named_image, &selector, slot_flags,
                                                 &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo create_soname(
      const char* soname, const char* symbol,
      uint32_t slot_flags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_chain_create_soname(&state_, soname, symbol, slot_flags, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] Result<yukiihook_c_chain_node*> add(void* replacement, void* user_data = nullptr,
                                                    uint32_t node_flags = 0U,
                                                    void** out_next = nullptr) noexcept {
    Result<yukiihook_c_chain_node*> out;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_chain_add(&state_, replacement, user_data, node_flags, out_next,
                                        &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  template <typename ReplFn, typename SlotFn,
            std::enable_if_t<detail::kSameFnSignatureIgnoreNoexceptV<ReplFn, SlotFn>, int> = 0>
  [[nodiscard]] Result<yukiihook_c_chain_node*> add(ReplFn replacement,
                                                    yukiihook::OriginalSlot<SlotFn>* next_slot,
                                                    void* user_data = nullptr,
                                                    uint32_t node_flags = 0U) noexcept {
    return add(detail::fn_to_void(replacement), user_data, node_flags,
               next_slot != nullptr ? next_slot->output_address() : nullptr);
  }

  template <typename ReplFn, std::enable_if_t<std::is_pointer_v<ReplFn> &&
                                                  std::is_function_v<std::remove_pointer_t<ReplFn>>,
                                              int> = 0>
  [[nodiscard]] Result<yukiihook_c_chain_node*> add(ReplFn replacement, std::nullptr_t,
                                                    void* user_data = nullptr,
                                                    uint32_t node_flags = 0U) noexcept {
    return add(detail::fn_to_void(replacement), user_data, node_flags, nullptr);
  }

  [[nodiscard]] ErrorInfo remove(yukiihook_c_chain_node* node) noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_chain_remove(&state_, node, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo destroy() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_chain_destroy(&state_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  void abandon() noexcept {
    yukiconnector_c_plt_chain_abandon(&state_);
    abandoned_ = true;
  }

  [[nodiscard]] bool active() const noexcept {
    return __atomic_load_n(&state_.active, __ATOMIC_ACQUIRE) != 0;
  }
  [[nodiscard]] const yukiihook_c_slot_interceptor* slot() const noexcept { return state_.slot; }
  [[nodiscard]] yukiplt_c_error last_plt_error() const noexcept { return state_.last_plt_error; }

 private:
  yukiconnector_c_plt_chain state_{};
  bool abandoned_ = false;
};

class PltListenerHub {
 public:
  PltListenerHub() noexcept = default;
  PltListenerHub(const PltListenerHub&) = delete;
  PltListenerHub& operator=(const PltListenerHub&) = delete;

  ~PltListenerHub() {
    const ErrorInfo err = detail::retry_transient([this]() noexcept { return destroy(); });
    if (!err.ok() && (state_.plt_handle.token != 0ULL || state_.slot != nullptr)) {
      yukiconnector_c_plt_listener_abandon(&state_);
    }
  }

  [[nodiscard]] ErrorInfo create(const yukiplt_c_image& image,
                                 const yukiplt_c_function_selector& selector,
                                 uint32_t slot_flags = 0U) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_listener_create(&state_, &image, &selector, slot_flags, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo create_named(const yukiplt_c_named_image& named_image,
                                       const yukiplt_c_function_selector& selector,
                                       uint32_t slot_flags = 0U) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_listener_create_named(&state_, &named_image, &selector, slot_flags,
                                                    &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo create_soname(const char* soname, const char* symbol,
                                        uint32_t slot_flags = 0U) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_listener_create_soname(&state_, soname, symbol, slot_flags, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] Result<yukiihook_c_listener*> add(
      const yukiihook::InvocationListener& listener) noexcept {
    Result<yukiihook_c_listener*> out;
    yukiihook_c_invocation_listener c_spec{};
    c_spec.struct_size = sizeof(c_spec);
    c_spec.flags = listener.flags;
    c_spec.on_enter = listener.on_enter;
    c_spec.on_leave = listener.on_leave;
    c_spec.user_data = listener.user_data;
    c_spec.target_tid = listener.target_tid;
    c_spec.reserved = 0U;
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_listener_add(&state_, &c_spec, &out.value, &c_err);
    out.error = ErrorInfo::from_c(c_err);
    return out;
  }

  [[nodiscard]] ErrorInfo remove(yukiihook_c_listener* listener) noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_listener_remove(&state_, listener, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  [[nodiscard]] ErrorInfo destroy() noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_plt_listener_destroy(&state_, &c_err);
    return ErrorInfo::from_c(c_err);
  }

  void abandon() noexcept {
    yukiconnector_c_plt_listener_abandon(&state_);
    abandoned_ = true;
  }

  [[nodiscard]] bool active() const noexcept {
    return __atomic_load_n(&state_.active, __ATOMIC_ACQUIRE) != 0;
  }
  [[nodiscard]] const yukiihook_c_slot_interceptor* slot() const noexcept { return state_.slot; }
  [[nodiscard]] yukiplt_c_error last_plt_error() const noexcept { return state_.last_plt_error; }

 private:
  yukiconnector_c_plt_listener_hub state_{};
  bool abandoned_ = false;
};

class HybridHook {
 public:
  HybridHook() noexcept = default;
  HybridHook(const HybridHook&) = delete;
  HybridHook& operator=(const HybridHook&) = delete;

  ~HybridHook() {
    const ErrorInfo err = detail::retry_transient(
        [this]() noexcept { return uninstall(yukiihook::UnhookMode::kRestoreBytes); });
    if (err.status == Status::kPatchRejected && is_inline()) {
      (void)detail::retry_transient([this]() noexcept {
        return uninstall(yukiihook::UnhookMode::kBypassOnForeignOverwrite);
      });
    }
    if (active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr ||
        state_.inline_hook != nullptr) {
      abandon();
    }
  }

  [[nodiscard]] ErrorInfo install(const yukiplt_c_image* caller_image,
                                  const yukiplt_c_function_selector* selector,
                                  void* fallback_inline_target, void* replacement,
                                  void* user_data = nullptr, uint32_t slot_flags = 0U,
                                  const yukiihook::InstallOptions& inline_options = {}) noexcept {
    if (abandoned_ || active() || state_.plt_handle.token != 0ULL || state_.slot != nullptr ||
        state_.inline_hook != nullptr) {
      return {Status::kAlreadyActive, ErrorSource::kConnector, YUKICONNECTOR_C_ALREADY_ACTIVE, 0,
              0};
    }
    yukiihook_c_install_options c_opts{};
    yukiihook_c_patch_backend c_override{};
    yukiihook_c_install_diagnostics c_diag{};
    yukiihook::detail::fill_c_options(inline_options, &c_opts, &c_override, &c_diag);
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_hybrid_install(&state_, caller_image, selector, fallback_inline_target,
                                         replacement, user_data, slot_flags, &c_opts, &c_err);
    if (inline_options.diagnostics != nullptr &&
        (c_diag.error != YUKIIHOOK_C_SUCCESS || c_diag.stage != YUKIIHOOK_C_STAGE_NONE ||
         c_diag.selected_path != YUKIIHOOK_C_PATH_NONE ||
         (c_err.status == YUKICONNECTOR_C_OK &&
          __atomic_load_n(&state_.mode, __ATOMIC_ACQUIRE) == YUKICONNECTOR_C_HYBRID_INLINE))) {
      *inline_options.diagnostics = yukiihook::InstallDiagnostics::from_c(c_diag);
    }
    return ErrorInfo::from_c(c_err);
  }

  template <
      typename TargetFn, typename ReplFn,
      std::enable_if_t<
          (std::is_same_v<TargetFn, void*> || std::is_same_v<TargetFn, std::nullptr_t> ||
           (std::is_pointer_v<TargetFn> && std::is_function_v<std::remove_pointer_t<TargetFn>>)) &&
              (std::is_same_v<ReplFn, void*> ||
               (std::is_pointer_v<ReplFn> && std::is_function_v<std::remove_pointer_t<ReplFn>>)) &&
              ((std::is_pointer_v<TargetFn> &&
                std::is_function_v<std::remove_pointer_t<TargetFn>>) ||
               (std::is_pointer_v<ReplFn> && std::is_function_v<std::remove_pointer_t<ReplFn>>)),
          int> = 0>
  [[nodiscard]] ErrorInfo install(const yukiplt_c_image* caller_image,
                                  const yukiplt_c_function_selector* selector,
                                  TargetFn fallback_inline_target, ReplFn replacement,
                                  void* user_data = nullptr, uint32_t slot_flags = 0U,
                                  const yukiihook::InstallOptions& inline_options = {}) noexcept {
    void* raw_target = nullptr;
    if constexpr (std::is_same_v<TargetFn, void*>) {
      raw_target = fallback_inline_target;
    } else if constexpr (!std::is_same_v<TargetFn, std::nullptr_t>) {
      raw_target = detail::fn_to_void(fallback_inline_target);
    }
    void* raw_repl = nullptr;
    if constexpr (std::is_same_v<ReplFn, void*>) {
      raw_repl = replacement;
    } else {
      raw_repl = detail::fn_to_void(replacement);
    }
    return install(caller_image, selector, raw_target, raw_repl, user_data, slot_flags,
                   inline_options);
  }

  template <typename Fn = void*>
  [[nodiscard]] Fn load_original() const noexcept {
    return reinterpret_cast<Fn>(
        reinterpret_cast<uintptr_t>(yukiconnector_c_hybrid_load_original(&state_)));
  }

  [[nodiscard]] ErrorInfo uninstall(
      yukiihook::UnhookMode inline_mode = yukiihook::UnhookMode::kRestoreBytes) noexcept {
    yukiconnector_c_error_info c_err{};
    yukiconnector_c_error_info_init(&c_err);
    (void)yukiconnector_c_hybrid_uninstall(&state_, static_cast<uint32_t>(inline_mode), &c_err);
    return ErrorInfo::from_c(c_err);
  }

  void abandon() noexcept {
    yukiconnector_c_hybrid_abandon(&state_);
    abandoned_ = true;
  }

  [[nodiscard]] bool active() const noexcept {
    return __atomic_load_n(&state_.mode, __ATOMIC_ACQUIRE) != YUKICONNECTOR_C_HYBRID_NONE;
  }
  [[nodiscard]] bool is_plt() const noexcept {
    return __atomic_load_n(&state_.mode, __ATOMIC_ACQUIRE) == YUKICONNECTOR_C_HYBRID_PLT;
  }
  [[nodiscard]] bool is_inline() const noexcept {
    return __atomic_load_n(&state_.mode, __ATOMIC_ACQUIRE) == YUKICONNECTOR_C_HYBRID_INLINE;
  }
  [[nodiscard]] const yukiihook_c_slot_interceptor* slot() const noexcept { return state_.slot; }
  [[nodiscard]] const yukiihook_c_hook* inline_hook() const noexcept { return state_.inline_hook; }
  [[nodiscard]] yukiplt_c_error last_plt_error() const noexcept { return state_.last_plt_error; }

 private:
  yukiconnector_c_hybrid_hook state_{};
  bool abandoned_ = false;
};
#endif  // YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK

[[nodiscard]] inline ErrorInfo trim_idle_storage() noexcept {
  yukiconnector_c_error_info c_err{};
  yukiconnector_c_error_info_init(&c_err);
  (void)yukiconnector_c_trim_idle_storage(&c_err);
  return ErrorInfo::from_c(c_err);
}

#if YUKICONNECTOR_HAS_PLT
namespace stealth {

enum class Access : uint32_t {
  Install = YUKICONNECTOR_C_STEALTH_INSTALL,
  Recover = YUKICONNECTOR_C_STEALTH_RECOVER,
  Retire = YUKICONNECTOR_C_STEALTH_RETIRE,
  Fork = YUKICONNECTOR_C_STEALTH_FORK,
};

class Operation {
 public:
  explicit Operation(Access access = Access::Install) noexcept
      : acquired_(yukiconnector_c_stealth_operation_enter(static_cast<uint32_t>(access)) != 0) {}
  ~Operation() {
    if (acquired_) yukiconnector_c_stealth_operation_leave();
  }
  void seal() const noexcept {
    if (acquired_) yukiconnector_c_stealth_operation_seal();
  }
  Operation(const Operation&) = delete;
  Operation& operator=(const Operation&) = delete;
  [[nodiscard]] explicit operator bool() const noexcept { return acquired_; }

 private:
  bool acquired_ = false;
};

class ExternalScope {
 public:
  explicit ExternalScope(unsigned timeout_ms = 5000U) noexcept {
    (void)yukiconnector_c_stealth_external_enter(static_cast<uint32_t>(timeout_ms), &owner_,
                                                 &error_);
  }
  ~ExternalScope() {
    if (owner_ != 0) yukiconnector_c_stealth_external_leave(owner_);
  }
  ExternalScope(const ExternalScope&) = delete;
  ExternalScope& operator=(const ExternalScope&) = delete;
  ExternalScope(ExternalScope&&) = delete;
  ExternalScope& operator=(ExternalScope&&) = delete;
  [[nodiscard]] explicit operator bool() const noexcept { return error_ == 0; }
  [[nodiscard]] int error() const noexcept { return error_; }

 private:
  int owner_ = 0;
  int error_ = 0;
};

[[nodiscard]] inline bool dispatch_allowed() noexcept {
  return yukiconnector_c_stealth_dispatch_allowed() != 0;
}

inline void set_recovery(int& owner_pending, bool pending) noexcept {
  yukiconnector_c_stealth_set_recovery(&owner_pending, pending ? 1 : 0);
}

// Callers sharing a bool flag across threads must serialize externally; prefer int& overload.
inline void set_recovery(bool& owner_pending, bool pending) noexcept {
  int flag = owner_pending ? 1 : 0;
  yukiconnector_c_stealth_set_recovery(&flag, pending ? 1 : 0);
  owner_pending = flag != 0;
}

[[nodiscard]] inline bool recovery_pending() noexcept {
  return yukiconnector_c_stealth_recovery_pending() != 0;
}

[[nodiscard]] inline bool retirement_window_ready(bool private_tsd_live) noexcept {
  return yukiconnector_c_stealth_retirement_window_ready(private_tsd_live ? 1 : 0) != 0;
}

inline void invalidate_fork_cache() noexcept { yukiconnector_c_stealth_invalidate_fork_cache(); }

[[nodiscard]] inline bool cache_window_active() noexcept {
  return yukiconnector_c_stealth_cache_window_active() != 0;
}

#if !defined(YUKICONNECTOR_NO_PLT_CPP_STL)
// Call and use maps_cache() / capture_maps() only while holding a stealth::Operation.
[[nodiscard]] inline yukiplt::MapsCache& maps_cache() noexcept {
  return *static_cast<yukiplt::MapsCache*>(yukiconnector_c_stealth_maps_cache_opaque());
}

[[nodiscard]] inline yukiplt::Error capture_maps() noexcept {
  yukiplt_c_error err{};
  (void)yukiconnector_c_stealth_capture_maps(&err);
  return {static_cast<yukiplt::ErrorCode>(err.code), err.sys_errno};
}

[[nodiscard]] inline yukiplt::Error unhook(yukiplt::HookHandle& handle,
                                           yukiplt::SlotReport* slots = nullptr, size_t count = 0U,
                                           yukiplt::OperationDiagnostic* diagnostic = nullptr) {
  if (!cache_window_active()) return yukiplt::unhook_diagnosed(handle, slots, count, diagnostic);
  const yukiplt::Error error =
      yukiplt::unhook_cached(maps_cache(), handle, slots, count, diagnostic);
  if (!error.ok()) {
    invalidate_fork_cache();
    if (handle.valid()) return yukiplt::unhook_diagnosed(handle, slots, count, diagnostic);
  }
  return error;
}

[[nodiscard]] inline yukiplt::Error rebind(yukiplt::HookHandle& handle, void* replacement,
                                           void** out_previous = nullptr,
                                           yukiplt::SlotReport* slots = nullptr, size_t count = 0U,
                                           yukiplt::OperationDiagnostic* diagnostic = nullptr) {
  if (!cache_window_active()) {
    return yukiplt::rebind_diagnosed(handle, replacement, out_previous, slots, count, diagnostic);
  }
  yukiplt::OperationDiagnostic local_diag{};
  yukiplt::OperationDiagnostic* const diag_ptr = diagnostic != nullptr ? diagnostic : &local_diag;
  const yukiplt::Error error = yukiplt::rebind_cached(maps_cache(), handle, replacement,
                                                      out_previous, slots, count, diag_ptr);
  if (!error.ok()) {
    const bool cache_error = diag_ptr->cause == yukiplt::ErrorCause::kCacheInvalid ||
                             diag_ptr->cause == yukiplt::ErrorCause::kCacheConflict ||
                             diag_ptr->cause == yukiplt::ErrorCause::kMapsCoverage ||
                             (error.code == yukiplt::ErrorCode::kPermissionDenied &&
                              ((diag_ptr->cause == yukiplt::ErrorCause::kVmaPolicy &&
                                diag_ptr->stage == yukiplt::OperationStage::kPrepare) ||
                               diag_ptr->stage == yukiplt::OperationStage::kRaise));
    if (cache_error || error.code == yukiplt::ErrorCode::kIndeterminate ||
        error.code == yukiplt::ErrorCode::kPermissionDenied ||
        error.code == yukiplt::ErrorCode::kImageInvalidated) {
      invalidate_fork_cache();
    }
    if (cache_error && handle.valid()) {
      return yukiplt::rebind_diagnosed(handle, replacement, out_previous, slots, count, diagnostic);
    }
  }
  return error;
}
#endif  // !defined(YUKICONNECTOR_NO_PLT_CPP_STL)

[[nodiscard]] inline bool shutdown(yukiconnector_c_runtime* rt,
                                   bool destroy_runtime = false) noexcept {
  return yukiconnector_c_stealth_shutdown(rt, destroy_runtime ? 1 : 0) != 0;
}

inline void set_underlying_fork(yukiconnector_c_fork_fn fn) noexcept {
  yukiconnector_c_stealth_set_underlying_fork(fn);
}

[[nodiscard]] inline yukiconnector_c_fork_fn underlying_fork() noexcept {
  return yukiconnector_c_stealth_underlying_fork();
}

[[nodiscard]] inline pid_t fork_process(
    yukiconnector_c_runtime* rt, yukiconnector_c_fork_fn original,
    const yukiconnector_c_stealth_fork_hooks* hooks = nullptr) noexcept {
  return yukiconnector_c_stealth_fork(rt, original, hooks);
}

}  // namespace stealth

namespace unwind_bridge {

using Config = yukiconnector_c_unwind_bridge_config;
using Binding = yukiconnector_c_unwind_binding;

[[nodiscard]] inline bool configure(const Config& cfg) noexcept {
  return yukiconnector_c_unwind_bridge_configure(&cfg) != 0;
}

[[nodiscard]] inline bool attach(const void* module_anchor, Binding* binding) noexcept {
  return yukiconnector_c_unwind_bridge_attach(module_anchor, binding) != 0;
}

[[nodiscard]] inline bool detach(Binding& binding) noexcept {
  return yukiconnector_c_unwind_bridge_detach(&binding) != 0;
}

[[nodiscard]] inline bool recover() noexcept {
  return yukiconnector_c_unwind_bridge_recover() != 0;
}

[[nodiscard]] inline bool has_active_hooks() noexcept {
  return yukiconnector_c_unwind_bridge_has_active_hooks() != 0;
}

inline void trim_idle_storage() noexcept { yukiconnector_c_unwind_bridge_trim_idle_storage(); }

}  // namespace unwind_bridge
#endif  // YUKICONNECTOR_HAS_PLT

}  // namespace yukiconnector

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC visibility pop
#endif

#endif  // YUKICONNECTOR_HPP_
