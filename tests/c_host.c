// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "yukiconnector.h"

#if YUKICONNECTOR_HAS_IHOOK && !defined(YUKICONNECTOR_TEST_SHARED)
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

#if !defined(YUKICONNECTOR_TEST_SHARED) && YUKICONNECTOR_HAS_IHOOK && YUKIIHOOK_ARCH_SUPPORTED
static void* g_c_inline_orig = NULL;

static uint8_t c_qemu_patch_checked(uintptr_t addr, const void* expected, const void* replacement,
                                    size_t len, uint32_t flags, void* ud) {
  return yukiihook_c_userspace_patch_checked(addr, expected, replacement, len,
                                             flags | YUKIIHOOK_C_PATCH_FLAG_QUIESCED, ud);
}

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

static int run_c_host_checks(void) {
  C_CHECK(yukiconnector_c_abi_version() == YUKICONNECTOR_C_ABI_VERSION);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_LINKER) == YUKICONNECTOR_HAS_LINKER);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_PLT) == YUKICONNECTOR_HAS_PLT);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_IHOOK) == YUKICONNECTOR_HAS_IHOOK);
  C_CHECK(yukiconnector_c_has_feature(YUKICONNECTOR_C_FEATURE_FORK_COORDINATOR) == 1);
  C_CHECK(strcmp(yukiconnector_c_status_name(YUKICONNECTOR_C_OK), "YUKICONNECTOR_C_OK") == 0);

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

#if !defined(YUKICONNECTOR_TEST_SHARED) && YUKIIHOOK_ARCH_SUPPORTED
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
    if (under_qemu) {
      yukiihook_c_drain_retired(1);
      C_CHECK(yukiihook_c_set_backend(NULL) == YUKIIHOOK_C_SUCCESS);
    }
    C_CHECK(yukiconnector_c_inline_drain_and_check_idle(1) == 1);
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
