// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#ifndef YUKICONNECTOR_INTERNAL_HPP_
#define YUKICONNECTOR_INTERNAL_HPP_

#include <elf.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "yukiconnector.h"

#if !defined(YUKICONNECTOR_ENABLE_RAW_ATFORK)
#define YUKICONNECTOR_ENABLE_RAW_ATFORK 1
#endif

#if !defined(YUKICONNECTOR_ENABLE_PLT_RULES)
#define YUKICONNECTOR_ENABLE_PLT_RULES 1
#endif

#if defined(YUKICONNECTOR_SYSTEM_PHDR_ITERATOR)
extern "C" int YUKICONNECTOR_SYSTEM_PHDR_ITERATOR(int (*)(struct dl_phdr_info*, size_t, void*),
                                                  void*);
#endif

namespace yukiconnector::internal {

#if UINTPTR_MAX > 0xffffffffU
using NativeEhdr = Elf64_Ehdr;
using NativePhdr = Elf64_Phdr;
using NativeDyn = Elf64_Dyn;
using NativeSym = Elf64_Sym;
constexpr unsigned elf_st_type(unsigned char info) noexcept { return ELF64_ST_TYPE(info); }
#else
using NativeEhdr = Elf32_Ehdr;
using NativePhdr = Elf32_Phdr;
using NativeDyn = Elf32_Dyn;
using NativeSym = Elf32_Sym;
constexpr unsigned elf_st_type(unsigned char info) noexcept { return ELF32_ST_TYPE(info); }
#endif

struct ErrnoGuard {
  int saved = errno;
  ErrnoGuard() noexcept = default;
  ~ErrnoGuard() { errno = saved; }
  ErrnoGuard(const ErrnoGuard&) = delete;
  ErrnoGuard& operator=(const ErrnoGuard&) = delete;
};

[[nodiscard]] inline uint32_t current_pid() noexcept {
  const uint32_t pid = static_cast<uint32_t>(getpid());
  return pid != 0U ? pid : 1U;
}

[[nodiscard]] int32_t current_tid() noexcept;
[[nodiscard]] bool is_tid_dead(uint32_t pid, int32_t tid) noexcept;

inline int system_iterate_phdr(int (*callback)(struct dl_phdr_info*, size_t, void*),
                               void* data) noexcept {
#if defined(YUKICONNECTOR_SYSTEM_PHDR_ITERATOR)
  return YUKICONNECTOR_SYSTEM_PHDR_ITERATOR(callback, data);
#else
  return dl_iterate_phdr(callback, data);
#endif
}

// Acquires the system dynamic-loader lock via system_iterate_phdr before invoking fn once,
// preserving the canonical dl_iterate_phdr -> RuleDriver / YukiPLT lock hierarchy.
template <typename Fn>
inline void run_with_dl_order(Fn&& fn) noexcept {
  struct Call {
    Fn* func;
    int ran;
  } call{&fn, 0};
  (void)system_iterate_phdr(
      [](struct dl_phdr_info*, size_t, void* raw) -> int {
        auto* c = static_cast<Call*>(raw);
        if (c != nullptr && c->ran == 0) {
          c->ran = 1;
          (*c->func)();
        }
        return 1;
      },
      &call);
  if (call.ran == 0) {
    fn();
  }
}

[[nodiscard]] inline bool slot_in_phdr_readable_load(uintptr_t load_bias, const void* raw_phdrs,
                                                     size_t phnum, uintptr_t slot_addr) noexcept {
  if (raw_phdrs == nullptr || phnum == 0U ||
      (reinterpret_cast<uintptr_t>(raw_phdrs) % alignof(NativePhdr)) != 0U || slot_addr == 0U ||
      (slot_addr % sizeof(void*)) != 0U || slot_addr > UINTPTR_MAX - sizeof(void*)) {
    return false;
  }
  const auto* phdrs = static_cast<const NativePhdr*>(raw_phdrs);
  for (size_t i = 0U; i < phnum; ++i) {
    if (phdrs[i].p_type != static_cast<uint32_t>(PT_LOAD) ||
        (phdrs[i].p_flags & static_cast<uint32_t>(PF_R)) == 0U ||
        phdrs[i].p_memsz < sizeof(void*)) {
      continue;
    }
    const uintptr_t seg_b = load_bias + static_cast<uintptr_t>(phdrs[i].p_vaddr);
    const size_t memsz = static_cast<size_t>(phdrs[i].p_memsz);
    if (memsz > UINTPTR_MAX - seg_b) continue;
    if (slot_addr >= seg_b && slot_addr <= seg_b + memsz - sizeof(void*)) {
      return true;
    }
  }
  return false;
}

// Fork-tolerant spinlock storing the non-zero owning PID in a 32-bit atomic word.
struct PidSpinLock {
  uint32_t state = 0U;

  void lock() noexcept {
    const uint32_t pid = current_pid();
    for (;;) {
      uint32_t cur = __atomic_load_n(&state, __ATOMIC_RELAXED);
      if (cur != pid && __atomic_compare_exchange_n(&state, &cur, pid, false, __ATOMIC_ACQUIRE,
                                                    __ATOMIC_RELAXED)) {
        return;
      }
      (void)sched_yield();
    }
  }

  void unlock() noexcept { __atomic_store_n(&state, 0U, __ATOMIC_RELEASE); }

  void reset_after_fork_child() noexcept { __atomic_store_n(&state, 0U, __ATOMIC_RELEASE); }
};

struct PidRecursiveLock {
  PidSpinLock gate{};
  uintptr_t owner = 0U;
  uint32_t owner_pid = 0U;
  uint32_t depth = 0U;

  [[nodiscard]] static uintptr_t self_token() noexcept {
    uintptr_t tok = 0U;
    const pthread_t self = pthread_self();
    static_assert(sizeof(self) <= sizeof(uintptr_t), "pthread_t must fit in uintptr_t");
    std::memcpy(&tok, &self, sizeof(self));
    return tok != 0U ? tok : 1U;
  }

  void lock() noexcept {
    const uintptr_t self = self_token();
    const uint32_t pid = current_pid();
    for (;;) {
      gate.lock();
      if (owner_pid != pid || owner == 0U) {
        owner_pid = pid;
        owner = self;
        depth = 1U;
        gate.unlock();
        return;
      }
      if (owner == self) {
        ++depth;
        gate.unlock();
        return;
      }
      gate.unlock();
      (void)sched_yield();
    }
  }

  void unlock() noexcept {
    const uintptr_t self = self_token();
    const uint32_t pid = current_pid();
    gate.lock();
    if (owner_pid == pid && owner == self) {
      if (depth > 1U) {
        --depth;
      } else {
        depth = 0U;
        owner = 0U;
      }
    }
    gate.unlock();
  }

  void reset_after_fork_child() noexcept {
    owner = 0U;
    owner_pid = current_pid();
    depth = 0U;
    gate.reset_after_fork_child();
  }
};

struct ScopedSpinLock {
  explicit ScopedSpinLock(PidSpinLock& lk) noexcept : lock_(lk) { lock_.lock(); }
  ~ScopedSpinLock() { lock_.unlock(); }
  ScopedSpinLock(const ScopedSpinLock&) = delete;
  ScopedSpinLock& operator=(const ScopedSpinLock&) = delete;

 private:
  PidSpinLock& lock_;
};

struct ScopedRecursiveLock {
  explicit ScopedRecursiveLock(PidRecursiveLock& lk) noexcept : lock_(lk) { lock_.lock(); }
  ~ScopedRecursiveLock() { lock_.unlock(); }
  ScopedRecursiveLock(const ScopedRecursiveLock&) = delete;
  ScopedRecursiveLock& operator=(const ScopedRecursiveLock&) = delete;

 private:
  PidRecursiveLock& lock_;
};

inline int32_t set_error(yukiconnector_c_error_info* out, int32_t status, uint32_t source,
                         int32_t raw_code, int32_t sys_errno = 0, uint32_t stage = 0U) noexcept {
  if (out != nullptr) {
    out->struct_size = sizeof(*out);
    out->status = status;
    out->source = source;
    out->raw_code = raw_code;
    out->sys_errno = sys_errno;
    out->stage = stage;
  }
  return status;
}

inline int32_t set_ok(yukiconnector_c_error_info* out) noexcept {
  return set_error(out, YUKICONNECTOR_C_OK, YUKICONNECTOR_C_SOURCE_NONE, 0, 0, 0U);
}

inline int32_t set_connector_error(yukiconnector_c_error_info* out, int32_t status,
                                   int32_t sys_errno = 0) noexcept {
  return set_error(
      out, status,
      status == YUKICONNECTOR_C_OK ? YUKICONNECTOR_C_SOURCE_NONE : YUKICONNECTOR_C_SOURCE_CONNECTOR,
      status, sys_errno, 0U);
}

#if YUKICONNECTOR_HAS_LINKER
[[nodiscard]] inline int32_t map_linker_code(uint32_t code) noexcept {
  switch (code) {
    case YUKILINKER_C_OK:
      return YUKICONNECTOR_C_OK;
    case YUKILINKER_C_UNSUPPORTED:
      return YUKICONNECTOR_C_UNSUPPORTED;
    case YUKILINKER_C_DEPENDENCY_MISSING:
    case YUKILINKER_C_SYMBOL_MISSING:
      return YUKICONNECTOR_C_NOT_FOUND;
    case YUKILINKER_C_PERMISSION_DENIED:
      return YUKICONNECTOR_C_PERMISSION_DENIED;
    case YUKILINKER_C_NO_MEMORY:
      return YUKICONNECTOR_C_OUT_OF_MEMORY;
    case YUKILINKER_C_BUSY:
    case YUKILINKER_C_RETRY:
      return YUKICONNECTOR_C_BUSY;
    case YUKILINKER_C_BUFFER_TOO_SMALL:
      return YUKICONNECTOR_C_BUFFER_TOO_SMALL;
    default:
      return YUKICONNECTOR_C_INVALID_ARGUMENT;
  }
}

inline int32_t set_linker_error(yukiconnector_c_error_info* out, uint32_t code,
                                int32_t sys_errno = 0, uint32_t stage = 0U) noexcept {
  return set_error(
      out, map_linker_code(code),
      code == YUKILINKER_C_OK ? YUKICONNECTOR_C_SOURCE_NONE : YUKICONNECTOR_C_SOURCE_LINKER,
      static_cast<int32_t>(code), sys_errno, stage);
}
#endif

#if YUKICONNECTOR_HAS_PLT
[[nodiscard]] inline int32_t map_plt_code(uint32_t code) noexcept {
  switch (code) {
    case YUKIPLT_C_SUCCESS:
      return YUKICONNECTOR_C_OK;
    case YUKIPLT_C_NULL_POINTER:
      return YUKICONNECTOR_C_NULL_POINTER;
    case YUKIPLT_C_OUT_OF_MEMORY:
      return YUKICONNECTOR_C_OUT_OF_MEMORY;
    case YUKIPLT_C_PERMISSION_DENIED:
      return YUKICONNECTOR_C_PERMISSION_DENIED;
    case YUKIPLT_C_SYMBOL_NOT_FOUND:
    case YUKIPLT_C_NO_HASH_TABLE:
    case YUKIPLT_C_IMAGE_NOT_FOUND:
    case YUKIPLT_C_IMAGE_INVALIDATED:
    case YUKIPLT_C_INVALID_IMAGE:
    case YUKIPLT_C_NOT_INSTALLED:
      return YUKICONNECTOR_C_NOT_FOUND;
    case YUKIPLT_C_ALREADY_HOOKED:
    case YUKIPLT_C_SLOT_OWNERSHIP_CONFLICT:
      return YUKICONNECTOR_C_ALREADY_HOOKED;
    case YUKIPLT_C_SLOT_MODIFIED_EXTERNALLY:
      return YUKICONNECTOR_C_PATCH_REJECTED;
    case YUKIPLT_C_INDETERMINATE:
      return YUKICONNECTOR_C_INDETERMINATE;
    case YUKIPLT_C_FORK_IN_PROGRESS:
      return YUKICONNECTOR_C_FORK_IN_PROGRESS;
    case YUKIPLT_C_FORK_CHILD_UNAVAILABLE:
      return YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE;
    case YUKIPLT_C_UNSUPPORTED_FORMAT:
    case YUKIPLT_C_UNSUPPORTED_RELOCATION:
      return YUKICONNECTOR_C_UNSUPPORTED;
    case YUKIPLT_C_OUT_OF_BOUNDS:
      return YUKICONNECTOR_C_BUFFER_TOO_SMALL;
    default:
      return YUKICONNECTOR_C_INVALID_ARGUMENT;
  }
}

inline int32_t set_plt_error(yukiconnector_c_error_info* out, yukiplt_c_error err,
                             uint32_t stage = 0U) noexcept {
  return set_error(
      out, map_plt_code(err.code),
      err.code == YUKIPLT_C_SUCCESS ? YUKICONNECTOR_C_SOURCE_NONE : YUKICONNECTOR_C_SOURCE_PLT,
      static_cast<int32_t>(err.code), err.sys_errno, stage);
}

[[nodiscard]] inline uintptr_t select_import_slot_address(
    const yukiplt_c_image* img, const yukiplt_c_function_selector* fn_sel) noexcept {
  if (img == nullptr || fn_sel == nullptr) return 0U;
  yukiplt_c_import_snapshot snap{};
  if (yukiplt_c_select_function_import(img, fn_sel, &snap).code != YUKIPLT_C_SUCCESS) return 0U;

  yukiplt_c_import_record rec{};
  char text_buf[1024]{};
  size_t req_cnt = 0U;
  size_t req_txt = 0U;
  uint32_t kind = 0U;
  size_t skipped = 0U;
  uintptr_t slot_addr = 0U;
  const yukiplt_c_error cp_err = yukiplt_c_import_snapshot_copy(
      &snap, &rec, 1U, text_buf, sizeof(text_buf), &req_cnt, &req_txt, &kind, &skipped);
  if (cp_err.code == YUKIPLT_C_SUCCESS && req_cnt != 0U) {
    slot_addr = rec.slot_address;
  } else if (cp_err.code == YUKIPLT_C_OUT_OF_BOUNDS && req_cnt != 0U) {
    const size_t alloc_txt = req_txt != 0U ? req_txt : 1U;
    auto* heap_recs = static_cast<yukiplt_c_import_record*>(
        std::calloc(req_cnt, sizeof(yukiplt_c_import_record)));
    auto* heap_txt = static_cast<char*>(std::calloc(alloc_txt, 1U));
    if (heap_recs != nullptr && heap_txt != nullptr &&
        yukiplt_c_import_snapshot_copy(&snap, heap_recs, req_cnt, heap_txt, alloc_txt, &req_cnt,
                                       &req_txt, &kind, &skipped)
                .code == YUKIPLT_C_SUCCESS &&
        req_cnt != 0U) {
      slot_addr = heap_recs[0].slot_address;
    }
    std::free(heap_recs);
    std::free(heap_txt);
  }
  (void)yukiplt_c_import_snapshot_destroy(&snap);
  return slot_addr;
}
#endif

#if YUKICONNECTOR_HAS_IHOOK
[[nodiscard]] inline int32_t map_ihook_code(int32_t code) noexcept {
  switch (code) {
    case YUKIIHOOK_C_SUCCESS:
      return YUKICONNECTOR_C_OK;
    case YUKIIHOOK_C_NULL_POINTER:
      return YUKICONNECTOR_C_NULL_POINTER;
    case YUKIIHOOK_C_OUT_OF_MEMORY:
    case YUKIIHOOK_C_INSUFFICIENT_CAPACITY:
    case YUKIIHOOK_C_NO_TRAMPOLINE_MAPPING:
      return YUKICONNECTOR_C_OUT_OF_MEMORY;
    case YUKIIHOOK_C_PERMISSION_DENIED:
    case YUKIIHOOK_C_TRAMPOLINE_PROTECTION:
      return YUKICONNECTOR_C_PERMISSION_DENIED;
    case YUKIIHOOK_C_NOT_FOUND:
      return YUKICONNECTOR_C_NOT_FOUND;
    case YUKIIHOOK_C_ALREADY_HOOKED:
    case YUKIIHOOK_C_OVERLAPPING_TARGET:
      return YUKICONNECTOR_C_ALREADY_HOOKED;
    case YUKIIHOOK_C_CONCURRENT_UNSAFE:
      return YUKICONNECTOR_C_BUSY;
    case YUKIIHOOK_C_PATCH_REJECTED:
      return YUKICONNECTOR_C_PATCH_REJECTED;
    case YUKIIHOOK_C_INDETERMINATE:
      return YUKICONNECTOR_C_INDETERMINATE;
    case YUKIIHOOK_C_FORK_IN_PROGRESS:
      return YUKICONNECTOR_C_FORK_IN_PROGRESS;
    case YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE:
      return YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE;
    case YUKIIHOOK_C_FEATURE_DISABLED:
      return YUKICONNECTOR_C_FEATURE_DISABLED;
    case YUKIIHOOK_C_UNSUPPORTED_ARCHITECTURE:
    case YUKIIHOOK_C_UNSUPPORTED_INSTRUCTION:
    case YUKIIHOOK_C_UNSUPPORTED_PLATFORM:
    case YUKIIHOOK_C_GCS_INCOMPATIBLE:
    case YUKIIHOOK_C_OVERLAPPING_LITERAL:
    case YUKIIHOOK_C_UNREACHABLE_BRANCH:
    case YUKIIHOOK_C_SYMBOL_TOO_SHORT:
    case YUKIIHOOK_C_INTERIOR_BRANCH_TARGET:
      return YUKICONNECTOR_C_UNSUPPORTED;
    default:
      return YUKICONNECTOR_C_INVALID_ARGUMENT;
  }
}

inline int32_t set_ihook_error(yukiconnector_c_error_info* out, int32_t code,
                               uint32_t stage = 0U) noexcept {
  return set_error(
      out, map_ihook_code(code),
      code == YUKIIHOOK_C_SUCCESS ? YUKICONNECTOR_C_SOURCE_NONE : YUKICONNECTOR_C_SOURCE_IHOOK,
      code, 0, stage);
}
#endif

#if YUKICONNECTOR_HAS_LINKER
struct TrackedImageEntry {
  yukilinker_c_image_id id{};
  const void* program_headers = nullptr;
  uintptr_t load_bias = 0U;
  uintptr_t mapping_start = 0U;
  size_t mapping_size = 0U;
  size_t program_header_count = 0U;
  uint32_t mapping_flags = 0U;
  uint32_t reserved = 0U;
};

struct TrackedImageChunk {
  TrackedImageEntry slots[32]{};
  TrackedImageChunk* next = nullptr;
};

struct ObserverCallFrame {
  ObserverCallFrame* next = nullptr;
  pthread_t thread{};
  uint32_t pid = 0U;
  uint32_t reserved = 0U;
};

struct ThreadViewScratch {
  ThreadViewScratch* next = nullptr;
  pthread_t thread{};
  uint32_t pid = 0U;
  int32_t tid = 0;
  uint8_t has_dlerror = 0U;
  uint64_t phdrs[512]{};
  char name[1024]{};
  char dlerror_buf[512]{};
};

struct TrackedImageTable {
  PidSpinLock lock{};
  ObserverCallFrame* observer_calls = nullptr;
  TrackedImageChunk* overflow = nullptr;
  ThreadViewScratch* scratch_head = nullptr;
  TrackedImageEntry inline_slots[32]{};

  void upsert(yukilinker_c_image_id id, uintptr_t load_bias, uintptr_t mapping_start,
              size_t mapping_size, const void* phdrs, size_t phnum,
              uint32_t mapping_flags) noexcept;
  void remove(yukilinker_c_image_id id) noexcept;
  [[nodiscard]] bool lookup(yukilinker_c_image_id id, TrackedImageEntry* out) noexcept;
  [[nodiscard]] size_t snapshot(TrackedImageEntry* inline_buf, size_t inline_cap,
                                TrackedImageEntry** heap_out) noexcept;
  void clear() noexcept;
  void reset_after_fork_child() noexcept;

  void enter_observer(ObserverCallFrame* frame) noexcept;
  void leave_observer(ObserverCallFrame* frame) noexcept;
  [[nodiscard]] bool in_observer_on_current_thread() noexcept;

  [[nodiscard]] ThreadViewScratch* thread_scratch() noexcept;
  void seed_from_runtime(yukilinker_c_runtime* rt) noexcept;
};

[[nodiscard]] inline bool linker_phase_is_mapped(uint32_t phase) noexcept {
  return phase == YUKILINKER_C_IMAGE_INITIALIZING || phase == YUKILINKER_C_IMAGE_READY ||
         phase == YUKILINKER_C_IMAGE_CLOSING;
}

[[nodiscard]] const void* resolve_in_memory_phdrs(const yukilinker_c_image_record* rec,
                                                  const void* snap_phdrs, size_t phnum) noexcept;

[[nodiscard]] bool lookup_private_image_symbol(yukilinker_c_runtime* rt, yukilinker_c_image_id id,
                                               const char* sym_name, void** out_addr,
                                               size_t* out_size,
                                               bool acquire_lease = true) noexcept;

[[nodiscard]] bool match_library_name(const char* candidate_path, const char* query_name) noexcept;

struct LinkerProviderCore {
  TrackedImageTable table{};
  yukilinker_c_runtime* runtime = nullptr;
  int active = 0;  // 0=inactive, 1=active, 2=activating, 3=unbinding, 4=broken
};
#endif  // YUKICONNECTOR_HAS_LINKER

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK
[[nodiscard]] inline yukiihook_c_image_view make_private_ihook_view(
    yukilinker_c_image_id id, uintptr_t load_bias, uintptr_t mapping_start, size_t mapping_size,
    const void* phdrs, size_t phnum, uint32_t mapping_flags, bool closing,
    const char* name) noexcept {
  yukiihook_c_image_view view{};
  view.struct_size = sizeof(view);
  view.flags =
      YUKIIHOOK_C_IMAGE_FLAG_PRIVATE |
      ((mapping_flags & YUKILINKER_C_MAPPING_FILE_BACKED) != 0U ? YUKIIHOOK_C_IMAGE_FLAG_FILE_BACKED
                                                                : 0U) |
      (closing ? YUKIIHOOK_C_IMAGE_FLAG_CLOSING : 0U);
  view.instance_token = id.generation;
  view.namespace_id = id.namespace_id;
  view.load_bias = load_bias;
  view.mapping_start = mapping_start;
  view.mapping_size = mapping_size;
  view.program_headers = phdrs;
  view.program_header_count = phnum;
  view.name = name;
  return view;
}

void fill_ihook_image_provider(LinkerProviderCore* core,
                               yukiihook_c_image_provider* out_provider) noexcept;
#endif

#if YUKICONNECTOR_HAS_PLT
struct RuleDriverRuntimeOps {
  int32_t (*destroy)(yukiconnector_c_rule_driver* drv,
                     yukiconnector_c_error_info* out_err) noexcept;
  yukiplt_c_rules* (*borrow_rules)(yukiconnector_c_rule_driver* drv) noexcept;
  const yukiplt_c_rules* (*borrow_rules_const)(const yukiconnector_c_rule_driver* drv) noexcept;
  void (*set_mux_attached)(yukiconnector_c_rule_driver* drv, bool attached) noexcept;
  int32_t (*ensure_ihook_observer)(yukiconnector_c_rule_driver* drv,
                                   yukiconnector_c_error_info* out_err) noexcept;
  void (*reset_after_fork_child)(yukiconnector_c_rule_driver* drv) noexcept;
  void (*on_private_pre_init)(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                              const void* phdrs, size_t phnum, uint64_t instance_token,
                              const char* origin) noexcept;
  int32_t (*check_private_pre_unmap)(yukiconnector_c_rule_driver* drv,
                                     uint64_t instance_token) noexcept;
  int32_t (*on_private_pre_unmap)(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                                  const void* phdrs, size_t phnum,
                                  uint64_t instance_token) noexcept;
  void (*on_private_retired)(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                             const void* phdrs, size_t phnum, uint64_t instance_token) noexcept;
};

#if YUKICONNECTOR_ENABLE_PLT_RULES
[[nodiscard]] int32_t create_managed_rule_driver(yukiconnector_c_rule_driver** out_drv,
                                                 const RuleDriverRuntimeOps** out_ops,
                                                 yukiconnector_c_error_info* out_err) noexcept;
#endif

void unwind_bridge_prepare_fork() noexcept;
void unwind_bridge_after_fork_parent() noexcept;
void unwind_bridge_after_fork_child() noexcept;
void stealth_session_prepare_fork() noexcept;
void stealth_session_after_fork_parent() noexcept;
void stealth_session_after_fork_child() noexcept;
void stealth_session_adopt_managed_fork_child() noexcept;
#endif

#if YUKICONNECTOR_HAS_IHOOK
[[nodiscard]] uint32_t active_connector_symbol_hooks() noexcept;
#endif

}  // namespace yukiconnector::internal

#endif  // YUKICONNECTOR_INTERNAL_HPP_
