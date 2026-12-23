// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include "internal.hpp"

#if YUKICONNECTOR_HAS_PLT

#include <dirent.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <ctime>
#include <new>
#include <yukiplt.hpp>

namespace {

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "stealth admission word must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "stealth epoch word must be lock-free");
static_assert(std::atomic<size_t>::is_always_lock_free,
              "stealth recovery counter must be lock-free");
static_assert(std::atomic<bool>::is_always_lock_free, "stealth seal flag must be lock-free");
static_assert(sizeof(pid_t) == sizeof(uint32_t), "pid_t must fit in 32 bits");

constexpr uint64_t kThreadMask = (uint64_t{1} << 31) - 1U;
constexpr uint64_t kExternalMask = kThreadMask << 31;
constexpr uint64_t kDraining = uint64_t{1} << 62;
constexpr uint64_t kDispatchFailed = uint64_t{1} << 63;
constexpr uint64_t kCacheExhausted = UINT64_MAX - 1U;

std::atomic<uint64_t> g_admission{0U};
std::atomic<uint32_t> g_operation_epoch{0U};
std::atomic<uint32_t> g_operation_waiters{0U};
std::atomic<pid_t> g_owner_pid{0};
std::atomic<size_t> g_pending_recoveries{0U};
std::atomic<bool> g_sealed{false};
yukiconnector::internal::PidRecursiveLock g_recovery_lock{};
yukiconnector::internal::PidRecursiveLock g_cache_lock{};
yukiconnector::internal::PidSpinLock g_fork_disp_lock{};

alignas(yukiplt::MapsCache) unsigned char g_cache_storage[sizeof(yukiplt::MapsCache)]{};
std::atomic<bool> g_cache_initialized{false};

[[nodiscard]] yukiplt::MapsCache& maps_cache_locked() noexcept {
  auto* slot = reinterpret_cast<yukiplt::MapsCache*>(g_cache_storage);
  if (!g_cache_initialized.load(std::memory_order_acquire)) {
    ::new (static_cast<void*>(slot)) yukiplt::MapsCache();
    g_cache_initialized.store(true, std::memory_order_release);
  }
  return *std::launder(slot);
}

std::atomic<uint64_t> g_cache_window{0U};
yukiconnector_c_fork_callbacks g_fork_callbacks{};
uint64_t g_subscription = 0U;
uint64_t g_next_subscription = 1U;
uint32_t g_stealth_fork_in_flight = 0U;
uint64_t g_stealth_fork_owner_tid = 0U;
std::atomic<pid_t> g_stealth_fork_child_pid{0};
std::atomic<pid_t (*)(void)> g_underlying_fork{nullptr};

[[nodiscard]] pid_t current_tid_pid() noexcept {
#if defined(__ANDROID__)
  return gettid();
#else
  return static_cast<pid_t>(syscall(SYS_gettid));
#endif
}

[[nodiscard]] uint64_t current_tid_u64() noexcept {
  return static_cast<uint64_t>(static_cast<uint32_t>(current_tid_pid()));
}

[[nodiscard]] uint64_t external_thread(uint64_t state) noexcept {
  return (state & kExternalMask) >> 31;
}

[[nodiscard]] bool own_process() noexcept {
  const pid_t current = getpid();
  pid_t empty = 0;
  (void)g_owner_pid.compare_exchange_strong(empty, current, std::memory_order_acq_rel);
  return g_owner_pid.load(std::memory_order_acquire) == current;
}

void wake_operation_waiters() noexcept {
  const int saved = errno;
  (void)g_operation_epoch.fetch_add(1U, std::memory_order_acq_rel);
  (void)syscall(SYS_futex, &g_operation_epoch, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
  errno = saved;
}

void release_operation() noexcept {
  const uint64_t thread = current_tid_u64();
  uint64_t state = g_admission.load(std::memory_order_acquire);
  for (;;) {
    if ((state & kThreadMask) != thread) return;
    if (g_admission.compare_exchange_weak(state, state & ~kThreadMask, std::memory_order_seq_cst,
                                          std::memory_order_acquire)) {
      if ((state & kDraining) != 0U || g_operation_waiters.load(std::memory_order_seq_cst) != 0U) {
        wake_operation_waiters();
      }
      return;
    }
  }
}

uint64_t close_cache_window() noexcept {
  uint64_t state = g_cache_window.load(std::memory_order_acquire);
  for (;;) {
    const uint64_t next =
        state >= kCacheExhausted - 2U ? kCacheExhausted : (state & ~uint64_t{1}) + 2U;
    if (g_cache_window.compare_exchange_weak(state, next, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
      return next;
    }
  }
}

[[nodiscard]] int monotonic_ns(uint64_t& value) noexcept {
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return errno;
  value = static_cast<uint64_t>(now.tv_sec) * 1000000000ULL + static_cast<uint64_t>(now.tv_nsec);
  return 0;
}

[[nodiscard]] int drain_operation(uint32_t timeout_ms) noexcept {
  uint64_t now = 0U;
  int error = monotonic_ns(now);
  if (error != 0) return error;
  const uint64_t deadline = now + (uint64_t{timeout_ms} * 1000000ULL);
  for (;;) {
    const uint32_t epoch = g_operation_epoch.load(std::memory_order_acquire);
    if ((g_admission.load(std::memory_order_acquire) & kThreadMask) == 0U) return 0;
    error = monotonic_ns(now);
    if (error != 0) return error;
    if (now >= deadline) return ETIMEDOUT;
    const uint64_t remaining = deadline - now;
    const timespec timeout{static_cast<time_t>(remaining / 1000000000ULL),
                           static_cast<long>(remaining % 1000000000ULL)};
    if (syscall(SYS_futex, &g_operation_epoch, FUTEX_WAIT_PRIVATE, epoch, &timeout, nullptr, 0) ==
            -1 &&
        errno != EINTR && errno != EAGAIN && errno != ETIMEDOUT) {
      return errno;
    }
  }
}

int subscribe_fork_callbacks(void*, const yukiconnector_c_fork_callbacks* callbacks,
                             uint64_t* token) noexcept {
  if (callbacks == nullptr || token == nullptr) return EINVAL;
  yukiconnector::internal::ScopedSpinLock guard(g_fork_disp_lock);
  if (g_subscription != 0U || g_next_subscription == 0U) return EBUSY;
  g_fork_callbacks = *callbacks;
  g_subscription = g_next_subscription++;
  *token = g_subscription;
  return 0;
}

int unsubscribe_fork_callbacks(void*, uint64_t token) noexcept {
  if (token == 0U) return EINVAL;
  const uint64_t self_tid = current_tid_u64();
  for (;;) {
    g_fork_disp_lock.lock();
    if (token != g_subscription) {
      g_fork_disp_lock.unlock();
      return EINVAL;
    }
    if (g_stealth_fork_in_flight == 0U) {
      g_fork_callbacks = {};
      g_subscription = 0U;
      g_fork_disp_lock.unlock();
      return 0;
    }
    if (g_stealth_fork_owner_tid == self_tid) {
      g_fork_disp_lock.unlock();
      return EBUSY;
    }
    g_fork_disp_lock.unlock();
    (void)sched_yield();
  }
}

[[nodiscard]] bool single_threaded() noexcept {
  const int saved = errno;
  DIR* directory = opendir("/proc/self/task");
  if (directory == nullptr) {
    errno = saved;
    return false;
  }
  size_t count = 0U;
  errno = 0;
  while (const dirent* entry = readdir(directory)) {
    if (entry->d_name[0] >= '0' && entry->d_name[0] <= '9') {
      if (++count > 1U) break;
    }
  }
  const int error = errno;
  const int closed = closedir(directory);
  errno = saved;
  return error == 0 && closed == 0 && count == 1U;
}

struct ScopedOperation {
  explicit ScopedOperation(uint32_t access) noexcept
      : acquired(yukiconnector_c_stealth_operation_enter(access) != 0) {}
  ~ScopedOperation() {
    if (acquired) yukiconnector_c_stealth_operation_leave();
  }
  ScopedOperation(const ScopedOperation&) = delete;
  ScopedOperation& operator=(const ScopedOperation&) = delete;
  bool acquired = false;
};

}  // namespace

extern "C" int yukiconnector_c_stealth_operation_enter(uint32_t access) noexcept {
  if (access > YUKICONNECTOR_C_STEALTH_FORK || !own_process()) return 0;
  const uint64_t thread = current_tid_u64();
  for (;;) {
    uint64_t state = g_admission.load(std::memory_order_acquire);
    if ((state & kThreadMask) == thread || (state & kDraining) != 0U ||
        ((state & kDispatchFailed) != 0U && access != YUKICONNECTOR_C_STEALTH_FORK) ||
        (external_thread(state) != 0U && external_thread(state) != thread) ||
        (g_sealed.load(std::memory_order_acquire) && access != YUKICONNECTOR_C_STEALTH_RETIRE) ||
        ((access == YUKICONNECTOR_C_STEALTH_INSTALL || access == YUKICONNECTOR_C_STEALTH_FORK) &&
         g_pending_recoveries.load(std::memory_order_acquire) != 0U)) {
      return 0;
    }
    if ((state & kThreadMask) != 0U) {
      const int saved = errno;
      const uint32_t epoch = g_operation_epoch.load(std::memory_order_acquire);
      (void)g_operation_waiters.fetch_add(1U, std::memory_order_seq_cst);
      const uint64_t recheck = g_admission.load(std::memory_order_seq_cst);
      const bool should_wait =
          (recheck & kThreadMask) != 0U && (recheck & kThreadMask) != thread &&
          (recheck & kDraining) == 0U &&
          ((recheck & kDispatchFailed) == 0U || access == YUKICONNECTOR_C_STEALTH_FORK) &&
          (external_thread(recheck) == 0U || external_thread(recheck) == thread) &&
          (!g_sealed.load(std::memory_order_seq_cst) || access == YUKICONNECTOR_C_STEALTH_RETIRE) &&
          ((access != YUKICONNECTOR_C_STEALTH_INSTALL && access != YUKICONNECTOR_C_STEALTH_FORK) ||
           g_pending_recoveries.load(std::memory_order_seq_cst) == 0U) &&
          g_operation_epoch.load(std::memory_order_seq_cst) == epoch;
      if (should_wait) {
        (void)syscall(SYS_futex, &g_operation_epoch, FUTEX_WAIT_PRIVATE, epoch, nullptr, nullptr,
                      0);
      }
      (void)g_operation_waiters.fetch_sub(1U, std::memory_order_acq_rel);
      errno = saved;
      continue;
    }
    if (g_admission.compare_exchange_weak(state, state | thread, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
      break;
    }
  }
  if ((g_sealed.load(std::memory_order_acquire) && access != YUKICONNECTOR_C_STEALTH_RETIRE) ||
      ((access == YUKICONNECTOR_C_STEALTH_INSTALL || access == YUKICONNECTOR_C_STEALTH_FORK) &&
       g_pending_recoveries.load(std::memory_order_acquire) != 0U)) {
    release_operation();
    return 0;
  }
  return 1;
}

extern "C" void yukiconnector_c_stealth_operation_leave(void) noexcept { release_operation(); }

extern "C" void yukiconnector_c_stealth_operation_seal(void) noexcept {
  g_sealed.store(true, std::memory_order_seq_cst);
  if (g_operation_waiters.load(std::memory_order_seq_cst) != 0U) {
    wake_operation_waiters();
  }
}

extern "C" int yukiconnector_c_stealth_external_enter(uint32_t timeout_ms, int* out_owner,
                                                      int* out_error) noexcept {
  if (out_owner != nullptr) *out_owner = 0;
  if (out_error != nullptr) *out_error = 0;
  if (out_owner == nullptr) {
    if (out_error != nullptr) *out_error = EINVAL;
    return 0;
  }

  const int saved = errno;
  int error = 0;
  bool owner = false;
  if (!own_process()) {
    error = ECHILD;
  } else {
    const uint64_t thread = current_tid_u64();
    uint64_t state = g_admission.load(std::memory_order_acquire);
    for (;;) {
      if ((state & kDispatchFailed) != 0U || g_sealed.load(std::memory_order_acquire)) {
        error = ECANCELED;
        break;
      }
      if ((state & kThreadMask) == thread) {
        error = EDEADLK;
        break;
      }
      if (external_thread(state) != 0U) {
        if (external_thread(state) != thread || (state & kDraining) != 0U) error = EBUSY;
        break;
      }
      if (g_admission.compare_exchange_weak(state, state | (thread << 31) | kDraining,
                                            std::memory_order_seq_cst, std::memory_order_acquire)) {
        owner = true;
        if (g_operation_waiters.load(std::memory_order_seq_cst) != 0U) {
          wake_operation_waiters();
        }
        break;
      }
    }
    (void)close_cache_window();
    if (owner) {
      error = drain_operation(timeout_ms);
      if (error == 0) {
        const uint64_t previous = g_admission.fetch_and(~kDraining, std::memory_order_acq_rel);
        if ((previous & kDispatchFailed) != 0U || g_sealed.load(std::memory_order_acquire)) {
          error = ECANCELED;
        }
      }
    }
    if (error != 0) {
      (void)g_admission.fetch_or(kDispatchFailed, std::memory_order_seq_cst);
      if (g_operation_waiters.load(std::memory_order_seq_cst) != 0U) {
        wake_operation_waiters();
      }
      if (owner) {
        (void)g_admission.fetch_and(~(kExternalMask | kDraining), std::memory_order_release);
        owner = false;
      }
    }
  }
  errno = saved;
  *out_owner = owner ? 1 : 0;
  if (out_error != nullptr) *out_error = error;
  return error == 0 ? 1 : 0;
}

extern "C" void yukiconnector_c_stealth_external_leave(int owner) noexcept {
  if (owner == 0 || g_owner_pid.load(std::memory_order_acquire) != getpid()) return;
  const uint64_t thread = current_tid_u64();
  uint64_t state = g_admission.load(std::memory_order_acquire);
  for (;;) {
    if (external_thread(state) != thread) return;
    if (g_admission.compare_exchange_weak(state, state & ~kExternalMask, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
      return;
    }
  }
}

extern "C" int yukiconnector_c_stealth_dispatch_allowed(void) noexcept {
  return (g_admission.load(std::memory_order_acquire) & kDispatchFailed) == 0U ? 1 : 0;
}

extern "C" void yukiconnector_c_stealth_set_recovery(int* owner_pending, int pending) noexcept {
  if (owner_pending == nullptr) return;
  yukiconnector::internal::ScopedRecursiveLock guard(g_recovery_lock);
  const int next_val = pending != 0 ? 1 : 0;
  const int prev_val = __atomic_exchange_n(owner_pending, next_val, __ATOMIC_ACQ_REL);
  if ((prev_val != 0) == (next_val != 0)) return;
  if (next_val != 0) {
    (void)g_pending_recoveries.fetch_add(1U, std::memory_order_seq_cst);
    if (g_operation_waiters.load(std::memory_order_seq_cst) != 0U) {
      wake_operation_waiters();
    }
    return;
  }
  const size_t cur = g_pending_recoveries.load(std::memory_order_relaxed);
  if (cur > 0U) g_pending_recoveries.store(cur - 1U, std::memory_order_release);
}

extern "C" int yukiconnector_c_stealth_recovery_pending(void) noexcept {
  return g_pending_recoveries.load(std::memory_order_acquire) != 0U ? 1 : 0;
}

extern "C" int yukiconnector_c_stealth_retirement_window_ready(int private_tsd_live) noexcept {
  return (g_admission.load(std::memory_order_acquire) &
          (kExternalMask | kDraining | kDispatchFailed)) == 0U &&
                 getpid() == current_tid_pid() &&
                 g_owner_pid.load(std::memory_order_acquire) == getpid() &&
                 (private_tsd_live == 0 || single_threaded())
             ? 1
             : 0;
}

extern "C" void* yukiconnector_c_stealth_maps_cache_opaque(void) noexcept {
  yukiconnector::internal::ScopedRecursiveLock guard(g_cache_lock);
  return &maps_cache_locked();
}

extern "C" int32_t yukiconnector_c_stealth_capture_maps(yukiplt_c_error* out_plt_err) noexcept {
  yukiconnector_c_stealth_invalidate_fork_cache();
  yukiconnector::internal::ScopedRecursiveLock guard(g_cache_lock);
  const yukiplt::Error err = maps_cache_locked().capture();
  yukiplt_c_error c_err{};
  c_err.code = static_cast<uint32_t>(err.code);
  c_err.sys_errno = err.sys_errno;
  if (out_plt_err != nullptr) *out_plt_err = c_err;
  return yukiconnector::internal::map_plt_code(c_err.code);
}

extern "C" void yukiconnector_c_stealth_invalidate_fork_cache(void) noexcept {
  (void)close_cache_window();
}

extern "C" int yukiconnector_c_stealth_cache_window_active(void) noexcept {
  return (g_cache_window.load(std::memory_order_acquire) & 1U) != 0U ? 1 : 0;
}

extern "C" int yukiconnector_c_stealth_shutdown(yukiconnector_c_runtime* rt,
                                                int destroy_runtime) noexcept {
  const uint64_t self_tid = current_tid_u64();
  const bool owns_operation =
      own_process() && ((g_admission.load(std::memory_order_acquire) & kThreadMask) == self_tid);
  bool acquired_local = false;
  if (!owns_operation) {
    if (yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_RETIRE) == 0) return 0;
    acquired_local = true;
  }
  auto leave_if_local = [&]() noexcept {
    if (acquired_local) yukiconnector_c_stealth_operation_leave();
  };

  if ((g_admission.load(std::memory_order_acquire) &
       (kExternalMask | kDraining | kDispatchFailed)) != 0U) {
    leave_if_local();
    return 0;
  }
  {
    yukiconnector::internal::ScopedRecursiveLock guard(g_cache_lock);
    if (g_cache_initialized.load(std::memory_order_acquire) && maps_cache_locked().has_bindings()) {
      leave_if_local();
      return 0;
    }
  }
  if (rt != nullptr) {
    if (destroy_runtime != 0) {
      if (yukiconnector_c_destroy(rt, nullptr) != YUKICONNECTOR_C_OK) {
        leave_if_local();
        return 0;
      }
    } else if (yukiconnector_c_disable_atfork(rt, nullptr) != YUKICONNECTOR_C_OK) {
      leave_if_local();
      return 0;
    }
  }
  yukiconnector_c_stealth_invalidate_fork_cache();
  {
    yukiconnector::internal::ScopedRecursiveLock guard(g_cache_lock);
    if (g_cache_initialized.load(std::memory_order_acquire)) {
      maps_cache_locked() = {};
    }
  }
  leave_if_local();
  return 1;
}

extern "C" void yukiconnector_c_stealth_set_underlying_fork(yukiconnector_c_fork_fn fn) noexcept {
  g_underlying_fork.store(fn, std::memory_order_release);
}

extern "C" yukiconnector_c_fork_fn yukiconnector_c_stealth_underlying_fork(void) noexcept {
  return g_underlying_fork.load(std::memory_order_acquire);
}

extern "C" pid_t yukiconnector_c_stealth_fork(
    yukiconnector_c_runtime* rt, yukiconnector_c_fork_fn original_fork,
    const yukiconnector_c_stealth_fork_hooks* hooks) noexcept {
  if (rt == nullptr || original_fork == nullptr ||
      (hooks != nullptr && hooks->struct_size < sizeof(*hooks))) {
    errno = EINVAL;
    return -1;
  }
  ScopedOperation operation(YUKICONNECTOR_C_STEALTH_FORK);
  if (!operation.acquired) {
    errno = EBUSY;
    return -1;
  }

  const yukiconnector_c_fork_dispatcher dispatcher{
      sizeof(dispatcher), 0U, nullptr, subscribe_fork_callbacks, unsubscribe_fork_callbacks};
  yukiconnector_c_error_info err{};
  yukiconnector_c_error_info_init(&err);
  if (yukiconnector_c_enable_atfork(rt, &dispatcher, &err) != YUKICONNECTOR_C_OK) {
    errno = err.sys_errno != 0 ? err.sys_errno : EBUSY;
    return -1;
  }

  const uint64_t fork_thread = current_tid_u64();
  yukiconnector_c_fork_callbacks callbacks{};
  {
    yukiconnector::internal::ScopedSpinLock guard(g_fork_disp_lock);
    if (g_fork_callbacks.prepare == nullptr || g_fork_callbacks.parent == nullptr ||
        g_fork_callbacks.child == nullptr) {
      errno = EBUSY;
      return -1;
    }
    callbacks = g_fork_callbacks;
    ++g_stealth_fork_in_flight;
    g_stealth_fork_owner_tid = fork_thread;
  }
  auto release_fork_guard = [&]() noexcept {
    yukiconnector::internal::ScopedSpinLock guard(g_fork_disp_lock);
    if (g_stealth_fork_in_flight > 0U) {
      --g_stealth_fork_in_flight;
      if (g_stealth_fork_in_flight == 0U) g_stealth_fork_owner_tid = 0U;
    }
  };

  yukiconnector_c_stealth_invalidate_fork_cache();
  const yukiconnector_c_stealth_fork_hooks safe_hooks =
      hooks != nullptr ? *hooks : yukiconnector_c_stealth_fork_hooks{};
  callbacks.prepare(callbacks.context);
  if (yukiconnector_c_fork_ready(rt, nullptr) != YUKICONNECTOR_C_OK ||
      (safe_hooks.prepare != nullptr && safe_hooks.prepare(safe_hooks.user) == 0)) {
    callbacks.parent(callbacks.context);
    release_fork_guard();
    errno = EBUSY;
    return -1;
  }

  const pid_t result = original_fork();
  const int saved_errno = errno;
  if (result == 0) {
    g_stealth_fork_child_pid.store(getpid(), std::memory_order_release);
    yukiconnector::internal::stealth_session_after_fork_child();
    yukiconnector::internal::unwind_bridge_after_fork_child();
    if (safe_hooks.after_child != nullptr) safe_hooks.after_child(safe_hooks.user);
    callbacks.child(callbacks.context);
    g_stealth_fork_child_pid.store(0, std::memory_order_release);
    const uint64_t inherited = g_admission.load(std::memory_order_acquire);
    const uint64_t child_thread = current_tid_u64();
    uint64_t child_state = child_thread | (inherited & kDispatchFailed);
    if (external_thread(inherited) == fork_thread && (inherited & kDraining) == 0U) {
      child_state |= child_thread << 31;
    }
    g_admission.store(child_state, std::memory_order_release);
    g_operation_epoch.store(0U, std::memory_order_release);
    g_operation_waiters.store(0U, std::memory_order_release);
    g_owner_pid.store(getpid(), std::memory_order_release);
    if (safe_hooks.post_child_callbacks != nullptr) {
      safe_hooks.post_child_callbacks(safe_hooks.user);
    }
    if (yukiconnector_c_fork_ready(rt, nullptr) != YUKICONNECTOR_C_OK) _exit(127);

    // System atfork callbacks in the child may have modified VMA protections.
    uint64_t window = close_cache_window();
    yukiplt::Error cap_err{};
    {
      yukiconnector::internal::ScopedRecursiveLock guard(g_cache_lock);
      cap_err = maps_cache_locked().capture();
    }
    if (cap_err.ok() && window != kCacheExhausted &&
        (g_admission.load(std::memory_order_acquire) &
         (kExternalMask | kDraining | kDispatchFailed)) == 0U) {
      (void)g_cache_window.compare_exchange_strong(window, window | 1ULL,
                                                   std::memory_order_acq_rel);
    }
  } else {
    if (safe_hooks.after_parent != nullptr) safe_hooks.after_parent(safe_hooks.user);
    callbacks.parent(callbacks.context);
    release_fork_guard();
  }
  errno = saved_errno;
  return result;
}

namespace yukiconnector::internal {

void stealth_session_prepare_fork() noexcept {
  g_cache_lock.lock();
  g_recovery_lock.lock();
}

void stealth_session_after_fork_parent() noexcept {
  g_recovery_lock.unlock();
  g_cache_lock.unlock();
}

void stealth_session_after_fork_child() noexcept {
  g_cache_lock.reset_after_fork_child();
  g_fork_disp_lock.reset_after_fork_child();
  g_recovery_lock.reset_after_fork_child();
  g_stealth_fork_in_flight = 0U;
  g_stealth_fork_owner_tid = 0U;
  g_operation_waiters.store(0U, std::memory_order_release);
  if (g_stealth_fork_child_pid.load(std::memory_order_acquire) != getpid()) {
    g_stealth_fork_child_pid.store(0, std::memory_order_release);
  }
}

void stealth_session_adopt_managed_fork_child() noexcept {
  if (g_stealth_fork_child_pid.load(std::memory_order_acquire) == getpid()) return;
  (void)close_cache_window();
  const uint64_t inherited = g_admission.load(std::memory_order_acquire);
  g_admission.store(inherited & kDispatchFailed, std::memory_order_release);
  g_operation_epoch.store(0U, std::memory_order_release);
  g_operation_waiters.store(0U, std::memory_order_release);
  if (g_owner_pid.load(std::memory_order_acquire) != 0) {
    g_owner_pid.store(getpid(), std::memory_order_release);
  }
}

}  // namespace yukiconnector::internal

#endif  // YUKICONNECTOR_HAS_PLT
