// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include "internal.hpp"

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK

struct yukiconnector_c_linker_ihook_bridge {
  yukiconnector::internal::LinkerProviderCore core{};
  int provider_registered = 0;
  int observer_registered = 0;
};

namespace yukiconnector::internal {

namespace {

[[nodiscard]] bool provider_is_live(const LinkerProviderCore* c,
                                    bool allow_unbinding = false) noexcept {
  if (c == nullptr) return false;
  const int st = __atomic_load_n(&c->active, __ATOMIC_ACQUIRE);
  return (st == 1 || st == 2) || (allow_unbinding && (st == 3 || st == 4));
}

[[nodiscard]] const char* copy_scratch_origin(ThreadViewScratch* scratch,
                                              const char* origin) noexcept {
  if (origin == nullptr || origin[0] == '\0') return nullptr;
  size_t olen = std::strlen(origin);
  if (olen >= sizeof(scratch->name)) olen = sizeof(scratch->name) - 1U;
  std::memcpy(scratch->name, origin, olen);
  scratch->name[olen] = '\0';
  return scratch->name;
}

void resolve_snapshot_phdrs(LinkerProviderCore* b, yukilinker_c_runtime* rt,
                            yukilinker_c_snapshot snap, size_t snap_idx,
                            const yukilinker_c_image_record& rec, uint32_t map_flags,
                            uint64_t (&phdr_buf)[512], const void** out_phdrs,
                            size_t* out_count) noexcept {
  TrackedImageEntry tr{};
  const bool have_tr = b->table.lookup(rec.id, &tr);
  if (have_tr && tr.program_headers != nullptr) {
    *out_phdrs = tr.program_headers;
    *out_count = tr.program_header_count;
    return;
  }
  size_t req_bytes = 0U;
  if (rec.program_header_count == 0U || rec.program_header_count > 64U ||
      yukilinker_c_snapshot_program_headers(rt, snap, snap_idx, phdr_buf, sizeof(phdr_buf),
                                            &req_bytes) != YUKILINKER_C_OK) {
    *out_phdrs = nullptr;
    *out_count = 0U;
    return;
  }
  const size_t phnum = static_cast<size_t>(rec.program_header_count);
  const void* resolved = resolve_in_memory_phdrs(&rec, phdr_buf, phnum);
  if (resolved != nullptr && resolved != static_cast<const void*>(phdr_buf)) {
    b->table.upsert(rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size, resolved, phnum,
                    map_flags != 0U ? map_flags : tr.mapping_flags);
    *out_phdrs = resolved;
  } else {
    *out_phdrs = static_cast<const void*>(phdr_buf);
  }
  *out_count = phnum;
}

int provider_iterate_images(void* context, yukiihook_c_image_visit_fn visitor,
                            void* visitor_data) noexcept {
  ErrnoGuard errno_guard;
  auto* b = static_cast<LinkerProviderCore*>(context);
  if (!provider_is_live(b) || visitor == nullptr) return 0;
  yukilinker_c_runtime* rt = __atomic_load_n(&b->runtime, __ATOMIC_ACQUIRE);
  if (rt == nullptr) return 0;

  const bool in_obs = b->table.in_observer_on_current_thread();
  int result = 0;
  uint64_t inline_closing_gens[64]{};
  uint64_t* heap_closing_gens = nullptr;
  size_t closing_cap = 64U;
  size_t closing_count = 0U;
  uint64_t phdr_buf[512]{};

  if (!in_obs) {
    yukilinker_c_snapshot snap{};
    size_t count = 0U;
    if (yukilinker_c_snapshot_acquire(rt, nullptr, nullptr, &snap, &count) != YUKILINKER_C_OK) {
      return 0;
    }
    for (size_t i = 0U; i != count; ++i) {
      yukilinker_c_image_record rec{};
      if (yukilinker_c_snapshot_image(rt, snap, i, &rec) != YUKILINKER_C_OK) continue;
      if (!linker_phase_is_mapped(rec.phase) || rec.mapping_size == 0U) continue;
      if (rec.phase == YUKILINKER_C_IMAGE_CLOSING && rec.id.generation != 0U) {
        if (closing_count == closing_cap && closing_cap <= (SIZE_MAX / (2U * sizeof(uint64_t)))) {
          const size_t next_cap = closing_cap * 2U;
          if (auto* grown = static_cast<uint64_t*>(std::calloc(next_cap, sizeof(uint64_t)));
              grown != nullptr) {
            std::memcpy(grown,
                        heap_closing_gens != nullptr ? heap_closing_gens : inline_closing_gens,
                        closing_count * sizeof(uint64_t));
            std::free(heap_closing_gens);
            heap_closing_gens = grown;
            closing_cap = next_cap;
          }
        }
        if (closing_count < closing_cap) {
          (heap_closing_gens != nullptr ? heap_closing_gens
                                        : inline_closing_gens)[closing_count++] = rec.id.generation;
        }
      }

      yukilinker_c_mapping_record map_rec{};
      const bool have_map = yukilinker_c_snapshot_mapping(rt, snap, i, &map_rec) == YUKILINKER_C_OK;
      const void* call_phdrs = nullptr;
      size_t call_phdr_count = 0U;
      resolve_snapshot_phdrs(b, rt, snap, i, rec, have_map ? map_rec.flags : 0U, phdr_buf,
                             &call_phdrs, &call_phdr_count);

      const yukiihook_c_image_view view = make_private_ihook_view(
          rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size, call_phdrs, call_phdr_count,
          have_map ? map_rec.flags : 0U, rec.phase == YUKILINKER_C_IMAGE_CLOSING, rec.origin);
      result = visitor(&view, visitor_data);
      if (result != 0) break;
    }
    (void)yukilinker_c_snapshot_release(rt, &snap);
    if (result != 0) {
      std::free(heap_closing_gens);
      return result;
    }
  }

  TrackedImageEntry inline_tr[32]{};
  TrackedImageEntry* heap_tr = nullptr;
  const size_t tr_count = b->table.snapshot(inline_tr, 32U, &heap_tr);
  const TrackedImageEntry* tr_list = heap_tr != nullptr ? heap_tr : inline_tr;
  const uint64_t* seen_gens =
      heap_closing_gens != nullptr ? heap_closing_gens : inline_closing_gens;

  for (size_t i = 0U; i < tr_count; ++i) {
    yukilinker_c_image_record rec{};
    if (yukilinker_c_image_query(rt, tr_list[i].id, &rec) != YUKILINKER_C_OK ||
        rec.phase == YUKILINKER_C_IMAGE_RETIRED || rec.phase == YUKILINKER_C_IMAGE_FAILED ||
        rec.mapping_size == 0U) {
      b->table.remove(tr_list[i].id);
      continue;
    }
    if (!in_obs) {
      if (rec.phase != YUKILINKER_C_IMAGE_CLOSING) continue;
      bool already_visited = false;
      for (size_t g = 0U; g < closing_count; ++g) {
        if (seen_gens[g] == rec.id.generation) {
          already_visited = true;
          break;
        }
      }
      if (already_visited) continue;
    } else if (!linker_phase_is_mapped(rec.phase)) {
      continue;
    }

    const void* tr_phdrs = tr_list[i].program_headers;
    size_t tr_phdr_count = tr_list[i].program_header_count;
    size_t oob_req = 0U;
    if (tr_phdrs == nullptr && rec.program_header_count > 0U && rec.program_header_count <= 64U &&
        yukilinker_c_image_program_headers(rt, rec.id, phdr_buf, sizeof(phdr_buf), &oob_req) ==
            YUKILINKER_C_OK) {
      tr_phdrs = static_cast<const void*>(phdr_buf);
      tr_phdr_count = static_cast<size_t>(rec.program_header_count);
    }

    const yukiihook_c_image_view view = make_private_ihook_view(
        rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size, tr_phdrs, tr_phdr_count,
        tr_list[i].mapping_flags, rec.phase == YUKILINKER_C_IMAGE_CLOSING, rec.origin);
    result = visitor(&view, visitor_data);
    if (result != 0) break;
  }

  std::free(heap_tr);
  std::free(heap_closing_gens);
  return result;
}

int provider_find_by_address(void* context, uintptr_t address,
                             yukiihook_c_image_view* out_view) noexcept {
  ErrnoGuard errno_guard;
#if defined(__aarch64__)
  address &= static_cast<uintptr_t>(0x00ffffffffffffffULL);
#endif
  auto* b = static_cast<LinkerProviderCore*>(context);
  if (!provider_is_live(b, /*allow_unbinding=*/true) || out_view == nullptr) return 0;
  yukilinker_c_runtime* rt = __atomic_load_n(&b->runtime, __ATOMIC_ACQUIRE);
  if (rt == nullptr) return 0;
  ThreadViewScratch* scratch = b->table.thread_scratch();
  if (scratch == nullptr) return 0;

  TrackedImageEntry inline_tr[32]{};
  TrackedImageEntry* heap_tr = nullptr;
  const size_t tr_count = b->table.snapshot(inline_tr, 32U, &heap_tr);
  const TrackedImageEntry* tr_list = heap_tr != nullptr ? heap_tr : inline_tr;
  bool found = false;

  for (size_t i = 0U; i < tr_count; ++i) {
    if (tr_list[i].mapping_size != 0U &&
        (address < tr_list[i].mapping_start ||
         address - tr_list[i].mapping_start >= tr_list[i].mapping_size)) {
      continue;
    }
    yukilinker_c_image_record rec{};
    if (yukilinker_c_image_query(rt, tr_list[i].id, &rec) != YUKILINKER_C_OK ||
        rec.phase == YUKILINKER_C_IMAGE_RETIRED || rec.phase == YUKILINKER_C_IMAGE_FAILED ||
        rec.mapping_size == 0U) {
      b->table.remove(tr_list[i].id);
      continue;
    }
    if (!linker_phase_is_mapped(rec.phase)) continue;
    if (address < rec.mapping_start || address - rec.mapping_start >= rec.mapping_size) continue;

    const void* tr_phdrs = tr_list[i].program_headers;
    size_t tr_phdr_count = tr_list[i].program_header_count;
    if (tr_phdrs == nullptr && rec.program_header_count > 0U && rec.program_header_count <= 64U) {
      size_t oob_req = 0U;
      if (yukilinker_c_image_program_headers(rt, rec.id, scratch->phdrs, sizeof(scratch->phdrs),
                                             &oob_req) == YUKILINKER_C_OK) {
        const size_t phnum = static_cast<size_t>(rec.program_header_count);
        const void* mem_p = resolve_in_memory_phdrs(&rec, scratch->phdrs, phnum);
        if (mem_p != nullptr && mem_p != static_cast<const void*>(scratch->phdrs)) {
          tr_phdrs = mem_p;
          b->table.upsert(rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size, mem_p, phnum,
                          tr_list[i].mapping_flags);
        } else {
          tr_phdrs = static_cast<const void*>(scratch->phdrs);
        }
        tr_phdr_count = phnum;
      }
    }

    *out_view = make_private_ihook_view(rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size,
                                        tr_phdrs, tr_phdr_count, tr_list[i].mapping_flags,
                                        rec.phase == YUKILINKER_C_IMAGE_CLOSING,
                                        copy_scratch_origin(scratch, rec.origin));
    found = true;
    break;
  }
  std::free(heap_tr);
  if (found || b->table.in_observer_on_current_thread()) return found ? 1 : 0;

  yukilinker_c_snapshot snap{};
  size_t count = 0U;
  if (yukilinker_c_snapshot_acquire(rt, nullptr, nullptr, &snap, &count) != YUKILINKER_C_OK) {
    return 0;
  }
  for (size_t i = 0U; i != count; ++i) {
    yukilinker_c_image_record rec{};
    if (yukilinker_c_snapshot_image(rt, snap, i, &rec) != YUKILINKER_C_OK) continue;
    if (!linker_phase_is_mapped(rec.phase) || rec.mapping_size == 0U) continue;
    if (address < rec.mapping_start || address - rec.mapping_start >= rec.mapping_size) continue;

    yukilinker_c_mapping_record map_rec{};
    const bool have_map = yukilinker_c_snapshot_mapping(rt, snap, i, &map_rec) == YUKILINKER_C_OK;
    const void* out_phdrs = nullptr;
    size_t out_phdr_count = 0U;
    resolve_snapshot_phdrs(b, rt, snap, i, rec, have_map ? map_rec.flags : 0U, scratch->phdrs,
                           &out_phdrs, &out_phdr_count);

    *out_view = make_private_ihook_view(rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size,
                                        out_phdrs, out_phdr_count, have_map ? map_rec.flags : 0U,
                                        rec.phase == YUKILINKER_C_IMAGE_CLOSING,
                                        copy_scratch_origin(scratch, rec.origin));
    found = true;
    break;
  }
  (void)yukilinker_c_snapshot_release(rt, &snap);
  return found ? 1 : 0;
}

int provider_lookup_symbol(void* context, uint64_t instance_token, uint64_t namespace_id,
                           const char* sym_name, const char* sym_version, void** out_addr,
                           size_t* out_size) noexcept {
  ErrnoGuard errno_guard;
  if (out_addr != nullptr) *out_addr = nullptr;
  if (out_size != nullptr) *out_size = 0U;
  if (sym_version != nullptr && sym_version[0] != '\0') return 0;
  auto* b = static_cast<LinkerProviderCore*>(context);
  if (!provider_is_live(b)) return 0;
  yukilinker_c_runtime* rt = __atomic_load_n(&b->runtime, __ATOMIC_ACQUIRE);
  if (rt == nullptr) return 0;
  return lookup_private_image_symbol(rt, {instance_token, namespace_id}, sym_name, out_addr,
                                     out_size, !b->table.in_observer_on_current_thread())
             ? 1
             : 0;
}

int provider_acquire_lease(void* context, uint64_t instance_token, uint64_t namespace_id,
                           uint64_t* out_lease_token) noexcept {
  ErrnoGuard errno_guard;
  auto* b = static_cast<LinkerProviderCore*>(context);
  if (!provider_is_live(b) || out_lease_token == nullptr || instance_token == 0U) return -1;
  yukilinker_c_runtime* rt = __atomic_load_n(&b->runtime, __ATOMIC_ACQUIRE);
  if (rt == nullptr) return -1;
  *out_lease_token = 0U;
  yukilinker_c_lease lease{};
  if (yukilinker_c_image_acquire(rt, {instance_token, namespace_id}, YUKILINKER_C_LEASE_EXECUTION,
                                 &lease) != YUKILINKER_C_OK ||
      lease.value == 0U) {
    return -1;
  }
  *out_lease_token = lease.value;
  return 0;
}

void provider_release_lease(void* context, uint64_t lease_token) noexcept {
  ErrnoGuard errno_guard;
  auto* b = static_cast<LinkerProviderCore*>(context);
  if (!provider_is_live(b, /*allow_unbinding=*/true) || lease_token == 0U) return;
  yukilinker_c_runtime* rt = __atomic_load_n(&b->runtime, __ATOMIC_ACQUIRE);
  if (rt == nullptr) return;
  yukilinker_c_lease lease{lease_token};
  (void)yukilinker_c_image_release(rt, &lease);
}

uint32_t standalone_observer_notify(void* context,
                                    const yukilinker_c_image_observer_notice* notice) noexcept {
  ErrnoGuard errno_guard;
  auto* bridge = static_cast<yukiconnector_c_linker_ihook_bridge*>(context);
  if (bridge == nullptr) return YUKILINKER_C_OK;
  LinkerProviderCore* b = &bridge->core;
  if (!provider_is_live(b) || notice == nullptr || notice->size < sizeof(*notice)) {
    return YUKILINKER_C_OK;
  }

  uint32_t ih_event = 0U;
  TrackedImageEntry retired_tr{};
  bool have_retired_tr = false;
  if (notice->event == YUKILINKER_C_OBSERVER_PRE_INIT ||
      notice->event == YUKILINKER_C_OBSERVER_PRE_UNMAP) {
    ih_event = (notice->event == YUKILINKER_C_OBSERVER_PRE_INIT)
                   ? YUKIIHOOK_C_IMAGE_EVENT_PRE_INIT
                   : YUKIIHOOK_C_IMAGE_EVENT_PRE_UNMAP;
    b->table.upsert(notice->image, notice->load_bias, notice->mapping_start, notice->mapping_size,
                    notice->program_headers, notice->program_header_count, notice->mapping_flags);
  } else if (notice->event == YUKILINKER_C_OBSERVER_RETIRED) {
    ih_event = YUKIIHOOK_C_IMAGE_EVENT_UNMAPPED;
    have_retired_tr = b->table.lookup(notice->image, &retired_tr);
  } else {
    return YUKILINKER_C_OK;
  }

  const bool is_retired = (notice->event == YUKILINKER_C_OBSERVER_RETIRED);
  const uint32_t eff_flags = (is_retired && have_retired_tr && notice->mapping_flags == 0U)
                                 ? retired_tr.mapping_flags
                                 : notice->mapping_flags;
  const uintptr_t eff_bias = (is_retired && notice->load_bias == 0U && have_retired_tr)
                                 ? retired_tr.load_bias
                                 : notice->load_bias;
  uintptr_t eff_start = notice->mapping_start;
  size_t eff_size = notice->mapping_size;
  if (is_retired && eff_size == 0U && have_retired_tr && retired_tr.mapping_size != 0U) {
    eff_start = retired_tr.mapping_start;
    eff_size = retired_tr.mapping_size;
  }

  const yukiihook_c_image_view view = make_private_ihook_view(
      notice->image, eff_bias, eff_start, eff_size, is_retired ? nullptr : notice->program_headers,
      is_retired ? 0U : notice->program_header_count, eff_flags,
      notice->event == YUKILINKER_C_OBSERVER_PRE_UNMAP, notice->origin);

  ObserverCallFrame obs_frame{};
  b->table.enter_observer(&obs_frame);
  const int32_t rc = yukiihook_c_notify_image_event(ih_event, &view);
  b->table.leave_observer(&obs_frame);

  if (is_retired) b->table.remove(notice->image);
  if (notice->event == YUKILINKER_C_OBSERVER_PRE_UNMAP && rc != YUKIIHOOK_C_SUCCESS &&
      rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
    return YUKILINKER_C_BUSY;
  }
  return YUKILINKER_C_OK;
}

}  // namespace

void fill_ihook_image_provider(LinkerProviderCore* core,
                               yukiihook_c_image_provider* out_provider) noexcept {
  std::memset(out_provider, 0, sizeof(*out_provider));
  out_provider->struct_size = sizeof(*out_provider);
  out_provider->version = YUKIIHOOK_C_IMAGE_PROVIDER_VERSION;
  out_provider->context = core;
  out_provider->iterate_images = provider_iterate_images;
  out_provider->find_by_address = provider_find_by_address;
  out_provider->lookup_symbol = provider_lookup_symbol;
  out_provider->acquire_lease = provider_acquire_lease;
  out_provider->release_lease = provider_release_lease;
}

}  // namespace yukiconnector::internal

extern "C" int32_t yukiconnector_c_linker_ihook_bind(
    yukilinker_c_runtime* linker, int register_observer,
    yukiconnector_c_linker_ihook_bridge** out_bridge,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (linker == nullptr || out_bridge == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  *out_bridge = nullptr;

  auto* b = static_cast<yukiconnector_c_linker_ihook_bridge*>(
      std::calloc(1U, sizeof(yukiconnector_c_linker_ihook_bridge)));
  if (b == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_OUT_OF_MEMORY);

  __atomic_store_n(&b->core.runtime, linker, __ATOMIC_RELEASE);
  __atomic_store_n(&b->core.active, 2, __ATOMIC_RELEASE);

  yukiihook_c_image_provider prov{};
  fill_ihook_image_provider(&b->core, &prov);
  const int32_t prov_rc = yukiihook_c_set_image_provider(&prov);
  if (prov_rc != YUKIIHOOK_C_SUCCESS) {
    std::free(b);
    return set_ihook_error(out_err, prov_rc);
  }
  __atomic_store_n(&b->provider_registered, 1, __ATOMIC_RELEASE);

  if (register_observer != 0) {
    yukilinker_c_image_observer_services obs{};
    obs.size = sizeof(obs);
    obs.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
    obs.context = b;
    obs.notify = standalone_observer_notify;
    const uint32_t obs_rc = yukilinker_c_image_observer_bind(linker, &obs);
    if (obs_rc != YUKILINKER_C_OK) {
      (void)yukiihook_c_set_image_provider(nullptr);
      std::free(b);
      return set_linker_error(out_err, obs_rc);
    }
    __atomic_store_n(&b->observer_registered, 1, __ATOMIC_RELEASE);
  }

  b->core.table.seed_from_runtime(linker);
  __atomic_store_n(&b->core.active, 1, __ATOMIC_RELEASE);
  *out_bridge = b;
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_linker_ihook_after_fork_child(
    yukiconnector_c_linker_ihook_bridge* bridge, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (bridge == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  bridge->core.table.reset_after_fork_child();
  if (!provider_is_live(&bridge->core)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NOT_ACTIVE);
  }
  if (__atomic_load_n(&bridge->observer_registered, __ATOMIC_ACQUIRE) != 0) {
    yukilinker_c_runtime* rt = __atomic_load_n(&bridge->core.runtime, __ATOMIC_ACQUIRE);
    if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_ACTIVE);
    yukilinker_c_image_observer_services obs{};
    obs.size = sizeof(obs);
    obs.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
    obs.context = bridge;
    obs.notify = standalone_observer_notify;
    const uint32_t obs_rc = yukilinker_c_image_observer_bind(rt, &obs);
    if (obs_rc != YUKILINKER_C_OK) {
      __atomic_store_n(&bridge->observer_registered, 0, __ATOMIC_RELEASE);
      return set_linker_error(out_err, obs_rc);
    }
  }
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_linker_ihook_unbind(
    yukiconnector_c_linker_ihook_bridge* bridge, yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (bridge == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);

  int prev = __atomic_load_n(&bridge->core.active, __ATOMIC_ACQUIRE);
  for (;;) {
    if (prev == 0) {
      std::free(bridge);
      return set_ok(out_err);
    }
    if (prev == 2 || prev == 3) return set_connector_error(out_err, YUKICONNECTOR_C_BUSY);
    if (__atomic_compare_exchange_n(&bridge->core.active, &prev, 3, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
      break;
    }
  }

  const bool from_broken = (prev == 4);
  yukilinker_c_runtime* rt = __atomic_load_n(&bridge->core.runtime, __ATOMIC_ACQUIRE);
  if (rt != nullptr && __atomic_load_n(&bridge->observer_registered, __ATOMIC_ACQUIRE) != 0) {
    const uint32_t obs_rc = yukilinker_c_image_observer_bind(rt, nullptr);
    if (obs_rc != YUKILINKER_C_OK && obs_rc != YUKILINKER_C_STALE_TOKEN) {
      __atomic_store_n(&bridge->core.active, from_broken ? 4 : 1, __ATOMIC_RELEASE);
      return set_linker_error(out_err, obs_rc);
    }
    __atomic_store_n(&bridge->observer_registered, 0, __ATOMIC_RELEASE);
  }

  if (__atomic_load_n(&bridge->provider_registered, __ATOMIC_ACQUIRE) != 0) {
    const int32_t prov_rc = yukiihook_c_set_image_provider(nullptr);
    if (prov_rc != YUKIIHOOK_C_SUCCESS && prov_rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
      __atomic_store_n(&bridge->core.active, 4, __ATOMIC_RELEASE);
      return set_ihook_error(out_err, prov_rc);
    }
    __atomic_store_n(&bridge->provider_registered, 0, __ATOMIC_RELEASE);
  }

  bridge->core.table.clear();
  __atomic_store_n(&bridge->core.runtime, static_cast<yukilinker_c_runtime*>(nullptr),
                   __ATOMIC_RELEASE);
  __atomic_store_n(&bridge->core.active, 0, __ATOMIC_RELEASE);
  std::free(bridge);
  return set_ok(out_err);
}

#else

namespace yukiconnector::internal {
int linker_ihook_tu_anchor_ = 0;
}  // namespace yukiconnector::internal

#endif  // YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK
