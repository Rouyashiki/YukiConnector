// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "yukiconnector.h"

#if (YUKICONNECTOR_HAS_IHOOK || YUKICONNECTOR_HAS_PLT) && !defined(YUKICONNECTOR_TEST_SHARED)
extern int yukiconnector_test_file_backed_add(int a, int b);
#endif

#define C_CHECK(cond)                                                              \
  do {                                                                             \
    if (!(cond)) {                                                                 \
      fprintf(stderr, "C_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      abort();                                                                     \
    }                                                                              \
  } while (0)

struct custom_fork_bus {
  yukiconnector_c_fork_callbacks cbs;
  int subscribed;
  int in_flight;
};

static int bus_subscribe(void* host_ctx, const yukiconnector_c_fork_callbacks* callbacks,
                         uint64_t* out_sub) {
  struct custom_fork_bus* bus = (struct custom_fork_bus*)host_ctx;
  if (bus == NULL || callbacks == NULL || out_sub == NULL) return 22;
  bus->cbs = *callbacks;
  bus->subscribed = 1;
  *out_sub = 77ULL;
  return 0;
}

static int bus_unsubscribe(void* host_ctx, uint64_t sub) {
  struct custom_fork_bus* bus = (struct custom_fork_bus*)host_ctx;
  if (bus == NULL || sub != 77ULL) return 22;
  if (bus->in_flight != 0 && bus->cbs.parent != NULL) {
    bus->in_flight = 0;
    bus->cbs.parent(bus->cbs.context);
  }
  bus->subscribed = 0;
  memset(&bus->cbs, 0, sizeof(bus->cbs));
  return 0;
}

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
typedef struct {
  const char* want_name;
  const void* expected_addr;
  int found;
  size_t count;
  int stop_after_one;
} CHostEnumState;

static int visit_c_host_sym_cb(const yukiihook_c_symbol_info* info, const char* sym_name,
                               const char* sym_version, void* user_data) {
  (void)sym_version;
  CHostEnumState* st = (CHostEnumState*)user_data;
  if (info == NULL || sym_name == NULL || st == NULL) return 1;
  ++st->count;
  if (st->want_name != NULL && strcmp(sym_name, st->want_name) == 0) {
    C_CHECK(info->address != NULL);
    if (st->expected_addr != NULL) {
      C_CHECK(((uintptr_t)info->address & ~(uintptr_t)1U) ==
              ((uintptr_t)st->expected_addr & ~(uintptr_t)1U));
    }
    st->found = 1;
  }
  return st->stop_after_one ? 1 : 0;
}
#endif

#if YUKICONNECTOR_HAS_LINKER
#include <android/dlext.h>
#include <dlfcn.h>
#include <link.h>

static void* c_host_dlopen(void* user, const yukilinker_c_host_dlopen_request* req) {
  (void)user;
  if (req->extension != NULL) {
    return android_dlopen_ext(req->name, req->flags, (const android_dlextinfo*)req->extension);
  }
  return dlopen(req->name, req->flags);
}

static int c_host_dlsym(void* user, void* handle, const char* name, const char* version,
                        void** address) {
  (void)user;
  (void)dlerror();
  *address =
      (version != NULL && version[0] != '\0') ? dlvsym(handle, name, version) : dlsym(handle, name);
  return dlerror() == NULL ? 1 : 0;
}

static int c_host_dlclose(void* user, void* handle) {
  (void)user;
  return dlclose(handle);
}

static int c_host_dladdr(void* user, const void* addr, Dl_info* info) {
  (void)user;
  return dladdr(addr, info);
}

static char* c_host_dlerror(void* user) {
  (void)user;
  return dlerror();
}

static int c_host_iterate_phdr(void* user, int (*visit)(struct dl_phdr_info*, size_t, void*),
                               void* data) {
  (void)user;
  return dl_iterate_phdr(visit, data);
}
#endif

static void populate_base_config(yukiconnector_c_config* cfg, void* borrowed_linker) {
  yukiconnector_c_config_init(cfg);
  if (!yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_RULE_DRIVER)) {
    cfg->flags &= ~(uint32_t)YUKICONNECTOR_C_MANAGE_PLT_RULES;
  }
#if YUKICONNECTOR_HAS_LINKER
  cfg->external_linker = (yukilinker_c_runtime*)borrowed_linker;
#else
  (void)borrowed_linker;
#endif
}

#if YUKICONNECTOR_HAS_IHOOK && YUKIIHOOK_ARCH_SUPPORTED
static uint8_t c_qemu_patch_checked(uintptr_t addr, const void* expected, const void* replacement,
                                    size_t len, uint32_t flags, void* ud) {
  return yukiihook_c_userspace_patch_checked(addr, expected, replacement, len,
                                             flags | YUKIIHOOK_C_PATCH_FLAG_QUIESCED, ud);
}
#endif

#if !defined(YUKICONNECTOR_TEST_SHARED) && YUKICONNECTOR_HAS_IHOOK && YUKIIHOOK_ARCH_SUPPORTED
static void* g_c_inline_orig = NULL;

#if defined(__arm__)
extern int yukiconnector_test_a32_fn(int x);
__attribute__((noinline)) static int c_inline_repl_a32(int x) {
  typedef int (*calc_fn)(int);
  calc_fn fn = (calc_fn)(uintptr_t)yukiihook_c_load_original_slot(&g_c_inline_orig);
  return fn(x) + 10000;
}
#else
extern int yukiconnector_test_file_backed_add(int a, int b);
__attribute__((noinline)) static int c_inline_repl_add(int a, int b) {
  typedef int (*add_fn)(int, int);
  add_fn fn = (add_fn)(uintptr_t)yukiihook_c_load_original_slot(&g_c_inline_orig);
  return fn(a, b) + 10000;
}
#endif
#endif

#if YUKICONNECTOR_HAS_PLT
static int g_c_unwind_phdr_calls = 0;
static int g_c_unwind_log_calls = 0;

static int c_unwind_phdr_replacement(int (*callback)(struct dl_phdr_info*, size_t, void*),
                                     void* data) {
  ++g_c_unwind_phdr_calls;
  return dl_iterate_phdr(callback, data);
}

static void c_unwind_log_cb(void* user, int level, const char* msg) {
  (void)level;
  (void)msg;
  int* calls = (int*)user;
  if (calls != NULL) (*calls)++;
}

#if !defined(YUKICONNECTOR_TEST_SHARED)
typedef struct {
  int next_seq;
  int prepare_seq;
  int after_parent_seq;
  int after_child_seq;
  int post_child_seq;
  int post_child_retirement_ready;
  int fail_prepare;
} CStealthForkProbe;

static int c_stealth_fork_prepare(void* user) {
  CStealthForkProbe* st = (CStealthForkProbe*)user;
  st->prepare_seq = ++st->next_seq;
  return st->fail_prepare ? 0 : 1;
}

static void c_stealth_fork_after_parent(void* user) {
  CStealthForkProbe* st = (CStealthForkProbe*)user;
  st->after_parent_seq = ++st->next_seq;
}

static void c_stealth_fork_after_child(void* user) {
  CStealthForkProbe* st = (CStealthForkProbe*)user;
  st->after_child_seq = ++st->next_seq;
}

static void c_stealth_fork_post_child(void* user) {
  CStealthForkProbe* st = (CStealthForkProbe*)user;
  st->post_child_seq = ++st->next_seq;
  st->post_child_retirement_ready = yukiconnector_c_stealth_retirement_window_ready(0);
}

struct CUnwindForkRaceCtx {
  int stop;
  int call_runtime_trim;
};

static void* c_unwind_fork_race_worker(void* arg) {
  struct CUnwindForkRaceCtx* ctx = (struct CUnwindForkRaceCtx*)arg;
  while (__atomic_load_n(&ctx->stop, __ATOMIC_ACQUIRE) == 0) {
    int pending = 0;
    yukiconnector_c_stealth_set_recovery(&pending, 1);
    yukiconnector_c_stealth_set_recovery(&pending, 0);
    yukiconnector_c_unwind_bridge_configure(NULL);
    yukiconnector_c_unwind_bridge_trim_idle_storage();
    if (ctx->call_runtime_trim != 0) {
      (void)yukiconnector_c_trim_idle_storage(NULL);
    }
  }
  return NULL;
}

static void test_c_unwind_fork_and_recovery_concurrency(void) {
  yukiconnector_c_config cfg;
  yukiconnector_c_config_init(&cfg);
  cfg.flags = YUKICONNECTOR_C_MANAGE_NONE | YUKICONNECTOR_C_NO_OWNED_LINKER;
  yukiconnector_c_runtime* rt = NULL;
  yukiconnector_c_error_info err;
  yukiconnector_c_error_info_init(&err);
  C_CHECK(yukiconnector_c_create(&cfg, &rt, &err) == YUKICONNECTOR_C_OK && rt != NULL);

  struct CUnwindForkRaceCtx ctx;
  ctx.stop = 0;
  ctx.call_runtime_trim = 0;
  pthread_t worker;
  C_CHECK(pthread_create(&worker, NULL, c_unwind_fork_race_worker, &ctx) == 0);

  for (int i = 0; i < 8; ++i) {
    (void)yukiconnector_c_stealth_recovery_pending();
    C_CHECK(yukiconnector_c_prepare_fork(rt, &err) == YUKICONNECTOR_C_OK);
    const pid_t pid = fork();
    C_CHECK(pid >= 0);
    if (pid == 0) {
      if (yukiconnector_c_after_fork_child(rt, &err) != YUKICONNECTOR_C_OK) _exit(31);
      if (yukiconnector_c_unwind_bridge_configure(NULL) != 1) _exit(32);
      yukiconnector_c_unwind_bridge_trim_idle_storage();
      if (yukiconnector_c_trim_idle_storage(NULL) != YUKICONNECTOR_C_OK) _exit(33);
      _exit(0);
    }
    C_CHECK(yukiconnector_c_after_fork_parent(rt, &err) == YUKICONNECTOR_C_OK);
    int st = 0;
    C_CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }

  __atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
  C_CHECK(pthread_join(worker, NULL) == 0);
  C_CHECK(yukiconnector_c_stealth_recovery_pending() == 0);

  if (yukiconnector_c_enable_atfork(rt, NULL, &err) == YUKICONNECTOR_C_OK) {
    ctx.stop = 0;
    ctx.call_runtime_trim = 1;
    C_CHECK(pthread_create(&worker, NULL, c_unwind_fork_race_worker, &ctx) == 0);
    for (int i = 0; i < 8; ++i) {
      (void)yukiconnector_c_stealth_recovery_pending();
      const pid_t pid = fork();
      C_CHECK(pid >= 0);
      if (pid == 0) {
        if (yukiconnector_c_unwind_bridge_configure(NULL) != 1) _exit(34);
        yukiconnector_c_unwind_bridge_trim_idle_storage();
        const int32_t trc = yukiconnector_c_trim_idle_storage(NULL);
        if (trc != YUKICONNECTOR_C_OK && trc != YUKICONNECTOR_C_INVALID_ARGUMENT) _exit(35);
        _exit(0);
      }
      int st = 0;
      C_CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    __atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
    C_CHECK(pthread_join(worker, NULL) == 0);
    C_CHECK(yukiconnector_c_stealth_recovery_pending() == 0);
    C_CHECK(yukiconnector_c_disable_atfork(rt, &err) == YUKICONNECTOR_C_OK);
  }

  C_CHECK(yukiconnector_c_destroy(rt, &err) == YUKICONNECTOR_C_OK);
}

struct CExtDrainCtx {
  int ready;
  int entered;
  int owner;
  int err;
  int release;
};

static void* c_ext_drain_worker(void* arg) {
  struct CExtDrainCtx* ctx = (struct CExtDrainCtx*)arg;
  ctx->entered = yukiconnector_c_stealth_external_enter(5000U, &ctx->owner, &ctx->err);
  __atomic_store_n(&ctx->ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&ctx->release, __ATOMIC_ACQUIRE)) {
    usleep(1000);
  }
  if (ctx->owner != 0) yukiconnector_c_stealth_external_leave(ctx->owner);
  return NULL;
}

static yukiconnector_c_fork_callbacks g_c_disp_cbs;
static int c_disp_sub(void* ctx, const yukiconnector_c_fork_callbacks* cbs, uint64_t* token) {
  (void)ctx;
  g_c_disp_cbs = *cbs;
  *token = 42U;
  return 0;
}
static int c_disp_unsub(void* ctx, uint64_t token) {
  (void)ctx;
  (void)token;
  memset(&g_c_disp_cbs, 0, sizeof(g_c_disp_cbs));
  return 0;
}

struct CExtHoldCtx {
  int ready;
  int entered;
  int owner;
  int err;
  int release;
};

static void* c_ext_hold_worker(void* opaque) {
  struct CExtHoldCtx* c = (struct CExtHoldCtx*)opaque;
  c->entered = yukiconnector_c_stealth_external_enter(1000U, &c->owner, &c->err);
  __atomic_store_n(&c->ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&c->release, __ATOMIC_ACQUIRE)) {
    usleep(1000);
  }
  if (c->owner != 0) yukiconnector_c_stealth_external_leave(c->owner);
  return NULL;
}

static void* c_ext_try_worker(void* opaque) {
  struct CExtHoldCtx* c = (struct CExtHoldCtx*)opaque;
  c->entered = yukiconnector_c_stealth_external_enter(0U, &c->owner, &c->err);
  return NULL;
}

static void* c_open_dlopen_target(void) {
  void* h = dlopen("libyukiconnector_dlopen_target.so", RTLD_NOW);
  if (h != NULL) return h;
  h = dlopen("./libyukiconnector_dlopen_target.so", RTLD_NOW);
  if (h != NULL) return h;
  char exe_path[512];
  const ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1U);
  if (len > 0) {
    exe_path[len] = '\0';
    char* slash = strrchr(exe_path, '/');
    if (slash != NULL) {
      *slash = '\0';
      char cand[768];
      if (snprintf(cand, sizeof(cand), "%s/libyukiconnector_dlopen_target.so", exe_path) > 0) {
        return dlopen(cand, RTLD_NOW);
      }
    }
  }
  return NULL;
}

static void test_c_ext_drain_and_managed_fork_unwind(void) {
  /* [P0-2]: retirement_window_ready and shutdown refuse while ExternalScope is draining. */
  C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_RETIRE) == 1);
  struct CExtDrainCtx dctx;
  memset(&dctx, 0, sizeof(dctx));
  pthread_t ext_thr;
  C_CHECK(pthread_create(&ext_thr, NULL, c_ext_drain_worker, &dctx) == 0);
  int saw_blocked = 0;
  for (int i = 0; i < 500; ++i) {
    if (yukiconnector_c_stealth_retirement_window_ready(0) == 0) {
      saw_blocked = 1;
      break;
    }
    usleep(1000);
  }
  C_CHECK(saw_blocked == 1);
  C_CHECK(yukiconnector_c_stealth_shutdown(NULL, 0) == 0);
  yukiconnector_c_stealth_operation_leave();
  while (!__atomic_load_n(&dctx.ready, __ATOMIC_ACQUIRE)) {
    usleep(1000);
  }
  C_CHECK(dctx.entered == 1 && dctx.owner == 1 && dctx.err == 0);
  /* Cross-thread leave must not clear another thread's active external scope. */
  yukiconnector_c_stealth_external_leave(1);
  C_CHECK(yukiconnector_c_stealth_retirement_window_ready(0) == 0);
  __atomic_store_n(&dctx.release, 1, __ATOMIC_RELEASE);
  C_CHECK(pthread_join(ext_thr, NULL) == 0);
  C_CHECK(yukiconnector_c_stealth_retirement_window_ready(0) == 1);

  /* [P1-4]: managed fork children (manual, pthread_atfork, custom dispatcher) adopt
   * stealth_session, while unmanaged raw fork keeps ECHILD rejection. */
  yukiconnector_c_unwind_bridge_config ucfg;
  memset(&ucfg, 0, sizeof(ucfg));
  ucfg.struct_size = (uint32_t)sizeof(ucfg);
  ucfg.iterate_phdr_replacement = (void*)(uintptr_t)&c_unwind_phdr_replacement;
  C_CHECK(yukiconnector_c_unwind_bridge_configure(&ucfg) == 1);

  yukiconnector_c_config cfg;
  yukiconnector_c_config_init(&cfg);
  cfg.flags = YUKICONNECTOR_C_MANAGE_NONE | YUKICONNECTOR_C_NO_OWNED_LINKER;
  yukiconnector_c_runtime* rt = NULL;
  yukiconnector_c_error_info err;
  yukiconnector_c_error_info_init(&err);
  C_CHECK(yukiconnector_c_create(&cfg, &rt, &err) == YUKICONNECTOR_C_OK && rt != NULL);

  void* dlh = c_open_dlopen_target();
  C_CHECK(dlh != NULL);
  void* probe_sym = dlsym(dlh, "yukiconnector_dlopen_probe_phdr");
  C_CHECK(probe_sym != NULL);

  yukiconnector_c_unwind_binding b;
  C_CHECK(yukiconnector_c_unwind_bridge_attach(probe_sym, &b) == 1 && b.count >= 1U);

  /* Unmanaged raw fork must reject child operations with ECHILD. */
  const pid_t raw_child = fork();
  C_CHECK(raw_child >= 0);
  if (raw_child == 0) {
    int ro = 0, re = 0;
    if (yukiconnector_c_stealth_external_enter(1000U, &ro, &re) != 0 || re != ECHILD) _exit(40);
    yukiconnector_c_unwind_binding tmp_b;
    if (yukiconnector_c_unwind_bridge_attach(probe_sym, &tmp_b) != 0) _exit(41);
    if (yukiconnector_c_unwind_bridge_recover() != 0) _exit(42);
    yukiconnector_c_unwind_binding cb = b;
    if (yukiconnector_c_unwind_bridge_detach(&cb) != 0) _exit(43);
    _exit(0);
  }
  int st = 0;
  C_CHECK(waitpid(raw_child, &st, 0) == raw_child && WIFEXITED(st) && WEXITSTATUS(st) == 0);

  /* 1. Manual prepare_fork / after_fork_child. */
  C_CHECK(yukiconnector_c_prepare_fork(rt, &err) == YUKICONNECTOR_C_OK);
  const pid_t m_child = fork();
  C_CHECK(m_child >= 0);
  if (m_child == 0) {
    if (yukiconnector_c_after_fork_child(rt, &err) != YUKICONNECTOR_C_OK) _exit(42);
    yukiconnector_c_unwind_binding cb = b;
    if (yukiconnector_c_unwind_bridge_detach(&cb) != 1) _exit(43);
    if (yukiconnector_c_unwind_bridge_attach(probe_sym, &cb) != 1 || cb.count < 1U) _exit(44);
    if (yukiconnector_c_unwind_bridge_detach(&cb) != 1) _exit(45);
    if (yukiconnector_c_unwind_bridge_recover() != 1) _exit(46);
    _exit(0);
  }
  C_CHECK(yukiconnector_c_after_fork_parent(rt, &err) == YUKICONNECTOR_C_OK);
  C_CHECK(waitpid(m_child, &st, 0) == m_child && WIFEXITED(st) && WEXITSTATUS(st) == 0);

  /* 2. Native pthread_atfork (enable_atfork(rt, NULL)). */
  if (yukiconnector_c_enable_atfork(rt, NULL, &err) == YUKICONNECTOR_C_OK) {
    const pid_t a_child = fork();
    C_CHECK(a_child >= 0);
    if (a_child == 0) {
      yukiconnector_c_unwind_binding cb = b;
      if (yukiconnector_c_unwind_bridge_detach(&cb) != 1) _exit(47);
      if (yukiconnector_c_unwind_bridge_attach(probe_sym, &cb) != 1 || cb.count < 1U) _exit(48);
      if (yukiconnector_c_unwind_bridge_detach(&cb) != 1) _exit(49);
      if (yukiconnector_c_unwind_bridge_recover() != 1) _exit(50);
      _exit(0);
    }
    C_CHECK(waitpid(a_child, &st, 0) == a_child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    C_CHECK(yukiconnector_c_disable_atfork(rt, &err) == YUKICONNECTOR_C_OK);
  }

  /* 3. Custom host fork_dispatcher. */
  yukiconnector_c_fork_dispatcher disp;
  memset(&disp, 0, sizeof(disp));
  disp.struct_size = (uint32_t)sizeof(disp);
  disp.subscribe = c_disp_sub;
  disp.unsubscribe_and_drain = c_disp_unsub;
  C_CHECK(yukiconnector_c_enable_atfork(rt, &disp, &err) == YUKICONNECTOR_C_OK);
  g_c_disp_cbs.prepare(g_c_disp_cbs.context);
  const pid_t d_child = fork();
  C_CHECK(d_child >= 0);
  if (d_child == 0) {
    g_c_disp_cbs.child(g_c_disp_cbs.context);
    yukiconnector_c_unwind_binding cb = b;
    if (yukiconnector_c_unwind_bridge_detach(&cb) != 1) _exit(51);
    if (yukiconnector_c_unwind_bridge_attach(probe_sym, &cb) != 1 || cb.count < 1U) _exit(52);
    if (yukiconnector_c_unwind_bridge_detach(&cb) != 1) _exit(53);
    if (yukiconnector_c_unwind_bridge_recover() != 1) _exit(54);
    _exit(0);
  }
  g_c_disp_cbs.parent(g_c_disp_cbs.context);
  C_CHECK(waitpid(d_child, &st, 0) == d_child && WIFEXITED(st) && WEXITSTATUS(st) == 0);

  /* [P1-6]: stale parent ExternalScope leave in managed child must not clear worker scope. */
  int p_owner = 0, p_err = 0;
  C_CHECK(yukiconnector_c_stealth_external_enter(1000U, &p_owner, &p_err) == 1 && p_owner == 1);
  g_c_disp_cbs.prepare(g_c_disp_cbs.context);
  const pid_t leave_child = fork();
  C_CHECK(leave_child >= 0);
  if (leave_child == 0) {
    g_c_disp_cbs.child(g_c_disp_cbs.context);
    struct CExtHoldCtx wctx;
    memset(&wctx, 0, sizeof(wctx));
    pthread_t wt;
    if (pthread_create(&wt, NULL, c_ext_hold_worker, &wctx) != 0) _exit(55);
    while (!__atomic_load_n(&wctx.ready, __ATOMIC_ACQUIRE)) usleep(1000);
    if (wctx.entered != 1 || wctx.owner != 1) _exit(56);
    yukiconnector_c_stealth_external_leave(p_owner);
    int pr_owner = 0, pr_err = 0;
    if (yukiconnector_c_stealth_external_enter(0U, &pr_owner, &pr_err) != 0 || pr_err != EBUSY) {
      _exit(57);
    }
    __atomic_store_n(&wctx.release, 1, __ATOMIC_RELEASE);
    if (pthread_join(wt, NULL) != 0) _exit(58);
    _exit(0);
  }
  g_c_disp_cbs.parent(g_c_disp_cbs.context);
  C_CHECK(waitpid(leave_child, &st, 0) == leave_child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  yukiconnector_c_stealth_external_leave(p_owner);

  /* [P1-7]: un-prepared child callback failing fork_ready must not adopt stealth_session. */
  const pid_t rej_child = fork();
  C_CHECK(rej_child >= 0);
  if (rej_child == 0) {
    g_c_disp_cbs.child(g_c_disp_cbs.context);
    int ro = 0, re = 0;
    if (yukiconnector_c_fork_ready(rt, NULL) == YUKICONNECTOR_C_OK) _exit(59);
    if (yukiconnector_c_stealth_external_enter(1000U, &ro, &re) != 0 || re != ECHILD) _exit(60);
    if (yukiconnector_c_stealth_retirement_window_ready(0) != 0) _exit(61);
    _exit(0);
  }
  C_CHECK(waitpid(rej_child, &st, 0) == rej_child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  C_CHECK(yukiconnector_c_disable_atfork(rt, &err) == YUKICONNECTOR_C_OK);

  C_CHECK(yukiconnector_c_unwind_bridge_detach(&b) == 1);
  C_CHECK(dlclose(dlh) == 0);
  C_CHECK(yukiconnector_c_unwind_bridge_configure(NULL) == 1);
  C_CHECK(yukiconnector_c_destroy(rt, &err) == YUKICONNECTOR_C_OK);
}

static void test_c_stealth_fork_and_seal_in_child(void) {
  const pid_t child = fork();
  C_CHECK(child >= 0);
  if (child == 0) {
    yukiconnector_c_config cfg;
    yukiconnector_c_config_init(&cfg);
    cfg.flags = YUKICONNECTOR_C_MANAGE_NONE | YUKICONNECTOR_C_NO_OWNED_LINKER;
    yukiconnector_c_runtime* rt = NULL;
    yukiconnector_c_error_info err;
    yukiconnector_c_error_info_init(&err);
    C_CHECK(yukiconnector_c_create(&cfg, &rt, &err) == YUKICONNECTOR_C_OK && rt != NULL);

    CStealthForkProbe bad_probe;
    memset(&bad_probe, 0, sizeof(bad_probe));
    bad_probe.fail_prepare = 1;
    yukiconnector_c_stealth_fork_hooks bad_hooks;
    memset(&bad_hooks, 0, sizeof(bad_hooks));
    bad_hooks.struct_size = (uint32_t)sizeof(bad_hooks);
    bad_hooks.user = &bad_probe;
    bad_hooks.prepare = c_stealth_fork_prepare;
    bad_hooks.after_parent = c_stealth_fork_after_parent;
    bad_hooks.after_child = c_stealth_fork_after_child;
    bad_hooks.post_child_callbacks = c_stealth_fork_post_child;
    errno = 0;
    C_CHECK(yukiconnector_c_stealth_fork(NULL, fork, NULL) == -1 && errno == EINVAL);
    errno = 0;
    C_CHECK(yukiconnector_c_stealth_fork(rt, NULL, NULL) == -1 && errno == EINVAL);
    errno = 0;
    C_CHECK(yukiconnector_c_stealth_fork(rt, fork, &bad_hooks) == -1 && errno == EBUSY);
    C_CHECK(bad_probe.prepare_seq == 1 && bad_probe.after_parent_seq == 0 &&
            bad_probe.after_child_seq == 0 && bad_probe.post_child_seq == 0);

    CStealthForkProbe probe;
    memset(&probe, 0, sizeof(probe));
    yukiconnector_c_stealth_fork_hooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.struct_size = (uint32_t)sizeof(hooks);
    hooks.user = &probe;
    hooks.prepare = c_stealth_fork_prepare;
    hooks.after_parent = c_stealth_fork_after_parent;
    hooks.after_child = c_stealth_fork_after_child;
    hooks.post_child_callbacks = c_stealth_fork_post_child;
    const pid_t gc = yukiconnector_c_stealth_fork(rt, fork, &hooks);
    C_CHECK(gc >= 0);
    if (gc == 0) {
      C_CHECK(probe.prepare_seq == 1 && probe.after_child_seq == 2 && probe.post_child_seq == 3 &&
              probe.post_child_retirement_ready == 1 && probe.after_parent_seq == 0);
      C_CHECK(yukiconnector_c_stealth_cache_window_active() == 1);
      yukiconnector_c_stealth_invalidate_fork_cache();
      C_CHECK(yukiconnector_c_stealth_cache_window_active() == 0);
      _exit(0);
    }
    C_CHECK(probe.prepare_seq == 1 && probe.after_parent_seq == 2 && probe.after_child_seq == 0 &&
            probe.post_child_seq == 0);
    int st = 0;
    C_CHECK(waitpid(gc, &st, 0) == gc && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* [P0-2]: stealth_fork while holding ExternalScope must preserve it in child. */
    int hold_owner = 0, hold_err = 0;
    C_CHECK(yukiconnector_c_stealth_external_enter(1000U, &hold_owner, &hold_err) == 1 &&
            hold_owner == 1);
    const pid_t ext_gc = yukiconnector_c_stealth_fork(rt, fork, NULL);
    C_CHECK(ext_gc >= 0);
    if (ext_gc == 0) {
      if (yukiconnector_c_stealth_cache_window_active() != 0) _exit(62);
      if (yukiconnector_c_stealth_retirement_window_ready(0) != 0) _exit(63);
      int nested_owner = 0, nested_err = 0;
      if (yukiconnector_c_stealth_external_enter(1000U, &nested_owner, &nested_err) != 1 ||
          nested_owner != 0 || nested_err != 0) {
        _exit(64);
      }
      yukiconnector_c_stealth_external_leave(hold_owner);
      if (yukiconnector_c_stealth_retirement_window_ready(0) != 1) _exit(65);
      _exit(0);
    }
    C_CHECK(waitpid(ext_gc, &st, 0) == ext_gc && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    const pid_t ext_gc2 = yukiconnector_c_stealth_fork(rt, fork, NULL);
    C_CHECK(ext_gc2 >= 0);
    if (ext_gc2 == 0) {
      if (yukiconnector_c_stealth_cache_window_active() != 0) _exit(66);
      struct CExtHoldCtx tctx;
      memset(&tctx, 0, sizeof(tctx));
      pthread_t tt;
      if (pthread_create(&tt, NULL, c_ext_try_worker, &tctx) != 0) _exit(67);
      if (pthread_join(tt, NULL) != 0) _exit(68);
      if (tctx.entered != 0 || tctx.err != EBUSY) _exit(69);
      if (yukiconnector_c_stealth_dispatch_allowed() != 0) _exit(70);
      _exit(0);
    }
    C_CHECK(waitpid(ext_gc2, &st, 0) == ext_gc2 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    yukiconnector_c_stealth_external_leave(hold_owner);

    C_CHECK(yukiconnector_c_stealth_shutdown(rt, 1) == 1);

    test_c_ext_drain_and_managed_fork_unwind();
    test_c_unwind_fork_and_recovery_concurrency();

    C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 1);
    yukiconnector_c_stealth_operation_seal();
    yukiconnector_c_stealth_operation_leave();
    C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 0);
    C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_RETIRE) == 1);
    yukiconnector_c_stealth_operation_leave();

    int ext_owner = 0;
    int ext_err = 0;
    C_CHECK(yukiconnector_c_stealth_external_enter(1000U, &ext_owner, &ext_err) == 0 &&
            ext_owner == 0 && ext_err == ECANCELED);
    C_CHECK(yukiconnector_c_stealth_dispatch_allowed() == 0);
    _exit(0);
  }
  int status = 0;
  C_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

struct COpSerialCtx {
  volatile int waited_entered;
  volatile int waited_ok;
};

struct CExtDrainWaitCtx {
  volatile int entered;
  int owner;
  int err;
};

static void* c_ext_drain_wait_worker(void* opaque) {
  struct CExtDrainWaitCtx* c = (struct CExtDrainWaitCtx*)opaque;
  c->entered = yukiconnector_c_stealth_external_enter(1000U, &c->owner, &c->err);
  return NULL;
}

static void* c_op_waiter_worker(void* arg) {
  struct COpSerialCtx* ctx = (struct COpSerialCtx*)arg;
  __atomic_store_n(&ctx->waited_entered, 1, __ATOMIC_RELEASE);
  const int ok = yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL);
  __atomic_store_n(&ctx->waited_ok, ok, __ATOMIC_RELEASE);
  if (ok != 0) yukiconnector_c_stealth_operation_leave();
  return NULL;
}

static void test_c_stealth_operation_serialization(void) {
#if YUKICONNECTOR_HAS_PLT
  /* Run in isolated fork children because seal() and ExternalScope drain failure are sticky. */
  {
    const pid_t child = fork();
    C_CHECK(child >= 0);
    if (child == 0) {
      struct COpSerialCtx ctx;
      memset(&ctx, 0, sizeof(ctx));
      C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 1);
      pthread_t waiter;
      C_CHECK(pthread_create(&waiter, NULL, c_op_waiter_worker, &ctx) == 0);
      while (__atomic_load_n(&ctx.waited_entered, __ATOMIC_ACQUIRE) == 0) sched_yield();
      usleep(20000);
      if (__atomic_load_n(&ctx.waited_ok, __ATOMIC_ACQUIRE) != 0) _exit(10);
      yukiconnector_c_stealth_operation_leave();
      C_CHECK(pthread_join(waiter, NULL) == 0);
      if (__atomic_load_n(&ctx.waited_ok, __ATOMIC_ACQUIRE) != 1) _exit(11);
      _exit(0);
    }
    int st = 0;
    C_CHECK(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  {
    const pid_t child = fork();
    C_CHECK(child >= 0);
    if (child == 0) {
      struct COpSerialCtx ctx;
      memset(&ctx, 0, sizeof(ctx));
      C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 1);
      pthread_t waiter;
      C_CHECK(pthread_create(&waiter, NULL, c_op_waiter_worker, &ctx) == 0);
      while (__atomic_load_n(&ctx.waited_entered, __ATOMIC_ACQUIRE) == 0) sched_yield();
      usleep(20000);
      yukiconnector_c_stealth_operation_seal();
      C_CHECK(pthread_join(waiter, NULL) == 0);
      yukiconnector_c_stealth_operation_leave();
      if (__atomic_load_n(&ctx.waited_ok, __ATOMIC_ACQUIRE) != 0) _exit(12);
      _exit(0);
    }
    int st = 0;
    C_CHECK(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  {
    const pid_t child = fork();
    C_CHECK(child >= 0);
    if (child == 0) {
      struct COpSerialCtx ctx;
      memset(&ctx, 0, sizeof(ctx));
      struct CExtDrainWaitCtx ext;
      memset(&ext, 0, sizeof(ext));
      C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 1);
      pthread_t waiter;
      C_CHECK(pthread_create(&waiter, NULL, c_op_waiter_worker, &ctx) == 0);
      while (__atomic_load_n(&ctx.waited_entered, __ATOMIC_ACQUIRE) == 0) sched_yield();
      usleep(20000);
      /* Start ExternalScope on a helper thread so kDraining wakes and rejects the waiter. */
      pthread_t drainer;
      C_CHECK(pthread_create(&drainer, NULL, c_ext_drain_wait_worker, &ext) == 0);
      C_CHECK(pthread_join(waiter, NULL) == 0);
      if (__atomic_load_n(&ctx.waited_ok, __ATOMIC_ACQUIRE) != 0) _exit(13);
      yukiconnector_c_stealth_operation_leave();
      C_CHECK(pthread_join(drainer, NULL) == 0);
      if (ext.entered != 1 || ext.owner != 1 || ext.err != 0) _exit(14);
      yukiconnector_c_stealth_external_leave(ext.owner);
      _exit(0);
    }
    int st = 0;
    C_CHECK(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
#endif
}

static void test_c_stealth_and_unwind(void) {
  test_c_stealth_operation_serialization();
  C_CHECK(yukiconnector_c_stealth_dispatch_allowed() == 1);
  C_CHECK(yukiconnector_c_stealth_operation_enter(99U) == 0);
  C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 1);
  C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 0);
  yukiconnector_c_stealth_operation_leave();

  int recovery = 0;
  yukiconnector_c_stealth_set_recovery(&recovery, 1);
  C_CHECK(recovery == 1 && yukiconnector_c_stealth_recovery_pending() == 1);
  C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 0);
  C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_RECOVER) == 1);
  yukiconnector_c_stealth_operation_leave();
  yukiconnector_c_stealth_set_recovery(&recovery, 0);
  C_CHECK(recovery == 0 && yukiconnector_c_stealth_recovery_pending() == 0);

  int ext_owner1 = 0;
  int ext_err1 = 0;
  C_CHECK(yukiconnector_c_stealth_external_enter(1000U, &ext_owner1, &ext_err1) == 1 &&
          ext_owner1 == 1 && ext_err1 == 0);
  int ext_owner2 = 0;
  int ext_err2 = 0;
  C_CHECK(yukiconnector_c_stealth_external_enter(1000U, &ext_owner2, &ext_err2) == 1 &&
          ext_owner2 == 0 && ext_err2 == 0);
  C_CHECK(yukiconnector_c_stealth_operation_enter(YUKICONNECTOR_C_STEALTH_INSTALL) == 1);
  yukiconnector_c_stealth_operation_leave();
  yukiconnector_c_stealth_external_leave(ext_owner2);
  yukiconnector_c_stealth_external_leave(ext_owner1);

  yukiplt_c_error plt_err;
  memset(&plt_err, 0, sizeof(plt_err));
  C_CHECK(yukiconnector_c_stealth_capture_maps(&plt_err) == YUKICONNECTOR_C_OK &&
          plt_err.code == YUKIPLT_C_SUCCESS);
  C_CHECK(yukiconnector_c_stealth_cache_window_active() == 0);
  C_CHECK(yukiconnector_c_stealth_maps_cache_opaque() != NULL);
  C_CHECK(yukiconnector_c_stealth_retirement_window_ready(0) == 1);
  C_CHECK(yukiconnector_c_stealth_underlying_fork() == NULL);
  yukiconnector_c_stealth_set_underlying_fork(fork);
  C_CHECK(yukiconnector_c_stealth_underlying_fork() == fork);
  yukiconnector_c_stealth_set_underlying_fork(NULL);

  yukiconnector_c_unwind_bridge_config bad_cfg;
  memset(&bad_cfg, 0, sizeof(bad_cfg));
  bad_cfg.struct_size = 1U;
  C_CHECK(yukiconnector_c_unwind_bridge_configure(&bad_cfg) == 0);

  yukiconnector_c_unwind_bridge_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = (uint32_t)sizeof(cfg);
  cfg.iterate_phdr_replacement = (void*)(uintptr_t)&c_unwind_phdr_replacement;
  cfg.log = c_unwind_log_cb;
  cfg.log_user = &g_c_unwind_log_calls;
  C_CHECK(yukiconnector_c_unwind_bridge_configure(&cfg) == 1);

  yukiconnector_c_unwind_binding b;
  C_CHECK(yukiconnector_c_unwind_bridge_attach(NULL, &b) == 0);
#if !defined(YUKICONNECTOR_TEST_SHARED)
  C_CHECK(yukiconnector_c_unwind_bridge_attach(
              (const void*)(uintptr_t)&yukiconnector_test_file_backed_add, &b) == 1);
  C_CHECK(yukiconnector_c_unwind_bridge_detach(&b) == 1);
#endif
  C_CHECK(yukiconnector_c_unwind_bridge_has_active_hooks() == 0);
  C_CHECK(yukiconnector_c_unwind_bridge_recover() == 1);
  C_CHECK(yukiconnector_c_trim_idle_storage(NULL) == YUKICONNECTOR_C_OK);
  C_CHECK(yukiconnector_c_unwind_bridge_configure(NULL) == 1);
}
#endif

static int run_c_host_checks(void) {
  C_CHECK(yukiconnector_c_abi_version() == YUKICONNECTOR_C_ABI_VERSION);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_LINKER) == YUKICONNECTOR_HAS_LINKER);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_PLT) == YUKICONNECTOR_HAS_PLT);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_IHOOK) == YUKICONNECTOR_HAS_IHOOK);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_FORK_COORDINATOR) == 1);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_STEALTH_SESSION) ==
          YUKICONNECTOR_HAS_PLT);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_UNWIND_BRIDGE) ==
          YUKICONNECTOR_HAS_PLT);
  C_CHECK(strcmp(yukiconnector_c_status_name(YUKICONNECTOR_C_OK), "YUKICONNECTOR_C_OK") == 0);
#if YUKICONNECTOR_HAS_PLT && !defined(YUKICONNECTOR_TEST_SHARED)
  test_c_stealth_fork_and_seal_in_child();
#endif
#if YUKICONNECTOR_HAS_PLT
  test_c_stealth_and_unwind();
#endif

#if YUKICONNECTOR_HAS_IHOOK && YUKIIHOOK_ARCH_SUPPORTED
  const int under_qemu = getenv("YUKIIHOOK_UNDER_QEMU") != NULL;
  if (under_qemu) {
    yukiihook_c_patch_backend qbe;
    memset(&qbe, 0, sizeof(qbe));
    qbe.struct_size = sizeof(qbe);
    qbe.kind = YUKIIHOOK_C_BACKEND_KERNEL;
    qbe.patch_checked = c_qemu_patch_checked;
    qbe.capabilities = YUKIIHOOK_C_BACKEND_CAP_NO_USERSPACE_QUIESCE;
    C_CHECK(yukiihook_c_set_backend(&qbe) == YUKIIHOOK_C_SUCCESS);
  }
#endif
  void* borrowed_linker = NULL;
#if YUKICONNECTOR_HAS_LINKER
  yukilinker_c_host_services svc;
  memset(&svc, 0, sizeof(svc));
  svc.size = sizeof(svc);
  svc.version = YUKILINKER_C_HOST_SERVICES_VERSION;
  svc.system_dlopen = c_host_dlopen;
  svc.system_dlsym = c_host_dlsym;
  svc.system_dlclose = c_host_dlclose;
  svc.system_dladdr = c_host_dladdr;
  svc.system_dlerror = c_host_dlerror;
  svc.system_iterate_phdr = c_host_iterate_phdr;
  borrowed_linker = yukilinker_c_runtime_create(&svc);
  C_CHECK(borrowed_linker != NULL);
#endif

  {
    yukiconnector_c_config bad_cfg;
    memset(&bad_cfg, 0, sizeof(bad_cfg));
    bad_cfg.struct_size = 4U;
    yukiconnector_c_runtime* rt = NULL;
    yukiconnector_c_error_info err;
    yukiconnector_c_error_info_init(&err);
    C_CHECK(yukiconnector_c_create(&bad_cfg, &rt, &err) == YUKICONNECTOR_C_INVALID_ARGUMENT);
    C_CHECK(rt == NULL && err.source == YUKICONNECTOR_C_SOURCE_CONNECTOR);
  }

  {
    if (yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_PLT) &&
        !yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_RULE_DRIVER)) {
      yukiconnector_c_config rule_cfg;
      yukiconnector_c_config_init(&rule_cfg);
      rule_cfg.flags = YUKICONNECTOR_C_MANAGE_PLT_RULES | YUKICONNECTOR_C_NO_OWNED_LINKER;
      yukiconnector_c_runtime* bad_rt = NULL;
      yukiconnector_c_error_info rule_err;
      yukiconnector_c_error_info_init(&rule_err);
      C_CHECK(yukiconnector_c_create(&rule_cfg, &bad_rt, &rule_err) ==
                  YUKICONNECTOR_C_FEATURE_DISABLED &&
              bad_rt == NULL);
    }

    yukiconnector_c_config cfg;
    populate_base_config(&cfg, borrowed_linker);

    yukiconnector_c_runtime* rt1 = NULL;
    yukiconnector_c_error_info err1;
    yukiconnector_c_error_info_init(&err1);
    int32_t c1_rc = yukiconnector_c_create(&cfg, &rt1, &err1);
    if (c1_rc == YUKICONNECTOR_C_OUT_OF_MEMORY && rt1 == NULL) {
      /* Raw pthread_atfork is disabled under STEALTH_EMBED; test manual/host-dispatched mode. */
      cfg.flags &= ~(uint32_t)YUKICONNECTOR_C_MANAGE_ATFORK;
#if !YUKICONNECTOR_HAS_LINKER
      cfg.flags |= YUKICONNECTOR_C_MANAGE_PATCH_BACKEND;
#endif
      yukiconnector_c_error_info_init(&err1);
      c1_rc = yukiconnector_c_create(&cfg, &rt1, &err1);
    }
    C_CHECK(c1_rc == YUKICONNECTOR_C_OK && rt1 != NULL);

    yukiconnector_c_runtime* rt2 = NULL;
    yukiconnector_c_error_info err2;
    yukiconnector_c_error_info_init(&err2);
    C_CHECK(yukiconnector_c_create(&cfg, &rt2, &err2) == YUKICONNECTOR_C_ALREADY_ACTIVE &&
            rt2 == NULL);

#if YUKICONNECTOR_HAS_PLT
    if (yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_RULE_DRIVER)) {
      C_CHECK(yukiconnector_c_borrow_rule_driver(rt1) != NULL);
      C_CHECK(yukiconnector_c_borrow_plt_rules(rt1) != NULL);
    } else {
      C_CHECK(yukiconnector_c_borrow_rule_driver(rt1) == NULL);
      C_CHECK(yukiconnector_c_borrow_plt_rules(rt1) == NULL);
    }
#endif
#if YUKICONNECTOR_HAS_LINKER
    C_CHECK(yukiconnector_c_borrow_linker(rt1) == (yukilinker_c_runtime*)borrowed_linker);
    C_CHECK(yukiconnector_c_is_owning_linker(rt1) == 0);
#endif

    if ((cfg.flags & YUKICONNECTOR_C_MANAGE_ATFORK) != 0U) {
      const pid_t pid = fork();
      C_CHECK(pid >= 0);
      if (pid == 0) {
#if YUKICONNECTOR_HAS_PLT
        if (yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_RULE_DRIVER)) {
          yukiconnector_c_error_info child_err;
          yukiconnector_c_error_info_init(&child_err);
          if (yukiconnector_c_rule_driver_refresh(yukiconnector_c_borrow_rule_driver(rt1),
                                                  &child_err) != YUKICONNECTOR_C_OK) {
            _exit(11);
          }
        }
#endif
        _exit(0);
      }
      int wstatus = 0;
      C_CHECK(waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    }
    C_CHECK(yukiconnector_c_destroy(rt1, &err1) == YUKICONNECTOR_C_OK);
  }

  {
    struct custom_fork_bus bus;
    memset(&bus, 0, sizeof(bus));
    yukiconnector_c_fork_dispatcher disp;
    memset(&disp, 0, sizeof(disp));
    disp.struct_size = sizeof(disp);
    disp.timeout_ms = 2000U;
    disp.context = &bus;
    disp.subscribe = bus_subscribe;
    disp.unsubscribe_and_drain = bus_unsubscribe;

    yukiconnector_c_config cfg;
    populate_base_config(&cfg, borrowed_linker);
    cfg.fork_dispatcher = &disp;

    yukiconnector_c_runtime* rt = NULL;
    yukiconnector_c_error_info err;
    yukiconnector_c_error_info_init(&err);
    C_CHECK(yukiconnector_c_create(&cfg, &rt, &err) == YUKICONNECTOR_C_OK && bus.subscribed == 1);

    bus.cbs.prepare(bus.cbs.context);
    bus.cbs.parent(bus.cbs.context);

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
    yukiconnector_c_plt_closure_hook chook;
    memset(&chook, 0xA5, sizeof(chook));
    yukiconnector_c_error_info perr;
    yukiconnector_c_error_info_init(&perr);
    const int32_t crc = yukiconnector_c_plt_install_closure_soname(
        &chook, "libnonexistent_yukiconnector_probe.so", "strlen", (void*)(uintptr_t)&bus_subscribe,
        NULL, 0U, &perr);
    C_CHECK(crc == YUKICONNECTOR_C_NOT_FOUND && perr.source == YUKICONNECTOR_C_SOURCE_PLT &&
            perr.raw_code == (int32_t)YUKIPLT_C_IMAGE_NOT_FOUND);
    C_CHECK(chook.active == 0 && chook.plt_handle.token == 0ULL && chook.slot == NULL);
    C_CHECK(yukiconnector_c_plt_uninstall_closure(&chook, &perr) == YUKICONNECTOR_C_OK);
#endif

    bus.in_flight = 1;
    bus.cbs.prepare(bus.cbs.context);
#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
    {
      yukiconnector_c_plt_closure_hook fhook;
      yukiconnector_c_error_info ferr;
      yukiconnector_c_error_info_init(&ferr);
      C_CHECK(yukiconnector_c_plt_install_closure_soname(
                  &fhook, "libnonexistent_yukiconnector_probe.so", "strlen",
                  (void*)(uintptr_t)&bus_subscribe, NULL, 0U,
                  &ferr) == YUKICONNECTOR_C_FORK_IN_PROGRESS);
    }
#endif
    C_CHECK(yukiconnector_c_destroy(rt, &err) == YUKICONNECTOR_C_OK && bus.subscribed == 0 &&
            bus.in_flight == 0);
  }

  {
    yukiconnector_c_config cfg;
    populate_base_config(&cfg, borrowed_linker);
    cfg.flags &= ~(uint32_t)YUKICONNECTOR_C_MANAGE_ATFORK;

    yukiconnector_c_runtime* rt = NULL;
    yukiconnector_c_error_info err;
    yukiconnector_c_error_info_init(&err);
    C_CHECK(yukiconnector_c_create(&cfg, &rt, &err) == YUKICONNECTOR_C_OK);

    C_CHECK(yukiconnector_c_prepare_fork(rt, &err) == YUKICONNECTOR_C_OK);
    C_CHECK(yukiconnector_c_destroy(rt, &err) == YUKICONNECTOR_C_FORK_IN_PROGRESS);
    const pid_t pid = fork();
    if (pid == 0) {
      if (yukiconnector_c_after_fork_child(rt, &err) != YUKICONNECTOR_C_OK) _exit(21);
      _exit(0);
    }
    C_CHECK(pid > 0 && yukiconnector_c_after_fork_parent(rt, &err) == YUKICONNECTOR_C_OK);
    int wstatus = 0;
    C_CHECK(waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

    const pid_t uncoord_pid = fork();
    if (uncoord_pid == 0) {
      if (yukiconnector_c_destroy(rt, &err) != YUKICONNECTOR_C_OK) _exit(22);
      _exit(0);
    }
    C_CHECK(uncoord_pid > 0 && waitpid(uncoord_pid, &wstatus, 0) == uncoord_pid &&
            WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    C_CHECK(yukiconnector_c_destroy(rt, &err) == YUKICONNECTOR_C_OK);
  }

  {
    struct custom_fork_bus bus;
    memset(&bus, 0, sizeof(bus));
    yukiconnector_c_fork_dispatcher disp;
    memset(&disp, 0, sizeof(disp));
    disp.struct_size = sizeof(disp);
    disp.timeout_ms = 2000U;
    disp.context = &bus;
    disp.subscribe = bus_subscribe;
    disp.unsubscribe_and_drain = bus_unsubscribe;

    yukiconnector_c_config cfg;
    yukiconnector_c_config_init(&cfg);
    cfg.flags = YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER | YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER |
                YUKICONNECTOR_C_NO_OWNED_LINKER;

    yukiconnector_c_runtime* rt = NULL;
    yukiconnector_c_error_info err;
    yukiconnector_c_error_info_init(&err);
    C_CHECK(yukiconnector_c_create(&cfg, &rt, &err) == YUKICONNECTOR_C_OK && rt != NULL);
#if YUKICONNECTOR_HAS_LINKER
    C_CHECK(yukiconnector_c_borrow_linker(rt) == NULL);
    C_CHECK(yukiconnector_c_attach_linker(rt, (yukilinker_c_runtime*)borrowed_linker, NULL, &err) ==
            YUKICONNECTOR_C_OK);
    C_CHECK(yukiconnector_c_borrow_linker(rt) == (yukilinker_c_runtime*)borrowed_linker);
#endif
    C_CHECK(yukiconnector_c_enable_atfork(rt, &disp, &err) == YUKICONNECTOR_C_OK &&
            bus.subscribed == 1);
    C_CHECK(yukiconnector_c_enable_atfork(rt, &disp, &err) == YUKICONNECTOR_C_OK);
    {
      yukiconnector_c_fork_dispatcher mismatch_disp = disp;
      mismatch_disp.timeout_ms = 3500U;
      C_CHECK(yukiconnector_c_enable_atfork(rt, &mismatch_disp, &err) ==
              YUKICONNECTOR_C_ALREADY_ACTIVE);
    }
    {
      const pid_t raw_child = fork();
      C_CHECK(raw_child >= 0);
      if (raw_child == 0) {
        if (yukiconnector_c_fork_ready(rt, &err) != YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE) {
          _exit(25);
        }
        if (yukiconnector_c_enable_atfork(rt, &disp, &err) !=
            YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE) {
          _exit(26);
        }
        _exit(0);
      }
      int raw_status = 0;
      C_CHECK(waitpid(raw_child, &raw_status, 0) == raw_child && WIFEXITED(raw_status) &&
              WEXITSTATUS(raw_status) == 0);
    }
    bus.cbs.prepare(bus.cbs.context);
    C_CHECK(yukiconnector_c_fork_ready(rt, &err) == YUKICONNECTOR_C_OK);
    bus.cbs.parent(bus.cbs.context);
    C_CHECK(yukiconnector_c_disable_atfork(rt, &err) == YUKICONNECTOR_C_OK && bus.subscribed == 0);
#if YUKICONNECTOR_HAS_LINKER
    C_CHECK(yukiconnector_c_detach_linker(rt, &err) == YUKICONNECTOR_C_OK);
    C_CHECK(yukiconnector_c_borrow_linker(rt) == NULL);
#endif
    C_CHECK(yukiconnector_c_destroy(rt, &err) == YUKICONNECTOR_C_OK);
  }

#if YUKICONNECTOR_HAS_IHOOK
  {
    void* orig = (void*)(uintptr_t)0x1234U;
    yukiihook_c_hook* ih = (yukiihook_c_hook*)(uintptr_t)0x5678U;
    yukiconnector_c_error_info err;
    yukiconnector_c_error_info_init(&err);
    C_CHECK(yukiconnector_c_inline_install(NULL, (void*)(uintptr_t)&bus_subscribe, NULL, &orig, &ih,
                                           &err) == YUKICONNECTOR_C_NULL_POINTER);
    C_CHECK(orig == NULL && ih == NULL && err.source == YUKICONNECTOR_C_SOURCE_IHOOK &&
            err.raw_code == YUKIIHOOK_C_NULL_POINTER && err.stage == YUKIIHOOK_C_STAGE_VALIDATE);

    yukiihook_c_install_options bad_opts;
    memset(&bad_opts, 0, sizeof(bad_opts));
    bad_opts.struct_size = 4U;
    C_CHECK(yukiconnector_c_inline_install((void*)(uintptr_t)&bus_subscribe,
                                           (void*)(uintptr_t)&bus_unsubscribe, &bad_opts, &orig,
                                           &ih, &err) == YUKICONNECTOR_C_INVALID_ARGUMENT &&
            err.source == YUKICONNECTOR_C_SOURCE_CONNECTOR);

#if YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86
    C_CHECK(yukiconnector_c_register_unwind_provider(NULL, &err) == YUKICONNECTOR_C_NULL_POINTER &&
            err.source == YUKICONNECTOR_C_SOURCE_IHOOK && err.raw_code == YUKIIHOOK_C_NULL_POINTER);
    yukiihook_c_unwind_provider bad_unw;
    memset(&bad_unw, 0, sizeof(bad_unw));
    bad_unw.struct_size = sizeof(bad_unw);
    bad_unw.version = YUKIIHOOK_C_UNWIND_PROVIDER_VERSION;
    C_CHECK(yukiconnector_c_register_unwind_provider(&bad_unw, &err) ==
                YUKICONNECTOR_C_INVALID_ARGUMENT &&
            err.source == YUKICONNECTOR_C_SOURCE_IHOOK &&
            err.raw_code == YUKIIHOOK_C_INVALID_ARGUMENT);
#endif

    yukiihook_c_symbol_hook* sh = (yukiihook_c_symbol_hook*)(uintptr_t)0x5678U;
    if (yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_SYMBOL_HOOK)) {
      C_CHECK(yukiconnector_c_symbol_install(NULL, "strlen", (void*)(uintptr_t)&bus_subscribe, NULL,
                                             &orig, &sh, &err) == YUKICONNECTOR_C_NULL_POINTER &&
              sh == NULL && err.source == YUKICONNECTOR_C_SOURCE_IHOOK &&
              err.stage == YUKIIHOOK_C_STAGE_VALIDATE);
    } else {
      C_CHECK(yukiconnector_c_symbol_install(NULL, "strlen", (void*)(uintptr_t)&bus_subscribe, NULL,
                                             &orig, &sh,
                                             &err) == YUKICONNECTOR_C_FEATURE_DISABLED &&
              sh == NULL && err.source == YUKICONNECTOR_C_SOURCE_IHOOK);
    }

#if YUKIIHOOK_ARCH_SUPPORTED
#if !defined(YUKICONNECTOR_TEST_SHARED)
    yukiihook_c_install_options iopts;
    yukiihook_c_install_options_init(&iopts);
    iopts.pre_publish_trampoline_slot = &g_c_inline_orig;
    g_c_inline_orig = NULL;
#if defined(__arm__)
    const int baseline = yukiconnector_test_a32_fn(9);
    C_CHECK(yukiconnector_c_inline_install((void*)(uintptr_t)&yukiconnector_test_a32_fn,
                                           (void*)(uintptr_t)&c_inline_repl_a32, &iopts, &orig, &ih,
                                           &err) == YUKICONNECTOR_C_OK &&
            ih != NULL && orig != NULL && yukiconnector_test_a32_fn(9) == baseline + 10000);
    C_CHECK(yukiconnector_c_inline_uninstall(ih, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES, &err) ==
                YUKICONNECTOR_C_OK &&
            yukiconnector_test_a32_fn(9) == baseline);
    g_c_inline_orig = NULL;
    C_CHECK(yukiconnector_c_inline_chain_hook((void*)(uintptr_t)&yukiconnector_test_a32_fn,
                                              (void*)(uintptr_t)&c_inline_repl_a32, &iopts,
                                              &g_c_inline_orig, &err) == YUKICONNECTOR_C_OK &&
            yukiconnector_test_a32_fn(9) == baseline + 10000);
    C_CHECK(yukiconnector_c_inline_chain_unhook(
                (void*)(uintptr_t)&yukiconnector_test_a32_fn, (void*)(uintptr_t)&c_inline_repl_a32,
                YUKIIHOOK_C_UNHOOK_RESTORE_BYTES, &err) == YUKICONNECTOR_C_OK &&
            yukiconnector_test_a32_fn(9) == baseline);
#else
    const int baseline = yukiconnector_test_file_backed_add(9, 4);
    C_CHECK(yukiconnector_c_inline_install((void*)(uintptr_t)&yukiconnector_test_file_backed_add,
                                           (void*)(uintptr_t)&c_inline_repl_add, &iopts, &orig, &ih,
                                           &err) == YUKICONNECTOR_C_OK &&
            ih != NULL && orig != NULL &&
            yukiconnector_test_file_backed_add(9, 4) == baseline + 10000);
    C_CHECK(yukiconnector_c_inline_uninstall(ih, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES, &err) ==
                YUKICONNECTOR_C_OK &&
            yukiconnector_test_file_backed_add(9, 4) == baseline);
    g_c_inline_orig = NULL;
    C_CHECK(yukiconnector_c_inline_chain_hook((void*)(uintptr_t)&yukiconnector_test_file_backed_add,
                                              (void*)(uintptr_t)&c_inline_repl_add, &iopts,
                                              &g_c_inline_orig, &err) == YUKICONNECTOR_C_OK &&
            yukiconnector_test_file_backed_add(9, 4) == baseline + 10000);
    C_CHECK(yukiconnector_c_inline_chain_unhook(
                (void*)(uintptr_t)&yukiconnector_test_file_backed_add,
                (void*)(uintptr_t)&c_inline_repl_add, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                &err) == YUKICONNECTOR_C_OK &&
            yukiconnector_test_file_backed_add(9, 4) == baseline);
#endif
#endif
    yukiihook_c_linker_monitor_shutdown();
    if (under_qemu) {
      yukiihook_c_drain_retired(1);
      C_CHECK(yukiihook_c_set_backend(NULL) == YUKIIHOOK_C_SUCCESS);
    }
    yukiihook_c_clear_records();
    C_CHECK(yukiconnector_c_inline_drain_and_check_idle(1) == 1);
#if YUKICONNECTOR_HAS_LINKER
    {
      yukiconnector_c_config mcfg;
      populate_base_config(&mcfg, borrowed_linker);
      mcfg.flags = YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER | YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER;
      yukiihook_c_patch_backend mbe;
      if (under_qemu) {
        memset(&mbe, 0, sizeof(mbe));
        mbe.struct_size = sizeof(mbe);
        mbe.kind = YUKIIHOOK_C_BACKEND_KERNEL;
        mbe.patch_checked = c_qemu_patch_checked;
        mbe.capabilities = YUKIIHOOK_C_BACKEND_CAP_NO_USERSPACE_QUIESCE;
        mcfg.patch_backend = &mbe;
      }
      yukiconnector_c_runtime* mrt = NULL;
      yukiconnector_c_error_info merr;
      yukiconnector_c_error_info_init(&merr);
      C_CHECK(yukiconnector_c_create(&mcfg, &mrt, &merr) == YUKICONNECTOR_C_OK && mrt != NULL);
      const int has_recorder = yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_FLIGHT_RECORDER);
      if (has_recorder) {
        C_CHECK(yukiihook_c_set_record_capacity(16U) == YUKIIHOOK_C_SUCCESS);
      } else {
        C_CHECK(yukiihook_c_set_record_capacity(16U) == YUKIIHOOK_C_FEATURE_DISABLED);
      }
      void* bad_orig = NULL;
      yukiihook_c_hook* bad_hook = NULL;
      C_CHECK(yukiconnector_c_inline_install(NULL, (void*)(uintptr_t)&bus_subscribe, NULL,
                                             &bad_orig, &bad_hook,
                                             &merr) == YUKICONNECTOR_C_NULL_POINTER);
      C_CHECK(yukiconnector_c_inline_chain_unhook(NULL, (void*)(uintptr_t)&bus_subscribe,
                                                  YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                                                  &merr) == YUKICONNECTOR_C_NULL_POINTER);
      yukiihook_c_flight_record recs[4];
      size_t before_n = 0U;
      if (has_recorder) {
        C_CHECK(yukiihook_c_get_records(recs, 4U, &before_n) == YUKIIHOOK_C_SUCCESS &&
                before_n >= 1U);
      }
      C_CHECK(yukiconnector_c_detach_linker(mrt, &merr) == YUKICONNECTOR_C_OK);
      if (has_recorder) {
        size_t after_detach_n = 0U;
        C_CHECK(yukiihook_c_get_records(recs, 4U, &after_detach_n) == YUKIIHOOK_C_SUCCESS &&
                after_detach_n >= before_n);
      }
      C_CHECK(yukiconnector_c_destroy(mrt, &merr) == YUKICONNECTOR_C_OK);
      if (has_recorder) {
        size_t after_destroy_n = 0U;
        C_CHECK(yukiihook_c_get_records(recs, 4U, &after_destroy_n) == YUKIIHOOK_C_SUCCESS &&
                after_destroy_n >= before_n);
      }
      yukiihook_c_linker_monitor_info minfo;
      memset(&minfo, 0, sizeof(minfo));
      minfo.struct_size = sizeof(minfo);
      if (yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_SYMBOL_HOOK)) {
        C_CHECK(yukiihook_c_get_linker_monitor_info(&minfo) == YUKIIHOOK_C_SUCCESS &&
                minfo.native_hooks_mask == 0U &&
                minfo.mode != YUKIIHOOK_C_LINKER_MONITOR_NATIVE_ACTIVE);
      } else {
        C_CHECK(yukiihook_c_get_linker_monitor_info(&minfo) == YUKIIHOOK_C_FEATURE_DISABLED);
      }
      yukiihook_c_clear_records();
      C_CHECK(yukiconnector_c_inline_drain_and_check_idle(1) == 1);
    }
#endif
#endif
  }
#endif

#if YUKICONNECTOR_HAS_IHOOK
  {
    yukiihook_c_pool_policy pol;
    memset(&pol, 0, sizeof(pol));
    pol.struct_size = sizeof(pol);
    C_CHECK(yukiihook_c_get_pool_policy(&pol) == YUKIIHOOK_C_SUCCESS);
#if defined(YUKICONNECTOR_TEST_EXPECT_VMA_NAMING)
    C_CHECK(pol.name_vmas == (uint32_t)YUKICONNECTOR_TEST_EXPECT_VMA_NAMING);
#endif
  }
#endif

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
  {
    yukiihook_c_image_view bad_view;
    C_CHECK(yukiconnector_c_view_from_plt_image(NULL, "libc.so", YUKIIHOOK_C_IMAGE_FLAG_SYSTEM,
                                                &bad_view) == YUKICONNECTOR_C_NULL_POINTER);
    yukiplt_c_image zero_img;
    memset(&zero_img, 0, sizeof(zero_img));
    C_CHECK(yukiconnector_c_view_from_plt_image(&zero_img, "libc.so", YUKIIHOOK_C_IMAGE_FLAG_SYSTEM,
                                                &bad_view) == YUKICONNECTOR_C_INVALID_ARGUMENT);

    yukiplt_c_image plt_img;
    memset(&plt_img, 0, sizeof(plt_img));
#if !defined(YUKICONNECTOR_TEST_SHARED)
    const void* probe_addr = (const void*)(uintptr_t)&yukiconnector_test_file_backed_add;
    const char* probe_sym = "yukiconnector_test_file_backed_add";
    const char* probe_name = "libyukiconnector_test_target.so";
#else
    const void* probe_addr = (const void*)(uintptr_t)&strlen;
    const char* probe_sym = "strlen";
    const char* probe_name = "libc.so";
#endif
    C_CHECK(yukiplt_c_image_containing(probe_addr, &plt_img).code == YUKIPLT_C_SUCCESS);
    yukiihook_c_image_view view;
    C_CHECK(yukiconnector_c_view_from_plt_image(&plt_img, probe_name, YUKIIHOOK_C_IMAGE_FLAG_SYSTEM,
                                                &view) == YUKICONNECTOR_C_OK);

    yukiihook_c_symbol_info sym_info;
    memset(&sym_info, 0, sizeof(sym_info));
    sym_info.struct_size = sizeof(sym_info);
    yukiconnector_c_error_info resolve_err;
    yukiconnector_c_error_info_init(&resolve_err);
    C_CHECK(yukiconnector_c_resolve_image_symbol(&view, probe_sym, NULL, YUKIIHOOK_C_RESOLVE_DYNSYM,
                                                 &sym_info, &resolve_err) == YUKICONNECTOR_C_OK);
    C_CHECK(sym_info.address != NULL && resolve_err.status == YUKICONNECTOR_C_OK);
#if !defined(YUKICONNECTOR_TEST_SHARED)
    C_CHECK(((uintptr_t)sym_info.address & ~(uintptr_t)1U) ==
            ((uintptr_t)probe_addr & ~(uintptr_t)1U));
#endif
    yukiconnector_c_error_info_init(&resolve_err);
    C_CHECK(yukiconnector_c_resolve_image_symbol(&view, "yukiconnector_definitely_missing_sym_name",
                                                 NULL, YUKIIHOOK_C_RESOLVE_DYNSYM, &sym_info,
                                                 &resolve_err) == YUKICONNECTOR_C_NOT_FOUND &&
            resolve_err.source == YUKICONNECTOR_C_SOURCE_IHOOK);

    CHostEnumState enum_st;
    memset(&enum_st, 0, sizeof(enum_st));
    enum_st.want_name = probe_sym;
#if !defined(YUKICONNECTOR_TEST_SHARED)
    enum_st.expected_addr = probe_addr;
#endif
    yukiconnector_c_error_info_init(&resolve_err);
    C_CHECK(yukiconnector_c_enumerate_image_symbols(NULL, YUKIIHOOK_C_RESOLVE_DYNSYM,
                                                    visit_c_host_sym_cb, &enum_st,
                                                    &resolve_err) == YUKICONNECTOR_C_NULL_POINTER &&
            resolve_err.source == YUKICONNECTOR_C_SOURCE_IHOOK);
    yukiconnector_c_error_info_init(&resolve_err);
    C_CHECK(yukiconnector_c_enumerate_image_symbols(
                &view, YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_NO_CACHE,
                visit_c_host_sym_cb, &enum_st, &resolve_err) == YUKICONNECTOR_C_OK &&
            resolve_err.status == YUKICONNECTOR_C_OK && enum_st.found == 1 && enum_st.count >= 1U);

    enum_st.found = 0;
    enum_st.count = 0U;
    enum_st.stop_after_one = 1;
    yukiconnector_c_error_info_init(&resolve_err);
    C_CHECK(yukiconnector_c_enumerate_image_symbols(
                &view, YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_NO_CACHE,
                visit_c_host_sym_cb, &enum_st, &resolve_err) == YUKICONNECTOR_C_OK &&
            enum_st.count == 1U);

    if (yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_SYMBOL_RESOLVER) == 1) {
      enum_st.found = 0;
      enum_st.count = 0U;
      enum_st.stop_after_one = 0;
      yukiconnector_c_error_info_init(&resolve_err);
      C_CHECK(yukiconnector_c_enumerate_image_symbols(
                  &view,
                  YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_SYMTAB |
                      YUKIIHOOK_C_RESOLVE_DEBUGDATA | YUKIIHOOK_C_RESOLVE_NO_CACHE,
                  visit_c_host_sym_cb, &enum_st, &resolve_err) == YUKICONNECTOR_C_OK &&
              enum_st.found == 1 && enum_st.count >= 1U);
    } else {
      yukiconnector_c_error_info_init(&resolve_err);
      C_CHECK(yukiconnector_c_enumerate_image_symbols(
                  &view, YUKIIHOOK_C_RESOLVE_SYMTAB, visit_c_host_sym_cb, &enum_st, &resolve_err) ==
                  YUKICONNECTOR_C_FEATURE_DISABLED &&
              resolve_err.source == YUKICONNECTOR_C_SOURCE_IHOOK);
    }
  }
#endif

#if YUKICONNECTOR_HAS_LINKER
  C_CHECK(yukilinker_c_runtime_destroy((yukilinker_c_runtime*)borrowed_linker) == 1U);
#endif
  return 0;
}

#if defined(YUKICONNECTOR_TEST_SHARED)
__attribute__((visibility("default"))) int yukiconnector_consumer_entry(void) {
  return run_c_host_checks();
}
#else
int main(void) {
  const int rc = run_c_host_checks();
  puts("PASS c_host");
  return rc;
}
#endif
