// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include "internal.hpp"

#if YUKICONNECTOR_HAS_PLT

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>
#include <yukiplt.hpp>

namespace {

constexpr size_t kMaxBatchSlots = 64U;
constexpr size_t kMaxSharedUnwinders = 3U;
constexpr uint32_t kImportSources =
    yukiplt::kSourceJmprel | yukiplt::kSourceNativeDynamic | yukiplt::kSourceNativeAndroidPacked;
constexpr int kLogLevelInfo = 1;
constexpr int kLogLevelError = 3;

struct PendingLog {
  void (*fn)(void*, int, const char*) = nullptr;
  void* user = nullptr;
  int level = 0;
  char msg[384]{};
};

struct PendingLogBatch {
  static constexpr size_t kInlineCap = 8U;
  PendingLog inline_logs[kInlineCap]{};
  PendingLog* heap_logs = nullptr;
  size_t count = 0U;
  size_t cap = kInlineCap;

  PendingLogBatch() noexcept = default;
  ~PendingLogBatch() { std::free(static_cast<void*>(heap_logs)); }
  PendingLogBatch(const PendingLogBatch&) = delete;
  PendingLogBatch& operator=(const PendingLogBatch&) = delete;

  void push(const PendingLog& item) noexcept {
    if (item.fn == nullptr) return;
    if (count == cap) {
      if (cap > SIZE_MAX / 2U / sizeof(PendingLog)) return;
      const size_t next_cap = cap * 2U;
      PendingLog* grown = nullptr;
      if (heap_logs == nullptr) {
        grown = static_cast<PendingLog*>(std::malloc(next_cap * sizeof(PendingLog)));
        if (grown == nullptr) return;
        std::memcpy(grown, inline_logs, count * sizeof(PendingLog));
      } else {
        grown = static_cast<PendingLog*>(
            std::realloc(static_cast<void*>(heap_logs), next_cap * sizeof(PendingLog)));
        if (grown == nullptr) return;
      }
      heap_logs = grown;
      cap = next_cap;
    }
    PendingLog* const dst = heap_logs != nullptr ? &heap_logs[count] : &inline_logs[count];
    *dst = item;
    ++count;
  }

  void flush() noexcept {
    PendingLog* const items = heap_logs != nullptr ? heap_logs : inline_logs;
    for (size_t i = 0U; i < count; ++i) {
      if (items[i].fn != nullptr) items[i].fn(items[i].user, items[i].level, items[i].msg);
    }
    count = 0U;
  }
};

struct Entry {
  uint64_t id = 0U;
  yukiplt::NamedImage image;
  yukiplt::HookHandle handle;
  size_t slot_count = 0U;
  size_t refcount = 0U;
  bool pinned_forever = false;
  int recovery = 0;
};

yukiconnector::internal::PidRecursiveLock g_lock{};
yukiconnector_c_unwind_bridge_config g_config{};
uint64_t g_next_id = 1U;
Entry** g_entries = nullptr;
size_t g_entry_count = 0U;
size_t g_entry_cap = 0U;
std::atomic<size_t> g_active_count{0U};
int g_orphan_recovery = 0;
std::atomic<bool> g_orphan_active{false};

void log_message_locked(PendingLogBatch& logs, int level, const char* fmt, ...) noexcept {
  if (g_config.log == nullptr) return;
  PendingLog entry{};
  entry.fn = g_config.log;
  entry.user = g_config.log_user;
  entry.level = level;
  va_list ap;
  va_start(ap, fmt);
  (void)std::vsnprintf(entry.msg, sizeof(entry.msg), fmt, ap);
  va_end(ap);
  logs.push(entry);
}

[[nodiscard]] bool ensure_entry_capacity() noexcept {
  if (g_entry_count < g_entry_cap) return true;
  const size_t next_cap = g_entry_cap == 0U ? 4U : g_entry_cap * 2U;
  if (next_cap > SIZE_MAX / sizeof(Entry*)) return false;
  auto* grown =
      static_cast<Entry**>(std::realloc(static_cast<void*>(g_entries), next_cap * sizeof(Entry*)));
  if (grown == nullptr) return false;
  g_entries = grown;
  g_entry_cap = next_cap;
  return true;
}

void erase_entry_at(size_t index) noexcept {
  if (index >= g_entry_count) return;
  delete g_entries[index];
  for (size_t i = index; i + 1U < g_entry_count; ++i) {
    g_entries[i] = g_entries[i + 1U];
  }
  --g_entry_count;
  g_entries[g_entry_count] = nullptr;
  g_active_count.store(g_entry_count, std::memory_order_release);
}

[[nodiscard]] bool same_image(const yukiplt::NamedImage& left,
                              const yukiplt::NamedImage& right) noexcept {
  return left.image.load_bias == right.image.load_bias &&
         left.image.phdr_table == right.image.phdr_table &&
         left.image.phdr_count == right.image.phdr_count &&
         left.image.instance_token == right.image.instance_token && left.path == right.path;
}

[[nodiscard]] Entry* find_entry_by_image(const yukiplt::NamedImage& image) noexcept {
  for (size_t i = 0U; i < g_entry_count; ++i) {
    Entry* const entry = g_entries[i];
    if (entry != nullptr && same_image(entry->image, image)) return entry;
  }
  return nullptr;
}

[[nodiscard]] size_t find_entry_index_by_id(uint64_t id) noexcept {
  for (size_t i = 0U; i < g_entry_count; ++i) {
    if (g_entries[i] != nullptr && g_entries[i]->id == id) return i;
  }
  return g_entry_count;
}

[[nodiscard]] void* replacement_for_import(std::string_view name) noexcept {
  if (name == "dl_iterate_phdr") return g_config.iterate_phdr_replacement;
#if defined(__arm__)
  if (name == "dl_unwind_find_exidx") return g_config.find_exidx_replacement;
#endif
  return nullptr;
}

[[nodiscard]] uintptr_t read_resolved_slot(const yukiplt::NamedImage& module_image,
                                           uintptr_t slot_addr) noexcept {
  if (slot_addr == 0U || (slot_addr % sizeof(void*)) != 0U ||
      slot_addr > UINTPTR_MAX - sizeof(void*)) {
    return 0U;
  }
  struct ReadCtx {
    const yukiplt::NamedImage* img;
    uintptr_t slot;
    uintptr_t value;
  } ctx{&module_image, slot_addr, 0U};
  (void)yukiconnector::internal::system_iterate_phdr(
      [](struct dl_phdr_info* info, size_t, void* raw) -> int {
        auto* c = static_cast<ReadCtx*>(raw);
        if (info == nullptr || c == nullptr || c->img == nullptr) return 0;
        if (static_cast<uintptr_t>(info->dlpi_addr) == c->img->image.load_bias &&
            reinterpret_cast<uintptr_t>(info->dlpi_phdr) ==
                reinterpret_cast<uintptr_t>(c->img->image.phdr_table) &&
            static_cast<size_t>(info->dlpi_phnum) == c->img->image.phdr_count) {
          if (yukiconnector::internal::slot_in_phdr_readable_load(
                  c->img->image.load_bias, info->dlpi_phdr, static_cast<size_t>(info->dlpi_phnum),
                  c->slot)) {
            c->value =
                __atomic_load_n(reinterpret_cast<const uintptr_t*>(c->slot), __ATOMIC_RELAXED);
          }
          return 1;
        }
        return 0;
      },
      &ctx);
  return ctx.value;
}

void discover_shared_unwinders(const yukiplt::NamedImage& module_image,
                               const yukiplt::FunctionImportSnapshot& snapshot,
                               yukiplt::NamedImage (&out_unwinders)[kMaxSharedUnwinders],
                               size_t& out_count) noexcept {
  out_count = 0U;
  uintptr_t unwind_target = 0U;
  uintptr_t throw_target = 0U;
  uintptr_t resume_target = 0U;
  uintptr_t personality_target = 0U;
  for (const auto& imp : snapshot.imports) {
    const std::string_view name = imp.base.import.symbol.view();
    if (unwind_target == 0U && name == "_Unwind_RaiseException") {
      unwind_target = read_resolved_slot(module_image, imp.base.import.slot_address);
    } else if (throw_target == 0U && name == "__cxa_throw") {
      throw_target = read_resolved_slot(module_image, imp.base.import.slot_address);
    } else if (resume_target == 0U && name == "_Unwind_Resume") {
      resume_target = read_resolved_slot(module_image, imp.base.import.slot_address);
    } else if (personality_target == 0U && name == "__gxx_personality_v0") {
      personality_target = read_resolved_slot(module_image, imp.base.import.slot_address);
    }
  }
  const uintptr_t candidates[] = {unwind_target, throw_target, resume_target, personality_target};
  for (const uintptr_t target : candidates) {
    if (target == 0U || out_count >= kMaxSharedUnwinders) continue;
    auto found = yukiplt::find_image_containing(reinterpret_cast<const void*>(target));
    if (!found || same_image(found.value(), module_image)) continue;
    bool duplicate = false;
    for (size_t i = 0U; i < out_count; ++i) {
      if (same_image(out_unwinders[i], found.value())) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) continue;
    out_unwinders[out_count++] = std::move(found.value());
  }
}

void bump_refcount(Entry& entry) noexcept {
  if (!entry.pinned_forever) ++entry.refcount;
}

[[nodiscard]] yukiplt::Error stealth_unhook_handle(
    yukiplt::HookHandle& handle, yukiplt::SlotReport* slots, size_t count,
    yukiplt::OperationDiagnostic* diagnostic) noexcept {
  if (yukiconnector_c_stealth_cache_window_active() == 0) {
    return yukiplt::unhook_diagnosed(handle, slots, count, diagnostic);
  }
  auto& cache = *static_cast<yukiplt::MapsCache*>(yukiconnector_c_stealth_maps_cache_opaque());
  const yukiplt::Error err = yukiplt::unhook_cached(cache, handle, slots, count, diagnostic);
  if (!err.ok()) {
    yukiconnector_c_stealth_invalidate_fork_cache();
    if (handle.valid()) {
      return yukiplt::unhook_diagnosed(handle, slots, count, diagnostic);
    }
  }
  return err;
}

[[nodiscard]] bool attach_single_image(const yukiplt::NamedImage& image, uint64_t* out_id,
                                       yukiplt::NamedImage (*out_shared)[kMaxSharedUnwinders],
                                       size_t* out_shared_count, PendingLogBatch& logs) noexcept {
  *out_id = 0U;
  if (out_shared_count != nullptr) *out_shared_count = 0U;

  Entry* const existing = find_entry_by_image(image);
  if (existing != nullptr && out_shared == nullptr) {
    bump_refcount(*existing);
    *out_id = existing->id;
    return true;
  }

  auto snapshot = yukiplt::inspect_function_imports_named(image, kImportSources);
  if (!snapshot) {
    log_message_locked(logs, kLogLevelError, "system-unwind: inspect failed path=%s code=%u",
                       image.path.c_str(), static_cast<unsigned>(snapshot.error().code));
    return false;
  }

  if (out_shared != nullptr && out_shared_count != nullptr) {
    discover_shared_unwinders(image, snapshot.value(), *out_shared, *out_shared_count);
  }

  if (existing != nullptr) {
    bump_refcount(*existing);
    *out_id = existing->id;
    return true;
  }

  size_t match_count = 0U;
  for (const auto& imp : snapshot.value().imports) {
    if (replacement_for_import(imp.base.import.symbol.view()) == nullptr) continue;
    if (match_count == kMaxBatchSlots) {
      log_message_locked(logs, kLogLevelError, "system-unwind: import batch limit exceeded path=%s",
                         image.path.c_str());
      return false;
    }
    ++match_count;
  }

  if (match_count == 0U) return true;

  auto* reqs = new (std::nothrow) yukiplt::FunctionHookRequestEx[match_count]{};
  auto* slots = new (std::nothrow) yukiplt::SlotReport[match_count]{};
  if (reqs == nullptr || slots == nullptr) {
    delete[] reqs;
    delete[] slots;
    return false;
  }

  size_t idx = 0U;
  for (const auto& imp : snapshot.value().imports) {
    if (idx >= match_count) break;
    void* const replacement = replacement_for_import(imp.base.import.symbol.view());
    if (replacement == nullptr) continue;
    reqs[idx++] = yukiplt::FunctionHookRequestEx{yukiplt::exact_function_selector(imp), replacement,
                                                 nullptr, false, 0U};
  }

  yukiplt_c_error cap_err{};
  if (yukiconnector_c_stealth_capture_maps(&cap_err) != YUKICONNECTOR_C_OK) {
    log_message_locked(logs, kLogLevelError,
                       "system-unwind: capture_maps failed path=%s code=%u sys=%d",
                       image.path.c_str(), static_cast<unsigned>(cap_err.code),
                       static_cast<int>(cap_err.sys_errno));
    delete[] reqs;
    delete[] slots;
    return false;
  }

  auto& cache = *static_cast<yukiplt::MapsCache*>(yukiconnector_c_stealth_maps_cache_opaque());
  yukiplt::OperationDiagnostic diag{};
  auto hooked =
      yukiplt::hook_function_imports_named_cached(cache, image, reqs, match_count, slots, &diag);
  delete[] reqs;
  delete[] slots;

  if (hooked.ok()) {
    Entry* const entry = new (std::nothrow) Entry{};
    if (entry == nullptr ||
        entry->image.path.try_assign(image.path.view()) != yukiplt::detail::SmallVecStatus::kOk ||
        g_next_id == 0U || !ensure_entry_capacity()) {
      delete entry;
      auto* rollback_slots = new (std::nothrow) yukiplt::SlotReport[match_count]{};
      yukiplt::OperationDiagnostic rollback_diag{};
      const yukiplt::Error rb_err =
          stealth_unhook_handle(hooked.handle, rollback_slots,
                                rollback_slots != nullptr ? match_count : 0U, &rollback_diag);
      delete[] rollback_slots;
      if (!rb_err.ok() && !rollback_diag.handle_consumed && hooked.handle.valid()) {
        yukiconnector_c_stealth_set_recovery(&g_orphan_recovery, 1);
        g_orphan_active.store(true, std::memory_order_release);
        log_message_locked(logs, kLogLevelError,
                           "system-unwind: OOM rollback failed path=%s code=%u", image.path.c_str(),
                           static_cast<unsigned>(rb_err.code));
      }
      return false;
    }
    entry->id = g_next_id++;
    entry->image.image = image.image;
    entry->handle = std::move(hooked.handle);
    entry->slot_count = match_count;
    entry->refcount = 1U;
    entry->pinned_forever = false;
    g_entries[g_entry_count++] = entry;
    g_active_count.store(g_entry_count, std::memory_order_release);
    *out_id = entry->id;
    log_message_locked(logs, kLogLevelInfo, "system-unwind: hooked %zu slot(s) in %s", match_count,
                       image.path.c_str());
    return true;
  }

  if (hooked.handle.valid()) {
    auto* rollback_slots = new (std::nothrow) yukiplt::SlotReport[match_count]{};
    yukiplt::OperationDiagnostic rollback_diag{};
    const yukiplt::Error rb_err =
        stealth_unhook_handle(hooked.handle, rollback_slots,
                              rollback_slots != nullptr ? match_count : 0U, &rollback_diag);
    delete[] rollback_slots;
    if (!rb_err.ok() && !rollback_diag.handle_consumed && hooked.handle.valid()) {
      Entry* const entry = new (std::nothrow) Entry{};
      if (entry != nullptr &&
          entry->image.path.try_assign(image.path.view()) == yukiplt::detail::SmallVecStatus::kOk &&
          g_next_id != 0U && ensure_entry_capacity()) {
        entry->id = g_next_id++;
        entry->image.image = image.image;
        entry->handle = std::move(hooked.handle);
        entry->slot_count = match_count;
        entry->refcount = 0U;
        entry->pinned_forever = false;
        yukiconnector_c_stealth_set_recovery(&entry->recovery, 1);
        g_entries[g_entry_count++] = entry;
        g_active_count.store(g_entry_count, std::memory_order_release);
      } else {
        delete entry;
        yukiconnector_c_stealth_set_recovery(&g_orphan_recovery, 1);
        g_orphan_active.store(true, std::memory_order_release);
      }
      log_message_locked(logs, kLogLevelError,
                         "system-unwind: hook rollback deferred path=%s code=%u cause=%s",
                         image.path.c_str(), static_cast<unsigned>(rb_err.code),
                         yukiplt::error_cause_name(rollback_diag.cause));
    }
  }

  log_message_locked(logs, kLogLevelError,
                     "system-unwind: hook failed path=%s code=%u cause=%s sys=%d",
                     image.path.c_str(), static_cast<unsigned>(hooked.error.code),
                     yukiplt::error_cause_name(diag.cause), hooked.error.sys_errno);
  return false;
}

void rollback_attached_id(uint64_t id, PendingLogBatch& logs) noexcept {
  const size_t entry_index = find_entry_index_by_id(id);
  if (entry_index == g_entry_count) return;
  Entry& entry = *g_entries[entry_index];
  if (entry.pinned_forever) return;
  if (entry.refcount > 1U) {
    --entry.refcount;
    return;
  }
  auto* slots =
      entry.slot_count > 0U ? new (std::nothrow) yukiplt::SlotReport[entry.slot_count]{} : nullptr;
  yukiplt::OperationDiagnostic diag{};
  const yukiplt::Error err =
      stealth_unhook_handle(entry.handle, slots, slots != nullptr ? entry.slot_count : 0U, &diag);
  delete[] slots;
  if (err.ok() || diag.handle_consumed || !entry.handle.valid()) {
    yukiconnector_c_stealth_set_recovery(&entry.recovery, 0);
    erase_entry_at(entry_index);
    return;
  }
  entry.refcount = 0U;
  yukiconnector_c_stealth_set_recovery(&entry.recovery, 1);
  log_message_locked(logs, kLogLevelError,
                     "system-unwind: attach rollback failed path=%s code=%u cause=%s",
                     entry.image.path.c_str(), static_cast<unsigned>(err.code),
                     yukiplt::error_cause_name(diag.cause));
}

void remove_binding_id(yukiconnector_c_unwind_binding& binding, uint8_t index) noexcept {
  for (uint8_t i = index; i + 1U < binding.count; ++i) {
    binding.ids[i] = binding.ids[i + 1U];
  }
  if (binding.count > 0U) binding.ids[--binding.count] = 0U;
}

}  // namespace

extern "C" int yukiconnector_c_unwind_bridge_configure(
    const yukiconnector_c_unwind_bridge_config* cfg) noexcept {
  if (cfg != nullptr && cfg->struct_size < sizeof(*cfg)) return 0;
  yukiconnector::internal::ScopedRecursiveLock guard(g_lock);
  g_config = cfg != nullptr ? *cfg : yukiconnector_c_unwind_bridge_config{};
  return 1;
}

extern "C" int yukiconnector_c_unwind_bridge_attach(
    const void* module_anchor, yukiconnector_c_unwind_binding* out_binding) noexcept {
  if (out_binding != nullptr) *out_binding = {};
  if (module_anchor == nullptr) return 0;

  if (yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 0) return 0;

  PendingLogBatch logs;
  bool all_ok = false;
  bool found_ok = false;
  {
    yukiconnector::internal::ScopedRecursiveLock guard(g_lock);
    auto found = yukiplt::find_image_containing(module_anchor);
    if (found) {
      found_ok = true;
      const bool pin_forever = out_binding == nullptr;
      uint64_t attached_ids[4]{};
      uint8_t attached_count = 0U;
      auto record_id = [&](uint64_t id) noexcept {
        if (id == 0U || attached_count >= sizeof(attached_ids) / sizeof(attached_ids[0])) return;
        for (uint8_t j = 0U; j < attached_count; ++j) {
          if (attached_ids[j] == id) return;
        }
        attached_ids[attached_count++] = id;
      };

      uint64_t id0 = 0U;
      yukiplt::NamedImage shared_unwinders[kMaxSharedUnwinders];
      size_t shared_count = 0U;
      all_ok = attach_single_image(found.value(), &id0, &shared_unwinders, &shared_count, logs);
      if (all_ok) {
        record_id(id0);
        for (size_t i = 0U; i < shared_count; ++i) {
          uint64_t shared_id = 0U;
          if (!attach_single_image(shared_unwinders[i], &shared_id, nullptr, nullptr, logs)) {
            all_ok = false;
            break;
          }
          record_id(shared_id);
        }
      }

      if (!all_ok) {
        for (uint8_t i = attached_count; i != 0U; --i) {
          rollback_attached_id(attached_ids[i - 1U], logs);
        }
        if (out_binding != nullptr) *out_binding = {};
      } else if (pin_forever) {
        for (uint8_t i = 0U; i < attached_count; ++i) {
          const size_t entry_index = find_entry_index_by_id(attached_ids[i]);
          if (entry_index < g_entry_count) {
            g_entries[entry_index]->pinned_forever = true;
            g_entries[entry_index]->refcount = 0U;
          }
        }
      } else if (out_binding != nullptr) {
        for (uint8_t i = 0U; i < attached_count; ++i) {
          out_binding->ids[out_binding->count++] = attached_ids[i];
        }
      }
    }
  }

  yukiconnector_c_stealth_operation_leave();
  if (!found_ok) return 0;
  logs.flush();
  return all_ok ? 1 : 0;
}

extern "C" int yukiconnector_c_unwind_bridge_detach(
    yukiconnector_c_unwind_binding* binding) noexcept {
  if (binding == nullptr) return 0;
  if (binding->count == 0U) return 1;
  if (binding->count > sizeof(binding->ids) / sizeof(binding->ids[0])) return 0;

  if (yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_RECOVER) == 0) return 0;
  PendingLogBatch logs;
  bool all_ok = true;
  {
    yukiconnector::internal::ScopedRecursiveLock guard(g_lock);
    for (uint8_t i = binding->count; i != 0U; --i) {
      const uint8_t binding_index = static_cast<uint8_t>(i - 1U);
      const size_t entry_index = find_entry_index_by_id(binding->ids[binding_index]);
      if (entry_index == g_entry_count) {
        remove_binding_id(*binding, binding_index);
        continue;
      }

      Entry& entry = *g_entries[entry_index];
      if (entry.pinned_forever) {
        remove_binding_id(*binding, binding_index);
        continue;
      }
      if (entry.refcount > 1U) {
        --entry.refcount;
        remove_binding_id(*binding, binding_index);
        continue;
      }

      auto* slots = entry.slot_count > 0U ? new (std::nothrow)
                                                yukiplt::SlotReport[entry.slot_count]{}
                                          : nullptr;
      yukiplt::OperationDiagnostic diag{};
      const yukiplt::Error err = stealth_unhook_handle(
          entry.handle, slots, slots != nullptr ? entry.slot_count : 0U, &diag);
      delete[] slots;
      if (err.ok() || diag.handle_consumed || !entry.handle.valid()) {
        yukiconnector_c_stealth_set_recovery(&entry.recovery, 0);
        erase_entry_at(entry_index);
        remove_binding_id(*binding, binding_index);
      } else {
        yukiconnector_c_stealth_set_recovery(&entry.recovery, 1);
        log_message_locked(logs, kLogLevelError,
                           "system-unwind: unhook failed path=%s code=%u cause=%s",
                           entry.image.path.c_str(), static_cast<unsigned>(err.code),
                           yukiplt::error_cause_name(diag.cause));
        all_ok = false;
      }
    }
  }

  yukiconnector_c_stealth_operation_leave();
  logs.flush();
  return all_ok ? 1 : 0;
}

extern "C" int yukiconnector_c_unwind_bridge_recover(void) noexcept {
  if (yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_RECOVER) == 0) return 0;
  PendingLogBatch logs;
  bool all_recovered = true;
  {
    yukiconnector::internal::ScopedRecursiveLock guard(g_lock);
    for (size_t i = g_entry_count; i != 0U; --i) {
      Entry& entry = *g_entries[i - 1U];
      if (entry.recovery == 0) continue;
      auto* slots = entry.slot_count > 0U ? new (std::nothrow)
                                                yukiplt::SlotReport[entry.slot_count]{}
                                          : nullptr;
      yukiplt::OperationDiagnostic diag{};
      const yukiplt::Error err = stealth_unhook_handle(
          entry.handle, slots, slots != nullptr ? entry.slot_count : 0U, &diag);
      delete[] slots;
      if (err.ok() || diag.handle_consumed || !entry.handle.valid()) {
        yukiconnector_c_stealth_set_recovery(&entry.recovery, 0);
        erase_entry_at(i - 1U);
      } else {
        log_message_locked(logs, kLogLevelError,
                           "system-unwind: recovery unhook failed path=%s code=%u cause=%s",
                           entry.image.path.c_str(), static_cast<unsigned>(err.code),
                           yukiplt::error_cause_name(diag.cause));
        all_recovered = false;
      }
    }
    if (g_orphan_active.load(std::memory_order_acquire)) {
      all_recovered = false;
    }
  }

  yukiconnector_c_stealth_operation_leave();
  logs.flush();
  return all_recovered ? 1 : 0;
}

extern "C" int yukiconnector_c_unwind_bridge_has_active_hooks(void) noexcept {
  return (g_active_count.load(std::memory_order_acquire) != 0U ||
          g_orphan_active.load(std::memory_order_acquire))
             ? 1
             : 0;
}

extern "C" void yukiconnector_c_unwind_bridge_trim_idle_storage(void) noexcept {
  yukiconnector::internal::ScopedRecursiveLock guard(g_lock);
  if (g_entry_count == 0U && g_entries != nullptr) {
    std::free(static_cast<void*>(g_entries));
    g_entries = nullptr;
    g_entry_cap = 0U;
  }
}

namespace yukiconnector::internal {

void unwind_bridge_prepare_fork() noexcept { g_lock.lock(); }

void unwind_bridge_after_fork_parent() noexcept { g_lock.unlock(); }

void unwind_bridge_after_fork_child() noexcept { g_lock.reset_after_fork_child(); }

}  // namespace yukiconnector::internal

#endif  // YUKICONNECTOR_HAS_PLT
