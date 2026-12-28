// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include <dlfcn.h>

#include <cstdio>

#include "internal.hpp"
#if YUKICONNECTOR_HAS_LINKER
#include <android/dlext.h>
#endif

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK
namespace yukiconnector::internal {
struct MuxPreUnmapFrame {
  MuxPreUnmapFrame* next = nullptr;
  pthread_t thread{};
  uint32_t pid = 0U;
  bool host_notified = false;
  const yukilinker_c_image_observer_notice* notice = nullptr;
};
}  // namespace yukiconnector::internal
#endif

struct yukiconnector_c_runtime {
  uint32_t flags = 0U;
  uint32_t fork_timeout_ms = 5000U;
  uint32_t active_fork_timeout_ms = 0U;
  uint32_t owner_pid = 0U;
  int claims_global_slot = 0;
  int manual_fork_active = 0;
  uint32_t manual_fork_pid = 0U;
  yukiconnector::internal::PidSpinLock atfork_lifecycle_lock{};

#if YUKICONNECTOR_HAS_LINKER
  yukiconnector::internal::PidSpinLock linker_lifecycle_lock{};
  yukiconnector::internal::LinkerProviderCore provider_core{};
  yukilinker_c_image_observer_services default_host_observer{};
  yukilinker_c_image_observer_services host_observer{};
  int owns_linker = 0;
  int observer_registered = 0;
#endif

#if YUKICONNECTOR_HAS_PLT
  yukiconnector_c_rule_driver* rule_driver = nullptr;
  const yukiconnector::internal::RuleDriverRuntimeOps* rule_driver_ops = nullptr;
  yukiplt_c_fork_callbacks plt_fork_cbs{};
  int plt_fork_subscribed = 0;
  int plt_atfork_enabled = 0;
#endif

#if YUKICONNECTOR_HAS_IHOOK
  yukiihook_c_patch_backend saved_backend{};
  int backend_managed = 0;
  int provider_registered = 0;
#if YUKICONNECTOR_HAS_LINKER
  yukiihook_c_image_observer* mux_pre_unmap_observer = nullptr;
  uint8_t mux_observer_armed = 0U;
  yukiconnector::internal::PidSpinLock mux_pre_unmap_lock{};
  yukiconnector::internal::MuxPreUnmapFrame* mux_pre_unmap_head = nullptr;
#endif
  yukiihook_c_fork_callbacks ihook_fork_cbs{};
  int ihook_fork_subscribed = 0;
  int ihook_atfork_enabled = 0;
#endif

  yukiconnector::internal::PidSpinLock fork_cb_lock{};
  uint32_t fork_in_flight = 0U;
  int atfork_managed = 0;
  int using_host_dispatcher = 0;
  yukiconnector_c_fork_dispatcher host_dispatcher{};
  uint64_t host_fork_subscription = 0ULL;
};

namespace yukiconnector::internal {

namespace {

PidSpinLock g_singleton_lock{};
yukiconnector_c_runtime* g_active_connector = nullptr;
uint32_t g_active_connector_pid = 0U;
uint32_t g_native_fork_in_flight = 0U;

#if YUKICONNECTOR_ENABLE_RAW_ATFORK
struct NativeForkSlot {
  yukiconnector_c_runtime* rt = nullptr;
  pthread_t thread{};
  uint32_t pid = 0U;
  int32_t tid = 0;
};

struct NativeForkOverflow {
  NativeForkOverflow* next = nullptr;
  NativeForkSlot slot{};
};

int g_native_atfork_registered = 0;
NativeForkSlot g_native_fork_slots[16]{};
NativeForkOverflow* g_native_fork_overflow = nullptr;

[[nodiscard]] bool record_native_fork_slot_locked(yukiconnector_c_runtime* rt,
                                                  uint32_t pid) noexcept {
  if (rt == nullptr) return false;
  const pthread_t self = pthread_self();
  const int32_t tid = current_tid();
  for (auto& slot : g_native_fork_slots) {
    if (slot.rt == nullptr || slot.pid != pid ||
        (slot.tid > 0 && slot.tid != tid && is_tid_dead(pid, slot.tid))) {
      slot = {rt, self, pid, tid};
      return true;
    }
  }
  for (NativeForkOverflow* cur = g_native_fork_overflow; cur != nullptr; cur = cur->next) {
    if (cur->slot.rt == nullptr || cur->slot.pid != pid ||
        (cur->slot.tid > 0 && cur->slot.tid != tid && is_tid_dead(pid, cur->slot.tid))) {
      cur->slot = {rt, self, pid, tid};
      return true;
    }
  }
  auto* node = static_cast<NativeForkOverflow*>(std::calloc(1U, sizeof(NativeForkOverflow)));
  if (node == nullptr) return false;
  node->slot = {rt, self, pid, tid};
  node->next = g_native_fork_overflow;
  g_native_fork_overflow = node;
  return true;
}

[[nodiscard]] yukiconnector_c_runtime* take_native_fork_slot_parent_locked(uint32_t pid) noexcept {
  const pthread_t self = pthread_self();
  for (auto& slot : g_native_fork_slots) {
    if (slot.rt != nullptr && slot.pid == pid && pthread_equal(slot.thread, self)) {
      yukiconnector_c_runtime* rt = slot.rt;
      slot = {};
      return rt;
    }
  }
  NativeForkOverflow** link = &g_native_fork_overflow;
  while (*link != nullptr) {
    NativeForkOverflow* cur = *link;
    if (cur->slot.rt != nullptr && cur->slot.pid == pid && pthread_equal(cur->slot.thread, self)) {
      yukiconnector_c_runtime* rt = cur->slot.rt;
      *link = cur->next;
      std::free(cur);
      return rt;
    }
    link = &cur->next;
  }
  return nullptr;
}

[[nodiscard]] yukiconnector_c_runtime* take_native_fork_slot_child_unlocked() noexcept {
  const pthread_t self = pthread_self();
  yukiconnector_c_runtime* found = nullptr;
  for (auto& slot : g_native_fork_slots) {
    if (found == nullptr && slot.rt != nullptr && pthread_equal(slot.thread, self)) {
      found = slot.rt;
    }
    slot = {};
  }
  for (NativeForkOverflow* cur = g_native_fork_overflow; cur != nullptr; cur = cur->next) {
    if (found == nullptr && cur->slot.rt != nullptr && pthread_equal(cur->slot.thread, self)) {
      found = cur->slot.rt;
    }
    cur->slot = {};
  }
  return found;
}
#endif  // YUKICONNECTOR_ENABLE_RAW_ATFORK

void clear_native_fork_slots_in_child() noexcept {
#if YUKICONNECTOR_ENABLE_RAW_ATFORK
  for (auto& slot : g_native_fork_slots) {
    slot = {};
  }
  for (NativeForkOverflow* cur = g_native_fork_overflow; cur != nullptr; cur = cur->next) {
    cur->slot = {};
  }
#endif
}

[[nodiscard]] bool is_current_thread_in_native_fork(const yukiconnector_c_runtime* rt) noexcept {
#if YUKICONNECTOR_ENABLE_RAW_ATFORK
  if (rt == nullptr) return false;
  const uint32_t pid = current_pid();
  const pthread_t self = pthread_self();
  ScopedSpinLock guard(g_singleton_lock);
  for (const auto& slot : g_native_fork_slots) {
    if (slot.rt == rt && slot.pid == pid && pthread_equal(slot.thread, self)) return true;
  }
  for (const NativeForkOverflow* cur = g_native_fork_overflow; cur != nullptr; cur = cur->next) {
    if (cur->slot.rt == rt && cur->slot.pid == pid && pthread_equal(cur->slot.thread, self)) {
      return true;
    }
  }
  return false;
#else
  (void)rt;
  return false;
#endif
}

#if YUKICONNECTOR_HAS_LINKER
char g_oom_dlerror_fallback[] = "dlsym failed";

void* default_host_dlopen(void*, const yukilinker_c_host_dlopen_request* req) noexcept {
  if (req == nullptr) return nullptr;
  if (req->extension != nullptr) {
    return android_dlopen_ext(req->name, req->flags,
                              static_cast<const android_dlextinfo*>(req->extension));
  }
  return dlopen(req->name, req->flags);
}

int default_host_dlsym(void* context, void* handle, const char* name, const char* version,
                       void** address) noexcept {
  (void)dlerror();
  *address = (version != nullptr && version[0] != '\0') ? dlvsym(handle, name, version)
                                                        : dlsym(handle, name);
  const char* err = dlerror();
  auto* rt = static_cast<yukiconnector_c_runtime*>(context);
  ThreadViewScratch* scratch = rt != nullptr ? rt->provider_core.table.thread_scratch() : nullptr;
  if (scratch != nullptr) {
    scratch->has_dlerror = err != nullptr ? 1U : 0U;
    if (err != nullptr) {
      (void)std::snprintf(scratch->dlerror_buf, sizeof(scratch->dlerror_buf), "%s", err);
    }
  }
  return err == nullptr ? 1 : 0;
}

int default_host_dlclose(void*, void* handle) noexcept { return dlclose(handle); }

int default_host_dladdr(void*, const void* addr, Dl_info* info) noexcept {
  return dladdr(addr, info);
}

char* default_host_dlerror(void* context) noexcept {
  auto* rt = static_cast<yukiconnector_c_runtime*>(context);
  ThreadViewScratch* scratch = rt != nullptr ? rt->provider_core.table.thread_scratch() : nullptr;
  if (scratch != nullptr && scratch->has_dlerror != 0U) {
    scratch->has_dlerror = 0U;
    return scratch->dlerror_buf;
  }
  char* sys_err = dlerror();
  return sys_err != nullptr ? sys_err : (scratch == nullptr ? g_oom_dlerror_fallback : nullptr);
}

int default_host_iterate_phdr(void*, int (*visit)(struct dl_phdr_info*, size_t, void*),
                              void* data) noexcept {
  return system_iterate_phdr(visit, data);
}

yukilinker_c_host_services make_default_linker_services(yukiconnector_c_runtime* rt) noexcept {
  yukilinker_c_host_services svc{};
  svc.size = sizeof(svc);
  svc.version = YUKILINKER_C_HOST_SERVICES_VERSION;
  svc.user = rt;
  svc.system_dlopen = default_host_dlopen;
  svc.system_dlsym = default_host_dlsym;
  svc.system_dlclose = default_host_dlclose;
  svc.system_dladdr = default_host_dladdr;
  svc.system_dlerror = default_host_dlerror;
  svc.system_iterate_phdr = default_host_iterate_phdr;
  return svc;
}

#if YUKICONNECTOR_HAS_IHOOK
void push_mux_pre_unmap_frame(yukiconnector_c_runtime* rt, MuxPreUnmapFrame* frame,
                              const yukilinker_c_image_observer_notice* notice,
                              bool already_notified) noexcept {
  const uint32_t pid = current_pid();
  frame->next = nullptr;
  frame->thread = pthread_self();
  frame->pid = pid;
  frame->host_notified = already_notified;
  frame->notice = notice;
  ScopedSpinLock guard(rt->mux_pre_unmap_lock);
  MuxPreUnmapFrame** link = &rt->mux_pre_unmap_head;
  while (*link != nullptr) {
    if ((*link)->pid != pid) {
      *link = (*link)->next;
    } else {
      link = &(*link)->next;
    }
  }
  frame->next = rt->mux_pre_unmap_head;
  rt->mux_pre_unmap_head = frame;
}

[[nodiscard]] bool pop_mux_pre_unmap_frame(yukiconnector_c_runtime* rt,
                                           MuxPreUnmapFrame* frame) noexcept {
  const uint32_t pid = current_pid();
  ScopedSpinLock guard(rt->mux_pre_unmap_lock);
  const bool notified = frame->host_notified;
  MuxPreUnmapFrame** link = &rt->mux_pre_unmap_head;
  while (*link != nullptr) {
    if (*link == frame || (*link)->pid != pid) {
      *link = (*link)->next;
    } else {
      link = &(*link)->next;
    }
  }
  return notified;
}

int32_t mux_ihook_pre_unmap_check_observer(uint32_t event, const yukiihook_c_image_view* view,
                                           void* user_data) noexcept {
  ErrnoGuard errno_guard;
  if (event != YUKIIHOOK_C_IMAGE_EVENT_PRE_UNMAP_CHECK || view == nullptr ||
      view->instance_token == 0ULL) {
    return YUKIIHOOK_C_SUCCESS;
  }
  auto* rt = static_cast<yukiconnector_c_runtime*>(user_data);
  if (rt == nullptr) return YUKIIHOOK_C_SUCCESS;

  const yukilinker_c_image_observer_notice* matched_notice = nullptr;
  {
    const uint32_t pid = current_pid();
    const pthread_t self = pthread_self();
    ScopedSpinLock guard(rt->mux_pre_unmap_lock);
    for (MuxPreUnmapFrame* f = rt->mux_pre_unmap_head; f != nullptr; f = f->next) {
      if (f->pid == pid && pthread_equal(f->thread, self)) {
        if (f->notice != nullptr && !f->host_notified &&
            view->instance_token == f->notice->image.generation) {
          f->host_notified = true;
          matched_notice = f->notice;
        }
        break;
      }
    }
  }
  if (matched_notice == nullptr) return YUKIIHOOK_C_SUCCESS;
  if (rt->host_observer.notify != nullptr &&
      rt->host_observer.notify(rt->host_observer.context, matched_notice) == YUKILINKER_C_BUSY) {
    return YUKIIHOOK_C_CONCURRENT_UNSAFE;
  }
  return YUKIIHOOK_C_SUCCESS;
}
#endif

uint32_t mux_observer_notify(void* context,
                             const yukilinker_c_image_observer_notice* notice) noexcept {
  ErrnoGuard errno_guard;
  auto* rt = static_cast<yukiconnector_c_runtime*>(context);
  if (rt == nullptr || notice == nullptr || notice->size < sizeof(*notice)) {
    return YUKILINKER_C_OK;
  }
  const int st = __atomic_load_n(&rt->provider_core.active, __ATOMIC_ACQUIRE);
  if (st != 1 && st != 2) return YUKILINKER_C_OK;

  TrackedImageTable& tbl = rt->provider_core.table;

  if (notice->event == YUKILINKER_C_OBSERVER_PRE_INIT) {
    tbl.upsert(notice->image, notice->load_bias, notice->mapping_start, notice->mapping_size,
               notice->program_headers, notice->program_header_count, notice->mapping_flags);

    ObserverCallFrame obs_frame{};
    tbl.enter_observer(&obs_frame);

#if YUKICONNECTOR_HAS_IHOOK
    if (__atomic_load_n(&rt->provider_registered, __ATOMIC_ACQUIRE) != 0) {
      const yukiihook_c_image_view view = make_private_ihook_view(
          notice->image, notice->load_bias, notice->mapping_start, notice->mapping_size,
          notice->program_headers, notice->program_header_count, notice->mapping_flags,
          /*closing=*/false, notice->origin);
      (void)yukiihook_c_notify_image_event(YUKIIHOOK_C_IMAGE_EVENT_PRE_INIT, &view);
    }
#endif

#if YUKICONNECTOR_HAS_PLT
    if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr) {
      rt->rule_driver_ops->on_private_pre_init(
          rt->rule_driver, notice->load_bias, notice->program_headers, notice->program_header_count,
          notice->image.generation, notice->origin);
    }
#endif

    if (rt->host_observer.notify != nullptr) {
      (void)rt->host_observer.notify(rt->host_observer.context, notice);
    }

    tbl.leave_observer(&obs_frame);
    return YUKILINKER_C_OK;
  }

  if (notice->event == YUKILINKER_C_OBSERVER_PRE_UNMAP) {
    tbl.upsert(notice->image, notice->load_bias, notice->mapping_start, notice->mapping_size,
               notice->program_headers, notice->program_header_count, notice->mapping_flags);

    ObserverCallFrame obs_frame{};
    tbl.enter_observer(&obs_frame);

#if YUKICONNECTOR_HAS_PLT
    if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr &&
        rt->rule_driver_ops->check_private_pre_unmap(rt->rule_driver, notice->image.generation) !=
            YUKICONNECTOR_C_OK) {
      tbl.leave_observer(&obs_frame);
      return YUKILINKER_C_BUSY;
    }
#endif

    bool host_notified = false;
#if YUKICONNECTOR_HAS_IHOOK
    if (rt->mux_pre_unmap_observer == nullptr && rt->host_observer.notify != nullptr) {
      host_notified = true;
      if (rt->host_observer.notify(rt->host_observer.context, notice) == YUKILINKER_C_BUSY) {
        tbl.leave_observer(&obs_frame);
        return YUKILINKER_C_BUSY;
      }
    }
    if (__atomic_load_n(&rt->provider_registered, __ATOMIC_ACQUIRE) != 0) {
      const yukiihook_c_image_view view = make_private_ihook_view(
          notice->image, notice->load_bias, notice->mapping_start, notice->mapping_size,
          notice->program_headers, notice->program_header_count, notice->mapping_flags,
          /*closing=*/true, notice->origin);
      MuxPreUnmapFrame mux_frame{};
      push_mux_pre_unmap_frame(rt, &mux_frame, notice, host_notified);
      const int32_t ih_rc =
          yukiihook_c_notify_image_event(YUKIIHOOK_C_IMAGE_EVENT_PRE_UNMAP, &view);
      if (pop_mux_pre_unmap_frame(rt, &mux_frame)) {
        host_notified = true;
      }
      if (ih_rc != YUKIIHOOK_C_SUCCESS && ih_rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
        tbl.leave_observer(&obs_frame);
        return YUKILINKER_C_BUSY;
      }
    }
#endif

    if (!host_notified && rt->host_observer.notify != nullptr &&
        rt->host_observer.notify(rt->host_observer.context, notice) == YUKILINKER_C_BUSY) {
      tbl.leave_observer(&obs_frame);
      return YUKILINKER_C_BUSY;
    }

#if YUKICONNECTOR_HAS_PLT
    if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr &&
        rt->rule_driver_ops->on_private_pre_unmap(
            rt->rule_driver, notice->load_bias, notice->program_headers,
            notice->program_header_count, notice->image.generation) != YUKICONNECTOR_C_OK) {
      tbl.leave_observer(&obs_frame);
      return YUKILINKER_C_BUSY;
    }
#endif

    tbl.leave_observer(&obs_frame);
    return YUKILINKER_C_OK;
  }

  if (notice->event == YUKILINKER_C_OBSERVER_RETIRED) {
#if YUKICONNECTOR_HAS_IHOOK || YUKICONNECTOR_HAS_PLT
    TrackedImageEntry retired_tr{};
    const bool have_tr = tbl.lookup(notice->image, &retired_tr);
    const uintptr_t eff_bias =
        (notice->load_bias != 0U || !have_tr) ? notice->load_bias : retired_tr.load_bias;
#endif

    ObserverCallFrame obs_frame{};
    tbl.enter_observer(&obs_frame);

#if YUKICONNECTOR_HAS_IHOOK
    if (__atomic_load_n(&rt->provider_registered, __ATOMIC_ACQUIRE) != 0) {
      const uintptr_t eff_start = (notice->mapping_start != 0U || !have_tr)
                                      ? notice->mapping_start
                                      : retired_tr.mapping_start;
      const size_t eff_size =
          (notice->mapping_size != 0U || !have_tr) ? notice->mapping_size : retired_tr.mapping_size;
      const uint32_t eff_flags = (notice->mapping_flags != 0U || !have_tr)
                                     ? notice->mapping_flags
                                     : retired_tr.mapping_flags;
      const yukiihook_c_image_view view =
          make_private_ihook_view(notice->image, eff_bias, eff_start, eff_size, nullptr, 0U,
                                  eff_flags, /*closing=*/false, notice->origin);
      (void)yukiihook_c_notify_image_event(YUKIIHOOK_C_IMAGE_EVENT_UNMAPPED, &view);
    }
#endif

#if YUKICONNECTOR_HAS_PLT
    if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr) {
      rt->rule_driver_ops->on_private_retired(
          rt->rule_driver, eff_bias, have_tr ? retired_tr.program_headers : notice->program_headers,
          have_tr ? retired_tr.program_header_count : notice->program_header_count,
          notice->image.generation);
    }
#endif

    if (rt->host_observer.notify != nullptr) {
      (void)rt->host_observer.notify(rt->host_observer.context, notice);
    }

    tbl.leave_observer(&obs_frame);
    tbl.remove(notice->image);
    return YUKILINKER_C_OK;
  }

  return YUKILINKER_C_OK;
}

void rebind_linker_observer_after_fork_child(yukiconnector_c_runtime* rt) noexcept {
  if (rt == nullptr || __atomic_load_n(&rt->observer_registered, __ATOMIC_ACQUIRE) == 0) return;
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker == nullptr) return;
  yukilinker_c_image_observer_services obs{};
  obs.size = sizeof(obs);
  obs.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
  obs.context = rt;
  obs.notify = mux_observer_notify;
  if (yukilinker_c_image_observer_bind(linker, &obs) != YUKILINKER_C_OK) {
    __atomic_store_n(&rt->observer_registered, 0, __ATOMIC_RELEASE);
  }
}
#endif  // YUKICONNECTOR_HAS_LINKER

#if YUKICONNECTOR_HAS_PLT
int plt_fork_subscribe_bridge(void* ctx, const yukiplt_c_fork_callbacks* cbs,
                              uint64_t* out_sub) noexcept {
  auto* rt = static_cast<yukiconnector_c_runtime*>(ctx);
  if (rt == nullptr || cbs == nullptr || out_sub == nullptr) return EINVAL;
  ScopedSpinLock guard(rt->fork_cb_lock);
  rt->plt_fork_cbs = *cbs;
  rt->plt_fork_subscribed = 1;
  *out_sub = 1ULL;
  return 0;
}

int plt_fork_unsubscribe_bridge(void* ctx, uint64_t sub) noexcept {
  auto* rt = static_cast<yukiconnector_c_runtime*>(ctx);
  if (rt == nullptr || sub != 1ULL) return EINVAL;
  for (;;) {
    rt->fork_cb_lock.lock();
    if (rt->fork_in_flight == 0U) {
      rt->plt_fork_subscribed = 0;
      rt->plt_fork_cbs = {};
      rt->fork_cb_lock.unlock();
      return 0;
    }
    rt->fork_cb_lock.unlock();
    (void)sched_yield();
  }
}
#endif

#if YUKICONNECTOR_HAS_IHOOK
int ihook_fork_subscribe_bridge(void* ctx, const yukiihook_c_fork_callbacks* cbs,
                                uint64_t* out_sub) noexcept {
  auto* rt = static_cast<yukiconnector_c_runtime*>(ctx);
  if (rt == nullptr || cbs == nullptr || out_sub == nullptr) return EINVAL;
  ScopedSpinLock guard(rt->fork_cb_lock);
  rt->ihook_fork_cbs = *cbs;
  rt->ihook_fork_subscribed = 1;
  *out_sub = 2ULL;
  return 0;
}

int ihook_fork_unsubscribe_bridge(void* ctx, uint64_t sub) noexcept {
  auto* rt = static_cast<yukiconnector_c_runtime*>(ctx);
  if (rt == nullptr || sub != 2ULL) return EINVAL;
  for (;;) {
    rt->fork_cb_lock.lock();
    if (rt->fork_in_flight == 0U) {
      rt->ihook_fork_subscribed = 0;
      rt->ihook_fork_cbs = {};
      rt->fork_cb_lock.unlock();
      return 0;
    }
    rt->fork_cb_lock.unlock();
    (void)sched_yield();
  }
}
#endif

void reset_connector_locks_in_child(yukiconnector_c_runtime* rt) noexcept {
  g_singleton_lock.reset_after_fork_child();
#if YUKICONNECTOR_HAS_PLT
  stealth_session_after_fork_child();
  unwind_bridge_after_fork_child();
#endif
  g_native_fork_in_flight = 0U;
  clear_native_fork_slots_in_child();
  if (rt != nullptr && g_active_connector == rt) {
    __atomic_store_n(&g_active_connector_pid, current_pid(), __ATOMIC_RELEASE);
  }
  if (rt == nullptr) return;
  __atomic_store_n(&rt->owner_pid, current_pid(), __ATOMIC_RELEASE);
  rt->atfork_lifecycle_lock.reset_after_fork_child();
  rt->fork_cb_lock.reset_after_fork_child();
  rt->fork_in_flight = 0U;
  __atomic_store_n(&rt->manual_fork_active, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&rt->manual_fork_pid, 0U, __ATOMIC_RELEASE);
#if YUKICONNECTOR_HAS_LINKER
  rt->linker_lifecycle_lock.reset_after_fork_child();
  rt->provider_core.table.reset_after_fork_child();
#if YUKICONNECTOR_HAS_IHOOK
  rt->mux_pre_unmap_lock.reset_after_fork_child();
  const uint32_t pid = current_pid();
  const pthread_t self = pthread_self();
  MuxPreUnmapFrame** link = &rt->mux_pre_unmap_head;
  while (*link != nullptr) {
    if ((*link)->pid != pid || !pthread_equal((*link)->thread, self)) {
      *link = (*link)->next;
    } else {
      link = &(*link)->next;
    }
  }
#endif
#endif
#if YUKICONNECTOR_HAS_PLT
  if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr) {
    rt->rule_driver_ops->reset_after_fork_child(rt->rule_driver);
  }
#endif
}

[[nodiscard]] bool dispatch_fork_prepare(yukiconnector_c_runtime* rt,
                                         bool drive_linker_explicitly) noexcept {
  if (rt == nullptr) return false;
#if YUKICONNECTOR_HAS_IHOOK
  yukiihook_c_fork_callbacks ih_cbs{};
  bool have_ih = false;
#endif
#if YUKICONNECTOR_HAS_PLT
  yukiplt_c_fork_callbacks plt_cbs{};
  bool have_plt = false;
#endif
  {
    ScopedSpinLock guard(rt->fork_cb_lock);
    if (__atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) == 0) return false;
    ++rt->fork_in_flight;
#if YUKICONNECTOR_HAS_IHOOK
    if (rt->ihook_fork_subscribed != 0 && rt->ihook_fork_cbs.prepare != nullptr) {
      ih_cbs = rt->ihook_fork_cbs;
      have_ih = true;
    }
#endif
#if YUKICONNECTOR_HAS_PLT
    if (rt->plt_fork_subscribed != 0 && rt->plt_fork_cbs.prepare != nullptr) {
      plt_cbs = rt->plt_fork_cbs;
      have_plt = true;
    }
#endif
  }

  // Prepare order: unwind_bridge -> stealth_session -> YukiIhook -> YukiPLT -> YukiLinker
#if YUKICONNECTOR_HAS_PLT
  unwind_bridge_prepare_fork();
  stealth_session_prepare_fork();
#endif
#if YUKICONNECTOR_HAS_IHOOK
  if (have_ih) ih_cbs.prepare(ih_cbs.context);
#endif
#if YUKICONNECTOR_HAS_PLT
  if (have_plt) plt_cbs.prepare(plt_cbs.context);
#endif
#if YUKICONNECTOR_HAS_LINKER
  if (drive_linker_explicitly) {
    yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
    if (linker != nullptr) yukilinker_c_prepare_fork(linker);
  }
#else
  (void)drive_linker_explicitly;
#endif
  return true;
}

void dispatch_fork_parent(yukiconnector_c_runtime* rt, bool drive_linker_explicitly) noexcept {
  if (rt == nullptr) return;
#if YUKICONNECTOR_HAS_PLT
  yukiplt_c_fork_callbacks plt_cbs{};
  bool have_plt = false;
#endif
#if YUKICONNECTOR_HAS_IHOOK
  yukiihook_c_fork_callbacks ih_cbs{};
  bool have_ih = false;
#endif
  {
    ScopedSpinLock guard(rt->fork_cb_lock);
    if (rt->fork_in_flight == 0U) return;
#if YUKICONNECTOR_HAS_PLT
    if (rt->plt_fork_subscribed != 0 && rt->plt_fork_cbs.parent != nullptr) {
      plt_cbs = rt->plt_fork_cbs;
      have_plt = true;
    }
#endif
#if YUKICONNECTOR_HAS_IHOOK
    if (rt->ihook_fork_subscribed != 0 && rt->ihook_fork_cbs.parent != nullptr) {
      ih_cbs = rt->ihook_fork_cbs;
      have_ih = true;
    }
#endif
  }

  // Parent order: YukiLinker -> YukiPLT -> YukiIhook -> stealth_session -> unwind_bridge
#if YUKICONNECTOR_HAS_LINKER
  if (drive_linker_explicitly) {
    yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
    if (linker != nullptr) yukilinker_c_after_fork(linker, 0);
  }
#else
  (void)drive_linker_explicitly;
#endif
#if YUKICONNECTOR_HAS_PLT
  if (have_plt) plt_cbs.parent(plt_cbs.context);
#endif
#if YUKICONNECTOR_HAS_IHOOK
  if (have_ih) ih_cbs.parent(ih_cbs.context);
#endif
#if YUKICONNECTOR_HAS_PLT
  stealth_session_after_fork_parent();
  unwind_bridge_after_fork_parent();
#endif
  {
    ScopedSpinLock guard(rt->fork_cb_lock);
    if (rt->fork_in_flight > 0U) --rt->fork_in_flight;
  }
}

void dispatch_fork_child(yukiconnector_c_runtime* rt, bool drive_linker_explicitly) noexcept {
  reset_connector_locks_in_child(rt);
  if (rt == nullptr || __atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) == 0) return;

  // Child order: YukiLinker -> YukiPLT -> YukiIhook -> Rebind YukiLinker ImageObserver
#if YUKICONNECTOR_HAS_LINKER
  if (drive_linker_explicitly) {
    yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
    if (linker != nullptr) yukilinker_c_after_fork(linker, 1);
  }
#else
  (void)drive_linker_explicitly;
#endif
#if YUKICONNECTOR_HAS_PLT
  if (rt->plt_fork_subscribed != 0 && rt->plt_fork_cbs.child != nullptr) {
    rt->plt_fork_cbs.child(rt->plt_fork_cbs.context);
  }
#endif
#if YUKICONNECTOR_HAS_IHOOK
  if (rt->ihook_fork_subscribed != 0 && rt->ihook_fork_cbs.child != nullptr) {
    rt->ihook_fork_cbs.child(rt->ihook_fork_cbs.context);
  }
#endif
#if YUKICONNECTOR_HAS_LINKER
  rebind_linker_observer_after_fork_child(rt);
#endif
#if YUKICONNECTOR_HAS_PLT
  if (yukiconnector_c_fork_ready(rt, nullptr) == YUKICONNECTOR_C_OK) {
    stealth_session_adopt_managed_fork_child();
  }
#endif
}

#if YUKICONNECTOR_ENABLE_RAW_ATFORK
void native_atfork_prepare() noexcept {
  ErrnoGuard errno_guard;
  yukiconnector_c_runtime* pinned = nullptr;
  const uint32_t pid = current_pid();
  {
    ScopedSpinLock guard(g_singleton_lock);
    yukiconnector_c_runtime* rt = __atomic_load_n(&g_active_connector, __ATOMIC_ACQUIRE);
    if (rt != nullptr && g_active_connector_pid == pid &&
        __atomic_load_n(&rt->using_host_dispatcher, __ATOMIC_ACQUIRE) == 0 &&
        __atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) != 0 &&
        record_native_fork_slot_locked(rt, pid)) {
      pinned = rt;
      ++g_native_fork_in_flight;
    }
  }
  if (pinned != nullptr && !dispatch_fork_prepare(pinned, /*drive_linker_explicitly=*/false)) {
    ScopedSpinLock guard(g_singleton_lock);
    (void)take_native_fork_slot_parent_locked(pid);
    if (g_native_fork_in_flight > 0U) --g_native_fork_in_flight;
  }
}

void native_atfork_parent() noexcept {
  ErrnoGuard errno_guard;
  const uint32_t pid = current_pid();
  yukiconnector_c_runtime* pinned = nullptr;
  {
    ScopedSpinLock guard(g_singleton_lock);
    pinned = take_native_fork_slot_parent_locked(pid);
  }
  if (pinned != nullptr) {
    dispatch_fork_parent(pinned, /*drive_linker_explicitly=*/false);
    ScopedSpinLock guard(g_singleton_lock);
    if (g_native_fork_in_flight > 0U) --g_native_fork_in_flight;
  }
}

void native_atfork_child() noexcept {
  ErrnoGuard errno_guard;
  g_singleton_lock.reset_after_fork_child();
  yukiconnector_c_runtime* pinned = take_native_fork_slot_child_unlocked();
  if (pinned != nullptr) {
    dispatch_fork_child(pinned, /*drive_linker_explicitly=*/false);
  } else {
    g_native_fork_in_flight = 0U;
#if YUKICONNECTOR_HAS_PLT
    stealth_session_after_fork_child();
    unwind_bridge_after_fork_child();
#endif
  }
}
#endif  // YUKICONNECTOR_ENABLE_RAW_ATFORK

void host_disp_prepare(void* ctx) noexcept {
  (void)dispatch_fork_prepare(static_cast<yukiconnector_c_runtime*>(ctx),
                              /*drive_linker_explicitly=*/true);
}

void host_disp_parent(void* ctx) noexcept {
  dispatch_fork_parent(static_cast<yukiconnector_c_runtime*>(ctx),
                       /*drive_linker_explicitly=*/true);
}

void host_disp_child(void* ctx) noexcept {
  dispatch_fork_child(static_cast<yukiconnector_c_runtime*>(ctx),
                      /*drive_linker_explicitly=*/true);
}

int ensure_native_atfork_registered() noexcept {
#if YUKICONNECTOR_ENABLE_RAW_ATFORK
  ScopedSpinLock guard(g_singleton_lock);
  if (g_native_atfork_registered != 0) return 0;
  const int rc = pthread_atfork(native_atfork_prepare, native_atfork_parent, native_atfork_child);
  if (rc == 0) g_native_atfork_registered = 1;
  return rc;
#else
  return ENOTSUP;
#endif
}

int32_t ensure_global_slot_claimed(yukiconnector_c_runtime* rt,
                                   yukiconnector_c_error_info* out_err) noexcept {
  if (rt->claims_global_slot != 0) return set_ok(out_err);
  ScopedSpinLock guard(g_singleton_lock);
  const uint32_t pid = current_pid();
  if (g_active_connector != nullptr && g_active_connector_pid == pid && g_active_connector != rt) {
    return set_connector_error(out_err, YUKICONNECTOR_C_ALREADY_ACTIVE);
  }
  __atomic_store_n(&g_active_connector, rt, __ATOMIC_RELEASE);
  g_active_connector_pid = pid;
  rt->claims_global_slot = 1;
  return set_ok(out_err);
}

[[nodiscard]] bool is_fork_in_flight_on_rt(yukiconnector_c_runtime* rt) noexcept {
  if (rt == nullptr) return false;
  if (__atomic_load_n(&rt->manual_fork_active, __ATOMIC_ACQUIRE) != 0 &&
      __atomic_load_n(&rt->manual_fork_pid, __ATOMIC_ACQUIRE) == current_pid()) {
    return true;
  }
  if (is_current_thread_in_native_fork(rt)) return true;
  ScopedSpinLock guard(rt->fork_cb_lock);
  return rt->fork_in_flight != 0U;
}

int32_t teardown_atfork(yukiconnector_c_runtime* rt, yukiconnector_c_error_info* out_err) noexcept {
  if ((__atomic_load_n(&rt->manual_fork_active, __ATOMIC_ACQUIRE) != 0 &&
       __atomic_load_n(&rt->manual_fork_pid, __ATOMIC_ACQUIRE) == current_pid()) ||
      is_current_thread_in_native_fork(rt)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }
  const bool was_managed = (__atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) != 0);
  const bool was_host = (__atomic_load_n(&rt->using_host_dispatcher, __ATOMIC_ACQUIRE) != 0);
  bool any_component_atfork = false;
#if YUKICONNECTOR_HAS_PLT
  any_component_atfork = any_component_atfork || (rt->plt_atfork_enabled != 0);
#endif
#if YUKICONNECTOR_HAS_IHOOK
  any_component_atfork = any_component_atfork || (rt->ihook_atfork_enabled != 0);
#endif
  if (!was_managed && !any_component_atfork) {
    return set_ok(out_err);
  }

  if (was_managed) {
    if (was_host && rt->host_dispatcher.unsubscribe_and_drain != nullptr) {
      const int unsub_rc = rt->host_dispatcher.unsubscribe_and_drain(rt->host_dispatcher.context,
                                                                     rt->host_fork_subscription);
      if (unsub_rc != 0) {
        return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT, unsub_rc);
      }
      rt->host_fork_subscription = 0ULL;
      __atomic_store_n(&rt->using_host_dispatcher, 0, __ATOMIC_RELEASE);
      __atomic_store_n(&rt->atfork_managed, 0, __ATOMIC_RELEASE);
    } else {
      const uint32_t pid = current_pid();
      for (;;) {
        g_singleton_lock.lock();
        __atomic_store_n(&rt->atfork_managed, 0, __ATOMIC_RELEASE);
        if (g_active_connector_pid != pid || g_native_fork_in_flight == 0U) {
          g_singleton_lock.unlock();
          break;
        }
        g_singleton_lock.unlock();
        (void)sched_yield();
      }
    }
  }

#if YUKICONNECTOR_HAS_PLT
  if (rt->plt_atfork_enabled != 0) {
    const yukiplt_c_error plt_err = yukiplt_c_disable_atfork();
    if (plt_err.code != YUKIPLT_C_SUCCESS && plt_err.code != YUKIPLT_C_FORK_CHILD_UNAVAILABLE) {
      if (was_managed && !was_host) __atomic_store_n(&rt->atfork_managed, 1, __ATOMIC_RELEASE);
      return set_plt_error(out_err, plt_err);
    }
    rt->plt_atfork_enabled = 0;
  }
#endif

#if YUKICONNECTOR_HAS_IHOOK
  if (rt->ihook_atfork_enabled != 0) {
    const int32_t ih_rc = yukiihook_c_disable_atfork();
    if (ih_rc != YUKIIHOOK_C_SUCCESS && ih_rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
      if (was_managed && !was_host) __atomic_store_n(&rt->atfork_managed, 1, __ATOMIC_RELEASE);
      return set_ihook_error(out_err, ih_rc);
    }
    rt->ihook_atfork_enabled = 0;
  }
#endif

  rt->host_dispatcher = {};
  rt->active_fork_timeout_ms = 0U;
  return set_ok(out_err);
}

int32_t enable_atfork_internal(yukiconnector_c_runtime* rt,
                               const yukiconnector_c_fork_dispatcher* fork_dispatcher,
                               yukiconnector_c_error_info* out_err) noexcept {
  if (fork_dispatcher != nullptr &&
      (fork_dispatcher->struct_size != sizeof(yukiconnector_c_fork_dispatcher) ||
       fork_dispatcher->subscribe == nullptr ||
       fork_dispatcher->unsubscribe_and_drain == nullptr)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  if (__atomic_load_n(&rt->owner_pid, __ATOMIC_ACQUIRE) != current_pid()) {
    const int32_t ready_rc = yukiconnector_c_fork_ready(rt, out_err);
    if (ready_rc != YUKICONNECTOR_C_OK) return ready_rc;
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE, EBUSY);
  }
  if (is_fork_in_flight_on_rt(rt)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }
  const uint32_t eff_timeout = (fork_dispatcher != nullptr && fork_dispatcher->timeout_ms != 0U)
                                   ? fork_dispatcher->timeout_ms
                                   : rt->fork_timeout_ms;
  if (__atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) != 0) {
    const int32_t ready_rc = yukiconnector_c_fork_ready(rt, out_err);
    if (ready_rc != YUKICONNECTOR_C_OK) return ready_rc;
    const bool cur_host = (__atomic_load_n(&rt->using_host_dispatcher, __ATOMIC_ACQUIRE) != 0);
    if (eff_timeout == rt->active_fork_timeout_ms) {
      if (fork_dispatcher != nullptr && cur_host &&
          rt->host_dispatcher.context == fork_dispatcher->context &&
          rt->host_dispatcher.subscribe == fork_dispatcher->subscribe &&
          rt->host_dispatcher.unsubscribe_and_drain == fork_dispatcher->unsubscribe_and_drain) {
        return set_ok(out_err);
      }
      if (fork_dispatcher == nullptr && !cur_host) {
        return set_ok(out_err);
      }
    }
    return set_connector_error(out_err, YUKICONNECTOR_C_ALREADY_ACTIVE);
  }

  const int32_t claim_rc = ensure_global_slot_claimed(rt, out_err);
  if (claim_rc != YUKICONNECTOR_C_OK) return claim_rc;

  auto rollback_partial = [&](int32_t status) noexcept -> int32_t {
    yukiconnector_c_error_info ignored{};
    (void)teardown_atfork(rt, &ignored);
    return status;
  };

#if YUKICONNECTOR_HAS_IHOOK
  yukiihook_c_fork_config ih_fcfg{};
  ih_fcfg.struct_size = sizeof(ih_fcfg);
  ih_fcfg.mode = YUKIIHOOK_C_FORK_HOST_DISPATCHER;
  ih_fcfg.timeout_ms = eff_timeout;
  ih_fcfg.context = rt;
  ih_fcfg.subscribe = ihook_fork_subscribe_bridge;
  ih_fcfg.unsubscribe_and_drain = ihook_fork_unsubscribe_bridge;
  const int32_t ih_frc = yukiihook_c_enable_atfork(&ih_fcfg);
  if (ih_frc != YUKIIHOOK_C_SUCCESS) return rollback_partial(set_ihook_error(out_err, ih_frc));
  rt->ihook_atfork_enabled = 1;
#endif

#if YUKICONNECTOR_HAS_PLT
  yukiplt_c_fork_config plt_fcfg{};
  plt_fcfg.struct_size = sizeof(plt_fcfg);
  plt_fcfg.mode = YUKIPLT_C_FORK_HOST_DISPATCHER;
  plt_fcfg.timeout_ms = eff_timeout;
  plt_fcfg.context = rt;
  plt_fcfg.subscribe = plt_fork_subscribe_bridge;
  plt_fcfg.unsubscribe_and_drain = plt_fork_unsubscribe_bridge;
  const yukiplt_c_error plt_ferr = yukiplt_c_enable_atfork(&plt_fcfg);
  if (plt_ferr.code != YUKIPLT_C_SUCCESS) {
    return rollback_partial(set_plt_error(out_err, plt_ferr));
  }
  rt->plt_atfork_enabled = 1;
#endif

  if (fork_dispatcher != nullptr) {
    rt->host_dispatcher = *fork_dispatcher;
    rt->active_fork_timeout_ms = eff_timeout;
    __atomic_store_n(&rt->using_host_dispatcher, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&rt->atfork_managed, 1, __ATOMIC_RELEASE);
    const yukiconnector_c_fork_callbacks cbs{host_disp_prepare, host_disp_parent, host_disp_child,
                                             rt};
    const int sub_rc = rt->host_dispatcher.subscribe(rt->host_dispatcher.context, &cbs,
                                                     &rt->host_fork_subscription);
    if (sub_rc != 0) {
      __atomic_store_n(&rt->atfork_managed, 0, __ATOMIC_RELEASE);
      __atomic_store_n(&rt->using_host_dispatcher, 0, __ATOMIC_RELEASE);
      rt->active_fork_timeout_ms = 0U;
      rt->host_dispatcher = {};
      return rollback_partial(
          set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT, sub_rc));
    }
  } else {
    const int atfork_rc = ensure_native_atfork_registered();
    if (atfork_rc != 0) {
      return rollback_partial(
          set_connector_error(out_err, YUKICONNECTOR_C_OUT_OF_MEMORY, atfork_rc));
    }
    rt->active_fork_timeout_ms = eff_timeout;
    __atomic_store_n(&rt->atfork_managed, 1, __ATOMIC_RELEASE);
  }

  return set_ok(out_err);
}

#if YUKICONNECTOR_HAS_LINKER
int32_t detach_linker_internal(yukiconnector_c_runtime* rt, bool destroy_owned,
                               yukiconnector_c_error_info* out_err) noexcept {
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker != nullptr && rt->provider_core.table.in_observer_on_current_thread()) {
    return set_linker_error(out_err, YUKILINKER_C_BUSY);
  }

  __atomic_store_n(&rt->provider_core.active, 3, __ATOMIC_RELEASE);
  if (linker != nullptr && __atomic_load_n(&rt->observer_registered, __ATOMIC_ACQUIRE) != 0) {
    const uint32_t obs_rc = yukilinker_c_image_observer_bind(linker, nullptr);
    if (obs_rc != YUKILINKER_C_OK && obs_rc != YUKILINKER_C_STALE_TOKEN) {
      __atomic_store_n(&rt->provider_core.active, 1, __ATOMIC_RELEASE);
      return set_linker_error(out_err, obs_rc);
    }
    __atomic_store_n(&rt->observer_registered, 0, __ATOMIC_RELEASE);
  }
#if YUKICONNECTOR_HAS_PLT
  if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr) {
    rt->rule_driver_ops->set_mux_attached(rt->rule_driver, false);
  }
#endif
#if YUKICONNECTOR_HAS_IHOOK
  if (rt->mux_pre_unmap_observer != nullptr) {
    const int32_t mobs_rc = yukiihook_c_unregister_image_observer(rt->mux_pre_unmap_observer);
    if (mobs_rc != YUKIIHOOK_C_SUCCESS && mobs_rc != YUKIIHOOK_C_NOT_FOUND &&
        mobs_rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
      return set_ihook_error(out_err, mobs_rc);
    }
    rt->mux_pre_unmap_observer = nullptr;
  }
  if (__atomic_load_n(&rt->provider_registered, __ATOMIC_ACQUIRE) != 0) {
    const int32_t prov_rc = yukiihook_c_set_image_provider(nullptr);
    if (prov_rc != YUKIIHOOK_C_SUCCESS && prov_rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
      __atomic_store_n(&rt->provider_core.active, 4, __ATOMIC_RELEASE);
      return set_ihook_error(out_err, prov_rc);
    }
    __atomic_store_n(&rt->provider_registered, 0, __ATOMIC_RELEASE);
  }
#endif

  if (destroy_owned && rt->owns_linker != 0 && linker != nullptr) {
    if (yukilinker_c_runtime_destroy(linker) == 0U) {
      return set_linker_error(out_err, YUKILINKER_C_BUSY);
    }
    rt->owns_linker = 0;
  }
  rt->provider_core.table.clear();
  rt->host_observer = rt->default_host_observer;
  __atomic_store_n(&rt->provider_core.runtime, static_cast<yukilinker_c_runtime*>(nullptr),
                   __ATOMIC_RELEASE);
  __atomic_store_n(&rt->provider_core.active, 0, __ATOMIC_RELEASE);
  return set_ok(out_err);
}

int32_t attach_linker_internal(yukiconnector_c_runtime* rt, yukilinker_c_runtime* linker,
                               bool owned, yukiconnector_c_error_info* out_err) noexcept {
  rt->owns_linker = owned ? 1 : 0;
  __atomic_store_n(&rt->provider_core.runtime, linker, __ATOMIC_RELEASE);
  __atomic_store_n(&rt->provider_core.active, 2, __ATOMIC_RELEASE);

  auto rollback = [&](int32_t status) noexcept -> int32_t {
    yukiconnector_c_error_info ignored{};
    (void)detach_linker_internal(rt, owned, &ignored);
    return status;
  };

  const bool manage_mux_observer = (rt->flags & YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER) != 0U;
#if YUKICONNECTOR_HAS_PLT
  if (manage_mux_observer && rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr) {
    rt->rule_driver_ops->set_mux_attached(rt->rule_driver, true);
  }
#endif

#if YUKICONNECTOR_HAS_IHOOK
  if ((rt->flags & YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER) != 0U) {
    yukiihook_c_image_provider prov{};
    fill_ihook_image_provider(&rt->provider_core, &prov);
    const int32_t prov_rc = yukiihook_c_set_image_provider(&prov);
    if (prov_rc != YUKIIHOOK_C_SUCCESS) return rollback(set_ihook_error(out_err, prov_rc));
    __atomic_store_n(&rt->provider_registered, 1, __ATOMIC_RELEASE);
#if YUKICONNECTOR_HAS_PLT
    if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr) {
      const int32_t obs_rc = rt->rule_driver_ops->ensure_ihook_observer(rt->rule_driver, out_err);
      if (obs_rc != YUKICONNECTOR_C_OK) return rollback(obs_rc);
    }
#endif
  }
#endif

  if (manage_mux_observer) {
#if YUKICONNECTOR_HAS_IHOOK
    if (__atomic_load_n(&rt->provider_registered, __ATOMIC_ACQUIRE) != 0) {
      const int32_t mobs_rc = yukiihook_c_register_image_observer(
          mux_ihook_pre_unmap_check_observer, rt, &rt->mux_pre_unmap_observer);
      if (mobs_rc != YUKIIHOOK_C_SUCCESS && mobs_rc != YUKIIHOOK_C_FEATURE_DISABLED &&
          mobs_rc != YUKIIHOOK_C_UNSUPPORTED_PLATFORM) {
        return rollback(set_ihook_error(out_err, mobs_rc));
      }
      if (mobs_rc == YUKIIHOOK_C_SUCCESS && rt->mux_pre_unmap_observer != nullptr) {
        rt->mux_observer_armed = 1U;
      }
    }
#endif
    yukilinker_c_image_observer_services obs{};
    obs.size = sizeof(obs);
    obs.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
    obs.context = rt;
    obs.notify = mux_observer_notify;
    const uint32_t obs_rc = yukilinker_c_image_observer_bind(linker, &obs);
    if (obs_rc != YUKILINKER_C_OK) return rollback(set_linker_error(out_err, obs_rc));
    __atomic_store_n(&rt->observer_registered, 1, __ATOMIC_RELEASE);
  }

  rt->provider_core.table.seed_from_runtime(linker);
  __atomic_store_n(&rt->provider_core.active, 1, __ATOMIC_RELEASE);
  return set_ok(out_err);
}

#if YUKICONNECTOR_HAS_PLT
int32_t resolve_plt_image_from_record(yukiconnector_c_runtime* rt, yukilinker_c_runtime* linker,
                                      const yukilinker_c_image_record& rec,
                                      yukiplt_c_image* out_image,
                                      yukiconnector_c_error_info* out_err) noexcept {
  if (rec.phase == YUKILINKER_C_IMAGE_MAPPING || rec.phase == YUKILINKER_C_IMAGE_RELOCATED) {
    return set_linker_error(out_err, YUKILINKER_C_BUSY, 0,
                            rec.phase == YUKILINKER_C_IMAGE_RELOCATED ? YUKILINKER_C_INITIALIZATION
                                                                      : YUKILINKER_C_METADATA);
  }
  if (!linker_phase_is_mapped(rec.phase) || rec.program_header_count == 0U ||
      rec.program_header_count > 64U) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }

  TrackedImageEntry tr{};
  const void* stable_phdrs = nullptr;
  size_t phnum = static_cast<size_t>(rec.program_header_count);
  if (rt->provider_core.table.lookup(rec.id, &tr) && tr.program_headers != nullptr &&
      tr.program_header_count != 0U) {
    stable_phdrs = tr.program_headers;
    phnum = tr.program_header_count;
  } else {
    uint64_t phdr_buf[512]{};
    size_t req = 0U;
    const uint32_t p_rc =
        yukilinker_c_image_program_headers(linker, rec.id, phdr_buf, sizeof(phdr_buf), &req);
    if (p_rc != YUKILINKER_C_OK) return set_linker_error(out_err, p_rc);
    const void* resolved = resolve_in_memory_phdrs(&rec, phdr_buf, phnum);
    if (resolved == nullptr || resolved == static_cast<const void*>(phdr_buf)) {
      return set_connector_error(out_err, YUKICONNECTOR_C_UNSUPPORTED);
    }
    stable_phdrs = resolved;
    rt->provider_core.table.upsert(rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size,
                                   stable_phdrs, phnum, tr.mapping_flags);
  }

  out_image->load_bias = rec.load_bias;
  out_image->program_headers = stable_phdrs;
  out_image->program_header_count = phnum;
  out_image->instance_token = rec.id.generation;
  return set_ok(out_err);
}
#endif
#endif  // YUKICONNECTOR_HAS_LINKER

}  // namespace

}  // namespace yukiconnector::internal

extern "C" uint32_t yukiconnector_c_abi_version(void) noexcept {
  return YUKICONNECTOR_C_ABI_VERSION;
}

extern "C" int yukiconnector_c_has_feature(uint32_t feature) noexcept {
  if (feature == YUKICONNECTOR_C_FEATURE_LINKER ||
      feature == YUKICONNECTOR_C_FEATURE_OBSERVER_MUX) {
    return YUKICONNECTOR_HAS_LINKER;
  }
  if (feature == YUKICONNECTOR_C_FEATURE_PLT) return YUKICONNECTOR_HAS_PLT;
  if (feature == YUKICONNECTOR_C_FEATURE_RULE_DRIVER) {
    return (YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_ENABLE_PLT_RULES) ? 1 : 0;
  }
  if (feature == YUKICONNECTOR_C_FEATURE_IHOOK) return YUKICONNECTOR_HAS_IHOOK;
  if (feature == YUKICONNECTOR_C_FEATURE_FORK_COORDINATOR) return 1;
  if (feature == YUKICONNECTOR_C_FEATURE_PLT_CLOSURE) {
#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
    return yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_SLOT_INTERCEPTOR) != 0 ? 1 : 0;
#else
    return 0;
#endif
  }
  if (feature == YUKICONNECTOR_C_FEATURE_HYBRID_HOOK) {
    return (YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK) ? 1 : 0;
  }
  if (feature == YUKICONNECTOR_C_FEATURE_STEALTH_SESSION ||
      feature == YUKICONNECTOR_C_FEATURE_UNWIND_BRIDGE) {
    return YUKICONNECTOR_HAS_PLT;
  }
  return 0;
}

extern "C" const char* yukiconnector_c_status_name(int32_t status) noexcept {
  switch (status) {
    case YUKICONNECTOR_C_OK:
      return "YUKICONNECTOR_C_OK";
    case YUKICONNECTOR_C_INVALID_ARGUMENT:
      return "YUKICONNECTOR_C_INVALID_ARGUMENT";
    case YUKICONNECTOR_C_NULL_POINTER:
      return "YUKICONNECTOR_C_NULL_POINTER";
    case YUKICONNECTOR_C_ALREADY_ACTIVE:
      return "YUKICONNECTOR_C_ALREADY_ACTIVE";
    case YUKICONNECTOR_C_NOT_ACTIVE:
      return "YUKICONNECTOR_C_NOT_ACTIVE";
    case YUKICONNECTOR_C_NOT_FOUND:
      return "YUKICONNECTOR_C_NOT_FOUND";
    case YUKICONNECTOR_C_ALREADY_HOOKED:
      return "YUKICONNECTOR_C_ALREADY_HOOKED";
    case YUKICONNECTOR_C_BUSY:
      return "YUKICONNECTOR_C_BUSY";
    case YUKICONNECTOR_C_OUT_OF_MEMORY:
      return "YUKICONNECTOR_C_OUT_OF_MEMORY";
    case YUKICONNECTOR_C_PERMISSION_DENIED:
      return "YUKICONNECTOR_C_PERMISSION_DENIED";
    case YUKICONNECTOR_C_UNSUPPORTED:
      return "YUKICONNECTOR_C_UNSUPPORTED";
    case YUKICONNECTOR_C_PATCH_REJECTED:
      return "YUKICONNECTOR_C_PATCH_REJECTED";
    case YUKICONNECTOR_C_INDETERMINATE:
      return "YUKICONNECTOR_C_INDETERMINATE";
    case YUKICONNECTOR_C_FORK_IN_PROGRESS:
      return "YUKICONNECTOR_C_FORK_IN_PROGRESS";
    case YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE:
      return "YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE";
    case YUKICONNECTOR_C_FEATURE_DISABLED:
      return "YUKICONNECTOR_C_FEATURE_DISABLED";
    case YUKICONNECTOR_C_BUFFER_TOO_SMALL:
      return "YUKICONNECTOR_C_BUFFER_TOO_SMALL";
    default:
      return "UNKNOWN";
  }
}

extern "C" void yukiconnector_c_error_info_init(yukiconnector_c_error_info* info) noexcept {
  if (info == nullptr) return;
  std::memset(info, 0, sizeof(*info));
  info->struct_size = sizeof(*info);
  info->status = YUKICONNECTOR_C_OK;
  info->source = YUKICONNECTOR_C_SOURCE_NONE;
}

extern "C" void yukiconnector_c_config_init(yukiconnector_c_config* cfg) noexcept {
  if (cfg == nullptr) return;
  std::memset(cfg, 0, sizeof(*cfg));
  cfg->struct_size = sizeof(*cfg);
  cfg->flags = YUKICONNECTOR_C_MANAGE_DEFAULT;
}

extern "C" int32_t yukiconnector_c_create(const yukiconnector_c_config* cfg,
                                          yukiconnector_c_runtime** out_rt,
                                          yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out_rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  *out_rt = nullptr;

  yukiconnector_c_config eff_cfg{};
  yukiconnector_c_config_init(&eff_cfg);
  if (cfg != nullptr) {
    if (cfg->struct_size != sizeof(yukiconnector_c_config)) {
      return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
    }
    eff_cfg = *cfg;
  }

  constexpr uint32_t kKnownFlags =
      YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER | YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER |
      YUKICONNECTOR_C_MANAGE_PLT_RULES | YUKICONNECTOR_C_MANAGE_ATFORK |
      YUKICONNECTOR_C_MANAGE_PATCH_BACKEND | YUKICONNECTOR_C_NO_OWNED_LINKER;
  if ((eff_cfg.flags & ~kKnownFlags) != 0U) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  if (eff_cfg.fork_dispatcher != nullptr &&
      (eff_cfg.fork_dispatcher->struct_size != sizeof(yukiconnector_c_fork_dispatcher) ||
       eff_cfg.fork_dispatcher->subscribe == nullptr ||
       eff_cfg.fork_dispatcher->unsubscribe_and_drain == nullptr)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
#if YUKICONNECTOR_HAS_LINKER
  if (eff_cfg.host_observer.notify != nullptr &&
      (eff_cfg.host_observer.size != sizeof(yukilinker_c_image_observer_services) ||
       eff_cfg.host_observer.version != YUKILINKER_C_IMAGE_OBSERVER_VERSION)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
#endif

  const bool want_patch_backend =
#if YUKICONNECTOR_HAS_IHOOK
      (eff_cfg.patch_backend != nullptr) ||
      ((eff_cfg.flags & YUKICONNECTOR_C_MANAGE_PATCH_BACKEND) != 0U);
#else
      false;
#endif
  const bool owns_linker =
#if YUKICONNECTOR_HAS_LINKER
      (eff_cfg.external_linker == nullptr) &&
      ((eff_cfg.flags & YUKICONNECTOR_C_NO_OWNED_LINKER) == 0U);
  const bool has_initial_linker = (eff_cfg.external_linker != nullptr) || owns_linker;
#else
      false;
#endif
  const bool want_linker_observer =
#if YUKICONNECTOR_HAS_LINKER
      has_initial_linker && ((eff_cfg.flags & YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER) != 0U);
#else
      false;
#endif
  const bool want_image_provider =
#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK
      has_initial_linker && ((eff_cfg.flags & YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER) != 0U);
#else
      false;
#endif
  const bool claims_global = owns_linker || want_patch_backend || want_linker_observer ||
                             want_image_provider ||
                             ((eff_cfg.flags & YUKICONNECTOR_C_MANAGE_ATFORK) != 0U);

  auto* rt =
      static_cast<yukiconnector_c_runtime*>(std::calloc(1U, sizeof(yukiconnector_c_runtime)));
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_OUT_OF_MEMORY);
  __atomic_store_n(&rt->owner_pid, current_pid(), __ATOMIC_RELEASE);
  rt->flags = eff_cfg.flags;
  rt->fork_timeout_ms =
      eff_cfg.fork_timeout_ms != 0U
          ? eff_cfg.fork_timeout_ms
          : ((eff_cfg.fork_dispatcher != nullptr && eff_cfg.fork_dispatcher->timeout_ms != 0U)
                 ? eff_cfg.fork_dispatcher->timeout_ms
                 : 5000U);

  if (claims_global) {
    const int32_t claim_rc = ensure_global_slot_claimed(rt, out_err);
    if (claim_rc != YUKICONNECTOR_C_OK) {
      std::free(rt);
      return claim_rc;
    }
  }

  auto fail_and_rollback = [&](int32_t status) noexcept -> int32_t {
    yukiconnector_c_error_info ignored{};
    (void)yukiconnector_c_destroy(rt, &ignored);
    return status;
  };

#if YUKICONNECTOR_HAS_IHOOK
  if (eff_cfg.patch_backend != nullptr) {
    rt->saved_backend.struct_size = sizeof(rt->saved_backend);
    const int32_t get_rc = yukiihook_c_get_backend(&rt->saved_backend);
    if (get_rc != YUKIIHOOK_C_SUCCESS) return fail_and_rollback(set_ihook_error(out_err, get_rc));
    const int32_t be_rc = yukiihook_c_set_backend(eff_cfg.patch_backend);
    if (be_rc != YUKIIHOOK_C_SUCCESS) return fail_and_rollback(set_ihook_error(out_err, be_rc));
    rt->backend_managed = 1;
  }
#endif

#if YUKICONNECTOR_HAS_PLT
  if ((eff_cfg.flags & YUKICONNECTOR_C_MANAGE_PLT_RULES) != 0U) {
#if YUKICONNECTOR_ENABLE_PLT_RULES
    yukiconnector_c_error_info drv_err{};
    yukiconnector_c_error_info_init(&drv_err);
    if (create_managed_rule_driver(&rt->rule_driver, &rt->rule_driver_ops, &drv_err) !=
        YUKICONNECTOR_C_OK) {
      if (out_err != nullptr) *out_err = drv_err;
      return fail_and_rollback(drv_err.status);
    }
#else
    return fail_and_rollback(set_connector_error(out_err, YUKICONNECTOR_C_FEATURE_DISABLED));
#endif
  }
#endif

#if YUKICONNECTOR_HAS_LINKER
  rt->default_host_observer = eff_cfg.host_observer;
  rt->host_observer = eff_cfg.host_observer;
  yukilinker_c_runtime* linker = eff_cfg.external_linker;
  bool created_linker = false;
  if (linker == nullptr && owns_linker) {
    const yukilinker_c_host_services default_svc = make_default_linker_services(rt);
    const yukilinker_c_host_services* svc =
        eff_cfg.linker_services != nullptr ? eff_cfg.linker_services : &default_svc;
    linker = yukilinker_c_runtime_create(svc);
    if (linker == nullptr) return fail_and_rollback(set_linker_error(out_err, YUKILINKER_C_BUSY));
    created_linker = true;
  }
  if (linker != nullptr) {
    const int32_t att_rc = attach_linker_internal(rt, linker, created_linker, out_err);
    if (att_rc != YUKICONNECTOR_C_OK) return fail_and_rollback(att_rc);
  }
#endif

  // Registered after YukiLinker creation so libc LIFO prepare runs Connector -> YukiLinker and FIFO
  // parent/child runs YukiLinker -> Connector.
  if ((eff_cfg.flags & YUKICONNECTOR_C_MANAGE_ATFORK) != 0U) {
    const int32_t af_rc = enable_atfork_internal(rt, eff_cfg.fork_dispatcher, out_err);
    if (af_rc != YUKICONNECTOR_C_OK) return fail_and_rollback(af_rc);
  }

  *out_rt = rt;
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_destroy(yukiconnector_c_runtime* rt,
                                           yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);

  if ((__atomic_load_n(&rt->manual_fork_active, __ATOMIC_ACQUIRE) != 0 &&
       __atomic_load_n(&rt->manual_fork_pid, __ATOMIC_ACQUIRE) == current_pid()) ||
      is_current_thread_in_native_fork(rt)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }

#if YUKICONNECTOR_HAS_LINKER
  yukilinker_c_runtime* pre_linker =
      rt->owns_linker != 0 ? __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE)
                           : nullptr;
  if (pre_linker != nullptr) {
    if (rt->provider_core.table.in_observer_on_current_thread()) {
      return set_linker_error(out_err, YUKILINKER_C_BUSY);
    }
    yukilinker_c_runtime_stats lstats{};
    lstats.size = sizeof(lstats);
    if (yukilinker_c_query_stats(pre_linker, &lstats) == YUKILINKER_C_OK &&
        (lstats.handles != 0ULL || lstats.uncertain_handles != 0ULL ||
         lstats.pending_operations != 0ULL)) {
      return set_linker_error(out_err, YUKILINKER_C_BUSY);
    }
  }
#endif

  {
    ScopedSpinLock atfork_guard(rt->atfork_lifecycle_lock);
    const int32_t fork_rc = teardown_atfork(rt, out_err);
    if (fork_rc != YUKICONNECTOR_C_OK) return fork_rc;
  }

#if YUKICONNECTOR_HAS_PLT
  if (rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr) {
    yukiconnector_c_error_info drv_err{};
    yukiconnector_c_error_info_init(&drv_err);
    const int32_t drv_rc = rt->rule_driver_ops->destroy(rt->rule_driver, &drv_err);
    if (drv_rc != YUKICONNECTOR_C_OK && drv_rc != YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE) {
      if (out_err != nullptr) *out_err = drv_err;
      return drv_rc;
    }
    rt->rule_driver = nullptr;
    rt->rule_driver_ops = nullptr;
  }
#endif

#if YUKICONNECTOR_HAS_LINKER
  const int32_t det_rc = detach_linker_internal(rt, /*destroy_owned=*/true, out_err);
  if (det_rc != YUKICONNECTOR_C_OK) return det_rc;
#elif YUKICONNECTOR_HAS_IHOOK
  if (__atomic_load_n(&rt->provider_registered, __ATOMIC_ACQUIRE) != 0) {
    const int32_t prov_rc = yukiihook_c_set_image_provider(nullptr);
    if (prov_rc != YUKIIHOOK_C_SUCCESS && prov_rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
      return set_ihook_error(out_err, prov_rc);
    }
    __atomic_store_n(&rt->provider_registered, 0, __ATOMIC_RELEASE);
  }
#endif

#if YUKICONNECTOR_HAS_IHOOK
#if YUKICONNECTOR_HAS_LINKER
  if (rt->mux_observer_armed != 0U) {
    if (active_connector_symbol_hooks() == 0U) {
      yukiihook_c_linker_monitor_shutdown();
    }
    rt->mux_observer_armed = 0U;
  }
#endif
  if (rt->backend_managed != 0) {
    const int32_t be_rc = yukiihook_c_set_backend(&rt->saved_backend);
    if (be_rc != YUKIIHOOK_C_SUCCESS && be_rc != YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE) {
      return set_ihook_error(out_err, be_rc);
    }
    rt->backend_managed = 0;
  }
#endif

  if (rt->claims_global_slot != 0) {
    ScopedSpinLock guard(g_singleton_lock);
    if (g_active_connector == rt) {
      __atomic_store_n(&g_active_connector, static_cast<yukiconnector_c_runtime*>(nullptr),
                       __ATOMIC_RELEASE);
      g_active_connector_pid = 0U;
    }
    rt->claims_global_slot = 0;
  }

  std::free(rt);
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_prepare_fork(yukiconnector_c_runtime* rt,
                                                yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  if (__atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) != 0) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  if (__atomic_load_n(&rt->owner_pid, __ATOMIC_ACQUIRE) != current_pid()) {
    const int32_t ready_rc = yukiconnector_c_fork_ready(rt, out_err);
    if (ready_rc != YUKICONNECTOR_C_OK) return ready_rc;
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE, EBUSY);
  }

  int expected = 0;
  if (!__atomic_compare_exchange_n(&rt->manual_fork_active, &expected, 1, false, __ATOMIC_ACQ_REL,
                                   __ATOMIC_ACQUIRE)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }
  __atomic_store_n(&rt->manual_fork_pid, current_pid(), __ATOMIC_RELEASE);

#if YUKICONNECTOR_HAS_PLT
  unwind_bridge_prepare_fork();
  stealth_session_prepare_fork();
#endif

#if YUKICONNECTOR_HAS_IHOOK
  const int32_t ih_rc = yukiihook_c_prepare_fork();
  if (ih_rc != YUKIIHOOK_C_SUCCESS) {
#if YUKICONNECTOR_HAS_PLT
    stealth_session_after_fork_parent();
    unwind_bridge_after_fork_parent();
#endif
    __atomic_store_n(&rt->manual_fork_pid, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&rt->manual_fork_active, 0, __ATOMIC_RELEASE);
    return set_ihook_error(out_err, ih_rc);
  }
#endif

#if YUKICONNECTOR_HAS_PLT
  const yukiplt_c_error plt_err = yukiplt_c_prepare_fork();
  if (plt_err.code != YUKIPLT_C_SUCCESS) {
#if YUKICONNECTOR_HAS_IHOOK
    (void)yukiihook_c_after_fork_parent();
#endif
    stealth_session_after_fork_parent();
    unwind_bridge_after_fork_parent();
    __atomic_store_n(&rt->manual_fork_pid, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&rt->manual_fork_active, 0, __ATOMIC_RELEASE);
    return set_plt_error(out_err, plt_err);
  }
#endif

#if YUKICONNECTOR_HAS_LINKER
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker != nullptr) yukilinker_c_prepare_fork(linker);
#endif

  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_after_fork_parent(yukiconnector_c_runtime* rt,
                                                     yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  if (__atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) != 0 ||
      __atomic_load_n(&rt->manual_fork_active, __ATOMIC_ACQUIRE) == 0 ||
      __atomic_load_n(&rt->manual_fork_pid, __ATOMIC_ACQUIRE) != current_pid()) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }

#if YUKICONNECTOR_HAS_LINKER
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker != nullptr) yukilinker_c_after_fork(linker, 0);
#endif

  int32_t first_err = set_ok(out_err);
#if YUKICONNECTOR_HAS_PLT
  const yukiplt_c_error plt_err = yukiplt_c_after_fork_parent();
  if (plt_err.code != YUKIPLT_C_SUCCESS && first_err == YUKICONNECTOR_C_OK) {
    first_err = set_plt_error(out_err, plt_err);
  }
#endif
#if YUKICONNECTOR_HAS_IHOOK
  const int32_t ih_rc = yukiihook_c_after_fork_parent();
  if (ih_rc != YUKIIHOOK_C_SUCCESS && first_err == YUKICONNECTOR_C_OK) {
    first_err = set_ihook_error(out_err, ih_rc);
  }
#endif
#if YUKICONNECTOR_HAS_PLT
  stealth_session_after_fork_parent();
  unwind_bridge_after_fork_parent();
#endif

  __atomic_store_n(&rt->manual_fork_pid, 0U, __ATOMIC_RELEASE);
  __atomic_store_n(&rt->manual_fork_active, 0, __ATOMIC_RELEASE);
  return first_err;
}

extern "C" int32_t yukiconnector_c_after_fork_child(yukiconnector_c_runtime* rt,
                                                    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  if (__atomic_load_n(&rt->atfork_managed, __ATOMIC_ACQUIRE) != 0 ||
      __atomic_load_n(&rt->manual_fork_active, __ATOMIC_ACQUIRE) == 0) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }

  reset_connector_locks_in_child(rt);

#if YUKICONNECTOR_HAS_LINKER
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker != nullptr) yukilinker_c_after_fork(linker, 1);
#endif

  int32_t first_err = set_ok(out_err);
#if YUKICONNECTOR_HAS_PLT
  const yukiplt_c_error plt_err = yukiplt_c_after_fork_child();
  if (plt_err.code != YUKIPLT_C_SUCCESS && first_err == YUKICONNECTOR_C_OK) {
    first_err = set_plt_error(out_err, plt_err);
  }
#endif
#if YUKICONNECTOR_HAS_IHOOK
  const int32_t ih_rc = yukiihook_c_after_fork_child();
  if (ih_rc != YUKIIHOOK_C_SUCCESS && first_err == YUKICONNECTOR_C_OK) {
    first_err = set_ihook_error(out_err, ih_rc);
  }
#endif
#if YUKICONNECTOR_HAS_LINKER
  rebind_linker_observer_after_fork_child(rt);
#endif

  __atomic_store_n(&rt->manual_fork_pid, 0U, __ATOMIC_RELEASE);
  __atomic_store_n(&rt->manual_fork_active, 0, __ATOMIC_RELEASE);
#if YUKICONNECTOR_HAS_PLT
  if (first_err == YUKICONNECTOR_C_OK &&
      yukiconnector_c_fork_ready(rt, nullptr) == YUKICONNECTOR_C_OK) {
    stealth_session_adopt_managed_fork_child();
  }
#endif
  return first_err;
}

extern "C" int32_t yukiconnector_c_enable_atfork(
    yukiconnector_c_runtime* rt, const yukiconnector_c_fork_dispatcher* fork_dispatcher,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  if (is_current_thread_in_native_fork(rt)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }
  ScopedSpinLock lifecycle_guard(rt->atfork_lifecycle_lock);
  return enable_atfork_internal(rt, fork_dispatcher, out_err);
}

extern "C" int32_t yukiconnector_c_disable_atfork(yukiconnector_c_runtime* rt,
                                                  yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  if (is_current_thread_in_native_fork(rt)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }
  ScopedSpinLock lifecycle_guard(rt->atfork_lifecycle_lock);
  return teardown_atfork(rt, out_err);
}

extern "C" int32_t yukiconnector_c_fork_ready(const yukiconnector_c_runtime* rt,
                                              yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);

#if YUKICONNECTOR_HAS_IHOOK
  if (rt->ihook_atfork_enabled != 0 ||
      __atomic_load_n(&rt->manual_fork_active, __ATOMIC_ACQUIRE) != 0) {
    yukiihook_c_fork_status ih_st{};
    ih_st.struct_size = sizeof(ih_st);
    const int32_t ih_rc = yukiihook_c_get_fork_status(&ih_st);
    if (ih_rc != YUKIIHOOK_C_SUCCESS) return set_ihook_error(out_err, ih_rc);
    if (ih_st.phase == YUKIIHOOK_C_FORK_REJECTED) {
      return set_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE,
                       YUKICONNECTOR_C_SOURCE_IHOOK, YUKIIHOOK_C_FORK_CHILD_UNAVAILABLE, EBUSY,
                       ih_st.reason);
    }
    if (ih_st.phase == YUKIIHOOK_C_FORK_DRAINING && ih_st.reason != YUKIIHOOK_C_FORK_REASON_NONE) {
      return set_error(out_err, YUKICONNECTOR_C_BUSY, YUKICONNECTOR_C_SOURCE_IHOOK,
                       YUKIIHOOK_C_FORK_IN_PROGRESS, EBUSY, ih_st.reason);
    }
  }
#endif

#if YUKICONNECTOR_HAS_PLT
  if (rt->plt_atfork_enabled != 0 ||
      __atomic_load_n(&rt->manual_fork_active, __ATOMIC_ACQUIRE) != 0) {
    yukiplt_c_fork_status plt_st{};
    plt_st.struct_size = sizeof(plt_st);
    const yukiplt_c_error plt_err = yukiplt_c_get_fork_status(&plt_st);
    if (plt_err.code != YUKIPLT_C_SUCCESS) return set_plt_error(out_err, plt_err);
    if (plt_st.phase == YUKIPLT_C_FORK_REJECTED) {
      return set_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE, YUKICONNECTOR_C_SOURCE_PLT,
                       static_cast<int32_t>(YUKIPLT_C_FORK_CHILD_UNAVAILABLE), EBUSY,
                       plt_st.reason);
    }
    if (plt_st.phase == YUKIPLT_C_FORK_DRAINING && plt_st.reason != YUKIPLT_C_FORK_REASON_NONE) {
      return set_error(out_err, YUKICONNECTOR_C_BUSY, YUKICONNECTOR_C_SOURCE_PLT,
                       static_cast<int32_t>(YUKIPLT_C_FORK_IN_PROGRESS), EBUSY, plt_st.reason);
    }
  }
#endif

#if YUKICONNECTOR_HAS_LINKER
  if ((rt->flags & YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER) != 0U &&
      __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE) != nullptr &&
      __atomic_load_n(&rt->observer_registered, __ATOMIC_ACQUIRE) == 0) {
    return set_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE, YUKICONNECTOR_C_SOURCE_LINKER,
                     static_cast<int32_t>(YUKILINKER_C_BUSY), EBUSY, 0U);
  }
#endif

  if (__atomic_load_n(&rt->owner_pid, __ATOMIC_ACQUIRE) != current_pid()) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE, EBUSY);
  }

  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_trim_idle_storage(yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
#if YUKICONNECTOR_HAS_PLT
  yukiconnector_c_unwind_bridge_trim_idle_storage();
  const yukiplt_c_error plt_err = yukiplt_c_trim_idle_storage();
  if (plt_err.code != YUKIPLT_C_SUCCESS) return set_plt_error(out_err, plt_err);
#endif
#if YUKICONNECTOR_HAS_IHOOK
  const int32_t ih_rc = yukiihook_c_trim_idle_storage();
  if (ih_rc != YUKIIHOOK_C_SUCCESS) return set_ihook_error(out_err, ih_rc);
#endif
  return set_ok(out_err);
}

#if YUKICONNECTOR_HAS_LINKER
extern "C" int32_t yukiconnector_c_attach_linker(
    yukiconnector_c_runtime* rt, yukilinker_c_runtime* linker,
    const yukilinker_c_image_observer_services* host_observer,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr || linker == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  if (host_observer != nullptr && host_observer->notify != nullptr &&
      (host_observer->size != sizeof(yukilinker_c_image_observer_services) ||
       host_observer->version != YUKILINKER_C_IMAGE_OBSERVER_VERSION)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  if (rt->provider_core.table.in_observer_on_current_thread()) {
    return set_linker_error(out_err, YUKILINKER_C_BUSY);
  }
  ScopedSpinLock lifecycle_guard(rt->linker_lifecycle_lock);
  if (__atomic_load_n(&rt->owner_pid, __ATOMIC_ACQUIRE) != current_pid()) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE, EBUSY);
  }
  if (is_fork_in_flight_on_rt(rt)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }
  if (__atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE) != nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_ALREADY_ACTIVE);
  }
  const int32_t claim_rc = ensure_global_slot_claimed(rt, out_err);
  if (claim_rc != YUKICONNECTOR_C_OK) return claim_rc;

  rt->host_observer = host_observer != nullptr ? *host_observer : rt->default_host_observer;
  return attach_linker_internal(rt, linker, /*owned=*/false, out_err);
}

extern "C" int32_t yukiconnector_c_detach_linker(yukiconnector_c_runtime* rt,
                                                 yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  if (rt->provider_core.table.in_observer_on_current_thread()) {
    return set_linker_error(out_err, YUKILINKER_C_BUSY);
  }
  ScopedSpinLock lifecycle_guard(rt->linker_lifecycle_lock);
  if (rt->owns_linker != 0) return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  if (__atomic_load_n(&rt->owner_pid, __ATOMIC_ACQUIRE) != current_pid()) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE, EBUSY);
  }
  if (is_fork_in_flight_on_rt(rt)) {
    return set_connector_error(out_err, YUKICONNECTOR_C_FORK_IN_PROGRESS);
  }
  if (__atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE) == nullptr) {
    return set_ok(out_err);
  }
  return detach_linker_internal(rt, /*destroy_owned=*/false, out_err);
}
extern "C" yukilinker_c_runtime* yukiconnector_c_borrow_linker(
    const yukiconnector_c_runtime* rt) noexcept {
  return rt != nullptr ? __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE) : nullptr;
}

extern "C" int yukiconnector_c_is_owning_linker(const yukiconnector_c_runtime* rt) noexcept {
  return (rt != nullptr && rt->owns_linker != 0) ? 1 : 0;
}

extern "C" int32_t yukiconnector_c_open_private_path(yukiconnector_c_runtime* rt, const char* path,
                                                     uint32_t dlopen_flags, uint32_t file_backed,
                                                     yukilinker_c_handle* out_handle,
                                                     yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr || path == nullptr || out_handle == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  *out_handle = {};
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_ACTIVE);

  yukilinker_c_open_options opts{};
  opts.size = sizeof(opts);
  opts.backend = YUKILINKER_C_BACKEND_PRIVATE;
  opts.flags = dlopen_flags != 0U ? dlopen_flags : static_cast<uint32_t>(RTLD_NOW);
  opts.file_backed = file_backed != 0U ? 1U : 0U;
  opts.origin = path;
  yukilinker_c_error yl_err{};
  const yukilinker_c_handle h = yukilinker_c_open_path(linker, path, &opts, &yl_err);
  if (h.generation == 0ULL) {
    return set_linker_error(out_err, yl_err.detail.code, yl_err.detail.system_errno,
                            yl_err.detail.stage);
  }
  *out_handle = h;
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_open_private_fd(yukiconnector_c_runtime* rt, int fd,
                                                   const char* origin, uint32_t dlopen_flags,
                                                   uint32_t file_backed,
                                                   yukilinker_c_handle* out_handle,
                                                   yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr || out_handle == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  *out_handle = {};
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_ACTIVE);

  yukilinker_c_open_options opts{};
  opts.size = sizeof(opts);
  opts.backend = YUKILINKER_C_BACKEND_PRIVATE;
  opts.flags = dlopen_flags != 0U ? dlopen_flags : static_cast<uint32_t>(RTLD_NOW);
  opts.file_backed = file_backed != 0U ? 1U : 0U;
  opts.origin = origin;
  yukilinker_c_error yl_err{};
  const yukilinker_c_handle h = yukilinker_c_open_fd(linker, fd, &opts, &yl_err);
  if (h.generation == 0ULL) {
    return set_linker_error(out_err, yl_err.detail.code, yl_err.detail.system_errno,
                            yl_err.detail.stage);
  }
  *out_handle = h;
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_close_module(yukiconnector_c_runtime* rt,
                                                yukilinker_c_handle handle, uint32_t* out_unmapped,
                                                yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out_unmapped != nullptr) *out_unmapped = 0U;
  if (rt == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_ACTIVE);

  const yukilinker_c_close_result res = yukilinker_c_close(linker, handle);
  if (out_unmapped != nullptr) *out_unmapped = res.info.private_mapping_unmapped;
  if (res.error.detail.code != YUKILINKER_C_OK) {
    return set_linker_error(out_err, res.error.detail.code, res.error.detail.system_errno,
                            res.error.detail.stage);
  }
  if (res.handle_valid != 0U && res.info.private_mapping_unmapped == 0U &&
      (res.info.retention_reasons & YUKILINKER_C_RETENTION_PRIVATE_HOLD) != 0U) {
    return set_linker_error(out_err, YUKILINKER_C_BUSY, 0, YUKILINKER_C_RETIREMENT);
  }
  return set_ok(out_err);
}

extern "C" int32_t yukiconnector_c_resolve_symbol(yukiconnector_c_runtime* rt, const char* lib_name,
                                                  const char* sym_name, const char* sym_version,
                                                  void** out_addr, size_t* out_size,
                                                  yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (out_addr != nullptr) *out_addr = nullptr;
  if (out_size != nullptr) *out_size = 0U;
  if (rt == nullptr || sym_name == nullptr || sym_name[0] == '\0' || out_addr == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }

#if YUKICONNECTOR_HAS_IHOOK
  if (__atomic_load_n(&rt->provider_registered, __ATOMIC_ACQUIRE) != 0) {
    yukiihook_c_symbol_info info{};
    info.struct_size = sizeof(info);
    if (yukiihook_c_resolve_symbol(lib_name, sym_name, sym_version, YUKIIHOOK_C_RESOLVE_DEFAULT,
                                   &info) == YUKIIHOOK_C_SUCCESS &&
        info.address != nullptr) {
      *out_addr = info.address;
      if (out_size != nullptr) *out_size = info.symbol_size;
      return set_ok(out_err);
    }
  }
#endif

  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker != nullptr && (sym_version == nullptr || sym_version[0] == '\0')) {
    TrackedImageEntry inline_tr[32]{};
    TrackedImageEntry* heap_tr = nullptr;
    const size_t tr_count = rt->provider_core.table.snapshot(inline_tr, 32U, &heap_tr);
    const TrackedImageEntry* tr_list = heap_tr != nullptr ? heap_tr : inline_tr;
    for (size_t i = 0U; i < tr_count; ++i) {
      yukilinker_c_image_record rec{};
      if (yukilinker_c_image_query(linker, tr_list[i].id, &rec) != YUKILINKER_C_OK ||
          !linker_phase_is_mapped(rec.phase) || !match_library_name(rec.origin, lib_name)) {
        continue;
      }
      void* found_addr = nullptr;
      size_t found_sz = 0U;
      if (lookup_private_image_symbol(linker, rec.id, sym_name, &found_addr, &found_sz,
                                      !rt->provider_core.table.in_observer_on_current_thread())) {
        std::free(heap_tr);
        *out_addr = found_addr;
        if (out_size != nullptr) *out_size = found_sz;
        return set_ok(out_err);
      }
    }
    std::free(heap_tr);
  }

  void* sys_handle = RTLD_DEFAULT;
  bool close_sys = false;
  if (lib_name != nullptr && lib_name[0] != '\0') {
    sys_handle = dlopen(lib_name, RTLD_NOW | RTLD_NOLOAD);
    if (sys_handle == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_FOUND);
    close_sys = true;
  }
  (void)dlerror();
  void* sys_sym = (sym_version != nullptr && sym_version[0] != '\0')
                      ? dlvsym(sys_handle, sym_name, sym_version)
                      : dlsym(sys_handle, sym_name);
  const bool sys_ok = (dlerror() == nullptr && sys_sym != nullptr);
  if (close_sys) (void)dlclose(sys_handle);
  if (!sys_ok) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_FOUND);

  *out_addr = sys_sym;
  return set_ok(out_err);
}
#endif  // YUKICONNECTOR_HAS_LINKER

#if YUKICONNECTOR_HAS_PLT
extern "C" yukiconnector_c_rule_driver* yukiconnector_c_borrow_rule_driver(
    yukiconnector_c_runtime* rt) noexcept {
  return rt != nullptr ? rt->rule_driver : nullptr;
}

extern "C" yukiplt_c_rules* yukiconnector_c_borrow_plt_rules(yukiconnector_c_runtime* rt) noexcept {
  return (rt != nullptr && rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr)
             ? rt->rule_driver_ops->borrow_rules(rt->rule_driver)
             : nullptr;
}

extern "C" const yukiplt_c_rules* yukiconnector_c_borrow_plt_rules_const(
    const yukiconnector_c_runtime* rt) noexcept {
  return (rt != nullptr && rt->rule_driver != nullptr && rt->rule_driver_ops != nullptr)
             ? rt->rule_driver_ops->borrow_rules_const(rt->rule_driver)
             : nullptr;
}
#endif

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_PLT
extern "C" int32_t yukiconnector_c_plt_image_from_handle(
    yukiconnector_c_runtime* rt, yukilinker_c_handle handle, yukiplt_c_image* out_image,
    yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr || out_image == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  std::memset(out_image, 0, sizeof(*out_image));
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_ACTIVE);

  yukilinker_c_image_record rec{};
  const uint32_t h_rc = yukilinker_c_handle_image(linker, handle, &rec);
  if (h_rc != YUKILINKER_C_OK) return set_linker_error(out_err, h_rc);
  return resolve_plt_image_from_record(rt, linker, rec, out_image, out_err);
}

extern "C" int32_t yukiconnector_c_plt_image_from_id(yukiconnector_c_runtime* rt,
                                                     yukilinker_c_image_id image_id,
                                                     yukiplt_c_image* out_image,
                                                     yukiconnector_c_error_info* out_err) noexcept {
  using namespace yukiconnector::internal;
  if (rt == nullptr || out_image == nullptr) {
    return set_connector_error(out_err, YUKICONNECTOR_C_NULL_POINTER);
  }
  std::memset(out_image, 0, sizeof(*out_image));
  if (image_id.generation == 0ULL) {
    return set_connector_error(out_err, YUKICONNECTOR_C_INVALID_ARGUMENT);
  }
  yukilinker_c_runtime* linker = __atomic_load_n(&rt->provider_core.runtime, __ATOMIC_ACQUIRE);
  if (linker == nullptr) return set_connector_error(out_err, YUKICONNECTOR_C_NOT_ACTIVE);

  yukilinker_c_image_record rec{};
  const uint32_t q_rc = yukilinker_c_image_query(linker, image_id, &rec);
  if (q_rc != YUKILINKER_C_OK) return set_linker_error(out_err, q_rc);
  return resolve_plt_image_from_record(rt, linker, rec, out_image, out_err);
}
#endif
