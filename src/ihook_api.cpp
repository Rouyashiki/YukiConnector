// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include "internal.hpp"

#if YUKICONNECTOR_HAS_IHOOK

namespace yukiconnector::internal {
namespace {

uint32_t g_active_connector_symbol_hooks = 0U;

void note_symbol_hook_installed(int32_t rc) noexcept {
  if (rc == YUKICONNECTOR_C_OK) {
    (void)__atomic_fetch_add(&g_active_connector_symbol_hooks, 1U, __ATOMIC_RELEASE);
  }
}

void note_symbol_hook_uninstalled(int32_t rc) noexcept {
  if (rc != YUKIIHOOK_C_SUCCESS) return;
  uint32_t cur = __atomic_load_n(&g_active_connector_symbol_hooks, __ATOMIC_RELAXED);
  while (cur != 0U && !__atomic_compare_exchange_n(&g_active_connector_symbol_hooks, &cur, cur - 1U,
                                                   false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
  }
}

[[nodiscard]] bool prepare_forwarded_install_opts(const yukiihook_c_install_options* in_opts,
                                                  yukiihook_c_install_options* out_opts,
                                                  yukiihook_c_install_diagnostics* local_diag,
                                                  bool* has_caller_diag) noexcept {
  yukiihook_c_install_options_init(out_opts);
  std::memset(local_diag, 0, sizeof(*local_diag));
  local_diag->struct_size = sizeof(*local_diag);
  *has_caller_diag = false;

  if (in_opts != nullptr) {
    const size_t base_v1_sz = offsetof(yukiihook_c_install_options, diagnostics);
    if (in_opts->struct_size != base_v1_sz &&
        in_opts->struct_size != sizeof(yukiihook_c_install_options)) {
      return false;
    }
    std::memcpy(out_opts, in_opts, in_opts->struct_size);
    out_opts->struct_size = static_cast<uint32_t>(sizeof(*out_opts));
  }
  if (out_opts->diagnostics != nullptr) {
    if (out_opts->diagnostics->struct_size != sizeof(yukiihook_c_install_diagnostics)) {
      return false;
    }
    *has_caller_diag = true;
  } else {
    out_opts->diagnostics = local_diag;
  }
  return true;
}

template <typename Fn>
int32_t forward_inline_op(const yukiihook_c_install_options* options,
                          yukiconnector_c_error_info* out_err, Fn&& op) noexcept {
  yukiihook_c_install_options eff_opts{};
  yukiihook_c_install_diagnostics local_diag{};
  bool caller_diag = false;
  if (!prepare_forwarded_install_opts(options, &eff_opts, &local_diag, &caller_diag)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  const int32_t rc = op(&eff_opts);
  const uint32_t stage = caller_diag ? eff_opts.diagnostics->stage : local_diag.stage;
  return set_ihook_error(out_err, rc, stage);
}

template <typename Fn>
int32_t forward_symbol_op(const yukiihook_c_symbol_hook_options* options, uint32_t extra_flags,
                          yukiconnector_c_error_info* out_err, Fn&& op) noexcept {
  yukiihook_c_symbol_hook_options eff_sym{};
  yukiihook_c_symbol_hook_options_init(&eff_sym);
  if (options != nullptr) {
    const size_t base_v1_sym_sz = offsetof(yukiihook_c_symbol_hook_options, sym_version);
    if (options->struct_size != base_v1_sym_sz &&
        options->struct_size != sizeof(yukiihook_c_symbol_hook_options)) {
      return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
    }
    std::memcpy(&eff_sym, options, options->struct_size);
    eff_sym.struct_size = static_cast<uint32_t>(sizeof(eff_sym));
  }
  eff_sym.flags |= extra_flags;

  yukiihook_c_install_options eff_inst{};
  yukiihook_c_install_diagnostics local_diag{};
  bool caller_diag = false;
  if (!prepare_forwarded_install_opts(eff_sym.install_options, &eff_inst, &local_diag,
                                      &caller_diag)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  eff_sym.install_options = &eff_inst;
  const int32_t rc = op(&eff_sym);
  const uint32_t stage = caller_diag ? eff_inst.diagnostics->stage : local_diag.stage;
  return set_ihook_error(out_err, rc, stage);
}

}  // namespace
uint32_t active_connector_symbol_hooks() noexcept {
  return __atomic_load_n(&g_active_connector_symbol_hooks, __ATOMIC_ACQUIRE);
}

}  // namespace yukiconnector::internal

extern "C" int32_t yukiconnector_c_inline_install(void* target, void* replacement,
                                                  const yukiihook_c_install_options* options,
                                                  void** out_original, yukiihook_c_hook** out_hook,
                                                  yukiconnector_c_error_info* out_err) noexcept {
  if (out_original != nullptr) *out_original = nullptr;
  if (out_hook != nullptr) *out_hook = nullptr;
  return yukiconnector::internal::forward_inline_op(
      options, out_err, [&](const yukiihook_c_install_options* eff) noexcept {
        return yukiihook_c_hook_install(target, replacement, eff, out_original, out_hook);
      });
}

extern "C" int32_t yukiconnector_c_inline_install_closure(
    void* target, void* replacement, void* user_data, const yukiihook_c_install_options* options,
    void** out_original, yukiihook_c_hook** out_hook,
    yukiconnector_c_error_info* out_err) noexcept {
  if (out_original != nullptr) *out_original = nullptr;
  if (out_hook != nullptr) *out_hook = nullptr;
  return yukiconnector::internal::forward_inline_op(
      options, out_err, [&](const yukiihook_c_install_options* eff) noexcept {
        return yukiihook_c_hook_install_closure(target, replacement, user_data, eff, out_original,
                                                out_hook);
      });
}

extern "C" int32_t yukiconnector_c_inline_uninstall(yukiihook_c_hook* hook, uint32_t unhook_mode,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_ihook_error(out_err,
                                                  yukiihook_c_hook_uninstall(hook, unhook_mode));
}

extern "C" int32_t yukiconnector_c_inline_chain_add(void* target, void* replacement,
                                                    void* user_data,
                                                    const yukiihook_c_install_options* options,
                                                    void** out_next_callable,
                                                    yukiihook_c_chain_node** out_node,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  if (out_next_callable != nullptr) *out_next_callable = nullptr;
  if (out_node != nullptr) *out_node = nullptr;
  return yukiconnector::internal::forward_inline_op(
      options, out_err, [&](const yukiihook_c_install_options* eff) noexcept {
        return yukiihook_c_chain_hook_closure(target, replacement, user_data, eff,
                                              out_next_callable, out_node);
      });
}

extern "C" int32_t yukiconnector_c_inline_chain_remove(
    yukiihook_c_chain_node* node, uint32_t unhook_mode,
    yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_ihook_error(out_err,
                                                  yukiihook_c_chain_unhook_node(node, unhook_mode));
}

extern "C" int32_t yukiconnector_c_inline_chain_hook(void* target, void* replacement,
                                                     const yukiihook_c_install_options* options,
                                                     void** out_original,
                                                     yukiconnector_c_error_info* out_err) noexcept {
  const bool preserve_orig =
      out_original != nullptr && options != nullptr &&
      ((options->struct_size >=
            offsetof(yukiihook_c_install_options, pre_publish_trampoline_slot) + sizeof(void**) &&
        options->pre_publish_trampoline_slot == out_original) ||
       (options->struct_size >=
            offsetof(yukiihook_c_install_options, pre_publish_entry_slot) + sizeof(void**) &&
        options->pre_publish_entry_slot == out_original));
  if (out_original != nullptr && !preserve_orig) *out_original = nullptr;
  return yukiconnector::internal::forward_inline_op(
      options, out_err, [&](const yukiihook_c_install_options* eff) noexcept {
        return yukiihook_c_chain_hook(target, replacement, eff, out_original);
      });
}

extern "C" int32_t yukiconnector_c_inline_chain_unhook(
    void* target, void* replacement, uint32_t unhook_mode,
    yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_ihook_error(
      out_err, yukiihook_c_chain_unhook(target, replacement, unhook_mode));
}

extern "C" int yukiconnector_c_inline_drain_and_check_idle(int single_threaded) noexcept {
  yukiihook_c_drain_retired(single_threaded != 0 ? 1 : 0);
  return yukiihook_c_is_idle() != 0 ? 1 : 0;
}

extern "C" int32_t yukiconnector_c_inline_attach(void* target,
                                                 const yukiihook_c_invocation_listener* listener,
                                                 const yukiihook_c_install_options* options,
                                                 yukiihook_c_listener** out_listener,
                                                 yukiconnector_c_error_info* out_err) noexcept {
  if (out_listener != nullptr) *out_listener = nullptr;
  return yukiconnector::internal::forward_inline_op(
      options, out_err, [&](const yukiihook_c_install_options* eff) noexcept {
        return yukiihook_c_attach(target, listener, eff, out_listener);
      });
}

extern "C" int32_t yukiconnector_c_inline_detach(yukiihook_c_listener* listener,
                                                 uint32_t unhook_mode,
                                                 yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_ihook_error(out_err,
                                                  yukiihook_c_detach(listener, unhook_mode));
}

extern "C" int32_t yukiconnector_c_symbol_install(const char* lib_name, const char* sym_name,
                                                  void* replacement,
                                                  const yukiihook_c_symbol_hook_options* options,
                                                  void** out_original,
                                                  yukiihook_c_symbol_hook** out_handle,
                                                  yukiconnector_c_error_info* out_err) noexcept {
  if (out_original != nullptr) *out_original = nullptr;
  if (out_handle != nullptr) *out_handle = nullptr;
  const int32_t rc = yukiconnector::internal::forward_symbol_op(
      options, 0U, out_err, [&](const yukiihook_c_symbol_hook_options* eff) noexcept {
        return yukiihook_c_symbol_hook_install(lib_name, sym_name, replacement, eff, out_original,
                                               out_handle);
      });
  yukiconnector::internal::note_symbol_hook_installed(rc);
  return rc;
}

extern "C" int32_t yukiconnector_c_symbol_install_closure(
    const char* lib_name, const char* sym_name, void* replacement, void* user_data,
    const yukiihook_c_symbol_hook_options* options, void** out_original,
    yukiihook_c_symbol_hook** out_handle, yukiconnector_c_error_info* out_err) noexcept {
  if (out_original != nullptr) *out_original = nullptr;
  if (out_handle != nullptr) *out_handle = nullptr;
  const int32_t rc = yukiconnector::internal::forward_symbol_op(
      options, 0U, out_err, [&](const yukiihook_c_symbol_hook_options* eff) noexcept {
        return yukiihook_c_symbol_hook_install_closure(lib_name, sym_name, replacement, user_data,
                                                       eff, out_original, out_handle);
      });
  yukiconnector::internal::note_symbol_hook_installed(rc);
  return rc;
}

extern "C" int32_t yukiconnector_c_symbol_chain_add(const char* lib_name, const char* sym_name,
                                                    void* replacement, void* user_data,
                                                    const yukiihook_c_symbol_hook_options* options,
                                                    void** out_next_callable,
                                                    yukiihook_c_symbol_hook** out_handle,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  if (out_next_callable != nullptr) *out_next_callable = nullptr;
  if (out_handle != nullptr) *out_handle = nullptr;
  const int32_t rc = yukiconnector::internal::forward_symbol_op(
      options, YUKIIHOOK_C_SYM_HOOK_CHAIN, out_err,
      [&](const yukiihook_c_symbol_hook_options* eff) noexcept {
        return user_data != nullptr
                   ? yukiihook_c_symbol_hook_install_closure(lib_name, sym_name, replacement,
                                                             user_data, eff, out_next_callable,
                                                             out_handle)
                   : yukiihook_c_symbol_hook_install(lib_name, sym_name, replacement, eff,
                                                     out_next_callable, out_handle);
      });
  yukiconnector::internal::note_symbol_hook_installed(rc);
  return rc;
}

extern "C" int32_t yukiconnector_c_symbol_attach(const char* lib_name, const char* sym_name,
                                                 const yukiihook_c_invocation_listener* listener,
                                                 const yukiihook_c_symbol_hook_options* options,
                                                 yukiihook_c_symbol_hook** out_handle,
                                                 yukiconnector_c_error_info* out_err) noexcept {
  if (out_handle != nullptr) *out_handle = nullptr;
  const int32_t rc = yukiconnector::internal::forward_symbol_op(
      options, 0U, out_err, [&](const yukiihook_c_symbol_hook_options* eff) noexcept {
        return yukiihook_c_symbol_attach(lib_name, sym_name, listener, eff, out_handle);
      });
  yukiconnector::internal::note_symbol_hook_installed(rc);
  return rc;
}

extern "C" int32_t yukiconnector_c_symbol_uninstall(yukiihook_c_symbol_hook* handle,
                                                    uint32_t unhook_mode,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  const int32_t ih_rc = yukiihook_c_symbol_hook_uninstall(handle, unhook_mode);
  yukiconnector::internal::note_symbol_hook_uninstalled(ih_rc);
  return yukiconnector::internal::set_ihook_error(out_err, ih_rc);
}

extern "C" int32_t yukiconnector_c_resolve_image_symbol(
    const yukiihook_c_image_view* view, const char* sym_name, const char* sym_version,
    uint32_t flags, yukiihook_c_symbol_info* out_info,
    yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_ihook_error(
      out_err, yukiihook_c_resolve_image_symbol(view, sym_name, sym_version, flags, out_info));
}

extern "C" int32_t yukiconnector_c_enumerate_image_symbols(
    const yukiihook_c_image_view* view, uint32_t resolve_flags, yukiihook_c_symbol_visit_fn visitor,
    void* user_data, yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_ihook_error(
      out_err, yukiihook_c_enumerate_image_symbols(view, resolve_flags, visitor, user_data));
}

#if YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86
extern "C" int32_t yukiconnector_c_register_unwind_provider(
    const yukiihook_c_unwind_provider* provider, yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_ihook_error(out_err,
                                                  yukiihook_c_register_unwind_provider(provider));
}
#endif

#else

namespace yukiconnector::internal {
int ihook_api_tu_anchor_ = 0;
}  // namespace yukiconnector::internal

#endif  // YUKICONNECTOR_HAS_IHOOK
