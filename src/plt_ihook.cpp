// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include "internal.hpp"

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK

#include <fcntl.h>

namespace yukiconnector::internal {

namespace {

[[nodiscard]] bool can_fallback_inline(uint32_t plt_code) noexcept {
  return plt_code == YUKIPLT_C_SYMBOL_NOT_FOUND || plt_code == YUKIPLT_C_NO_HASH_TABLE ||
         plt_code == YUKIPLT_C_UNSUPPORTED_RELOCATION || plt_code == YUKIPLT_C_PERMISSION_DENIED;
}

[[nodiscard]] bool slot_addr_readable(uintptr_t addr) noexcept {
  ErrnoGuard errno_guard;
  if (addr == 0U || (addr % sizeof(void*)) != 0U || addr > UINTPTR_MAX - sizeof(void*)) {
    return false;
  }
  int fd = -1;
  do {
#ifdef O_CLOEXEC
    fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
#else
    fd = open("/proc/self/maps", O_RDONLY);
#endif
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return false;

  const uintptr_t want_end = addr + sizeof(void*);
  bool readable = false;
  char buf[2048];
  char line[128];
  size_t line_len = 0U;
  bool discard = false;

  for (;;) {
    ssize_t n = -1;
    do {
      n = read(fd, buf, sizeof(buf));
    } while (n < 0 && errno == EINTR);
    if (n <= 0) break;
    for (ssize_t i = 0; i < n; ++i) {
      const char ch = buf[i];
      if (ch == '\n') {
        line[line_len] = '\0';
        const char* p = line;
        uint64_t lo = 0ULL;
        uint64_t hi = 0ULL;
        bool ok_lo = false;
        bool ok_hi = false;
        auto parse_hex = [](const char*& s, char delim, uint64_t& val) noexcept -> bool {
          bool any = false;
          while (*s != '\0' && *s != delim) {
            unsigned d = 0U;
            if (*s >= '0' && *s <= '9')
              d = static_cast<unsigned>(*s - '0');
            else if (*s >= 'a' && *s <= 'f')
              d = 10U + static_cast<unsigned>(*s - 'a');
            else if (*s >= 'A' && *s <= 'F')
              d = 10U + static_cast<unsigned>(*s - 'A');
            else
              break;
            val = (val << 4U) | static_cast<uint64_t>(d);
            any = true;
            ++s;
          }
          return any;
        };
        ok_lo = parse_hex(p, '-', lo);
        if (ok_lo && *p == '-') {
          ++p;
          ok_hi = parse_hex(p, ' ', hi);
          if (ok_hi && *p == ' ') {
            while (*p == ' ') ++p;
            if (lo <= static_cast<uint64_t>(addr) && static_cast<uint64_t>(want_end) <= hi) {
              readable = (*p == 'r');
              (void)close(fd);
              return readable;
            }
            if (lo > static_cast<uint64_t>(addr)) {
              (void)close(fd);
              return false;
            }
          }
        }
        line_len = 0U;
        discard = false;
      } else if (!discard) {
        if (line_len + 1U < sizeof(line)) {
          line[line_len++] = ch;
        } else {
          discard = true;
        }
      }
    }
  }
  (void)close(fd);
  return readable;
}

[[nodiscard]] void* peek_live_import_target(const yukiplt_c_image* image,
                                            const yukiplt_c_function_selector* selector) noexcept {
  ErrnoGuard errno_guard;
  const uintptr_t slot_addr = select_import_slot_address(image, selector);
  if (slot_addr == 0U || (slot_addr % sizeof(void*)) != 0U ||
      slot_addr > UINTPTR_MAX - sizeof(void*)) {
    return nullptr;
  }
  if (image->instance_token == 0ULL) {
    struct ReadSysCtx {
      const yukiplt_c_image* img;
      uintptr_t slot;
      void* value;
    } ctx{image, slot_addr, nullptr};
    (void)system_iterate_phdr(
        [](struct dl_phdr_info* info, size_t, void* raw) -> int {
          auto* c = static_cast<ReadSysCtx*>(raw);
          if (info == nullptr || c == nullptr || c->img == nullptr) return 0;
          if (static_cast<uintptr_t>(info->dlpi_addr) == c->img->load_bias &&
              static_cast<const void*>(info->dlpi_phdr) == c->img->program_headers &&
              static_cast<size_t>(info->dlpi_phnum) == c->img->program_header_count) {
            if (slot_in_phdr_readable_load(c->img->load_bias, info->dlpi_phdr,
                                           static_cast<size_t>(info->dlpi_phnum), c->slot)) {
              c->value = __atomic_load_n(reinterpret_cast<void* const*>(c->slot), __ATOMIC_ACQUIRE);
            }
            return 1;
          }
          return 0;
        },
        &ctx);
    return ctx.value;
  }
  if (!slot_in_phdr_readable_load(image->load_bias, image->program_headers,
                                  image->program_header_count, slot_addr) ||
      !slot_addr_readable(slot_addr)) {
    return nullptr;
  }
  return __atomic_load_n(reinterpret_cast<void* const*>(slot_addr), __ATOMIC_ACQUIRE);
}

template <typename SlotHookStruct, typename CreateSlotFn, typename HookPltFn>
int32_t install_slot_backed_plt(SlotHookStruct* out, CreateSlotFn&& create_slot,
                                HookPltFn&& hook_plt,
                                yukiconnector_c_error_info* out_err) noexcept {
  std::memset(out, 0, sizeof(*out));

  void* stub_entry = nullptr;
  void** orig_slot = nullptr;
  yukiihook_c_slot_interceptor* slot = nullptr;
  const int32_t slot_rc = create_slot(&stub_entry, &orig_slot, &slot);
  if (slot_rc != YUKIIHOOK_C_SUCCESS) return set_ihook_error(out_err, slot_rc);

  __atomic_store_n(&out->original_slot, orig_slot, __ATOMIC_RELEASE);

  yukiplt_c_handle handle{};
  const yukiplt_c_error plt_err = hook_plt(stub_entry, orig_slot, &handle);
  out->last_plt_error = plt_err;
  if (plt_err.code != YUKIPLT_C_SUCCESS) {
    if (handle.token == 0ULL) {
      const int32_t rel_rc = yukiihook_c_slot_interceptor_release(slot);
      if (rel_rc != YUKIIHOOK_C_SUCCESS && rel_rc != YUKIIHOOK_C_NOT_FOUND) {
        out->slot = slot;
      } else {
        __atomic_store_n(&out->original_slot, static_cast<void**>(nullptr), __ATOMIC_RELEASE);
      }
    } else {
      out->plt_handle = handle;
      out->slot = slot;
    }
    return set_plt_error(out_err, plt_err);
  }

  out->plt_handle = handle;
  out->slot = slot;
  __atomic_store_n(&out->active, 1, __ATOMIC_RELEASE);
  return set_ok(out_err);
}

template <typename SlotHookStruct, typename InstallByImageFn>
int32_t install_slot_backed_soname(SlotHookStruct* out, const char* soname, const char* symbol,
                                   yukiconnector_c_error_info* out_err,
                                   InstallByImageFn&& install_fn) noexcept {
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (soname == nullptr || symbol == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  yukiplt_c_image img{};
  const yukiplt_c_error img_err = yukiplt_c_image_from_soname(soname, &img);
  if (img_err.code != YUKIPLT_C_SUCCESS) {
    out->last_plt_error = img_err;
    return set_plt_error(out_err, img_err);
  }
  const yukiplt_c_function_selector sel = YUKIPLT_C_FUNCTION_SELECTOR(symbol);
  return install_fn(&img, &sel);
}

template <typename SlotHookStruct>
int32_t teardown_slot_backed_plt(SlotHookStruct* obj,
                                 yukiconnector_c_error_info* out_err) noexcept {
  if (obj == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  if (obj->plt_handle.token == 0ULL && obj->slot == nullptr) {
    __atomic_store_n(&obj->active, 0, __ATOMIC_RELEASE);
    return set_ok(out_err);
  }
  if (obj->plt_handle.token != 0ULL) {
    const yukiplt_c_error err = yukiplt_c_unhook(&obj->plt_handle, nullptr, 0U);
    obj->last_plt_error = err;
    if (err.code != YUKIPLT_C_SUCCESS && err.code != YUKIPLT_C_IMAGE_INVALIDATED) {
      return set_plt_error(out_err, err);
    }
    obj->plt_handle.token = 0ULL;
    __atomic_store_n(&obj->active, 0, __ATOMIC_RELEASE);
  }
  if (obj->slot != nullptr) {
    void** saved_orig = __atomic_load_n(&obj->original_slot, __ATOMIC_RELAXED);
    __atomic_store_n(&obj->original_slot, static_cast<void**>(nullptr), __ATOMIC_RELEASE);
    const int32_t slot_rc = yukiihook_c_slot_interceptor_release(obj->slot);
    if (slot_rc != YUKIIHOOK_C_SUCCESS && slot_rc != YUKIIHOOK_C_NOT_FOUND) {
      __atomic_store_n(&obj->original_slot, saved_orig, __ATOMIC_RELEASE);
      return set_ihook_error(out_err, slot_rc);
    }
    obj->slot = nullptr;
  }
  __atomic_store_n(&obj->original_slot, static_cast<void**>(nullptr), __ATOMIC_RELEASE);
  __atomic_store_n(&obj->active, 0, __ATOMIC_RELEASE);
  return set_ok(out_err);
}

template <typename SlotHookStruct>
void abandon_slot_backed_plt(SlotHookStruct* obj) noexcept {
  if (obj == nullptr) return;
  if (obj->plt_handle.token != 0ULL) {
    (void)yukiplt_c_abandon(&obj->plt_handle);
    obj->plt_handle.token = 0ULL;
  }
  // Keep obj->slot and its published original_slot resident because live GOT slots or in-flight
  // callers may still reference the stub entry and original pointer.
  obj->slot = nullptr;
  __atomic_store_n(&obj->active, 0, __ATOMIC_RELEASE);
}

void latch_closure_original(yukiconnector_c_plt_closure_hook* hook) noexcept {
  if (hook == nullptr) return;
  void** slot_ptr = __atomic_load_n(&hook->original_slot, __ATOMIC_ACQUIRE);
  if (slot_ptr != nullptr) {
    void* latched = yukiplt_c_load_original(slot_ptr);
    if (latched != nullptr) __atomic_store_n(&hook->direct_original, latched, __ATOMIC_RELEASE);
  }
}

}  // namespace

}  // namespace yukiconnector::internal

extern "C" int32_t yukiconnector_c_plt_image_from_view(const yukiihook_c_image_view* view,
                                                       yukiplt_c_image* out_image) noexcept {
  if (view == nullptr || out_image == nullptr) return YUKICONNECTOR_C_NULL_POINTER;
  if (view->struct_size < sizeof(*view) || view->program_headers == nullptr ||
      view->program_header_count == 0U) {
    return YUKICONNECTOR_C_INVALID_ARGUMENT;
  }
  out_image->load_bias = view->load_bias;
  out_image->program_headers = view->program_headers;
  out_image->program_header_count = view->program_header_count;
  out_image->instance_token = view->instance_token;
  return YUKICONNECTOR_C_OK;
}

extern "C" int32_t yukiconnector_c_view_from_plt_image(const yukiplt_c_image* image,
                                                       const char* name, uint32_t flags,
                                                       yukiihook_c_image_view* out_view) noexcept {
  if (image == nullptr || out_view == nullptr) return YUKICONNECTOR_C_NULL_POINTER;
  if (image->program_headers == nullptr || image->program_header_count == 0U) {
    return YUKICONNECTOR_C_INVALID_ARGUMENT;
  }
  std::memset(out_view, 0, sizeof(*out_view));
  out_view->struct_size = sizeof(*out_view);
  out_view->flags = flags;
  out_view->instance_token = image->instance_token;
  out_view->load_bias = image->load_bias;
  out_view->program_headers = image->program_headers;
  out_view->program_header_count = image->program_header_count;
  out_view->name = name;
  return YUKICONNECTOR_C_OK;
}

extern "C" int32_t yukiconnector_c_plt_install_closure(
    yukiconnector_c_plt_closure_hook* out, const yukiplt_c_image* image,
    const yukiplt_c_function_selector* selector, void* replacement, void* user_data,
    uint32_t slot_flags, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (image == nullptr || selector == nullptr || replacement == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  const int32_t rc = install_slot_backed_plt(
      out,
      [&](void** stub, void*** orig, yukiihook_c_slot_interceptor** slot) noexcept {
        return yukiihook_c_slot_interceptor_create_closure(replacement, user_data, slot_flags, stub,
                                                           orig, slot);
      },
      [&](void* stub, void** orig, yukiplt_c_handle* handle) noexcept {
        return yukiplt_c_hook_function(image, selector, stub, orig, handle, nullptr);
      },
      out_err);
  latch_closure_original(out);
  return rc;
}

extern "C" int32_t yukiconnector_c_plt_install_closure_named(
    yukiconnector_c_plt_closure_hook* out, const yukiplt_c_named_image* named_image,
    const yukiplt_c_function_selector* selector, void* replacement, void* user_data,
    uint32_t slot_flags, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (named_image == nullptr || selector == nullptr || replacement == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  const int32_t rc = install_slot_backed_plt(
      out,
      [&](void** stub, void*** orig, yukiihook_c_slot_interceptor** slot) noexcept {
        return yukiihook_c_slot_interceptor_create_closure(replacement, user_data, slot_flags, stub,
                                                           orig, slot);
      },
      [&](void* stub, void** orig, yukiplt_c_handle* handle) noexcept {
        return yukiplt_c_hook_function_named(named_image, selector, stub, orig, handle, nullptr);
      },
      out_err);
  latch_closure_original(out);
  return rc;
}

extern "C" int32_t yukiconnector_c_plt_install_closure_soname(
    yukiconnector_c_plt_closure_hook* out, const char* soname, const char* symbol,
    void* replacement, void* user_data, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (replacement == nullptr) {
    if (out != nullptr) std::memset(out, 0, sizeof(*out));
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  return install_slot_backed_soname(
      out, soname, symbol, out_err,
      [&](const yukiplt_c_image* img, const yukiplt_c_function_selector* sel) noexcept {
        return yukiconnector_c_plt_install_closure(out, img, sel, replacement, user_data,
                                                   slot_flags, out_err);
      });
}

extern "C" void* yukiconnector_c_plt_closure_load_original(
    const yukiconnector_c_plt_closure_hook* hook) noexcept {
  if (hook == nullptr) return nullptr;
  void** slot_ptr = __atomic_load_n(&hook->original_slot, __ATOMIC_ACQUIRE);
  if (slot_ptr != nullptr) {
    void* val = yukiplt_c_load_original(slot_ptr);
    if (val != nullptr) return val;
  }
  return __atomic_load_n(&hook->direct_original, __ATOMIC_ACQUIRE);
}

extern "C" int32_t yukiconnector_c_plt_uninstall_closure(
    yukiconnector_c_plt_closure_hook* hook, yukiconnector_c_error_info* out_err) noexcept {
  yukiconnector::internal::latch_closure_original(hook);
  return yukiconnector::internal::teardown_slot_backed_plt(hook, out_err);
}

extern "C" void yukiconnector_c_plt_abandon_closure(
    yukiconnector_c_plt_closure_hook* hook) noexcept {
  yukiconnector::internal::abandon_slot_backed_plt(hook);
}

extern "C" int32_t yukiconnector_c_plt_chain_create(yukiconnector_c_plt_chain* out,
                                                    const yukiplt_c_image* image,
                                                    const yukiplt_c_function_selector* selector,
                                                    uint32_t slot_flags,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (image == nullptr || selector == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  return install_slot_backed_plt(
      out,
      [&](void** stub, void*** orig, yukiihook_c_slot_interceptor** slot) noexcept {
        return yukiihook_c_slot_interceptor_create_chain(slot_flags, stub, orig, slot);
      },
      [&](void* stub, void** orig, yukiplt_c_handle* handle) noexcept {
        return yukiplt_c_hook_function(image, selector, stub, orig, handle, nullptr);
      },
      out_err);
}

extern "C" int32_t yukiconnector_c_plt_chain_create_named(
    yukiconnector_c_plt_chain* out, const yukiplt_c_named_image* named_image,
    const yukiplt_c_function_selector* selector, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (named_image == nullptr || selector == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  return install_slot_backed_plt(
      out,
      [&](void** stub, void*** orig, yukiihook_c_slot_interceptor** slot) noexcept {
        return yukiihook_c_slot_interceptor_create_chain(slot_flags, stub, orig, slot);
      },
      [&](void* stub, void** orig, yukiplt_c_handle* handle) noexcept {
        return yukiplt_c_hook_function_named(named_image, selector, stub, orig, handle, nullptr);
      },
      out_err);
}

extern "C" int32_t yukiconnector_c_plt_chain_create_soname(
    yukiconnector_c_plt_chain* out, const char* soname, const char* symbol, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::install_slot_backed_soname(
      out, soname, symbol, out_err,
      [&](const yukiplt_c_image* img, const yukiplt_c_function_selector* sel) noexcept {
        return yukiconnector_c_plt_chain_create(out, img, sel, slot_flags, out_err);
      });
}

extern "C" int32_t yukiconnector_c_plt_chain_add(yukiconnector_c_plt_chain* chain,
                                                 void* replacement, void* user_data,
                                                 uint32_t node_flags, void** out_next_callable,
                                                 yukiihook_c_chain_node** out_node,
                                                 yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (chain == nullptr || chain->slot == nullptr ||
      __atomic_load_n(&chain->active, __ATOMIC_ACQUIRE) == 0) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  return set_ihook_error(out_err,
                         yukiihook_c_slot_chain_add(chain->slot, replacement, user_data, node_flags,
                                                    out_next_callable, out_node));
}

extern "C" int32_t yukiconnector_c_plt_chain_remove(yukiconnector_c_plt_chain* chain,
                                                    yukiihook_c_chain_node* node,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (chain == nullptr || chain->slot == nullptr ||
      __atomic_load_n(&chain->active, __ATOMIC_ACQUIRE) == 0) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  return set_ihook_error(out_err, yukiihook_c_slot_chain_remove(chain->slot, node));
}

extern "C" int32_t yukiconnector_c_plt_chain_destroy(yukiconnector_c_plt_chain* chain,
                                                     yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::teardown_slot_backed_plt(chain, out_err);
}

extern "C" void yukiconnector_c_plt_chain_abandon(yukiconnector_c_plt_chain* chain) noexcept {
  yukiconnector::internal::abandon_slot_backed_plt(chain);
}

extern "C" int32_t yukiconnector_c_plt_listener_create(
    yukiconnector_c_plt_listener_hub* out, const yukiplt_c_image* image,
    const yukiplt_c_function_selector* selector, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (image == nullptr || selector == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  return install_slot_backed_plt(
      out,
      [&](void** stub, void*** orig, yukiihook_c_slot_interceptor** slot) noexcept {
        return yukiihook_c_slot_interceptor_create_listener(slot_flags, stub, orig, slot);
      },
      [&](void* stub, void** orig, yukiplt_c_handle* handle) noexcept {
        return yukiplt_c_hook_function(image, selector, stub, orig, handle, nullptr);
      },
      out_err);
}

extern "C" int32_t yukiconnector_c_plt_listener_create_named(
    yukiconnector_c_plt_listener_hub* out, const yukiplt_c_named_image* named_image,
    const yukiplt_c_function_selector* selector, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (named_image == nullptr || selector == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  return install_slot_backed_plt(
      out,
      [&](void** stub, void*** orig, yukiihook_c_slot_interceptor** slot) noexcept {
        return yukiihook_c_slot_interceptor_create_listener(slot_flags, stub, orig, slot);
      },
      [&](void* stub, void** orig, yukiplt_c_handle* handle) noexcept {
        return yukiplt_c_hook_function_named(named_image, selector, stub, orig, handle, nullptr);
      },
      out_err);
}

extern "C" int32_t yukiconnector_c_plt_listener_create_soname(
    yukiconnector_c_plt_listener_hub* out, const char* soname, const char* symbol,
    uint32_t slot_flags, yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::install_slot_backed_soname(
      out, soname, symbol, out_err,
      [&](const yukiplt_c_image* img, const yukiplt_c_function_selector* sel) noexcept {
        return yukiconnector_c_plt_listener_create(out, img, sel, slot_flags, out_err);
      });
}

extern "C" int32_t yukiconnector_c_plt_listener_add(yukiconnector_c_plt_listener_hub* hub,
                                                    const yukiihook_c_invocation_listener* listener,
                                                    yukiihook_c_listener** out_listener,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (hub == nullptr || hub->slot == nullptr ||
      __atomic_load_n(&hub->active, __ATOMIC_ACQUIRE) == 0) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  return set_ihook_error(out_err, yukiihook_c_slot_listener_add(hub->slot, listener, out_listener));
}

extern "C" int32_t yukiconnector_c_plt_listener_remove(
    yukiconnector_c_plt_listener_hub* hub, yukiihook_c_listener* listener,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (hub == nullptr || hub->slot == nullptr ||
      __atomic_load_n(&hub->active, __ATOMIC_ACQUIRE) == 0) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  return set_ihook_error(out_err, yukiihook_c_slot_listener_remove(hub->slot, listener));
}

extern "C" int32_t yukiconnector_c_plt_listener_destroy(
    yukiconnector_c_plt_listener_hub* hub, yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::teardown_slot_backed_plt(hub, out_err);
}

extern "C" void yukiconnector_c_plt_listener_abandon(
    yukiconnector_c_plt_listener_hub* hub) noexcept {
  yukiconnector::internal::abandon_slot_backed_plt(hub);
}

extern "C" int32_t yukiconnector_c_hybrid_install(yukiconnector_c_hybrid_hook* out,
                                                  const yukiplt_c_image* caller_image,
                                                  const yukiplt_c_function_selector* selector,
                                                  void* fallback_inline_target, void* replacement,
                                                  void* user_data, uint32_t slot_flags,
                                                  const yukiihook_c_install_options* inline_options,
                                                  yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  std::memset(out, 0, sizeof(*out));
  if (replacement == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }

  constexpr uint32_t kKnownSlotFlags = YUKIIHOOK_C_SLOT_SAFE_RECLAIM |
                                       YUKIIHOOK_C_SLOT_NO_REENTRANT |
                                       YUKIIHOOK_C_SLOT_THUMB_CALLABLE;
  if ((slot_flags & ~kKnownSlotFlags) != 0U) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }

  yukiihook_c_install_options merged_opts{};
  yukiihook_c_install_options_init(&merged_opts);
  if (inline_options != nullptr) {
    const size_t base_v1_sz = offsetof(yukiihook_c_install_options, diagnostics);
    if (inline_options->struct_size != base_v1_sz &&
        inline_options->struct_size != sizeof(yukiihook_c_install_options)) {
      return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
    }
    std::memcpy(&merged_opts, inline_options, inline_options->struct_size);
    merged_opts.struct_size = static_cast<uint32_t>(sizeof(merged_opts));
  }

  if (caller_image != nullptr && selector != nullptr) {
    void* live_got = peek_live_import_target(caller_image, selector);
    if (user_data != nullptr || slot_flags != 0U) {
      uint32_t eff_slot_flags = slot_flags;
#if defined(__arm__)
      const uintptr_t thumb_probe = live_got != nullptr
                                        ? reinterpret_cast<uintptr_t>(live_got)
                                        : (fallback_inline_target != nullptr
                                               ? reinterpret_cast<uintptr_t>(fallback_inline_target)
                                               : reinterpret_cast<uintptr_t>(replacement));
      if ((thumb_probe & uintptr_t{1U}) != 0U) {
        eff_slot_flags |= YUKIIHOOK_C_SLOT_THUMB_CALLABLE;
      }
#endif
      void* stub_entry = nullptr;
      void** orig_slot = nullptr;
      yukiihook_c_slot_interceptor* slot = nullptr;
      const int32_t slot_rc = yukiihook_c_slot_interceptor_create_closure(
          replacement, user_data, eff_slot_flags, &stub_entry, &orig_slot, &slot);
      if (slot_rc == YUKIIHOOK_C_SUCCESS) {
        if (live_got != nullptr) {
          __atomic_store_n(orig_slot, live_got, __ATOMIC_RELEASE);
          __atomic_store_n(&out->direct_original, live_got, __ATOMIC_RELEASE);
        }
        void* prev_user_slot = nullptr;
        if (merged_opts.pre_publish_trampoline_slot != nullptr) {
          prev_user_slot =
              __atomic_load_n(merged_opts.pre_publish_trampoline_slot, __ATOMIC_RELAXED);
          if (live_got != nullptr) {
            __atomic_store_n(merged_opts.pre_publish_trampoline_slot, live_got, __ATOMIC_RELEASE);
          }
        }
        __atomic_store_n(&out->original_slot, orig_slot, __ATOMIC_RELEASE);
        __atomic_store_n(&out->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_PLT),
                         __ATOMIC_RELEASE);
        yukiplt_c_handle handle{};
        const yukiplt_c_error plt_err = yukiplt_c_hook_function(caller_image, selector, stub_entry,
                                                                orig_slot, &handle, nullptr);
        out->last_plt_error = plt_err;
        if (plt_err.code == YUKIPLT_C_SUCCESS) {
          void* latched = yukiplt_c_load_original(orig_slot);
          __atomic_store_n(&out->direct_original, latched, __ATOMIC_RELEASE);
          if (merged_opts.pre_publish_trampoline_slot != nullptr) {
            __atomic_store_n(merged_opts.pre_publish_trampoline_slot, latched, __ATOMIC_RELEASE);
          }
          out->plt_handle = handle;
          out->slot = slot;
          return set_ok(out_err);
        }
        if (handle.token == 0ULL) {
          if (merged_opts.pre_publish_trampoline_slot != nullptr) {
            __atomic_store_n(merged_opts.pre_publish_trampoline_slot, prev_user_slot,
                             __ATOMIC_RELEASE);
          }
          __atomic_store_n(&out->direct_original, nullptr, __ATOMIC_RELEASE);
          __atomic_store_n(&out->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                           __ATOMIC_RELEASE);
          __atomic_store_n(&out->original_slot, static_cast<void**>(nullptr), __ATOMIC_RELEASE);
          const int32_t rel_rc = yukiihook_c_slot_interceptor_release(slot);
          if (rel_rc != YUKIIHOOK_C_SUCCESS && rel_rc != YUKIIHOOK_C_NOT_FOUND) {
            out->slot = slot;
            return set_ihook_error(out_err, rel_rc);
          }
        } else {
          void* latched = yukiplt_c_load_original(orig_slot);
          if (latched != nullptr) {
            __atomic_store_n(&out->direct_original, latched, __ATOMIC_RELEASE);
            if (merged_opts.pre_publish_trampoline_slot != nullptr) {
              __atomic_store_n(merged_opts.pre_publish_trampoline_slot, latched, __ATOMIC_RELEASE);
            }
          }
          out->plt_handle = handle;
          out->slot = slot;
          return set_plt_error(out_err, plt_err);
        }
        if (fallback_inline_target == nullptr || !can_fallback_inline(plt_err.code)) {
          return set_plt_error(out_err, plt_err);
        }
      } else if (fallback_inline_target == nullptr ||
                 (slot_rc != YUKIIHOOK_C_UNSUPPORTED_ARCHITECTURE &&
                  slot_rc != YUKIIHOOK_C_FEATURE_DISABLED)) {
        return set_ihook_error(out_err, slot_rc);
      }
    } else {
      void** plt_orig_slot = merged_opts.pre_publish_trampoline_slot != nullptr
                                 ? merged_opts.pre_publish_trampoline_slot
                                 : &out->direct_original;
      void* prev_user_slot =
          merged_opts.pre_publish_trampoline_slot != nullptr
              ? __atomic_load_n(merged_opts.pre_publish_trampoline_slot, __ATOMIC_RELAXED)
              : nullptr;
      if (live_got != nullptr) {
        __atomic_store_n(plt_orig_slot, live_got, __ATOMIC_RELEASE);
        if (plt_orig_slot != &out->direct_original) {
          __atomic_store_n(&out->direct_original, live_got, __ATOMIC_RELEASE);
        }
      }
      __atomic_store_n(&out->original_slot, plt_orig_slot, __ATOMIC_RELEASE);
      __atomic_store_n(&out->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_PLT),
                       __ATOMIC_RELEASE);
      yukiplt_c_handle handle{};
      const yukiplt_c_error plt_err = yukiplt_c_hook_function(caller_image, selector, replacement,
                                                              plt_orig_slot, &handle, nullptr);
      out->last_plt_error = plt_err;
      if (plt_err.code == YUKIPLT_C_SUCCESS) {
        if (plt_orig_slot != &out->direct_original) {
          __atomic_store_n(&out->direct_original, yukiplt_c_load_original(plt_orig_slot),
                           __ATOMIC_RELEASE);
        }
        out->plt_handle = handle;
        return set_ok(out_err);
      }
      if (handle.token != 0ULL) {
        out->plt_handle = handle;
        return set_plt_error(out_err, plt_err);
      }
      if (merged_opts.pre_publish_trampoline_slot != nullptr) {
        __atomic_store_n(merged_opts.pre_publish_trampoline_slot, prev_user_slot, __ATOMIC_RELEASE);
      }
      __atomic_store_n(&out->direct_original, nullptr, __ATOMIC_RELEASE);
      __atomic_store_n(&out->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                       __ATOMIC_RELEASE);
      __atomic_store_n(&out->original_slot, static_cast<void**>(nullptr), __ATOMIC_RELEASE);
      if (fallback_inline_target == nullptr || !can_fallback_inline(plt_err.code)) {
        return set_plt_error(out_err, plt_err);
      }
    }
  }

  if (fallback_inline_target == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NOT_FOUND);
  }

  if ((slot_flags & YUKIIHOOK_C_SLOT_SAFE_RECLAIM) != 0U) {
    merged_opts.flags |= YUKIIHOOK_C_INSTALL_SAFE_RECLAIM_PROXY;
  }
  if ((slot_flags & YUKIIHOOK_C_SLOT_NO_REENTRANT) != 0U) {
    merged_opts.flags |= YUKIIHOOK_C_INSTALL_NO_REENTRANT;
  }
  const bool use_inline_closure =
      user_data != nullptr ||
      (slot_flags & (YUKIIHOOK_C_SLOT_SAFE_RECLAIM | YUKIIHOOK_C_SLOT_NO_REENTRANT)) != 0U;
  void** target_orig_slot = merged_opts.pre_publish_trampoline_slot != nullptr
                                ? merged_opts.pre_publish_trampoline_slot
                                : &out->direct_original;
  merged_opts.pre_publish_trampoline_slot = target_orig_slot;

  __atomic_store_n(&out->original_slot, target_orig_slot, __ATOMIC_RELEASE);
  __atomic_store_n(&out->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_INLINE),
                   __ATOMIC_RELEASE);

  void* orig = nullptr;
  yukiihook_c_hook* ih_hook = nullptr;
  const int32_t ih_rc =
      use_inline_closure
          ? yukiihook_c_hook_install_closure(fallback_inline_target, replacement, user_data,
                                             &merged_opts, &orig, &ih_hook)
          : yukiihook_c_hook_install(fallback_inline_target, replacement, &merged_opts, &orig,
                                     &ih_hook);
  if (ih_rc != YUKIIHOOK_C_SUCCESS) {
    if (ih_hook != nullptr) {
      __atomic_store_n(&out->direct_original, orig, __ATOMIC_RELEASE);
      out->inline_hook = ih_hook;
    } else {
      __atomic_store_n(&out->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                       __ATOMIC_RELEASE);
      __atomic_store_n(&out->original_slot, static_cast<void**>(nullptr), __ATOMIC_RELEASE);
    }
    return set_ihook_error(out_err, ih_rc);
  }

  __atomic_store_n(&out->direct_original, orig, __ATOMIC_RELEASE);
  out->inline_hook = ih_hook;
  return set_ok(out_err);
}

extern "C" void* yukiconnector_c_hybrid_load_original(
    const yukiconnector_c_hybrid_hook* hook) noexcept {
  if (hook == nullptr) return nullptr;
  const uint32_t mode = __atomic_load_n(&hook->mode, __ATOMIC_ACQUIRE);
  void** slot_ptr = __atomic_load_n(&hook->original_slot, __ATOMIC_ACQUIRE);
  if (mode == YUKICONNECTOR_C_HYBRID_PLT && slot_ptr != nullptr) {
    void* val = yukiplt_c_load_original(slot_ptr);
    if (val != nullptr) return val;
  } else if (mode == YUKICONNECTOR_C_HYBRID_INLINE && slot_ptr != nullptr) {
    void* val = yukiihook_c_load_original_slot(slot_ptr);
    if (val != nullptr) return val;
  }
  return __atomic_load_n(&hook->direct_original, __ATOMIC_ACQUIRE);
}

extern "C" int32_t yukiconnector_c_hybrid_uninstall(yukiconnector_c_hybrid_hook* hook,
                                                    uint32_t inline_unhook_mode,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (hook == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  const uint32_t mode = __atomic_load_n(&hook->mode, __ATOMIC_ACQUIRE);
  if (mode == YUKICONNECTOR_C_HYBRID_PLT || hook->plt_handle.token != 0ULL ||
      hook->slot != nullptr) {
    if (hook->plt_handle.token != 0ULL) {
      const yukiplt_c_error err = yukiplt_c_unhook(&hook->plt_handle, nullptr, 0U);
      hook->last_plt_error = err;
      if (err.code != YUKIPLT_C_SUCCESS && err.code != YUKIPLT_C_IMAGE_INVALIDATED) {
        return set_plt_error(out_err, err);
      }
      hook->plt_handle.token = 0ULL;
      if (hook->slot == nullptr) {
        __atomic_store_n(&hook->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                         __ATOMIC_RELEASE);
      }
    }
    if (hook->slot != nullptr) {
      void** saved_orig = __atomic_load_n(&hook->original_slot, __ATOMIC_RELAXED);
      __atomic_store_n(&hook->original_slot, &hook->direct_original, __ATOMIC_RELEASE);
      const int32_t slot_rc = yukiihook_c_slot_interceptor_release(hook->slot);
      if (slot_rc != YUKIIHOOK_C_SUCCESS && slot_rc != YUKIIHOOK_C_NOT_FOUND) {
        __atomic_store_n(&hook->original_slot, saved_orig, __ATOMIC_RELEASE);
        return set_ihook_error(out_err, slot_rc);
      }
      hook->slot = nullptr;
    }
    __atomic_store_n(&hook->original_slot, &hook->direct_original, __ATOMIC_RELEASE);
    __atomic_store_n(&hook->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                     __ATOMIC_RELEASE);
    return set_ok(out_err);
  }
  if (hook->inline_hook != nullptr) {
    const int32_t rc = yukiihook_c_hook_uninstall(hook->inline_hook, inline_unhook_mode);
    if (rc == YUKIIHOOK_C_SUCCESS || rc == YUKIIHOOK_C_NOT_FOUND) {
      hook->inline_hook = nullptr;
      __atomic_store_n(&hook->original_slot, &hook->direct_original, __ATOMIC_RELEASE);
      __atomic_store_n(&hook->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                       __ATOMIC_RELEASE);
      return set_ok(out_err);
    }
    return set_ihook_error(out_err, rc);
  }
  __atomic_store_n(&hook->original_slot, &hook->direct_original, __ATOMIC_RELEASE);
  __atomic_store_n(&hook->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                   __ATOMIC_RELEASE);
  return set_ok(out_err);
}

extern "C" void yukiconnector_c_hybrid_abandon(yukiconnector_c_hybrid_hook* hook) noexcept {
  if (hook == nullptr) return;
  if (hook->plt_handle.token != 0ULL) {
    (void)yukiplt_c_abandon(&hook->plt_handle);
    hook->plt_handle.token = 0ULL;
  }
  hook->slot = nullptr;
  if (hook->inline_hook != nullptr) {
    yukiihook_c_hook_abandon(hook->inline_hook);
    hook->inline_hook = nullptr;
  }
  __atomic_store_n(&hook->original_slot, &hook->direct_original, __ATOMIC_RELEASE);
  __atomic_store_n(&hook->mode, static_cast<uint32_t>(YUKICONNECTOR_C_HYBRID_NONE),
                   __ATOMIC_RELEASE);
}

#else

namespace yukiconnector::internal {
int plt_ihook_tu_anchor_ = 0;
}  // namespace yukiconnector::internal

#endif  // YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
