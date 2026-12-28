// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include "internal.hpp"

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_ENABLE_PLT_RULES

#include <new>

namespace {

constexpr size_t kUnloadingCacheCap = 64U;

struct UnloadingCachedImage {
  uint64_t instance_token = 0ULL;
  uintptr_t load_bias = 0U;
  const void* program_headers = nullptr;
  size_t program_header_count = 0U;
};

struct UnloadingCachedNode {
  UnloadingCachedNode* next = nullptr;
  UnloadingCachedImage entry{};
};

#if YUKICONNECTOR_HAS_IHOOK
struct TrackedSlotEntry {
  const yukiihook_c_slot_interceptor* slot = nullptr;
  uint64_t rule_id = 0ULL;
};

struct ClosureSlotGroup {
  ClosureSlotGroup* next = nullptr;
  void* orig_target = nullptr;
  void* stub_entry = nullptr;
  yukiihook_c_slot_interceptor* slot = nullptr;
  void** slot_orig_ptr = nullptr;
};

struct ClosureBiasSubRule {
  ClosureBiasSubRule* next = nullptr;
  uint64_t sub_rule_id = 0ULL;
  uintptr_t load_bias = 0U;
  uint32_t is_private = 0U;
  ClosureSlotGroup* group = nullptr;
  void** originals_array = nullptr;
  size_t capacity = 0U;
  size_t retired_used = 0U;
};

struct OwnedClosureRuleNode {
  OwnedClosureRuleNode* next = nullptr;
  uint64_t rule_id = 0ULL;
  uint64_t primary_rule_id = 0ULL;
  void* replacement = nullptr;
  void* user_data = nullptr;
  uint32_t slot_flags = 0U;
  bool split_by_bias = false;
  ClosureSlotGroup primary_group{};
  ClosureSlotGroup* extra_groups = nullptr;
  ClosureBiasSubRule* sub_rules = nullptr;
  void** originals_array = nullptr;
  size_t capacity = 0U;
  yukiplt_c_image_selector image_sel{};
  yukiplt_c_function_selector fn_sel{};
  char* image_name_copy = nullptr;
  char* symbol_copy = nullptr;
  char* version_copy = nullptr;
  char* dependency_copy = nullptr;
};
#endif

}  // namespace

struct yukiconnector_c_rule_driver {
  yukiconnector::internal::PidRecursiveLock lock{};
  yukiplt_c_rules rules{};
  yukiplt_c_error last_plt_error{};
  int active = 0;
  int mux_attached = 0;
  UnloadingCachedImage unloading_cache[kUnloadingCacheCap]{};
  UnloadingCachedNode* unloading_overflow = nullptr;
  size_t unloading_cursor = 0U;
#if YUKICONNECTOR_HAS_IHOOK
  yukiihook_c_image_observer* ihook_observer = nullptr;
  yukiihook_c_image_observer* pending_ihook_observer = nullptr;
  uint32_t observer_op_pid = 0U;
  TrackedSlotEntry inline_slots[16]{};
  TrackedSlotEntry* heap_slots = nullptr;
  size_t slot_count = 0U;
  size_t slot_capacity = 16U;
  OwnedClosureRuleNode* owned_closures = nullptr;
#endif
};

namespace yukiconnector::internal {

void rule_driver_set_mux_attached(yukiconnector_c_rule_driver* drv, bool attached) noexcept;
[[nodiscard]] int32_t rule_driver_ensure_ihook_observer(
    yukiconnector_c_rule_driver* drv, yukiconnector_c_error_info* out_err) noexcept;
void rule_driver_reset_after_fork_child(yukiconnector_c_rule_driver* drv) noexcept;
void rule_driver_on_private_pre_init(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                                     const void* phdrs, size_t phnum, uint64_t instance_token,
                                     const char* origin) noexcept;
[[nodiscard]] int32_t rule_driver_check_private_pre_unmap(yukiconnector_c_rule_driver* drv,
                                                          uint64_t instance_token) noexcept;
[[nodiscard]] int32_t rule_driver_on_private_pre_unmap(yukiconnector_c_rule_driver* drv,
                                                       uintptr_t load_bias, const void* phdrs,
                                                       size_t phnum,
                                                       uint64_t instance_token) noexcept;
void rule_driver_on_private_retired(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                                    const void* phdrs, size_t phnum,
                                    uint64_t instance_token) noexcept;

namespace {

#if YUKICONNECTOR_HAS_IHOOK
#define YC_OBSERVER_DETACHING (reinterpret_cast<yukiihook_c_image_observer*>(uintptr_t{1U}))
#define YC_OBSERVER_REGISTERING (reinterpret_cast<yukiihook_c_image_observer*>(uintptr_t{2U}))
#endif

void free_unloading_overflow_locked(yukiconnector_c_rule_driver* drv) noexcept {
  UnloadingCachedNode* cur = drv->unloading_overflow;
  drv->unloading_overflow = nullptr;
  while (cur != nullptr) {
    UnloadingCachedNode* next = cur->next;
    std::free(cur);
    cur = next;
  }
}

void cache_unloading_locked(yukiconnector_c_rule_driver* drv, uint64_t instance_token,
                            uintptr_t load_bias, const void* phdrs, size_t phnum) noexcept {
  if (instance_token == 0ULL) return;
  for (size_t i = 0U; i < kUnloadingCacheCap; ++i) {
    if (drv->unloading_cache[i].instance_token == instance_token) {
      drv->unloading_cache[i] = {instance_token, load_bias, phdrs, phnum};
      return;
    }
  }
  for (UnloadingCachedNode* cur = drv->unloading_overflow; cur != nullptr; cur = cur->next) {
    if (cur->entry.instance_token == instance_token) {
      cur->entry = {instance_token, load_bias, phdrs, phnum};
      return;
    }
  }
  for (size_t i = 0U; i < kUnloadingCacheCap; ++i) {
    if (drv->unloading_cache[i].instance_token == 0ULL) {
      drv->unloading_cache[i] = {instance_token, load_bias, phdrs, phnum};
      return;
    }
  }
  if (auto* node = static_cast<UnloadingCachedNode*>(std::calloc(1U, sizeof(UnloadingCachedNode)));
      node != nullptr) {
    node->entry = {instance_token, load_bias, phdrs, phnum};
    node->next = drv->unloading_overflow;
    drv->unloading_overflow = node;
    return;
  }
  const size_t slot = drv->unloading_cursor % kUnloadingCacheCap;
  drv->unloading_cursor = slot + 1U;
  drv->unloading_cache[slot] = {instance_token, load_bias, phdrs, phnum};
}

bool pop_unloading_cache_locked(yukiconnector_c_rule_driver* drv, uint64_t instance_token,
                                yukiplt_c_image* io_img) noexcept {
  auto apply_cached = [&](const UnloadingCachedImage& e) noexcept {
    if (io_img->program_headers == nullptr || io_img->program_header_count == 0U) {
      io_img->load_bias = e.load_bias;
      io_img->program_headers = e.program_headers;
      io_img->program_header_count = e.program_header_count;
    }
  };
  for (size_t i = 0U; i < kUnloadingCacheCap; ++i) {
    if (drv->unloading_cache[i].instance_token == instance_token) {
      apply_cached(drv->unloading_cache[i]);
      drv->unloading_cache[i] = {};
      return true;
    }
  }
  UnloadingCachedNode** link = &drv->unloading_overflow;
  while (*link != nullptr) {
    UnloadingCachedNode* cur = *link;
    if (cur->entry.instance_token == instance_token) {
      apply_cached(cur->entry);
      *link = cur->next;
      std::free(cur);
      return true;
    }
    link = &cur->next;
  }
  return false;
}

[[nodiscard]] bool binding_state_is_live(uint32_t state) noexcept {
  return state == YUKIPLT_C_RULE_INSTALLED || state == YUKIPLT_C_RULE_INDETERMINATE ||
         state == YUKIPLT_C_RULE_RESTORE_FAILED || state == YUKIPLT_C_RULE_ABANDONED;
}

void release_absent_system_bindings_locked(yukiconnector_c_rule_driver* drv, uintptr_t bias_filter,
                                           bool match_bias) noexcept;

#if YUKICONNECTOR_HAS_IHOOK
[[nodiscard]] TrackedSlotEntry* slot_entries_locked(yukiconnector_c_rule_driver* drv) noexcept {
  return drv->heap_slots != nullptr ? drv->heap_slots : drv->inline_slots;
}

[[nodiscard]] const TrackedSlotEntry* slot_entries_locked(
    const yukiconnector_c_rule_driver* drv) noexcept {
  return drv->heap_slots != nullptr ? drv->heap_slots : drv->inline_slots;
}

int32_t track_slot_locked(yukiconnector_c_rule_driver* drv,
                          const yukiihook_c_slot_interceptor* slot, uint64_t rule_id) noexcept {
  TrackedSlotEntry* entries = slot_entries_locked(drv);
  for (size_t i = 0U; i < drv->slot_count; ++i) {
    if (entries[i].slot == slot && entries[i].rule_id == rule_id) return YUKICONNECTOR_C_OK;
  }
  if (drv->slot_count == drv->slot_capacity) {
    if (drv->slot_capacity > (SIZE_MAX / (2U * sizeof(TrackedSlotEntry)))) {
      return YUKICONNECTOR_C_OUT_OF_MEMORY;
    }
    const size_t next_cap = drv->slot_capacity != 0U ? drv->slot_capacity * 2U : 16U;
    auto* grown = static_cast<TrackedSlotEntry*>(std::calloc(next_cap, sizeof(TrackedSlotEntry)));
    if (grown == nullptr) return YUKICONNECTOR_C_OUT_OF_MEMORY;
    std::memcpy(grown, entries, drv->slot_count * sizeof(TrackedSlotEntry));
    std::free(drv->heap_slots);
    drv->heap_slots = grown;
    drv->slot_capacity = next_cap;
    entries = grown;
  }
  entries[drv->slot_count++] = {slot, rule_id};
  return YUKICONNECTOR_C_OK;
}

void untrack_slot_rule_locked(yukiconnector_c_rule_driver* drv,
                              const yukiihook_c_slot_interceptor* slot, uint64_t rule_id) noexcept {
  TrackedSlotEntry* entries = slot_entries_locked(drv);
  for (size_t i = 0U; i < drv->slot_count;) {
    if (entries[i].slot == slot && entries[i].rule_id == rule_id) {
      entries[i] = entries[drv->slot_count - 1U];
      entries[--drv->slot_count] = {};
    } else {
      ++i;
    }
  }
}

bool untrack_slot_locked(yukiconnector_c_rule_driver* drv,
                         const yukiihook_c_slot_interceptor* slot) noexcept {
  TrackedSlotEntry* entries = slot_entries_locked(drv);
  bool any_removed = false;
  for (size_t i = 0U; i < drv->slot_count;) {
    if (entries[i].slot == slot) {
      entries[i] = entries[drv->slot_count - 1U];
      entries[--drv->slot_count] = {};
      any_removed = true;
    } else {
      ++i;
    }
  }
  return any_removed;
}

[[nodiscard]] bool copy_nullable_cstr(const char* src, char** out) noexcept {
  *out = nullptr;
  if (src == nullptr) return true;
  const size_t n = std::strlen(src) + 1U;
  auto* copy = static_cast<char*>(std::calloc(n, 1U));
  if (copy == nullptr) return false;
  std::memcpy(copy, src, n);
  *out = copy;
  return true;
}

void free_closure_node_strings(OwnedClosureRuleNode* n) noexcept {
  if (n == nullptr) return;
  std::free(n->image_name_copy);
  std::free(n->symbol_copy);
  std::free(n->version_copy);
  std::free(n->dependency_copy);
  n->image_name_copy = nullptr;
  n->symbol_copy = nullptr;
  n->version_copy = nullptr;
  n->dependency_copy = nullptr;
}

[[nodiscard]] bool private_image_matches_filter(const yukiplt_c_image_selector& filter,
                                                uintptr_t load_bias, const char* path) noexcept {
  const char* p = path != nullptr ? path : "";
  switch (filter.match) {
    case YUKIPLT_C_IMAGE_BIAS:
      return load_bias == filter.load_bias;
    case YUKIPLT_C_IMAGE_PATH:
      return filter.name != nullptr && std::strcmp(p, filter.name) == 0;
    case YUKIPLT_C_IMAGE_BASENAME: {
      if (filter.name == nullptr) return false;
      const char* slash = std::strrchr(p, '/');
      return std::strcmp(slash != nullptr ? slash + 1 : p, filter.name) == 0;
    }
    default:
      return false;
  }
}

[[nodiscard]] bool peek_got_in_verified_phdr(const yukiplt_c_image* img,
                                             const yukiplt_c_function_selector* fn_sel,
                                             void** out_val) noexcept {
  *out_val = nullptr;
  if (img == nullptr || fn_sel == nullptr) return false;
  const uintptr_t slot_addr = select_import_slot_address(img, fn_sel);
  if (!slot_in_phdr_readable_load(img->load_bias, img->program_headers, img->program_header_count,
                                  slot_addr)) {
    return false;
  }
  *out_val = __atomic_load_n(reinterpret_cast<void* const*>(slot_addr), __ATOMIC_ACQUIRE);
  return true;
}

// Snapshots live YukiPLT rule bindings once using stack storage with heap fallback; returns false
// only if snapshot/allocation fails (so fail-safe callers can assume conservatively busy).
template <typename Visitor>
[[nodiscard]] bool for_each_live_rule_binding_locked(const yukiconnector_c_rule_driver* drv,
                                                     Visitor&& visit) noexcept {
  if (drv == nullptr || drv->rules.token == 0ULL) return true;
  yukiplt_c_bindings bindings{};
  if (yukiplt_c_rules_snapshot_bindings(&drv->rules, &bindings).code != YUKIPLT_C_SUCCESS) {
    return false;
  }
  yukiplt_c_binding_record inline_recs[16]{};
  char inline_text[2048]{};
  size_t req_cnt = 0U;
  size_t req_txt = 0U;
  size_t recs_cap = 16U;
  yukiplt_c_binding_record* heap_recs = nullptr;
  char* heap_text = nullptr;
  const yukiplt_c_binding_record* recs = inline_recs;

  yukiplt_c_error cp_err = yukiplt_c_bindings_copy(&bindings, inline_recs, 16U, inline_text,
                                                   sizeof(inline_text), &req_cnt, &req_txt);
  if (cp_err.code == YUKIPLT_C_OUT_OF_BOUNDS && req_cnt != 0U) {
    const size_t alloc_cnt = req_cnt;
    const size_t alloc_txt = req_txt != 0U ? req_txt : 1U;
    heap_recs = static_cast<yukiplt_c_binding_record*>(
        std::calloc(alloc_cnt, sizeof(yukiplt_c_binding_record)));
    heap_text = static_cast<char*>(std::calloc(alloc_txt, 1U));
    if (heap_recs != nullptr && heap_text != nullptr) {
      cp_err = yukiplt_c_bindings_copy(&bindings, heap_recs, alloc_cnt, heap_text, alloc_txt,
                                       &req_cnt, &req_txt);
      recs = heap_recs;
      recs_cap = alloc_cnt;
    }
  }
  const bool ok = (cp_err.code == YUKIPLT_C_SUCCESS);
  if (ok) {
    const size_t cnt = req_cnt < recs_cap ? req_cnt : recs_cap;
    for (size_t i = 0U; i < cnt; ++i) {
      if (binding_state_is_live(recs[i].state) && visit(recs[i])) break;
    }
  }
  std::free(heap_recs);
  std::free(heap_text);
  (void)yukiplt_c_bindings_destroy(&bindings);
  return ok;
}

[[nodiscard]] bool is_node_stub_entry(const OwnedClosureRuleNode* n, const void* addr) noexcept {
  if (n == nullptr || addr == nullptr) return false;
  if (n->primary_group.stub_entry == addr) return true;
  for (const ClosureSlotGroup* g = n->extra_groups; g != nullptr; g = g->next) {
    if (g->stub_entry == addr) return true;
  }
  return false;
}

[[nodiscard]] bool group_has_live_bindings_locked(const yukiconnector_c_rule_driver* drv,
                                                  const OwnedClosureRuleNode* n,
                                                  const ClosureSlotGroup* grp,
                                                  uint64_t ignore_sub_rule_id = 0ULL) noexcept {
  for (const ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
    if (s->group != grp || s->sub_rule_id == 0ULL || s->sub_rule_id == ignore_sub_rule_id) {
      continue;
    }
    yukiplt_c_rule_statistics rstats{};
    if (yukiplt_c_rules_get_rule_statistics(&drv->rules, s->sub_rule_id, &rstats).code ==
            YUKIPLT_C_SUCCESS &&
        rstats.active_handles > 0U) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] size_t total_split_used_locked(const yukiconnector_c_rule_driver* drv,
                                             const OwnedClosureRuleNode* n) noexcept {
  size_t used = 0U;
  for (const ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
    used += s->retired_used;
    if (s->sub_rule_id == 0ULL) continue;
    yukiplt_c_rule_statistics rstats{};
    if (yukiplt_c_rules_get_rule_statistics(&drv->rules, s->sub_rule_id, &rstats).code ==
        YUKIPLT_C_SUCCESS) {
      used += rstats.original_used;
    }
  }
  return used;
}

void retire_bias_subrule_locked(yukiconnector_c_rule_driver* drv, ClosureBiasSubRule* s) noexcept {
  if (drv == nullptr || s == nullptr || s->sub_rule_id == 0ULL) return;
  yukiplt_c_rule_statistics rstats{};
  if (yukiplt_c_rules_get_rule_statistics(&drv->rules, s->sub_rule_id, &rstats).code ==
      YUKIPLT_C_SUCCESS) {
    s->retired_used += rstats.original_used;
  }
  yukiplt_c_rule_report rep{};
  (void)yukiplt_c_rules_remove(&drv->rules, s->sub_rule_id, &rep);
  (void)yukiplt_c_rule_report_destroy(&rep);
  if (s->group != nullptr && s->group->slot != nullptr) {
    untrack_slot_rule_locked(drv, s->group->slot, s->sub_rule_id);
  }
  s->sub_rule_id = 0ULL;
}

void retire_subrules_at_bias_locked(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                                    bool private_only) noexcept {
  for (OwnedClosureRuleNode* n = drv->owned_closures; n != nullptr; n = n->next) {
    if (n->rule_id == 0ULL || !n->split_by_bias) continue;
    for (ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
      if (s->sub_rule_id == 0ULL || s->load_bias != load_bias) continue;
      if ((private_only && s->is_private == 0U) || (!private_only && s->is_private != 0U)) {
        continue;
      }
      retire_bias_subrule_locked(drv, s);
    }
  }
}

[[nodiscard]] bool has_active_system_subrule_at_bias_locked(const yukiconnector_c_rule_driver* drv,
                                                            uintptr_t load_bias) noexcept {
  for (const OwnedClosureRuleNode* n = drv->owned_closures; n != nullptr; n = n->next) {
    if (n->rule_id == 0ULL || !n->split_by_bias) continue;
    for (const ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
      if (s->sub_rule_id != 0ULL && s->is_private == 0U && s->load_bias == load_bias) return true;
    }
  }
  return false;
}

[[nodiscard]] bool subrule_has_live_binding_for_exact_image_locked(
    const yukiconnector_c_rule_driver* drv, uint64_t sub_rule_id,
    const yukiplt_c_image* img) noexcept {
  if (drv == nullptr || sub_rule_id == 0ULL || img == nullptr) return false;
  bool live = false;
  (void)for_each_live_rule_binding_locked(drv, [&](const yukiplt_c_binding_record& r) noexcept {
    if (r.rule_id == sub_rule_id && r.image.load_bias == img->load_bias &&
        r.image.program_headers == img->program_headers &&
        r.image.program_header_count == img->program_header_count &&
        r.image.instance_token == img->instance_token) {
      live = true;
      return true;
    }
    return false;
  });
  return live;
}

[[nodiscard]] ClosureSlotGroup* acquire_slot_group_for_target_locked(
    const yukiconnector_c_rule_driver* drv, OwnedClosureRuleNode* n, void* target_val,
    uint64_t ignore_sub_rule_id = 0ULL) noexcept {
  if (target_val == nullptr || n->primary_group.orig_target == target_val) {
    return &n->primary_group;
  }
  for (ClosureSlotGroup* g = n->extra_groups; g != nullptr; g = g->next) {
    if (g->orig_target == target_val) return g;
  }
  auto claim_idle_group = [&](ClosureSlotGroup* g) noexcept -> bool {
    if (g->orig_target != nullptr &&
        group_has_live_bindings_locked(drv, n, g, ignore_sub_rule_id)) {
      return false;
    }
    g->orig_target = target_val;
    __atomic_store_n(g->slot_orig_ptr, target_val, __ATOMIC_RELEASE);
    return true;
  };
  if (claim_idle_group(&n->primary_group)) return &n->primary_group;
  for (ClosureSlotGroup* g = n->extra_groups; g != nullptr; g = g->next) {
    if (claim_idle_group(g)) return g;
  }
  auto* fresh = static_cast<ClosureSlotGroup*>(std::calloc(1U, sizeof(ClosureSlotGroup)));
  if (fresh == nullptr) return nullptr;
  if (yukiihook_c_slot_interceptor_create_closure(n->replacement, n->user_data, n->slot_flags,
                                                  &fresh->stub_entry, &fresh->slot_orig_ptr,
                                                  &fresh->slot) != YUKIIHOOK_C_SUCCESS) {
    std::free(fresh);
    return nullptr;
  }
  fresh->orig_target = target_val;
  __atomic_store_n(fresh->slot_orig_ptr, target_val, __ATOMIC_RELEASE);
  fresh->next = n->extra_groups;
  n->extra_groups = fresh;
  return fresh;
}

void ensure_bias_subrule_for_image_locked(yukiconnector_c_rule_driver* drv, OwnedClosureRuleNode* n,
                                          const yukiplt_c_image* img) noexcept {
  if (drv == nullptr || n == nullptr || img == nullptr || n->rule_id == 0ULL) return;
  void* got_val = nullptr;
  const bool has_got = peek_got_in_verified_phdr(img, &n->fn_sel, &got_val);
  if (has_got && is_node_stub_entry(n, got_val)) return;

  const uint32_t want_priv = (img->instance_token != 0ULL) ? 1U : 0U;
  ClosureBiasSubRule* existing = nullptr;
  for (ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
    if (s->load_bias == img->load_bias && s->sub_rule_id != 0ULL && s->is_private == want_priv) {
      existing = s;
      break;
    }
  }
  if (existing != nullptr) {
    if (!has_got || got_val == nullptr || existing->group->orig_target == got_val) return;
    if (existing->group->orig_target == nullptr ||
        (!subrule_has_live_binding_for_exact_image_locked(drv, existing->sub_rule_id, img) &&
         !group_has_live_bindings_locked(drv, n, existing->group, existing->sub_rule_id))) {
      existing->group->orig_target = got_val;
      __atomic_store_n(existing->group->slot_orig_ptr, got_val, __ATOMIC_RELEASE);
      return;
    }
    if (subrule_has_live_binding_for_exact_image_locked(drv, existing->sub_rule_id, img)) return;
    retire_bias_subrule_locked(drv, existing);
  }

  const size_t used = total_split_used_locked(drv, n);
  if (used >= n->capacity) return;
  const size_t sub_cap = n->capacity - used;
  ClosureSlotGroup* grp =
      acquire_slot_group_for_target_locked(drv, n, has_got ? got_val : nullptr, 0ULL);
  if (grp == nullptr) return;

  // Keep previously published original slots immutable for the lifetime of the closure rule.
  auto* target_sub = static_cast<ClosureBiasSubRule*>(std::calloc(1U, sizeof(ClosureBiasSubRule)));
  if (target_sub == nullptr) return;
  auto* sub_origs = new (std::nothrow) void*[sub_cap]();
  if (sub_origs == nullptr) {
    std::free(target_sub);
    return;
  }

  yukiplt_c_image_selector bias_sel{};
  bias_sel.struct_size = sizeof(bias_sel);
  bias_sel.match = YUKIPLT_C_IMAGE_BIAS;
  bias_sel.load_bias = img->load_bias;

  uint64_t sub_id = 0ULL;
  if (yukiplt_c_rules_add_function(&drv->rules, &bias_sel, &n->fn_sel, grp->stub_entry, sub_origs,
                                   sub_cap, &sub_id)
          .code != YUKIPLT_C_SUCCESS) {
    delete[] sub_origs;
    std::free(target_sub);
    return;
  }
  if (track_slot_locked(drv, grp->slot, sub_id) != YUKICONNECTOR_C_OK) {
    yukiplt_c_rule_report rep{};
    (void)yukiplt_c_rules_remove(&drv->rules, sub_id, &rep);
    (void)yukiplt_c_rule_report_destroy(&rep);
    delete[] sub_origs;
    std::free(target_sub);
    return;
  }
  target_sub->sub_rule_id = sub_id;
  target_sub->load_bias = img->load_bias;
  target_sub->is_private = want_priv;
  target_sub->group = grp;
  target_sub->originals_array = sub_origs;
  target_sub->capacity = sub_cap;
  target_sub->next = n->sub_rules;
  n->sub_rules = target_sub;
}

[[nodiscard]] bool owned_closure_needs_prepublish_locked(const yukiconnector_c_rule_driver* drv,
                                                         const OwnedClosureRuleNode* n) noexcept {
  if (n == nullptr || n->rule_id == 0ULL) return false;
  if (n->split_by_bias) return true;
  if (n->primary_rule_id == 0ULL || n->primary_group.slot_orig_ptr == nullptr) return false;
  if (__atomic_load_n(n->primary_group.slot_orig_ptr, __ATOMIC_ACQUIRE) == nullptr) return true;
  yukiplt_c_rule_statistics rstats{};
  return yukiplt_c_rules_get_rule_statistics(&drv->rules, n->primary_rule_id, &rstats).code ==
             YUKIPLT_C_SUCCESS &&
         rstats.active_handles == 0U;
}

void prepublish_owned_closures_for_refresh_locked(yukiconnector_c_rule_driver* drv) noexcept {
  for (OwnedClosureRuleNode* n = drv->owned_closures; n != nullptr; n = n->next) {
    if (!owned_closure_needs_prepublish_locked(drv, n)) continue;
    yukiplt_c_image_list list{};
    if (yukiplt_c_find_images(&n->image_sel, &list).code != YUKIPLT_C_SUCCESS) continue;
    yukiplt_c_image_record inline_imgs[8]{};
    char inline_txt[2048]{};
    size_t req_cnt = 0U;
    size_t req_txt = 0U;
    size_t imgs_cap = 8U;
    yukiplt_c_image_record* heap_imgs = nullptr;
    char* heap_txt = nullptr;
    const yukiplt_c_image_record* imgs = inline_imgs;
    yukiplt_c_error cp_err = yukiplt_c_image_list_copy(&list, inline_imgs, 8U, inline_txt,
                                                       sizeof(inline_txt), &req_cnt, &req_txt);
    if (cp_err.code == YUKIPLT_C_OUT_OF_BOUNDS && req_cnt != 0U) {
      const size_t alloc_cnt = req_cnt;
      const size_t alloc_txt = req_txt != 0U ? req_txt : 1U;
      heap_imgs = static_cast<yukiplt_c_image_record*>(
          std::calloc(alloc_cnt, sizeof(yukiplt_c_image_record)));
      heap_txt = static_cast<char*>(std::calloc(alloc_txt, 1U));
      if (heap_imgs != nullptr && heap_txt != nullptr) {
        cp_err = yukiplt_c_image_list_copy(&list, heap_imgs, alloc_cnt, heap_txt, alloc_txt,
                                           &req_cnt, &req_txt);
        imgs = heap_imgs;
        imgs_cap = alloc_cnt;
      }
    }
    if (cp_err.code == YUKIPLT_C_SUCCESS) {
      const size_t img_cnt = req_cnt < imgs_cap ? req_cnt : imgs_cap;
      if (n->split_by_bias) {
        for (ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
          if (s->sub_rule_id == 0ULL || s->is_private != 0U) continue;
          bool still_matches = false;
          for (size_t i = 0U; i < img_cnt; ++i) {
            if (imgs[i].image.load_bias == s->load_bias) {
              still_matches = true;
              break;
            }
          }
          if (!still_matches) retire_bias_subrule_locked(drv, s);
        }
        for (size_t i = 0U; i < img_cnt; ++i) {
          ensure_bias_subrule_for_image_locked(drv, n, &imgs[i].image);
        }
      } else {
        for (size_t i = 0U; i < img_cnt; ++i) {
          void* val = nullptr;
          if (peek_got_in_verified_phdr(&imgs[i].image, &n->fn_sel, &val) && val != nullptr &&
              !is_node_stub_entry(n, val)) {
            n->primary_group.orig_target = val;
            __atomic_store_n(n->primary_group.slot_orig_ptr, val, __ATOMIC_RELEASE);
            break;
          }
        }
      }
    }
    std::free(heap_imgs);
    std::free(heap_txt);
    (void)yukiplt_c_image_list_destroy(&list);
  }
}

void prepublish_owned_closures_for_private_image_locked(yukiconnector_c_rule_driver* drv,
                                                        const yukiplt_c_image* img,
                                                        const char* origin) noexcept {
  for (OwnedClosureRuleNode* n = drv->owned_closures; n != nullptr; n = n->next) {
    if (!owned_closure_needs_prepublish_locked(drv, n) ||
        !private_image_matches_filter(n->image_sel, img->load_bias, origin)) {
      continue;
    }
    if (n->split_by_bias) {
      ensure_bias_subrule_for_image_locked(drv, n, img);
    } else {
      void* val = nullptr;
      if (peek_got_in_verified_phdr(img, &n->fn_sel, &val) && val != nullptr &&
          !is_node_stub_entry(n, val)) {
        n->primary_group.orig_target = val;
        __atomic_store_n(n->primary_group.slot_orig_ptr, val, __ATOMIC_RELEASE);
      }
    }
  }
}

[[nodiscard]] void* find_live_binding_original_locked(const yukiconnector_c_rule_driver* drv,
                                                      uint64_t rule_id, void* const* orig_arr,
                                                      size_t cap) noexcept {
  if (drv == nullptr || rule_id == 0ULL || orig_arr == nullptr) return nullptr;
  void* live_orig = nullptr;
  (void)for_each_live_rule_binding_locked(drv, [&](const yukiplt_c_binding_record& r) noexcept {
    if (r.rule_id == rule_id && r.original_index < cap) {
      if (void* cand = yukiplt_c_load_original(&orig_arr[r.original_index]); cand != nullptr) {
        live_orig = cand;
        return true;
      }
    }
    return false;
  });
  return live_orig;
}

void sync_owned_closure_originals_locked(yukiconnector_c_rule_driver* drv) noexcept {
  for (OwnedClosureRuleNode* n = drv->owned_closures; n != nullptr; n = n->next) {
    if (n->rule_id == 0ULL) continue;
    if (n->split_by_bias) {
      for (ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
        if (s->sub_rule_id == 0ULL || s->group == nullptr || s->group->slot_orig_ptr == nullptr ||
            s->originals_array == nullptr ||
            __atomic_load_n(s->group->slot_orig_ptr, __ATOMIC_ACQUIRE) != nullptr) {
          continue;
        }
        void* resolved =
            find_live_binding_original_locked(drv, s->sub_rule_id, s->originals_array, s->capacity);
        for (size_t k = 0U; resolved == nullptr && k < s->capacity; ++k) {
          resolved = yukiplt_c_load_original(&s->originals_array[k]);
        }
        if (resolved != nullptr) {
          s->group->orig_target = resolved;
          __atomic_store_n(s->group->slot_orig_ptr, resolved, __ATOMIC_RELEASE);
        }
      }
      continue;
    }
    if (n->primary_rule_id == 0ULL || n->primary_group.slot_orig_ptr == nullptr ||
        n->originals_array == nullptr) {
      continue;
    }
    if (void* live_orig = find_live_binding_original_locked(drv, n->primary_rule_id,
                                                            n->originals_array, n->capacity);
        live_orig != nullptr) {
      n->primary_group.orig_target = live_orig;
      __atomic_store_n(n->primary_group.slot_orig_ptr, live_orig, __ATOMIC_RELEASE);
      continue;
    }
    yukiplt_c_rule_statistics rstats{};
    if (yukiplt_c_rules_get_rule_statistics(&drv->rules, n->primary_rule_id, &rstats).code ==
            YUKIPLT_C_SUCCESS &&
        rstats.original_used > 0U) {
      const size_t latest =
          (rstats.original_used <= n->capacity ? rstats.original_used : n->capacity) - 1U;
      void* cand = yukiplt_c_load_original(&n->originals_array[latest]);
      if (cand != nullptr &&
          (__atomic_load_n(n->primary_group.slot_orig_ptr, __ATOMIC_ACQUIRE) == nullptr ||
           rstats.active_handles <= 1U)) {
        n->primary_group.orig_target = cand;
        __atomic_store_n(n->primary_group.slot_orig_ptr, cand, __ATOMIC_RELEASE);
      }
      continue;
    }
    if (__atomic_load_n(n->primary_group.slot_orig_ptr, __ATOMIC_ACQUIRE) == nullptr) {
      for (size_t k = 0U; k < n->capacity; ++k) {
        if (void* cand = yukiplt_c_load_original(&n->originals_array[k]); cand != nullptr) {
          n->primary_group.orig_target = cand;
          __atomic_store_n(n->primary_group.slot_orig_ptr, cand, __ATOMIC_RELEASE);
          break;
        }
      }
    }
  }
}

[[nodiscard]] bool release_closure_node_resources_locked(yukiconnector_c_rule_driver* drv,
                                                         OwnedClosureRuleNode* n,
                                                         bool unhooked_cleanly) noexcept {
  (void)untrack_slot_locked(drv, n->primary_group.slot);
  for (ClosureSlotGroup* g = n->extra_groups; g != nullptr; g = g->next) {
    (void)untrack_slot_locked(drv, g->slot);
  }
  free_closure_node_strings(n);

  ClosureBiasSubRule* sub = n->sub_rules;
  n->sub_rules = nullptr;
  while (sub != nullptr) {
    ClosureBiasSubRule* next_sub = sub->next;
    if (unhooked_cleanly) {
      delete[] sub->originals_array;
      sub->originals_array = nullptr;
    }
    std::free(sub);
    sub = next_sub;
  }

  if (!unhooked_cleanly) {
    ClosureSlotGroup* g = n->extra_groups;
    n->extra_groups = nullptr;
    while (g != nullptr) {
      ClosureSlotGroup* next_g = g->next;
      std::free(g);
      g = next_g;
    }
    return true;
  }

  delete[] n->originals_array;
  n->originals_array = nullptr;

  bool all_slots_released = true;
  if (n->primary_group.slot != nullptr) {
    const int32_t rel_rc = yukiihook_c_slot_interceptor_release(n->primary_group.slot);
    if (rel_rc == YUKIIHOOK_C_SUCCESS || rel_rc == YUKIIHOOK_C_NOT_FOUND) {
      n->primary_group.slot = nullptr;
    } else {
      all_slots_released = false;
    }
  }

  ClosureSlotGroup** glink = &n->extra_groups;
  while (*glink != nullptr) {
    ClosureSlotGroup* g = *glink;
    if (g->slot != nullptr) {
      const int32_t rel_rc = yukiihook_c_slot_interceptor_release(g->slot);
      if (rel_rc != YUKIIHOOK_C_SUCCESS && rel_rc != YUKIIHOOK_C_NOT_FOUND) {
        all_slots_released = false;
        glink = &g->next;
        continue;
      }
      g->slot = nullptr;
    }
    *glink = g->next;
    std::free(g);
  }
  return all_slots_released;
}

void release_owned_closure_for_rule_locked(yukiconnector_c_rule_driver* drv, uint64_t rule_id,
                                           bool unhooked_cleanly) noexcept {
  OwnedClosureRuleNode** link = &drv->owned_closures;
  while (*link != nullptr) {
    OwnedClosureRuleNode* n = *link;
    if ((n->rule_id == 0ULL && unhooked_cleanly) || n->rule_id == rule_id) {
      const bool clean = (n->rule_id == 0ULL) ? true : unhooked_cleanly;
      if (!release_closure_node_resources_locked(drv, n, clean)) {
        n->rule_id = 0ULL;
        link = &n->next;
        continue;
      }
      *link = n->next;
      std::free(n);
      continue;
    }
    link = &n->next;
  }
}

[[nodiscard]] bool release_all_owned_closures_locked(yukiconnector_c_rule_driver* drv,
                                                     bool unhooked_cleanly) noexcept {
  OwnedClosureRuleNode** link = &drv->owned_closures;
  bool all_released = true;
  while (*link != nullptr) {
    OwnedClosureRuleNode* cur = *link;
    if (!release_closure_node_resources_locked(drv, cur, unhooked_cleanly)) {
      cur->rule_id = 0ULL;
      all_released = false;
      link = &cur->next;
      continue;
    }
    *link = cur->next;
    std::free(cur);
  }
  return all_released;
}

[[nodiscard]] bool closure_public_rule_owns_subrule_locked(const yukiconnector_c_rule_driver* drv,
                                                           uint64_t candidate_public_id,
                                                           uint64_t binding_rule_id) noexcept {
  if (candidate_public_id == 0ULL || binding_rule_id == 0ULL) return false;
  for (const OwnedClosureRuleNode* n = drv->owned_closures; n != nullptr; n = n->next) {
    if (n->rule_id != candidate_public_id || !n->split_by_bias) continue;
    for (const ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
      if (s->sub_rule_id == binding_rule_id) return true;
    }
  }
  return false;
}

[[nodiscard]] bool image_has_matching_active_binding_locked(const yukiconnector_c_rule_driver* drv,
                                                            uint64_t instance_token,
                                                            const uint64_t* busy_rules,
                                                            size_t busy_rule_count,
                                                            bool wildcard_busy) noexcept {
  if (drv == nullptr || instance_token == 0ULL || drv->rules.token == 0ULL) return false;
  bool matched = false;
  const bool snap_ok =
      for_each_live_rule_binding_locked(drv, [&](const yukiplt_c_binding_record& r) noexcept {
        if (r.image.instance_token != instance_token) return false;
        if (wildcard_busy) {
          matched = true;
          return true;
        }
        for (size_t k = 0U; k < busy_rule_count; ++k) {
          if (busy_rules[k] == r.rule_id ||
              closure_public_rule_owns_subrule_locked(drv, busy_rules[k], r.rule_id)) {
            matched = true;
            return true;
          }
        }
        return false;
      });
  return !snap_ok || matched;
}

[[nodiscard]] int32_t check_tracked_slots_locked(const yukiconnector_c_rule_driver* drv,
                                                 uint64_t instance_token) noexcept {
  if (drv->slot_count == 0U) return YUKICONNECTOR_C_OK;
  const TrackedSlotEntry* entries = slot_entries_locked(drv);
  uint64_t inline_busy_rules[16]{};
  uint64_t* heap_busy_rules = nullptr;
  size_t busy_rule_count = 0U;
  bool wildcard_busy = false;
  bool any_busy = false;

  for (size_t i = 0U; i < drv->slot_count; ++i) {
    if (entries[i].slot == nullptr) continue;
    uint32_t active_calls = 0U;
    const int32_t rc = yukiihook_c_slot_interceptor_active_calls(entries[i].slot, &active_calls);
    if ((rc != YUKIIHOOK_C_SUCCESS && rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) ||
        active_calls != 0U) {
      any_busy = true;
      if (entries[i].rule_id == 0ULL) {
        wildcard_busy = true;
        break;
      }
      if (busy_rule_count < 16U) {
        inline_busy_rules[busy_rule_count++] = entries[i].rule_id;
      } else {
        if (heap_busy_rules == nullptr) {
          heap_busy_rules = static_cast<uint64_t*>(std::calloc(drv->slot_count, sizeof(uint64_t)));
          if (heap_busy_rules == nullptr) {
            wildcard_busy = true;
            break;
          }
          std::memcpy(heap_busy_rules, inline_busy_rules, 16U * sizeof(uint64_t));
        }
        heap_busy_rules[busy_rule_count++] = entries[i].rule_id;
      }
    }
  }
  if (!any_busy) return YUKICONNECTOR_C_OK;
  const uint64_t* rules_ptr = heap_busy_rules != nullptr ? heap_busy_rules : inline_busy_rules;
  const bool matched = image_has_matching_active_binding_locked(drv, instance_token, rules_ptr,
                                                                busy_rule_count, wildcard_busy);
  std::free(heap_busy_rules);
  return matched ? YUKICONNECTOR_C_BUSY : YUKICONNECTOR_C_OK;
}

int32_t on_ihook_image_event(uint32_t event, const yukiihook_c_image_view* view,
                             void* user_data) noexcept {
  ErrnoGuard errno_guard;
  auto* drv = static_cast<yukiconnector_c_rule_driver*>(user_data);
  if (drv == nullptr || __atomic_load_n(&drv->active, __ATOMIC_ACQUIRE) == 0 || view == nullptr ||
      view->struct_size < sizeof(*view)) {
    return YUKIIHOOK_C_SUCCESS;
  }

  // Private images driven by Connector's YukiLinker Observer Multiplexer ignore YukiIhook's
  // secondary broadcast so notifications are never processed twice.
  if (view->instance_token != 0ULL && __atomic_load_n(&drv->mux_attached, __ATOMIC_ACQUIRE) != 0) {
    return YUKIIHOOK_C_SUCCESS;
  }

  if (view->instance_token == 0ULL) {
    const bool is_unmapped_no_phdr =
        (event == YUKIIHOOK_C_IMAGE_EVENT_UNMAPPED &&
         (view->program_headers == nullptr || view->program_header_count == 0U));
    if (event == YUKIIHOOK_C_IMAGE_EVENT_PRE_INIT || is_unmapped_no_phdr) {
      run_with_dl_order([&]() noexcept {
        drv->lock.lock();
        if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0 && drv->rules.token != 0ULL) {
          if (is_unmapped_no_phdr) {
            release_absent_system_bindings_locked(drv, view->load_bias, view->load_bias != 0U);
          }
          prepublish_owned_closures_for_refresh_locked(drv);
          yukiplt_c_rule_report rep{};
          drv->last_plt_error = yukiplt_c_rules_refresh(&drv->rules, &rep);
          (void)yukiplt_c_rule_report_destroy(&rep);
          sync_owned_closure_originals_locked(drv);
          if (is_unmapped_no_phdr) {
            size_t pruned = 0U;
            (void)yukiplt_c_rules_prune_history(&drv->rules, &pruned);
          }
        }
        drv->lock.unlock();
      });
      return YUKIIHOOK_C_SUCCESS;
    }
    if ((event == YUKIIHOOK_C_IMAGE_EVENT_PRE_UNMAP || event == YUKIIHOOK_C_IMAGE_EVENT_UNMAPPED) &&
        view->program_headers != nullptr && view->program_header_count != 0U) {
      const yukiplt_c_image sys_img{view->load_bias, view->program_headers,
                                    view->program_header_count, 0ULL};
      const bool prune_after = (event == YUKIIHOOK_C_IMAGE_EVENT_UNMAPPED);
      run_with_dl_order([&]() noexcept {
        drv->lock.lock();
        if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0 && drv->rules.token != 0ULL) {
          yukiplt_c_rule_report rep{};
          drv->last_plt_error = yukiplt_c_rules_release_image(&drv->rules, &sys_img, &rep);
          (void)yukiplt_c_rule_report_destroy(&rep);
          if (drv->last_plt_error.code == YUKIPLT_C_SUCCESS ||
              drv->last_plt_error.code == YUKIPLT_C_IMAGE_INVALIDATED) {
            retire_subrules_at_bias_locked(drv, sys_img.load_bias, /*private_only=*/false);
          }
          if (prune_after) {
            size_t pruned = 0U;
            (void)yukiplt_c_rules_prune_history(&drv->rules, &pruned);
          }
        }
        drv->lock.unlock();
      });
      return YUKIIHOOK_C_SUCCESS;
    }
    return YUKIIHOOK_C_SUCCESS;
  }

  if (event == YUKIIHOOK_C_IMAGE_EVENT_PRE_INIT) {
    rule_driver_on_private_pre_init(drv, view->load_bias, view->program_headers,
                                    view->program_header_count, view->instance_token, view->name);
    return YUKIIHOOK_C_SUCCESS;
  }
  if (event == YUKIIHOOK_C_IMAGE_EVENT_PRE_UNMAP_CHECK) {
    return rule_driver_check_private_pre_unmap(drv, view->instance_token) == YUKICONNECTOR_C_OK
               ? YUKIIHOOK_C_SUCCESS
               : YUKIIHOOK_C_CONCURRENT_UNSAFE;
  }
  if (event == YUKIIHOOK_C_IMAGE_EVENT_PRE_UNMAP) {
    if (rule_driver_check_private_pre_unmap(drv, view->instance_token) != YUKICONNECTOR_C_OK) {
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
    return rule_driver_on_private_pre_unmap(drv, view->load_bias, view->program_headers,
                                            view->program_header_count,
                                            view->instance_token) == YUKICONNECTOR_C_OK
               ? YUKIIHOOK_C_SUCCESS
               : YUKIIHOOK_C_CONCURRENT_UNSAFE;
  }
  if (event == YUKIIHOOK_C_IMAGE_EVENT_UNMAPPED) {
    rule_driver_on_private_retired(drv, view->load_bias, view->program_headers,
                                   view->program_header_count, view->instance_token);
  }
  return YUKIIHOOK_C_SUCCESS;
}
#endif  // YUKICONNECTOR_HAS_IHOOK

void release_absent_system_bindings_locked(yukiconnector_c_rule_driver* drv, uintptr_t bias_filter,
                                           bool match_bias) noexcept {
  if (drv == nullptr || drv->rules.token == 0ULL) return;
  yukiplt_c_bindings bindings{};
  if (yukiplt_c_rules_snapshot_bindings(&drv->rules, &bindings).code != YUKIPLT_C_SUCCESS) {
    return;
  }
  yukiplt_c_binding_record inline_recs[16]{};
  char inline_text[2048]{};
  size_t req_cnt = 0U;
  size_t req_txt = 0U;
  size_t recs_cap = 16U;
  size_t text_cap = sizeof(inline_text);
  yukiplt_c_binding_record* heap_recs = nullptr;
  char* heap_text = nullptr;
  const yukiplt_c_binding_record* recs = inline_recs;
  const char* text = inline_text;

  yukiplt_c_error cp_err = yukiplt_c_bindings_copy(&bindings, inline_recs, 16U, inline_text,
                                                   sizeof(inline_text), &req_cnt, &req_txt);
  if (cp_err.code == YUKIPLT_C_OUT_OF_BOUNDS && req_cnt != 0U) {
    const size_t alloc_cnt = req_cnt;
    const size_t alloc_txt = req_txt != 0U ? req_txt : 1U;
    heap_recs = static_cast<yukiplt_c_binding_record*>(
        std::calloc(alloc_cnt, sizeof(yukiplt_c_binding_record)));
    heap_text = static_cast<char*>(std::calloc(alloc_txt, 1U));
    if (heap_recs != nullptr && heap_text != nullptr) {
      cp_err = yukiplt_c_bindings_copy(&bindings, heap_recs, alloc_cnt, heap_text, alloc_txt,
                                       &req_cnt, &req_txt);
      recs = heap_recs;
      recs_cap = alloc_cnt;
      text = heap_text;
      text_cap = alloc_txt;
    }
  }
  (void)yukiplt_c_bindings_destroy(&bindings);

  struct SystemBindingCandidate {
    yukiplt_c_image image;
    const char* path;
    size_t path_len;
    uint8_t live;
  };
  SystemBindingCandidate inline_cands[16]{};
  SystemBindingCandidate* cands = inline_cands;
  size_t count = 0U;
  size_t cap = 16U;
  bool heap_cands = false;

  if (cp_err.code == YUKIPLT_C_SUCCESS) {
    const size_t rec_cnt = req_cnt < recs_cap ? req_cnt : recs_cap;
    for (size_t k = 0U; k < rec_cnt; ++k) {
      const yukiplt_c_binding_record& r = recs[k];
      if (!binding_state_is_live(r.state) || r.image.instance_token != 0ULL) continue;
      if (match_bias && r.image.load_bias != bias_filter) continue;
      const bool valid_ref = (r.path.offset < text_cap && r.path.length < text_cap - r.path.offset);
      const char* r_path = valid_ref ? (text + r.path.offset) : "";
      const size_t r_len = valid_ref ? r.path.length : 0U;
      bool dup = false;
      for (size_t i = 0U; i < count; ++i) {
        if (cands[i].image.load_bias == r.image.load_bias &&
            cands[i].image.program_headers == r.image.program_headers &&
            cands[i].image.program_header_count == r.image.program_header_count &&
            cands[i].path_len == r_len &&
            (r_len == 0U || std::memcmp(cands[i].path, r_path, r_len) == 0)) {
          dup = true;
          break;
        }
      }
      if (dup) continue;
      if (count == cap) {
        if (cap > (SIZE_MAX / (2U * sizeof(SystemBindingCandidate)))) break;
        const size_t next_cap = cap != 0U ? cap * 2U : 16U;
        auto* grown = static_cast<SystemBindingCandidate*>(
            std::calloc(next_cap, sizeof(SystemBindingCandidate)));
        if (grown == nullptr) break;
        std::memcpy(grown, cands, count * sizeof(SystemBindingCandidate));
        if (heap_cands) std::free(cands);
        cands = grown;
        cap = next_cap;
        heap_cands = true;
      }
      cands[count++] = {r.image, r_path, r_len, 0U};
    }
  }

  if (count != 0U) {
    struct LiveCheckCtx {
      SystemBindingCandidate* cands;
      size_t count;
    } lctx{cands, count};
    (void)system_iterate_phdr(
        [](struct dl_phdr_info* info, size_t, void* raw) -> int {
          auto* c = static_cast<LiveCheckCtx*>(raw);
          if (info == nullptr || info->dlpi_phdr == nullptr || info->dlpi_phnum == 0U) return 0;
          const uintptr_t bias = static_cast<uintptr_t>(info->dlpi_addr);
          const char* dl_name = info->dlpi_name != nullptr ? info->dlpi_name : "";
          const size_t dl_len = std::strlen(dl_name);
          for (size_t i = 0U; i < c->count; ++i) {
            if (c->cands[i].image.load_bias == bias &&
                c->cands[i].image.program_headers == static_cast<const void*>(info->dlpi_phdr) &&
                c->cands[i].image.program_header_count == static_cast<size_t>(info->dlpi_phnum) &&
                c->cands[i].path_len == dl_len &&
                (dl_len == 0U || std::memcmp(c->cands[i].path, dl_name, dl_len) == 0)) {
              c->cands[i].live = 1U;
            }
          }
          return 0;
        },
        &lctx);

    for (size_t i = 0U; i < count; ++i) {
      if (cands[i].live != 0U) continue;
      bool already_released = false;
      for (size_t j = 0U; j < i; ++j) {
        if (cands[j].live == 0U && cands[j].image.load_bias == cands[i].image.load_bias &&
            cands[j].image.program_headers == cands[i].image.program_headers &&
            cands[j].image.program_header_count == cands[i].image.program_header_count) {
          already_released = true;
          break;
        }
      }
      if (already_released) continue;
      yukiplt_c_rule_report rep{};
      const yukiplt_c_error rel_err =
          yukiplt_c_rules_release_image(&drv->rules, &cands[i].image, &rep);
      (void)yukiplt_c_rule_report_destroy(&rep);
#if YUKICONNECTOR_HAS_IHOOK
      if (rel_err.code == YUKIPLT_C_SUCCESS || rel_err.code == YUKIPLT_C_IMAGE_INVALIDATED) {
        retire_subrules_at_bias_locked(drv, cands[i].image.load_bias, /*private_only=*/false);
      }
#else
      (void)rel_err;
#endif
    }
  }

  if (heap_cands) std::free(cands);
  std::free(heap_recs);
  std::free(heap_text);
}

template <typename Fn>
int32_t run_active_rule_op(yukiconnector_c_rule_driver* drv, yukiconnector_c_error_info* out_err,
                           Fn&& op) noexcept {
  if (drv == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  yukiconnector_c_error_info err{};
  yukiconnector_c_error_info_init(&err);
  run_with_dl_order([&]() noexcept {
    drv->lock.lock();
    if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) == 0 || drv->rules.token == 0ULL) {
      (void)set_connector_error(&err, YUKICONNECTOR_C_NOT_ACTIVE);
    } else {
      op(&err);
    }
    drv->lock.unlock();
  });
  if (out_err != nullptr) *out_err = err;
  return err.status;
}

}  // namespace

void rule_driver_set_mux_attached(yukiconnector_c_rule_driver* drv, bool attached) noexcept {
  if (drv != nullptr) __atomic_store_n(&drv->mux_attached, attached ? 1 : 0, __ATOMIC_RELEASE);
}

void reconcile_forked_observer_locked(yukiconnector_c_rule_driver* drv) noexcept {
#if YUKICONNECTOR_HAS_IHOOK
  if ((drv->ihook_observer == YC_OBSERVER_REGISTERING ||
       drv->ihook_observer == YC_OBSERVER_DETACHING) &&
      drv->observer_op_pid != current_pid()) {
    drv->ihook_observer = __atomic_load_n(&drv->pending_ihook_observer, __ATOMIC_ACQUIRE);
    __atomic_store_n(&drv->pending_ihook_observer, nullptr, __ATOMIC_RELAXED);
    drv->observer_op_pid = 0U;
  }
#else
  (void)drv;
#endif
}

int32_t rule_driver_ensure_ihook_observer(yukiconnector_c_rule_driver* drv,
                                          yukiconnector_c_error_info* out_err) noexcept {
  if (drv == nullptr) return set_ok(out_err);
#if YUKICONNECTOR_HAS_IHOOK
  const uint32_t self_pid = current_pid();
  for (;;) {
    drv->lock.lock();
    reconcile_forked_observer_locked(drv);
    if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) == 0) {
      drv->lock.unlock();
      return set_ok(out_err);
    }
    if (drv->ihook_observer == YC_OBSERVER_REGISTERING) {
      drv->lock.unlock();
      sched_yield();
      continue;
    }
    if (drv->ihook_observer != nullptr) {
      drv->lock.unlock();
      return set_ok(out_err);
    }
    __atomic_store_n(&drv->pending_ihook_observer, nullptr, __ATOMIC_RELAXED);
    drv->observer_op_pid = self_pid;
    drv->ihook_observer = YC_OBSERVER_REGISTERING;
    drv->lock.unlock();
    break;
  }

  const int32_t obs_rc =
      yukiihook_c_register_image_observer(on_ihook_image_event, drv, &drv->pending_ihook_observer);
  drv->lock.lock();
  if (drv->ihook_observer == YC_OBSERVER_REGISTERING && drv->observer_op_pid == self_pid) {
    yukiihook_c_image_observer* registered =
        __atomic_load_n(&drv->pending_ihook_observer, __ATOMIC_ACQUIRE);
    __atomic_store_n(&drv->pending_ihook_observer, nullptr, __ATOMIC_RELAXED);
    drv->observer_op_pid = 0U;
    drv->ihook_observer = (obs_rc == YUKIIHOOK_C_SUCCESS) ? registered : nullptr;
  }
  drv->lock.unlock();
  if (obs_rc == YUKIIHOOK_C_FEATURE_DISABLED || obs_rc == YUKIIHOOK_C_UNSUPPORTED_PLATFORM) {
    return set_ok(out_err);
  }
  if (obs_rc != YUKIIHOOK_C_SUCCESS) {
    return set_ihook_error(out_err, obs_rc);
  }
#endif
  return set_ok(out_err);
}

void rule_driver_reset_after_fork_child(yukiconnector_c_rule_driver* drv) noexcept {
  if (drv != nullptr) {
    drv->lock.reset_after_fork_child();
    reconcile_forked_observer_locked(drv);
  }
}

void rule_driver_on_private_pre_init(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                                     const void* phdrs, size_t phnum, uint64_t instance_token,
                                     const char* origin) noexcept {
  if (drv == nullptr || instance_token == 0ULL || phdrs == nullptr || phnum == 0U) return;
#if YUKICONNECTOR_HAS_IHOOK
  drv->lock.lock();
  const bool need_sys_retire =
      (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0 && drv->rules.token != 0ULL &&
       has_active_system_subrule_at_bias_locked(drv, load_bias));
  drv->lock.unlock();
  if (need_sys_retire) {
    run_with_dl_order([&]() noexcept {
      drv->lock.lock();
      if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0 && drv->rules.token != 0ULL) {
        retire_subrules_at_bias_locked(drv, load_bias, /*private_only=*/false);
      }
      drv->lock.unlock();
    });
  }
#endif
  drv->lock.lock();
  if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0 && drv->rules.token != 0ULL) {
    yukiplt_c_image img{load_bias, phdrs, phnum, instance_token};
#if YUKICONNECTOR_HAS_IHOOK
    prepublish_owned_closures_for_private_image_locked(drv, &img, origin);
#endif
    yukiplt_c_rule_report rep{};
    drv->last_plt_error =
        yukiplt_c_rules_notify_loaded(&drv->rules, &img, origin != nullptr ? origin : "", &rep);
    (void)yukiplt_c_rule_report_destroy(&rep);
#if YUKICONNECTOR_HAS_IHOOK
    sync_owned_closure_originals_locked(drv);
#endif
  }
  drv->lock.unlock();
}

int32_t rule_driver_check_private_pre_unmap(yukiconnector_c_rule_driver* drv,
                                            uint64_t instance_token) noexcept {
  if (drv == nullptr || instance_token == 0ULL) return YUKICONNECTOR_C_OK;
  yukiplt_c_fork_status fstat{};
  fstat.struct_size = sizeof(fstat);
  if (yukiplt_c_get_fork_status(&fstat).code == YUKIPLT_C_SUCCESS &&
      fstat.phase == YUKIPLT_C_FORK_DRAINING) {
    return YUKICONNECTOR_C_FORK_IN_PROGRESS;
  }
#if YUKICONNECTOR_HAS_IHOOK
  drv->lock.lock();
  const int32_t rc = (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0)
                         ? check_tracked_slots_locked(drv, instance_token)
                         : YUKICONNECTOR_C_OK;
  drv->lock.unlock();
  return rc;
#else
  return YUKICONNECTOR_C_OK;
#endif
}

int32_t rule_driver_on_private_pre_unmap(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                                         const void* phdrs, size_t phnum,
                                         uint64_t instance_token) noexcept {
  if (drv == nullptr || instance_token == 0ULL || phdrs == nullptr || phnum == 0U) {
    return YUKICONNECTOR_C_OK;
  }
  drv->lock.lock();
  int32_t out_rc = YUKICONNECTOR_C_OK;
  if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0 && drv->rules.token != 0ULL) {
    cache_unloading_locked(drv, instance_token, load_bias, phdrs, phnum);
    yukiplt_c_image img{load_bias, phdrs, phnum, instance_token};
    yukiplt_c_rule_report rep{};
    const yukiplt_c_error err = yukiplt_c_rules_notify_unloading(&drv->rules, &img, &rep);
    drv->last_plt_error = err;
    (void)yukiplt_c_rule_report_destroy(&rep);
    if (err.code != YUKIPLT_C_SUCCESS && err.code != YUKIPLT_C_FORK_CHILD_UNAVAILABLE) {
      out_rc = map_plt_code(err.code);
    } else if (err.code == YUKIPLT_C_SUCCESS) {
#if YUKICONNECTOR_HAS_IHOOK
      retire_subrules_at_bias_locked(drv, load_bias, /*private_only=*/true);
#endif
    }
  }
  drv->lock.unlock();
  return out_rc;
}

void rule_driver_on_private_retired(yukiconnector_c_rule_driver* drv, uintptr_t load_bias,
                                    const void* phdrs, size_t phnum,
                                    uint64_t instance_token) noexcept {
  if (drv == nullptr || instance_token == 0ULL) return;
  drv->lock.lock();
  yukiplt_c_image img{load_bias, phdrs, phnum, instance_token};
  (void)pop_unloading_cache_locked(drv, instance_token, &img);
  if (img.program_headers != nullptr && img.program_header_count != 0U) {
    (void)yukiplt_c_forget_image(&img);
  }
  if (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0 && drv->rules.token != 0ULL) {
    size_t pruned = 0U;
    (void)yukiplt_c_rules_prune_history(&drv->rules, &pruned);
  }
  drv->lock.unlock();
}

}  // namespace yukiconnector::internal

extern "C" int32_t yukiconnector_c_rule_driver_create(
    yukiconnector_c_rule_driver** out_drv, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out_drv == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  *out_drv = nullptr;

  auto* drv = static_cast<yukiconnector_c_rule_driver*>(
      std::calloc(1U, sizeof(yukiconnector_c_rule_driver)));
  if (drv == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_OUT_OF_MEMORY);
#if YUKICONNECTOR_HAS_IHOOK
  drv->slot_capacity = 16U;
#endif

  const yukiplt_c_error create_err = yukiplt_c_rules_create(&drv->rules);
  if (create_err.code != YUKIPLT_C_SUCCESS) {
    std::free(drv);
    return set_plt_error(out_err, create_err);
  }

  __atomic_store_n(&drv->active, 1, __ATOMIC_RELEASE);

#if YUKICONNECTOR_HAS_IHOOK
  const int32_t obs_rc =
      yukiihook_c_register_image_observer(on_ihook_image_event, drv, &drv->ihook_observer);
  if (obs_rc != YUKIIHOOK_C_SUCCESS && obs_rc != YUKIIHOOK_C_FEATURE_DISABLED &&
      obs_rc != YUKIIHOOK_C_UNSUPPORTED_PLATFORM) {
    __atomic_store_n(&drv->active, 0, __ATOMIC_RELEASE);
    (void)yukiplt_c_rules_destroy(&drv->rules);
    std::free(drv);
    return set_ihook_error(out_err, obs_rc);
  }
#endif

  *out_drv = drv;
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_rule_driver_destroy(
    yukiconnector_c_rule_driver* drv, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (drv == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);

  yukiconnector_c_error_info err{};
  yukiconnector_c_error_info_init(&err);
#if YUKICONNECTOR_HAS_IHOOK
  yukiihook_c_image_observer* obs_to_unregister = nullptr;
#endif
  bool ready_to_free = false;

  run_with_dl_order([&]() noexcept {
    drv->lock.lock();
    set_ok(&err);
    bool unhooked_cleanly = true;

    if (drv->rules.token != 0ULL) {
      yukiplt_c_rule_report rep{};
      const yukiplt_c_error unhook_err = yukiplt_c_rules_unhook(&drv->rules, &rep);
      drv->last_plt_error = unhook_err;
      (void)yukiplt_c_rule_report_destroy(&rep);
      if (unhook_err.code == YUKIPLT_C_FORK_IN_PROGRESS) {
        (void)set_plt_error(&err, unhook_err);
        drv->lock.unlock();
        return;
      }
      if (unhook_err.code == YUKIPLT_C_FORK_CHILD_UNAVAILABLE) {
        unhooked_cleanly = false;
        (void)set_plt_error(&err, unhook_err);
      } else if (unhook_err.code != YUKIPLT_C_SUCCESS) {
        (void)set_plt_error(&err, unhook_err);
        drv->lock.unlock();
        return;
      } else {
        const yukiplt_c_error destroy_err = yukiplt_c_rules_destroy(&drv->rules);
        if (destroy_err.code != YUKIPLT_C_SUCCESS) {
          drv->last_plt_error = destroy_err;
          (void)set_plt_error(&err, destroy_err);
          if (drv->rules.token != 0ULL) {
            drv->lock.unlock();
            return;
          }
        }
      }
    }

    __atomic_store_n(&drv->active, 0, __ATOMIC_RELEASE);
#if YUKICONNECTOR_HAS_IHOOK
    const uint32_t self_pid = current_pid();
    reconcile_forked_observer_locked(drv);
    if (drv->ihook_observer == YC_OBSERVER_DETACHING ||
        drv->ihook_observer == YC_OBSERVER_REGISTERING) {
      if (err.status == YUKICONNECTOR_C_OK) (void)set_connector_error(&err, YUKICONNECTOR_C_BUSY);
      drv->lock.unlock();
      return;
    }
    if (drv->ihook_observer != nullptr) {
      obs_to_unregister = drv->ihook_observer;
      __atomic_store_n(&drv->pending_ihook_observer, obs_to_unregister, __ATOMIC_RELEASE);
      drv->observer_op_pid = self_pid;
      drv->ihook_observer = YC_OBSERVER_DETACHING;
    }
    const bool closures_done = release_all_owned_closures_locked(drv, unhooked_cleanly);
    std::free(drv->heap_slots);
    drv->heap_slots = nullptr;
    for (auto& slot : drv->inline_slots) slot = {};
    drv->slot_count = 0U;
    drv->slot_capacity = 16U;
    if (!closures_done) {
      if (err.status == YUKICONNECTOR_C_OK) (void)set_connector_error(&err, YUKICONNECTOR_C_BUSY);
      drv->lock.unlock();
      return;
    }
#else
    (void)unhooked_cleanly;
#endif
    for (auto& entry : drv->unloading_cache) entry = {};
    free_unloading_overflow_locked(drv);
    drv->unloading_cursor = 0U;
    ready_to_free = true;
    drv->lock.unlock();
  });

#if YUKICONNECTOR_HAS_IHOOK
  if (obs_to_unregister != nullptr) {
    const uint32_t self_pid = current_pid();
    const int32_t obs_rc = yukiihook_c_unregister_image_observer(obs_to_unregister);
    const bool obs_gone = obs_rc == YUKIIHOOK_C_SUCCESS || obs_rc == YUKIIHOOK_C_NOT_FOUND ||
                          obs_rc == YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE;
    if (obs_gone) {
      __atomic_store_n(&drv->pending_ihook_observer, nullptr, __ATOMIC_RELEASE);
    }
    drv->lock.lock();
    if (obs_gone) {
      if (drv->ihook_observer == YC_OBSERVER_DETACHING && drv->observer_op_pid == self_pid) {
        __atomic_store_n(&drv->pending_ihook_observer, nullptr, __ATOMIC_RELAXED);
        drv->observer_op_pid = 0U;
        drv->ihook_observer = nullptr;
      }
    } else {
      if (drv->ihook_observer == YC_OBSERVER_DETACHING && drv->observer_op_pid == self_pid) {
        __atomic_store_n(&drv->pending_ihook_observer, nullptr, __ATOMIC_RELAXED);
        drv->observer_op_pid = 0U;
        drv->ihook_observer = obs_to_unregister;
      }
      ready_to_free = false;
      if (err.status == YUKICONNECTOR_C_OK) (void)set_ihook_error(&err, obs_rc);
    }
    drv->lock.unlock();
  }
#endif

  if (out_err != nullptr) *out_err = err;
  const int32_t final_status = err.status;
  if (ready_to_free) std::free(drv);
  return final_status;
}

extern "C" yukiplt_c_rules* yukiconnector_c_rule_driver_borrow_rules(
    yukiconnector_c_rule_driver* drv) noexcept {
  return drv != nullptr ? &drv->rules : nullptr;
}

extern "C" const yukiplt_c_rules* yukiconnector_c_rule_driver_borrow_rules_const(
    const yukiconnector_c_rule_driver* drv) noexcept {
  return drv != nullptr ? &drv->rules : nullptr;
}

extern "C" int32_t yukiconnector_c_rule_driver_add_rule(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image_selector* image_sel,
    const yukiplt_c_selector* sel, void* replacement, void** originals, size_t originals_capacity,
    uint64_t* out_rule_id, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (drv == nullptr || image_sel == nullptr || sel == nullptr || replacement == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  (void)rule_driver_ensure_ihook_observer(drv, nullptr);
  uint64_t local_id = 0ULL;
  uint64_t* id_dst = out_rule_id != nullptr ? out_rule_id : &local_id;
  return run_active_rule_op(drv, out_err, [&](yukiconnector_c_error_info* err) noexcept {
    const yukiplt_c_error e = yukiplt_c_rules_add(&drv->rules, image_sel, sel, replacement,
                                                  originals, originals_capacity, id_dst);
    drv->last_plt_error = e;
    (void)set_plt_error(err, e);
  });
}

extern "C" int32_t yukiconnector_c_rule_driver_add_function_rule(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image_selector* image_sel,
    const yukiplt_c_function_selector* fn_sel, void* replacement, void** originals,
    size_t originals_capacity, uint64_t* out_rule_id,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (drv == nullptr || image_sel == nullptr || fn_sel == nullptr || replacement == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  (void)rule_driver_ensure_ihook_observer(drv, nullptr);
  uint64_t local_id = 0ULL;
  uint64_t* id_dst = out_rule_id != nullptr ? out_rule_id : &local_id;
  return run_active_rule_op(drv, out_err, [&](yukiconnector_c_error_info* err) noexcept {
    const yukiplt_c_error e = yukiplt_c_rules_add_function(
        &drv->rules, image_sel, fn_sel, replacement, originals, originals_capacity, id_dst);
    drv->last_plt_error = e;
    (void)set_plt_error(err, e);
  });
}

extern "C" int32_t yukiconnector_c_rule_driver_remove_rule(
    yukiconnector_c_rule_driver* drv, uint64_t rule_id,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  return run_active_rule_op(drv, out_err, [&](yukiconnector_c_error_info* err) noexcept {
#if YUKICONNECTOR_HAS_IHOOK
    if (rule_id != 0ULL) {
      for (OwnedClosureRuleNode* n = drv->owned_closures; n != nullptr; n = n->next) {
        if (n->rule_id == rule_id && n->split_by_bias) {
          yukiplt_c_error first_err{YUKIPLT_C_SUCCESS, 0};
          for (ClosureBiasSubRule* s = n->sub_rules; s != nullptr; s = s->next) {
            if (s->sub_rule_id == 0ULL) continue;
            yukiplt_c_rule_report srep{};
            const yukiplt_c_error se = yukiplt_c_rules_remove(&drv->rules, s->sub_rule_id, &srep);
            (void)yukiplt_c_rule_report_destroy(&srep);
            if (se.code != YUKIPLT_C_SUCCESS && first_err.code == YUKIPLT_C_SUCCESS) {
              first_err = se;
            }
          }
          drv->last_plt_error = first_err;
          if (first_err.code == YUKIPLT_C_SUCCESS) {
            release_owned_closure_for_rule_locked(drv, rule_id, /*unhooked_cleanly=*/true);
          }
          (void)set_plt_error(err, first_err);
          return;
        }
      }
    }
#endif
    yukiplt_c_rule_report rep{};
    const yukiplt_c_error e = yukiplt_c_rules_remove(&drv->rules, rule_id, &rep);
    drv->last_plt_error = e;
    (void)yukiplt_c_rule_report_destroy(&rep);
#if YUKICONNECTOR_HAS_IHOOK
    if (e.code == YUKIPLT_C_SUCCESS) {
      release_owned_closure_for_rule_locked(drv, rule_id, /*unhooked_cleanly=*/true);
    }
#endif
    (void)set_plt_error(err, e);
  });
}

extern "C" int32_t yukiconnector_c_rule_driver_refresh(
    yukiconnector_c_rule_driver* drv, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (drv != nullptr) {
    (void)rule_driver_ensure_ihook_observer(drv, nullptr);
  }
  return run_active_rule_op(drv, out_err, [&](yukiconnector_c_error_info* err) noexcept {
    release_absent_system_bindings_locked(drv, 0U, /*match_bias=*/false);
#if YUKICONNECTOR_HAS_IHOOK
    prepublish_owned_closures_for_refresh_locked(drv);
#endif
    yukiplt_c_rule_report rep{};
    const yukiplt_c_error e = yukiplt_c_rules_refresh(&drv->rules, &rep);
    drv->last_plt_error = e;
    (void)yukiplt_c_rule_report_destroy(&rep);
#if YUKICONNECTOR_HAS_IHOOK
    sync_owned_closure_originals_locked(drv);
#endif
    (void)set_plt_error(err, e);
  });
}

extern "C" int32_t yukiconnector_c_rule_driver_release_image(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image* image,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (drv == nullptr || image == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  const yukiplt_c_image img_copy = *image;
  return run_active_rule_op(drv, out_err, [&](yukiconnector_c_error_info* err) noexcept {
    yukiplt_c_rule_report rep{};
    const yukiplt_c_error e = yukiplt_c_rules_release_image(&drv->rules, &img_copy, &rep);
    drv->last_plt_error = e;
    (void)yukiplt_c_rule_report_destroy(&rep);
    if (e.code == YUKIPLT_C_SUCCESS || e.code == YUKIPLT_C_IMAGE_INVALIDATED) {
#if YUKICONNECTOR_HAS_IHOOK
      retire_subrules_at_bias_locked(drv, img_copy.load_bias,
                                     /*private_only=*/img_copy.instance_token != 0ULL);
#endif
      (void)set_ok(err);
    } else {
      (void)set_plt_error(err, e);
    }
  });
}

extern "C" int32_t yukiconnector_c_rule_driver_prune_history(
    yukiconnector_c_rule_driver* drv, size_t* out_pruned,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  size_t pruned = 0U;
  const int32_t rc =
      run_active_rule_op(drv, out_err, [&](yukiconnector_c_error_info* err) noexcept {
        const yukiplt_c_error e = yukiplt_c_rules_prune_history(&drv->rules, &pruned);
        drv->last_plt_error = e;
        (void)set_plt_error(err, e);
      });
  if (out_pruned != nullptr) *out_pruned = pruned;
  return rc;
}

#if YUKICONNECTOR_HAS_IHOOK
extern "C" int32_t yukiconnector_c_rule_driver_track_slot(yukiconnector_c_rule_driver* drv,
                                                          const yukiihook_c_slot_interceptor* slot,
                                                          uint64_t rule_id) noexcept {
  using namespace yukiconnector::internal;
  if (drv == nullptr || slot == nullptr) return YUKICONNECTOR_C_NULL_POINTER;
  drv->lock.lock();
  const int32_t rc = (__atomic_load_n(&drv->active, __ATOMIC_RELAXED) != 0)
                         ? track_slot_locked(drv, slot, rule_id)
                         : YUKICONNECTOR_C_NOT_ACTIVE;
  drv->lock.unlock();
  return rc;
}

extern "C" int32_t yukiconnector_c_rule_driver_untrack_slot(
    yukiconnector_c_rule_driver* drv, const yukiihook_c_slot_interceptor* slot) noexcept {
  using namespace yukiconnector::internal;
  if (drv == nullptr || slot == nullptr) return YUKICONNECTOR_C_NULL_POINTER;
  drv->lock.lock();
  const bool found = untrack_slot_locked(drv, slot);
  drv->lock.unlock();
  return found ? YUKICONNECTOR_C_OK : YUKICONNECTOR_C_NOT_FOUND;
}

extern "C" int32_t yukiconnector_c_rule_driver_add_closure_rule(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image_selector* image_sel,
    const yukiplt_c_function_selector* fn_sel, void* replacement, void* user_data,
    uint32_t slot_flags, size_t max_bindings, uint64_t* out_rule_id,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (drv == nullptr || image_sel == nullptr || fn_sel == nullptr || replacement == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  (void)rule_driver_ensure_ihook_observer(drv, nullptr);
  const size_t cap = max_bindings != 0U ? max_bindings : 64U;
  auto* node = static_cast<OwnedClosureRuleNode*>(std::calloc(1U, sizeof(OwnedClosureRuleNode)));
  auto* orig_arr = new (std::nothrow) void*[cap]();
  if (node == nullptr || orig_arr == nullptr) {
    std::free(node);
    delete[] orig_arr;
    return set_connector_error(out_err, YUKICONNECTOR_C_OUT_OF_MEMORY);
  }
  if (image_sel->struct_size != sizeof(*image_sel) || fn_sel->struct_size != sizeof(*fn_sel) ||
      fn_sel->base.symbol == nullptr) {
    std::free(node);
    delete[] orig_arr;
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  if (!copy_nullable_cstr(image_sel->name, &node->image_name_copy) ||
      !copy_nullable_cstr(fn_sel->base.symbol, &node->symbol_copy) ||
      !copy_nullable_cstr(fn_sel->base.version, &node->version_copy) ||
      !copy_nullable_cstr(fn_sel->base.dependency, &node->dependency_copy)) {
    free_closure_node_strings(node);
    std::free(node);
    delete[] orig_arr;
    return set_connector_error(out_err, YUKICONNECTOR_C_OUT_OF_MEMORY);
  }
  node->image_sel = *image_sel;
  node->image_sel.name = node->image_name_copy;
  node->fn_sel = *fn_sel;
  node->fn_sel.base.symbol = node->symbol_copy;
  node->fn_sel.base.version = node->version_copy;
  node->fn_sel.base.dependency = node->dependency_copy;

  void* stub_entry = nullptr;
  void** slot_orig = nullptr;
  yukiihook_c_slot_interceptor* slot = nullptr;
  const int32_t slot_rc = yukiihook_c_slot_interceptor_create_closure(
      replacement, user_data, slot_flags, &stub_entry, &slot_orig, &slot);
  if (slot_rc != YUKIIHOOK_C_SUCCESS) {
    free_closure_node_strings(node);
    std::free(node);
    delete[] orig_arr;
    return set_ihook_error(out_err, slot_rc);
  }

  node->replacement = replacement;
  node->user_data = user_data;
  node->slot_flags = slot_flags;
  node->primary_group.stub_entry = stub_entry;
  node->primary_group.slot = slot;
  node->primary_group.slot_orig_ptr = slot_orig;
  node->originals_array = orig_arr;
  node->capacity = cap;
  node->split_by_bias =
      (image_sel->match != YUKIPLT_C_IMAGE_MAIN && image_sel->match != YUKIPLT_C_IMAGE_BIAS);

  uint64_t local_id = 0ULL;
  uint64_t* id_dst = out_rule_id != nullptr ? out_rule_id : &local_id;
  bool adopted = false;
  const int32_t rc =
      run_active_rule_op(drv, out_err, [&](yukiconnector_c_error_info* err) noexcept {
        uint64_t rule_id = 0ULL;
        const yukiplt_c_error e =
            yukiplt_c_rules_add_function(&drv->rules, image_sel, fn_sel, stub_entry,
                                         node->originals_array, node->capacity, &rule_id);
        drv->last_plt_error = e;
        if (e.code != YUKIPLT_C_SUCCESS) {
          (void)set_plt_error(err, e);
          return;
        }
        if (node->split_by_bias) {
          yukiplt_c_rule_report rep{};
          (void)yukiplt_c_rules_remove(&drv->rules, rule_id, &rep);
          (void)yukiplt_c_rule_report_destroy(&rep);
          node->primary_rule_id = 0ULL;
        } else {
          const int32_t tr_rc = track_slot_locked(drv, node->primary_group.slot, rule_id);
          if (tr_rc != YUKICONNECTOR_C_OK) {
            yukiplt_c_rule_report rep{};
            (void)yukiplt_c_rules_remove(&drv->rules, rule_id, &rep);
            (void)yukiplt_c_rule_report_destroy(&rep);
            (void)set_connector_error(err, tr_rc);
            return;
          }
          node->primary_rule_id = rule_id;
        }
        node->rule_id = rule_id;
        node->next = drv->owned_closures;
        drv->owned_closures = node;
        adopted = true;
        *id_dst = rule_id;
        (void)set_ok(err);
      });

  if (!adopted) {
    (void)yukiihook_c_slot_interceptor_release(slot);
    free_closure_node_strings(node);
    delete[] orig_arr;
    std::free(node);
  }
  return rc;
}
#undef YC_OBSERVER_REGISTERING
#undef YC_OBSERVER_DETACHING
#endif  // YUKICONNECTOR_HAS_IHOOK

namespace yukiconnector::internal {

namespace {

constexpr RuleDriverRuntimeOps kRuleDriverRuntimeOps = {
    yukiconnector_c_rule_driver_destroy,
    yukiconnector_c_rule_driver_borrow_rules,
    yukiconnector_c_rule_driver_borrow_rules_const,
    rule_driver_set_mux_attached,
    rule_driver_ensure_ihook_observer,
    rule_driver_reset_after_fork_child,
    rule_driver_on_private_pre_init,
    rule_driver_check_private_pre_unmap,
    rule_driver_on_private_pre_unmap,
    rule_driver_on_private_retired,
};

}  // namespace

int32_t create_managed_rule_driver(yukiconnector_c_rule_driver** out_drv,
                                   const RuleDriverRuntimeOps** out_ops,
                                   yukiconnector_c_error_info* out_err) noexcept {
  if (out_drv == nullptr || out_ops == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  *out_ops = nullptr;
  const int32_t rc = yukiconnector_c_rule_driver_create(out_drv, out_err);
  if (rc == YUKICONNECTOR_C_OK) {
    *out_ops = &kRuleDriverRuntimeOps;
  }
  return rc;
}

}  // namespace yukiconnector::internal

#elif YUKICONNECTOR_HAS_PLT

extern "C" int32_t yukiconnector_c_rule_driver_create(
    yukiconnector_c_rule_driver** out_drv, yukiconnector_c_error_info* out_err) noexcept {
  if (out_drv != nullptr) *out_drv = nullptr;
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

extern "C" int32_t yukiconnector_c_rule_driver_destroy(
    yukiconnector_c_rule_driver*, yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

extern "C" yukiplt_c_rules* yukiconnector_c_rule_driver_borrow_rules(
    yukiconnector_c_rule_driver*) noexcept {
  return nullptr;
}

extern "C" const yukiplt_c_rules* yukiconnector_c_rule_driver_borrow_rules_const(
    const yukiconnector_c_rule_driver*) noexcept {
  return nullptr;
}

extern "C" int32_t yukiconnector_c_rule_driver_add_rule(
    yukiconnector_c_rule_driver*, const yukiplt_c_image_selector*, const yukiplt_c_selector*, void*,
    void**, size_t, uint64_t* out_rule_id, yukiconnector_c_error_info* out_err) noexcept {
  if (out_rule_id != nullptr) *out_rule_id = 0ULL;
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

extern "C" int32_t yukiconnector_c_rule_driver_add_function_rule(
    yukiconnector_c_rule_driver*, const yukiplt_c_image_selector*,
    const yukiplt_c_function_selector*, void*, void**, size_t, uint64_t* out_rule_id,
    yukiconnector_c_error_info* out_err) noexcept {
  if (out_rule_id != nullptr) *out_rule_id = 0ULL;
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

extern "C" int32_t yukiconnector_c_rule_driver_remove_rule(
    yukiconnector_c_rule_driver*, uint64_t, yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

extern "C" int32_t yukiconnector_c_rule_driver_refresh(
    yukiconnector_c_rule_driver*, yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

extern "C" int32_t yukiconnector_c_rule_driver_release_image(
    yukiconnector_c_rule_driver*, const yukiplt_c_image*,
    yukiconnector_c_error_info* out_err) noexcept {
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

extern "C" int32_t yukiconnector_c_rule_driver_prune_history(
    yukiconnector_c_rule_driver*, size_t* out_pruned,
    yukiconnector_c_error_info* out_err) noexcept {
  if (out_pruned != nullptr) *out_pruned = 0U;
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}

#if YUKICONNECTOR_HAS_IHOOK
extern "C" int32_t yukiconnector_c_rule_driver_track_slot(yukiconnector_c_rule_driver*,
                                                          const yukiihook_c_slot_interceptor*,
                                                          uint64_t) noexcept {
  return YUKICONNECTOR_C_FEATURE_DISABLED;
}

extern "C" int32_t yukiconnector_c_rule_driver_untrack_slot(
    yukiconnector_c_rule_driver*, const yukiihook_c_slot_interceptor*) noexcept {
  return YUKICONNECTOR_C_FEATURE_DISABLED;
}

extern "C" int32_t yukiconnector_c_rule_driver_add_closure_rule(
    yukiconnector_c_rule_driver*, const yukiplt_c_image_selector*,
    const yukiplt_c_function_selector*, void*, void*, uint32_t, size_t, uint64_t* out_rule_id,
    yukiconnector_c_error_info* out_err) noexcept {
  if (out_rule_id != nullptr) *out_rule_id = 0ULL;
  return yukiconnector::internal::set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED);
}
#endif

#else

namespace yukiconnector::internal {
int linker_plt_tu_anchor_ = 0;
}  // namespace yukiconnector::internal

#endif  // YUKICONNECTOR_HAS_PLT
