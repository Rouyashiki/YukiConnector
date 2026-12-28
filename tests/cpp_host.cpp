// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "yukiconnector.hpp"
#if YUKICONNECTOR_HAS_LINKER
#include <android/dlext.h>
#endif

#if !defined(YUKICONNECTOR_TEST_SHARED)
extern "C" int yukiconnector_test_file_backed_add(int a, int b);
#if defined(__arm__)
extern "C" int yukiconnector_test_a32_fn(int x);
#endif
#endif

#define TEST_CHECK(cond)                                                              \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                   \
    }                                                                                 \
  } while (false)

namespace {

using AddFn = int (*)(int, int);
using UnaryFn = int (*)(int);
using GetCtorResFn = int (*)();
using StrlenFn = size_t (*)(const char*);
using GetCtorStrlenFn = size_t (*)();

template <typename Fn>
void* fn_to_void(Fn fn) noexcept {
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(fn));
}

#if !defined(YUKICONNECTOR_TEST_SHARED)

#if YUKICONNECTOR_HAS_PLT
void* open_fixture_dso(const char* base_name, const char* explicit_path = nullptr) {
  if (explicit_path != nullptr && explicit_path[0] != '\0') {
    if (void* h = dlopen(explicit_path, RTLD_NOW)) return h;
  }
  if (void* h = dlopen(base_name, RTLD_NOW)) return h;
  char rel[256]{};
  std::snprintf(rel, sizeof(rel), "./%s", base_name);
  if (void* h = dlopen(rel, RTLD_NOW)) return h;

  char exe_path[512]{};
  const ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1U);
  if (len > 0) {
    exe_path[len] = '\0';
    if (char* slash = std::strrchr(exe_path, '/')) {
      *slash = '\0';
      char cand[1024]{};
      std::snprintf(cand, sizeof(cand), "%s/%s", exe_path, base_name);
      return dlopen(cand, RTLD_NOW);
    }
  }
  return nullptr;
}
#endif

#if YUKICONNECTOR_HAS_IHOOK
bool running_under_qemu_linux_user() {
  if (std::getenv("YUKIIHOOK_UNDER_QEMU") != nullptr) return true;
  DIR* dir = opendir("/proc/self/task");
  if (dir == nullptr) return false;
  unsigned total = 0U;
  bool saw_qemu_comm = false;
  while (const dirent* ent = readdir(dir)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    ++total;
    char path[300]{}, comm[64]{};
    std::snprintf(path, sizeof(path), "/proc/self/task/%.64s/comm", ent->d_name);
    if (FILE* f = std::fopen(path, "r")) {
      if (std::fgets(comm, sizeof(comm), f) != nullptr && std::strncmp(comm, "qemu-", 5U) == 0) {
        saw_qemu_comm = true;
      }
      std::fclose(f);
    }
  }
  closedir(dir);
  return total > 1U && saw_qemu_comm;
}

#if YUKIIHOOK_ARCH_SUPPORTED
#if defined(__arm__)
yukiihook::OriginalSlot<UnaryFn> g_fwd_inline_orig;
yukiihook::OriginalSlot<UnaryFn> g_fwd_chain_next;
__attribute__((noinline)) int fwd_inline_repl_a32(int x) {
  return g_fwd_inline_orig.load()(x) + 600;
}
__attribute__((noinline)) int fwd_chain_repl_a32(int x) { return g_fwd_chain_next.load()(x) + 90; }
#else
yukiihook::OriginalSlot<AddFn> g_fwd_inline_orig;
yukiihook::OriginalSlot<AddFn> g_fwd_chain_next;
__attribute__((noinline)) int fwd_inline_repl_add(int a, int b) {
  return g_fwd_inline_orig.load()(a, b) + 600;
}
__attribute__((noinline)) int fwd_chain_repl_add(int a, int b) {
  return g_fwd_chain_next.load()(a, b) + 90;
}
#endif
#endif

void test_ihook_convenience_forwarding() {
  yukiconnector::Runtime inactive_rt;
  const auto inact_res = inactive_rt.hook_inline(reinterpret_cast<void*>(uintptr_t{0x1000U}),
                                                 reinterpret_cast<void*>(uintptr_t{0x2000U}));
  TEST_CHECK(!inact_res.ok() && inact_res.error.status == yukiconnector::Status::kNotActive &&
             inact_res.error.source == yukiconnector::ErrorSource::kConnector);
  const auto inact_sym =
      inactive_rt.hook_symbol("libc.so", "strlen", reinterpret_cast<void*>(uintptr_t{0x2000U}));
  TEST_CHECK(!inact_sym.ok() && inact_sym.error.status == yukiconnector::Status::kNotActive);
#if YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86
  const auto inact_unw = inactive_rt.register_unwind_provider();
  TEST_CHECK(!inact_unw.ok() && inact_unw.status == yukiconnector::Status::kNotActive &&
             inact_unw.source == yukiconnector::ErrorSource::kConnector);
  yukiihook_c_unwind_provider bad_unw{};
  bad_unw.struct_size = 4U;
  const auto bad_unw_res = yukiconnector::register_unwind_provider(bad_unw);
  TEST_CHECK(!bad_unw_res.ok() && bad_unw_res.status == yukiconnector::Status::kInvalidArgument &&
             bad_unw_res.source == yukiconnector::ErrorSource::kIhook &&
             bad_unw_res.raw_code == YUKIIHOOK_C_INVALID_ARGUMENT);
  yukiconnector::Config unw_cfg{};
  unw_cfg.flags = YUKICONNECTOR_C_NO_OWNED_LINKER;
  yukiconnector::Runtime unw_rt;
  TEST_CHECK(unw_rt.init(unw_cfg).ok());
  const auto ok_unw = unw_rt.register_unwind_provider();
  TEST_CHECK(ok_unw.ok() && ok_unw.source == yukiconnector::ErrorSource::kNone);
  TEST_CHECK(yukiconnector::register_unwind_provider().ok());
  TEST_CHECK(unw_rt.shutdown().ok());
#endif

  const auto null_res =
      yukiconnector::inline_install(nullptr, reinterpret_cast<void*>(uintptr_t{0x2000U}));
  TEST_CHECK(!null_res.ok() && null_res.error.status == yukiconnector::Status::kNullPointer &&
             null_res.error.source == yukiconnector::ErrorSource::kIhook &&
             null_res.error.stage == YUKIIHOOK_C_STAGE_VALIDATE);

#if YUKIIHOOK_ARCH_SUPPORTED
  g_fwd_inline_orig.clear();
  g_fwd_chain_next.clear();
#if defined(__arm__)
  {
    auto h = yukiconnector::inline_install(yukiconnector_test_a32_fn, fwd_inline_repl_a32,
                                           &g_fwd_inline_orig);
    TEST_CHECK(h.ok() && yukiconnector_test_a32_fn(5) == 618);
    TEST_CHECK(h.value.uninstall() == yukiihook::Error::kSuccess &&
               yukiconnector_test_a32_fn(5) == 18);
  }
  {
    auto cn = yukiconnector::inline_chain_add(yukiconnector_test_a32_fn, fwd_chain_repl_a32,
                                              &g_fwd_chain_next);
    TEST_CHECK(cn.ok() && yukiconnector_test_a32_fn(5) == 108);
    TEST_CHECK(cn.value.unhook() == yukiihook::Error::kSuccess &&
               yukiconnector_test_a32_fn(5) == 18);
  }
#else
  {
    auto h = yukiconnector::inline_install(yukiconnector_test_file_backed_add, fwd_inline_repl_add,
                                           &g_fwd_inline_orig);
    TEST_CHECK(h.ok() && yukiconnector_test_file_backed_add(3, 4) == 607);
    TEST_CHECK(h.value.uninstall() == yukiihook::Error::kSuccess &&
               yukiconnector_test_file_backed_add(3, 4) == 7);
  }
  {
    auto cn = yukiconnector::inline_chain_add(yukiconnector_test_file_backed_add,
                                              fwd_chain_repl_add, &g_fwd_chain_next);
    TEST_CHECK(cn.ok() && yukiconnector_test_file_backed_add(3, 4) == 97);
    TEST_CHECK(cn.value.unhook() == yukiihook::Error::kSuccess &&
               yukiconnector_test_file_backed_add(3, 4) == 7);
  }
#endif
  yukiihook::drain_retired(true);
#endif
#if YUKICONNECTOR_HAS_IHOOK
  {
    yukiihook_c_pool_policy pol{};
    pol.struct_size = sizeof(pol);
    TEST_CHECK(yukiihook_c_get_pool_policy(&pol) == YUKIIHOOK_C_SUCCESS);
#if defined(YUKICONNECTOR_TEST_EXPECT_VMA_NAMING)
    TEST_CHECK(pol.name_vmas == static_cast<uint32_t>(YUKICONNECTOR_TEST_EXPECT_VMA_NAMING));
#endif
  }
#endif
#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
  {
    yukiplt_c_image plt_img{};
#if !defined(YUKICONNECTOR_TEST_SHARED)
    const void* probe_addr = fn_to_void(&yukiconnector_test_file_backed_add);
    const char* probe_sym = "yukiconnector_test_file_backed_add";
    const char* probe_name = "libyukiconnector_test_target.so";
#else
    const void* probe_addr = fn_to_void(&strlen);
    const char* probe_sym = "strlen";
    const char* probe_name = "libc.so";
#endif
    TEST_CHECK(yukiplt_c_image_containing(probe_addr, &plt_img).code == YUKIPLT_C_SUCCESS);
    auto view_res = yukiconnector::view_from_plt_image(plt_img, probe_name);
    TEST_CHECK(view_res.ok());
    auto sym_res = yukiconnector::resolve_image_symbol(view_res.value, probe_sym);
    TEST_CHECK(sym_res.ok() && sym_res.value.address != nullptr);
#if !defined(YUKICONNECTOR_TEST_SHARED)
    TEST_CHECK((reinterpret_cast<uintptr_t>(sym_res.value.address) & ~uintptr_t{1}) ==
               (reinterpret_cast<uintptr_t>(probe_addr) & ~uintptr_t{1}));
#endif
    auto miss_res =
        yukiconnector::resolve_image_symbol(view_res.value, "yukiconnector_missing_export_symbol");
    TEST_CHECK(!miss_res.ok() && miss_res.error.status == yukiconnector::Status::kNotFound &&
               miss_res.error.source == yukiconnector::ErrorSource::kIhook);

    bool enum_found = false;
    size_t enum_count = 0U;
    auto enum_err = yukiconnector::enumerate_image_symbols(
        view_res.value,
        [&](const yukiihook_c_symbol_info& info, const char* name, const char*) noexcept {
          ++enum_count;
          if (std::strcmp(name, probe_sym) == 0) {
            TEST_CHECK(info.address != nullptr);
#if !defined(YUKICONNECTOR_TEST_SHARED)
            TEST_CHECK((reinterpret_cast<uintptr_t>(info.address) & ~uintptr_t{1}) ==
                       (reinterpret_cast<uintptr_t>(probe_addr) & ~uintptr_t{1}));
#endif
            enum_found = true;
          }
          return true;
        },
        YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_NO_CACHE);
    TEST_CHECK(enum_err.ok() && enum_found && enum_count >= 1U);

    size_t stop_count = 0U;
    auto stop_err = yukiconnector::enumerate_image_symbols(
        view_res.value,
        [&](const yukiihook_c_symbol_info&, const char*, const char*) noexcept {
          ++stop_count;
          return false;
        },
        YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_NO_CACHE);
    TEST_CHECK(stop_err.ok() && stop_count == 1U);

    auto bad_enum_err = yukiconnector::enumerate_image_symbols(
        view_res.value,
        [](const yukiihook_c_symbol_info&, const char*, const char*) noexcept { return true; },
        YUKIIHOOK_C_RESOLVE_ALLOW_CLONE_SUFFIX);
    TEST_CHECK(!bad_enum_err.ok() &&
               bad_enum_err.status == yukiconnector::Status::kInvalidArgument &&
               bad_enum_err.source == yukiconnector::ErrorSource::kIhook);

    if (yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_SYMBOL_RESOLVER) == 1) {
      bool ext_found = false;
      auto ext_err = yukiconnector::enumerate_image_symbols(
          view_res.value,
          [&](const yukiihook_c_symbol_info& info, const char* name, const char*) noexcept {
            if (std::strcmp(name, probe_sym) == 0 && info.address != nullptr) {
              ext_found = true;
              return false;
            }
            return true;
          },
          YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_SYMTAB | YUKIIHOOK_C_RESOLVE_DEBUGDATA |
              YUKIIHOOK_C_RESOLVE_NO_CACHE);
      TEST_CHECK(ext_err.ok() && ext_found);
    }
  }
#endif
}

void test_dispatcher_timeout_inheritance_in_child() {
  const pid_t pid = fork();
  TEST_CHECK(pid >= 0);
  if (pid == 0) {
    struct LocalBus {
      yukiconnector_c_fork_callbacks cbs{};
    } bus{};
    yukiconnector_c_fork_dispatcher disp{};
    disp.struct_size = sizeof(disp);
    disp.timeout_ms = 15U;
    disp.context = &bus;
    disp.subscribe = [](void* ctx, const yukiconnector_c_fork_callbacks* cbs,
                        uint64_t* out_sub) -> int {
      static_cast<LocalBus*>(ctx)->cbs = *cbs;
      *out_sub = 99ULL;
      return 0;
    };
    disp.unsubscribe_and_drain = [](void*, uint64_t) -> int { return 0; };

    yukiconnector::Config cfg{};
    cfg.flags = YUKICONNECTOR_C_MANAGE_ATFORK;
    cfg.fork_timeout_ms = 0U;
    cfg.fork_dispatcher = &disp;
    yukiconnector::Runtime rt;
    if (!rt.init(cfg).ok()) _exit(61);

    struct HoldState {
      std::atomic<bool> entered{false};
      std::atomic<bool> failed{false};
      std::atomic<bool> release{false};
    } hold{};
    pthread_t wtid{};
    if (pthread_create(
            &wtid, nullptr,
            [](void* raw) -> void* {
              auto* st = static_cast<HoldState*>(raw);
              (void)yukiihook_c_enumerate_symbols(
                  "libyukiconnector_test_target.so", YUKIIHOOK_C_RESOLVE_DYNSYM,
                  [](const yukiihook_c_symbol_info*, const char*, const char*, void* ud) -> int {
                    auto* s = static_cast<HoldState*>(ud);
                    s->entered.store(true, std::memory_order_release);
                    while (!s->release.load(std::memory_order_acquire)) usleep(1000);
                    return 0;
                  },
                  st);
              if (!st->entered.load(std::memory_order_acquire)) {
                st->failed.store(true, std::memory_order_release);
              }
              return nullptr;
            },
            &hold) != 0) {
      _exit(62);
    }
    while (!hold.entered.load(std::memory_order_acquire) &&
           !hold.failed.load(std::memory_order_acquire)) {
      usleep(1000);
    }
    if (hold.failed.load(std::memory_order_acquire)) {
      (void)pthread_join(wtid, nullptr);
      _exit(64);
    }

    bus.cbs.prepare(bus.cbs.context);
    const auto draining_ready = rt.fork_ready();
    yukiihook_c_fork_status fst{};
    fst.struct_size = sizeof(fst);
    const int32_t st_rc = yukiihook_c_get_fork_status(&fst);
    bus.cbs.parent(bus.cbs.context);
    hold.release.store(true, std::memory_order_release);
    (void)pthread_join(wtid, nullptr);
    const auto post_parent_ready = rt.fork_ready();
    const auto post_parent_enable = rt.enable_atfork(&disp);
    (void)rt.shutdown();

    if (draining_ready.status != yukiconnector::Status::kBusy || !post_parent_ready.ok() ||
        !post_parent_enable.ok() || st_rc != YUKIIHOOK_C_SUCCESS ||
        fst.phase != YUKIIHOOK_C_FORK_DRAINING || fst.reason != YUKIIHOOK_C_FORK_REASON_TIMEOUT) {
      _exit(63);
    }
    _exit(0);
  }
  int wstatus = 0;
  TEST_CHECK(waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}
#endif  // YUKICONNECTOR_HAS_IHOOK

#if YUKICONNECTOR_HAS_PLT
void* g_rule_originals[8]{};

__attribute__((noinline)) size_t rule_hooked_strlen(const char* s) {
  for (int i = 7; i >= 0; --i) {
    if (void* raw = yukiplt_c_load_original(&g_rule_originals[i]); raw != nullptr) {
      return reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(raw))(s) + 1000U;
    }
  }
  return std::strlen(s) + 1000U;
}

#if YUKICONNECTOR_HAS_IHOOK
yukiconnector::HybridHook* g_active_hybrid_strlen = nullptr;

__attribute__((noinline)) size_t hybrid_hooked_strlen(const char* s) {
  return g_active_hybrid_strlen->load_original<StrlenFn>()(s) + 2000U;
}

#if YUKIIHOOK_ARCH_SUPPORTED
yukiconnector::HybridHook* g_active_hybrid_add = nullptr;
#if defined(__arm__)
__attribute__((noinline)) int hybrid_hooked_a32(int x) {
  return g_active_hybrid_add->load_original<UnaryFn>()(x) + 3000;
}
#else
__attribute__((noinline)) int hybrid_hooked_add(int a, int b) {
  return g_active_hybrid_add->load_original<AddFn>()(a, b) + 3000;
}
#endif

__attribute__((noinline)) size_t plt_closure_strlen(const char* s) {
  const auto* bonus = yukiihook::current_hook_data<const size_t>();
  const auto orig = yukiihook::current_original<StrlenFn>();
  TEST_CHECK(bonus != nullptr && orig != nullptr && yukiihook::current_caller_address() != nullptr);
  return orig(s) + *bonus;
}
#endif
#endif

void test_runtime_rules_and_slot_bridges() {
  for (auto& s : g_rule_originals) s = nullptr;

#if YUKICONNECTOR_HAS_LINKER
  yukiconnector::RuleDriver standalone_drv;
  TEST_CHECK(standalone_drv.init().ok() && standalone_drv.active());
  yukiconnector::RuleDriverView rules = standalone_drv.view();
#else
  yukiconnector::Config cfg{};
  cfg.flags = YUKICONNECTOR_C_MANAGE_PLT_RULES | YUKICONNECTOR_C_MANAGE_ATFORK;
  yukiconnector::Runtime rt;
  TEST_CHECK(rt.init(cfg).ok() && rt.active() && rt.raw_plt_rules() != nullptr);
  yukiconnector::RuleDriverView rules = rt.rules();
#endif

  yukiplt_c_image_selector img_sel{};
  img_sel.struct_size = sizeof(img_sel);
  img_sel.match = YUKIPLT_C_IMAGE_BASENAME;
  img_sel.name = "libyukiconnector_dlopen_target.so";
  const yukiplt_c_function_selector fn_sel = YUKIPLT_C_FUNCTION_SELECTOR("strlen");

  const auto rule_res =
      rules.add_function_rule(img_sel, fn_sel, rule_hooked_strlen, g_rule_originals, 8U);
  TEST_CHECK(rule_res.ok() && rule_res.value != 0ULL);

  yukiplt_c_rules_statistics stats{};
  TEST_CHECK(yukiplt_c_rules_get_statistics(rules.raw_rules(), &stats).code == YUKIPLT_C_SUCCESS &&
             stats.active_rules == 1U);

  bool manual_sync = true;
#if YUKICONNECTOR_HAS_IHOOK
  bool observer_receives_events = false;
  yukiihook_c_linker_monitor_info minfo{};
  minfo.struct_size = sizeof(minfo);
  if (yukiihook_c_get_linker_monitor_info(&minfo) == YUKIIHOOK_C_SUCCESS) {
    if (minfo.mode == YUKIIHOOK_C_LINKER_MONITOR_NATIVE_ACTIVE) {
      manual_sync = false;
      observer_receives_events = true;
    } else if (minfo.mode == YUKIIHOOK_C_LINKER_MONITOR_PROVIDER_ONLY ||
               minfo.mode == YUKIIHOOK_C_LINKER_MONITOR_UNAVAILABLE) {
      observer_receives_events = true;
    }
  }
#endif

  void* h1 = open_fixture_dso("libyukiconnector_dlopen_target.so");
  TEST_CHECK(h1 != nullptr);
  if (manual_sync) TEST_CHECK(rules.refresh().ok());

  auto measure_fn = reinterpret_cast<StrlenFn>(
      reinterpret_cast<uintptr_t>(dlsym(h1, "yukiconnector_dlopen_measure_str")));
  TEST_CHECK(measure_fn != nullptr && measure_fn("hello") == 1005U);

  yukiplt_c_image h1_sys_img{};
  if (manual_sync) {
    TEST_CHECK(yukiplt_c_image_from_soname("libyukiconnector_dlopen_target.so", &h1_sys_img).code ==
               YUKIPLT_C_SUCCESS);
  }
  TEST_CHECK(dlclose(h1) == 0);
  if (manual_sync) {
#if YUKICONNECTOR_HAS_IHOOK
    if (observer_receives_events) {
      yukiihook_c_image_view unmapped_view{};
      unmapped_view.struct_size = sizeof(unmapped_view);
      unmapped_view.load_bias = h1_sys_img.load_bias;
      unmapped_view.program_headers = h1_sys_img.program_headers;
      unmapped_view.program_header_count = h1_sys_img.program_header_count;
      unmapped_view.name = "libyukiconnector_dlopen_target.so";
      TEST_CHECK(yukiihook_c_notify_image_event(YUKIIHOOK_C_IMAGE_EVENT_UNMAPPED, &unmapped_view) ==
                 YUKIIHOOK_C_SUCCESS);
    } else {
      TEST_CHECK(rules.release_image(h1_sys_img).ok() && rules.prune_history().ok());
    }
#else
    TEST_CHECK(rules.release_image(h1_sys_img).ok() && rules.prune_history().ok());
#endif
  }

  void* h2 = open_fixture_dso("libyukiconnector_dlopen_target.so");
  TEST_CHECK(h2 != nullptr);
  if (manual_sync) TEST_CHECK(rules.refresh().ok());
  auto measure_fn2 = reinterpret_cast<StrlenFn>(
      reinterpret_cast<uintptr_t>(dlsym(h2, "yukiconnector_dlopen_measure_str")));
  TEST_CHECK(measure_fn2 != nullptr && measure_fn2("world") == 1005U);

  TEST_CHECK(rules.remove_rule(rule_res.value).ok() && measure_fn2("world") == 5U);

  yukiplt_c_image dl_img{};
  TEST_CHECK(yukiplt_c_image_from_soname("libyukiconnector_dlopen_target.so", &dl_img).code ==
             YUKIPLT_C_SUCCESS);

#if YUKICONNECTOR_HAS_IHOOK
  void* real_strlen = dlsym(RTLD_DEFAULT, "strlen");
  TEST_CHECK(real_strlen != nullptr);
  uint8_t strlen_before[8]{};
  std::memcpy(
      strlen_before,
      reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(real_strlen) & ~uintptr_t{1}),
      sizeof(strlen_before));

  yukiconnector::HybridHook hybrid_plt;
  yukiihook::OriginalSlot<StrlenFn> plt_pre_pub;
  yukiihook::InstallOptions plt_opts{};
  plt_opts.pre_publish_trampoline_slot = plt_pre_pub.output_address();
  g_active_hybrid_strlen = &hybrid_plt;
  TEST_CHECK(
      hybrid_plt.install(&dl_img, &fn_sel, real_strlen, hybrid_hooked_strlen, nullptr, 0U, plt_opts)
          .ok());
  TEST_CHECK(hybrid_plt.is_plt() && plt_pre_pub.load() != nullptr && measure_fn2("abcd") == 2004U);
  TEST_CHECK(
      hybrid_plt.install(&dl_img, &fn_sel, real_strlen, hybrid_hooked_strlen, nullptr, 0U, plt_opts)
              .status == yukiconnector::Status::kAlreadyActive &&
      measure_fn2("abcd") == 2004U);
  TEST_CHECK(std::memcmp(strlen_before,
                         reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(real_strlen) &
                                                       ~uintptr_t{1}),
                         sizeof(strlen_before)) == 0);
  TEST_CHECK(hybrid_plt.uninstall().ok() && measure_fn2("abcd") == 4U &&
             hybrid_plt.load_original<StrlenFn>() != nullptr);
  g_active_hybrid_strlen = nullptr;

  {
    const yukiplt_c_function_selector missing_sym_probe =
        YUKIPLT_C_FUNCTION_SELECTOR("yukiconnector_nonexistent_plt_sym");
    yukiconnector::HybridHook hybrid_fail;
    yukiihook::OriginalSlot<StrlenFn> fail_pre_pub;
    yukiihook::InstallOptions fail_opts{};
    fail_opts.pre_publish_trampoline_slot = fail_pre_pub.output_address();
    TEST_CHECK(!hybrid_fail
                    .install(&dl_img, &missing_sym_probe, nullptr, hybrid_hooked_strlen, nullptr,
                             0U, fail_opts)
                    .ok() &&
               fail_pre_pub.load() == nullptr);
    TEST_CHECK(!hybrid_fail
                    .install(&dl_img, &missing_sym_probe, reinterpret_cast<void*>(uintptr_t{4}),
                             hybrid_hooked_strlen, nullptr, 0U, fail_opts)
                    .ok() &&
               fail_pre_pub.load() == nullptr);
  }

#if YUKIIHOOK_ARCH_SUPPORTED
  const yukiplt_c_function_selector missing_import =
      YUKIPLT_C_FUNCTION_SELECTOR("yukiconnector_nonexistent_plt_sym");
  yukiconnector::HybridHook hybrid_inline;
  yukiihook::InstallDiagnostics hdiag{};
  yukiihook::InstallOptions hopts{};
  hopts.diagnostics = &hdiag;
  g_active_hybrid_add = &hybrid_inline;
#if defined(__arm__)
  void* fb_target = fn_to_void(yukiconnector_test_a32_fn);
  void* fb_repl = fn_to_void(hybrid_hooked_a32);
#else
  void* fb_target = fn_to_void(yukiconnector_test_file_backed_add);
  void* fb_repl = fn_to_void(hybrid_hooked_add);
#endif
  TEST_CHECK(hybrid_inline.install(&dl_img, &missing_import, fb_target, fb_repl, nullptr, 0U, hopts)
                 .ok() &&
             hybrid_inline.is_inline());
#if defined(__arm__)
  TEST_CHECK(yukiconnector_test_a32_fn(5) == 3018);
#else
  TEST_CHECK(yukiconnector_test_file_backed_add(3, 4) == 3007);
#endif
  TEST_CHECK(hybrid_inline.uninstall().ok());
  g_active_hybrid_add = nullptr;

#if !defined(__arm__)
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void* opt_pages =
      mmap(nullptr, ps * 2U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  TEST_CHECK(opt_pages != MAP_FAILED &&
             mprotect(static_cast<uint8_t*>(opt_pages) + ps, ps, PROT_NONE) == 0);
  const size_t legacy_sz = offsetof(yukiihook_c_install_options, diagnostics);
  auto* tail_opts = reinterpret_cast<yukiihook_c_install_options*>(
      static_cast<uint8_t*>(opt_pages) + ps - legacy_sz);
  std::memset(tail_opts, 0, legacy_sz);
  tail_opts->struct_size = static_cast<uint32_t>(legacy_sz);
  tail_opts->flags = YUKIIHOOK_C_INSTALL_PREFER_RELATIVE;
  yukiconnector_c_hybrid_hook c_hybrid{};
  TEST_CHECK(yukiconnector_c_hybrid_install(&c_hybrid, &dl_img, &missing_import, fb_target,
                                            fn_to_void(+[](int a, int b) { return a + b + 4000; }),
                                            nullptr, 0U, tail_opts,
                                            nullptr) == YUKICONNECTOR_C_OK &&
             yukiconnector_test_file_backed_add(3, 4) == 4007 &&
             yukiconnector_c_hybrid_uninstall(&c_hybrid, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                                              nullptr) == YUKICONNECTOR_C_OK &&
             munmap(opt_pages, ps * 2U) == 0);
#endif

  if (yukiconnector::has_feature(yukiconnector::Feature::kPltClosure)) {
    size_t bonus_500 = 500U;
    yukiconnector::PltClosureHook chook;
    TEST_CHECK(chook
                   .install_soname("libyukiconnector_dlopen_target.so", "strlen",
                                   plt_closure_strlen, &bonus_500)
                   .ok());
    TEST_CHECK(chook
                   .install_soname("libyukiconnector_dlopen_target.so", "strlen",
                                   plt_closure_strlen, &bonus_500)
                   .status == yukiconnector::Status::kAlreadyActive);
    TEST_CHECK(measure_fn2("test") == 504U && chook.uninstall().ok() &&
               chook.load_original<StrlenFn>() != nullptr);
    {
      yukiconnector::PltClosureHook abandoned_probe;
      abandoned_probe.abandon();
      TEST_CHECK(abandoned_probe
                     .install_soname("libyukiconnector_dlopen_target.so", "strlen",
                                     plt_closure_strlen, &bonus_500)
                     .status == yukiconnector::Status::kAlreadyActive);
    }

    static yukiihook::OriginalSlot<StrlenFn> noexcept_slot;
    noexcept_slot.clear();
    yukiconnector::PltChain pchain;
    TEST_CHECK(pchain.create(dl_img, fn_sel).ok() && pchain.active() && pchain.slot() != nullptr);
    const auto n1 = pchain.add(
        +[](const char* s) noexcept -> size_t { return noexcept_slot.load()(s) + 300U; },
        &noexcept_slot);
    const auto n2 = pchain.add(
        +[](const char* s) noexcept -> size_t {
          return yukiihook::current_original<StrlenFn>()(s) + 10U;
        },
        nullptr);
    TEST_CHECK(n1.ok() && n2.ok() && measure_fn2("hello") == 315U);
    TEST_CHECK(pchain.remove(n2.value).ok() && pchain.remove(n1.value).ok() &&
               pchain.destroy().ok() && !pchain.active());

    if (yukiihook::has_feature(yukiihook::Feature::kInvocationListener)) {
      yukiconnector::PltListenerHub lhub;
      TEST_CHECK(lhub.create_soname("libyukiconnector_dlopen_target.so", "strlen").ok() &&
                 lhub.active() && lhub.slot() != nullptr);
      yukiihook::InvocationListener lspec{};
      lspec.on_enter = [](yukiihook_c_invocation_context* ctx) {
        ctx->invocation_data[0] = 0xabcdef01ULL;
        errno = EPERM;
      };
      lspec.on_leave = [](yukiihook_c_invocation_context* ctx) {
        TEST_CHECK(ctx->invocation_data[0] == 0xabcdef01ULL);
#if defined(__aarch64__)
        ctx->cpu_context->regs.arm64.x[0] += 70ULL;
#elif defined(__arm__)
        ctx->cpu_context->regs.arm32.r[0] += 70U;
#elif defined(__x86_64__) && !defined(__ILP32__)
        ctx->cpu_context->regs.x64.rax += 70ULL;
#elif defined(__i386__)
        ctx->cpu_context->regs.x86.eax += 70U;
#endif
        errno = EACCES;
      };
      const auto lnode = lhub.add(lspec);
      errno = ENOENT;
      TEST_CHECK(lnode.ok() && measure_fn2("test") == 74U && errno == ENOENT);
      TEST_CHECK(lhub.remove(lnode.value).ok() && lhub.destroy().ok() && !lhub.active());
    }

    size_t closure_rule_bonus = 700U;
    const auto cr1 =
        rules.add_closure_rule(img_sel, fn_sel, plt_closure_strlen, &closure_rule_bonus);
    yukiplt_c_image_selector peer_sel = img_sel;
    peer_sel.name = "libyukiconnector_dlopen_peer.so";
    const auto cr2 =
        rules.add_closure_rule(peer_sel, fn_sel, plt_closure_strlen, &closure_rule_bonus);
    TEST_CHECK(cr1.ok() && cr2.ok());
    void* h_peer = open_fixture_dso("libyukiconnector_dlopen_peer.so");
    TEST_CHECK(h_peer != nullptr && rules.refresh().ok());
    yukiplt_c_image peer_sys_img{};
    if (manual_sync) {
      TEST_CHECK(
          yukiplt_c_image_from_soname("libyukiconnector_dlopen_peer.so", &peer_sys_img).code ==
          YUKIPLT_C_SUCCESS);
    }
    auto peer_measure = reinterpret_cast<StrlenFn>(
        reinterpret_cast<uintptr_t>(dlsym(h_peer, "yukiconnector_dlopen_measure_str")));
    TEST_CHECK(peer_measure != nullptr && measure_fn2("abc") == 703U &&
               peer_measure("abcd") == 704U);
    TEST_CHECK(dlclose(h_peer) == 0);
    if (manual_sync) {
      TEST_CHECK(rules.release_image(peer_sys_img).ok() && rules.prune_history().ok());
    }
    void* h_peer2 = open_fixture_dso("libyukiconnector_dlopen_peer.so");
    TEST_CHECK(h_peer2 != nullptr && rules.refresh().ok());
    auto peer_measure2 = reinterpret_cast<StrlenFn>(
        reinterpret_cast<uintptr_t>(dlsym(h_peer2, "yukiconnector_dlopen_measure_str")));
    TEST_CHECK(peer_measure2 != nullptr && peer_measure2("abcde") == 705U);
    TEST_CHECK(rules.remove_rule(cr1.value).ok() && rules.remove_rule(cr2.value).ok());
    TEST_CHECK(dlclose(h_peer2) == 0);
  } else {
    size_t bonus_500 = 500U;
    yukiconnector::PltClosureHook chook;
    TEST_CHECK(chook
                   .install_soname("libyukiconnector_dlopen_target.so", "strlen",
                                   plt_closure_strlen, &bonus_500)
                   .status == yukiconnector::Status::kFeatureDisabled);
  }
#endif
#endif

  TEST_CHECK(dlclose(h2) == 0 && rules.release_image(dl_img).ok());
#if YUKICONNECTOR_HAS_LINKER
  TEST_CHECK(standalone_drv.shutdown().ok());
#else
  TEST_CHECK(rt.shutdown().ok());
#endif

  {
    struct ScopedIgnoreIhookThread {
      ScopedIgnoreIhookThread() noexcept {
#if YUKICONNECTOR_HAS_IHOOK
        yukiihook_c_ignore_current_thread();
#endif
      }
      ~ScopedIgnoreIhookThread() {
#if YUKICONNECTOR_HAS_IHOOK
        yukiihook_c_unignore_current_thread();
#endif
      }
      ScopedIgnoreIhookThread(const ScopedIgnoreIhookThread&) = delete;
      ScopedIgnoreIhookThread& operator=(const ScopedIgnoreIhookThread&) = delete;
    };

    for (auto& s : g_rule_originals) s = nullptr;
    yukiconnector::RuleDriver refresh_drv;
    TEST_CHECK(refresh_drv.init().ok());
    const auto manual_rule = refresh_drv.view().add_function_rule(
        img_sel, fn_sel, rule_hooked_strlen, g_rule_originals, 8U);
    TEST_CHECK(manual_rule.ok() && manual_rule.value != 0ULL);

    void* hm1 = nullptr;
    {
      ScopedIgnoreIhookThread quiet;
      hm1 = open_fixture_dso("libyukiconnector_dlopen_target.so");
    }
    TEST_CHECK(hm1 != nullptr && refresh_drv.view().refresh().ok());
    auto hm1_measure = reinterpret_cast<StrlenFn>(
        reinterpret_cast<uintptr_t>(dlsym(hm1, "yukiconnector_dlopen_measure_str")));
    TEST_CHECK(hm1_measure != nullptr && hm1_measure("hello") == 1005U);

    {
      ScopedIgnoreIhookThread quiet;
      TEST_CHECK(dlclose(hm1) == 0);
    }
    TEST_CHECK(refresh_drv.view().refresh().ok());

    void* hm2 = nullptr;
    {
      ScopedIgnoreIhookThread quiet;
      hm2 = open_fixture_dso("libyukiconnector_dlopen_target.so");
    }
    TEST_CHECK(hm2 != nullptr && refresh_drv.view().refresh().ok());
    auto hm2_measure = reinterpret_cast<StrlenFn>(
        reinterpret_cast<uintptr_t>(dlsym(hm2, "yukiconnector_dlopen_measure_str")));
    TEST_CHECK(hm2_measure != nullptr && hm2_measure("world") == 1005U);
    TEST_CHECK(refresh_drv.view().remove_rule(manual_rule.value).ok() &&
               hm2_measure("world") == 5U);

    // Exercise same-bias different-path swap without an intermediate refresh or release_image.
    yukiplt_c_image hm2_img{};
    TEST_CHECK(yukiplt_c_image_from_soname("libyukiconnector_dlopen_target.so", &hm2_img).code ==
               YUKIPLT_C_SUCCESS);
    for (auto& s : g_rule_originals) s = nullptr;
    yukiplt_c_image_selector bias_sel{};
    bias_sel.struct_size = sizeof(bias_sel);
    bias_sel.match = YUKIPLT_C_IMAGE_BIAS;
    bias_sel.load_bias = hm2_img.load_bias;
    const auto bias_rule = refresh_drv.view().add_function_rule(
        bias_sel, fn_sel, rule_hooked_strlen, g_rule_originals, 8U);
    TEST_CHECK(bias_rule.ok() && refresh_drv.view().refresh().ok() && hm2_measure("bias") == 1004U);

    void* h_swap = nullptr;
    {
      ScopedIgnoreIhookThread quiet;
      TEST_CHECK(dlclose(hm2) == 0);
      h_swap = open_fixture_dso("libyukiconnector_dlopen_peer.so");
    }
    TEST_CHECK(h_swap != nullptr && refresh_drv.view().refresh().ok());
    yukiplt_c_image swap_img{};
    TEST_CHECK(yukiplt_c_image_from_soname("libyukiconnector_dlopen_peer.so", &swap_img).code ==
               YUKIPLT_C_SUCCESS);
    auto swap_measure = reinterpret_cast<StrlenFn>(
        reinterpret_cast<uintptr_t>(dlsym(h_swap, "yukiconnector_dlopen_measure_str")));
    TEST_CHECK(swap_measure != nullptr);
    if (swap_img.load_bias == hm2_img.load_bias) {
      TEST_CHECK(swap_measure("swap") == 1004U);
    }

    {
      ScopedIgnoreIhookThread quiet;
      TEST_CHECK(dlclose(h_swap) == 0);
    }
    TEST_CHECK(refresh_drv.view().refresh().ok() && refresh_drv.view().prune_history().ok());
    TEST_CHECK(refresh_drv.shutdown().ok());
  }

  {
    void* pinned_peer = manual_sync ? open_fixture_dso("libyukiconnector_dlopen_peer.so") : nullptr;
    if (manual_sync) TEST_CHECK(pinned_peer != nullptr);
    yukiplt_c_image_selector conc_sel = img_sel;
    if (manual_sync) conc_sel.name = "libyukiconnector_dlopen_peer.so";

    yukiconnector::RuleDriver conc_drv;
    TEST_CHECK(conc_drv.init().ok());
    static void* s_conc_orig[32]{};
    for (auto& e : s_conc_orig) e = nullptr;
    auto conc_repl = +[](const char* s) -> size_t {
      for (int i = 31; i >= 0; --i) {
        if (void* raw = yukiplt_c_load_original(&s_conc_orig[i]); raw != nullptr) {
          return reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(raw))(s) + 1000U;
        }
      }
      return std::strlen(s) + 1000U;
    };
    TEST_CHECK(
        conc_drv.view().add_function_rule(conc_sel, fn_sel, conc_repl, s_conc_orig, 32U).ok());
    std::atomic<bool> stop{false};
    std::pair<yukiconnector::RuleDriver*, std::atomic<bool>*> rctx{&conc_drv, &stop};
    pthread_t rtid{};
    TEST_CHECK(pthread_create(
                   &rtid, nullptr,
                   [](void* raw) -> void* {
                     auto* p =
                         static_cast<std::pair<yukiconnector::RuleDriver*, std::atomic<bool>*>*>(
                             raw);
                     while (!p->second->load(std::memory_order_acquire)) {
                       TEST_CHECK(p->first->view().refresh().ok());
                     }
                     return nullptr;
                   },
                   &rctx) == 0);
    for (unsigned i = 0U; i < 12U; ++i) {
      void* dh = open_fixture_dso("libyukiconnector_dlopen_target.so");
      TEST_CHECK(dh != nullptr && dlclose(dh) == 0);
    }
    stop.store(true, std::memory_order_release);
    TEST_CHECK(pthread_join(rtid, nullptr) == 0 && conc_drv.shutdown().ok());
    if (pinned_peer != nullptr) TEST_CHECK(dlclose(pinned_peer) == 0);
  }
}
#endif  // YUKICONNECTOR_HAS_PLT

#if YUKICONNECTOR_HAS_LINKER
thread_local char g_saved_dlerror[512];
thread_local bool g_pending_dlerror = false;

void* host_dlopen(void*, const yukilinker_c_host_dlopen_request* req) {
  if (req->extension != nullptr) {
    return android_dlopen_ext(req->name, req->flags,
                              static_cast<const android_dlextinfo*>(req->extension));
  }
  return dlopen(req->name, req->flags);
}

int host_dlsym(void*, void* handle, const char* name, const char* version, void** address) {
  (void)dlerror();
  *address = (version != nullptr && version[0] != '\0') ? dlvsym(handle, name, version)
                                                        : dlsym(handle, name);
  const char* err = dlerror();
  g_pending_dlerror = (err != nullptr);
  if (err != nullptr) std::snprintf(g_saved_dlerror, sizeof(g_saved_dlerror), "%s", err);
  return err == nullptr ? 1 : 0;
}

int host_dlclose(void*, void* handle) { return dlclose(handle); }
int host_dladdr(void*, const void* addr, Dl_info* info) { return dladdr(addr, info); }

char* host_dlerror(void*) {
  if (g_pending_dlerror) {
    g_pending_dlerror = false;
    return g_saved_dlerror;
  }
  return dlerror();
}

int host_iterate_phdr(void*, int (*visit)(struct dl_phdr_info*, size_t, void*), void* data) {
  return dl_iterate_phdr(visit, data);
}

yukilinker_c_host_services make_host_services() {
  yukilinker_c_host_services svc{};
  svc.size = sizeof(svc);
  svc.version = YUKILINKER_C_HOST_SERVICES_VERSION;
  svc.system_dlopen = host_dlopen;
  svc.system_dlsym = host_dlsym;
  svc.system_dlclose = host_dlclose;
  svc.system_dladdr = host_dladdr;
  svc.system_dlerror = host_dlerror;
  svc.system_iterate_phdr = host_iterate_phdr;
  return svc;
}

int open_dlopen_target_fd(const char* explicit_path) {
  if (explicit_path != nullptr && explicit_path[0] != '\0') {
    const int fd = open(explicit_path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) return fd;
  }
  char exe_path[512]{};
  const ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1U);
  if (len > 0) {
    exe_path[len] = '\0';
    if (char* slash = std::strrchr(exe_path, '/')) {
      *slash = '\0';
      char candidate[1024]{};
      std::snprintf(candidate, sizeof(candidate), "%s/libyukiconnector_dlopen_target.so", exe_path);
      const int fd = open(candidate, O_RDONLY | O_CLOEXEC);
      if (fd >= 0) return fd;
    }
  }
  return open("./libyukiconnector_dlopen_target.so", O_RDONLY | O_CLOEXEC);
}

struct HostObserverCounter {
  uint32_t pre_init = 0U;
  uint32_t pre_unmap = 0U;
  uint32_t retired = 0U;
  bool veto_pre_unmap = false;
};

uint32_t count_host_observer(void* context, const yukilinker_c_image_observer_notice* notice) {
  auto* cnt = static_cast<HostObserverCounter*>(context);
  if (cnt == nullptr || notice == nullptr) return YUKILINKER_C_OK;
  if (notice->event == YUKILINKER_C_OBSERVER_PRE_INIT) ++cnt->pre_init;
  if (notice->event == YUKILINKER_C_OBSERVER_PRE_UNMAP) {
    ++cnt->pre_unmap;
    if (cnt->veto_pre_unmap) return YUKILINKER_C_BUSY;
  }
  if (notice->event == YUKILINKER_C_OBSERVER_RETIRED) ++cnt->retired;
  return YUKILINKER_C_OK;
}

#if YUKICONNECTOR_HAS_PLT
void* g_mux_plt_originals[8]{};

__attribute__((noinline)) size_t mux_plt_strlen(const char* s) {
  for (int i = 7; i >= 0; --i) {
    if (void* raw = yukiplt_c_load_original(&g_mux_plt_originals[i]); raw != nullptr) {
      return reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(raw))(s) + 1000U;
    }
  }
  return std::strlen(s) + 1000U;
}

void* g_handle_direct_orig = nullptr;
__attribute__((noinline)) size_t handle_direct_strlen(const char* s) {
  void* raw = yukiplt_c_load_original(&g_handle_direct_orig);
  return reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(raw))(s) + 4000U;
}
#endif

void test_owning_linker_busy_shutdown_in_child(const char* explicit_path) {
  const pid_t pid = fork();
  TEST_CHECK(pid >= 0);
  if (pid == 0) {
    yukiconnector::Runtime owning_conn;
    if (!owning_conn.init().ok() || !owning_conn.owns_linker()) _exit(41);
    const int fd = open_dlopen_target_fd(explicit_path);
    if (fd < 0) _exit(42);
    const auto h = owning_conn.open_private_fd(fd, "/private/libyukiconnector_dlopen_target.so");
    (void)close(fd);
    if (!h.ok()) _exit(43);

    const auto busy_st = owning_conn.shutdown();
    if (busy_st.status != yukiconnector::Status::kBusy || !owning_conn.active()) _exit(44);

    const auto closed = owning_conn.close_module(h.value);
    if (!closed.ok() || !closed.value) _exit(45);
    if (!owning_conn.shutdown().ok() || owning_conn.active()) _exit(46);
    _exit(0);
  }
  int wstatus = 0;
  TEST_CHECK(waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

void test_linker_plt_mux_and_fork(yukilinker_c_runtime* raw_linker, const char* explicit_path) {
  HostObserverCounter obs_counts{};
  yukiconnector::Config cfg{};
  cfg.external_linker = raw_linker;
  cfg.host_observer.size = sizeof(cfg.host_observer);
  cfg.host_observer.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
  cfg.host_observer.context = &obs_counts;
  cfg.host_observer.notify = count_host_observer;

  yukiconnector::Runtime conn;
  TEST_CHECK(conn.init(cfg).ok() && conn.active() && !conn.owns_linker() &&
             conn.raw_linker() == raw_linker);

#if YUKICONNECTOR_HAS_PLT
  for (auto& e : g_mux_plt_originals) e = nullptr;
  yukiplt_c_image_selector img_sel{};
  img_sel.struct_size = sizeof(img_sel);
  img_sel.match = YUKIPLT_C_IMAGE_BASENAME;
  img_sel.name = "libyukiconnector_dlopen_target.so";
  const yukiplt_c_function_selector fn_sel = YUKIPLT_C_FUNCTION_SELECTOR("strlen");
  const auto rule_id =
      conn.rules().add_function_rule(img_sel, fn_sel, mux_plt_strlen, g_mux_plt_originals, 8U);
  TEST_CHECK(rule_id.ok());

  const int fd1 = open_dlopen_target_fd(explicit_path);
  TEST_CHECK(fd1 >= 0);
  const auto h1 = conn.open_private_fd(fd1, "/private/libyukiconnector_dlopen_target.so");
  TEST_CHECK(close(fd1) == 0 && h1.ok() && obs_counts.pre_init == 1U);

  const auto ctor_lookup =
      yukilinker_c_lookup(raw_linker, h1.value, "yukiconnector_dlopen_get_ctor_strlen", nullptr);
  const auto measure_lookup =
      yukilinker_c_lookup(raw_linker, h1.value, "yukiconnector_dlopen_measure_str", nullptr);
  TEST_CHECK(ctor_lookup.found != 0U && measure_lookup.found != 0U);
  auto ctor_strlen =
      reinterpret_cast<GetCtorStrlenFn>(reinterpret_cast<uintptr_t>(ctor_lookup.address));
  auto measure_fn = reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(measure_lookup.address));
  TEST_CHECK(ctor_strlen() == 1007U && measure_fn("priv") == 1004U);

  {
    const auto mul_sym =
        conn.resolve_symbol("libyukiconnector_dlopen_target.so", "yukiconnector_dlopen_mul");
    TEST_CHECK(mul_sym.ok() && mul_sym.value != nullptr);

    yukilinker_c_image_record img_rec{};
    TEST_CHECK(yukilinker_c_handle_image(raw_linker, h1.value, &img_rec) == YUKILINKER_C_OK);
    const auto h1_plt = conn.plt_image_from_handle(h1.value);
    TEST_CHECK(h1_plt.ok());
    int hdr_prot = PROT_READ;
    const auto* h1_phdrs = static_cast<const ElfW(Phdr)*>(h1_plt.value.program_headers);
    for (size_t i = 0; i < h1_plt.value.program_header_count; ++i) {
      if (h1_phdrs[i].p_type == PT_LOAD) {
        if ((h1_phdrs[i].p_flags & PF_X) != 0U) hdr_prot |= PROT_EXEC;
        break;
      }
    }
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* hdr_bytes = reinterpret_cast<uint8_t*>(img_rec.mapping_start);
    if (hdr_bytes != nullptr && (img_rec.mapping_start % ps) == 0U &&
        std::memcmp(hdr_bytes,
                    "\x7f"
                    "ELF",
                    4U) == 0) {
      uint8_t saved_ident[4]{};
      std::memcpy(saved_ident, hdr_bytes, sizeof(saved_ident));
      if (mprotect(hdr_bytes, ps, hdr_prot | PROT_WRITE) == 0) {
        std::memset(hdr_bytes, 0, sizeof(saved_ident));
        TEST_CHECK(mprotect(hdr_bytes, ps, hdr_prot) == 0);
        const auto oob_sym =
            conn.resolve_symbol("libyukiconnector_dlopen_target.so", "yukiconnector_dlopen_mul");
        TEST_CHECK(oob_sym.ok() && oob_sym.value == mul_sym.value);
        TEST_CHECK(mprotect(hdr_bytes, ps, hdr_prot | PROT_WRITE) == 0);
        std::memcpy(hdr_bytes, saved_ident, sizeof(saved_ident));
        TEST_CHECK(mprotect(hdr_bytes, ps, hdr_prot) == 0);
      }
    }
  }

  const auto closed1 = conn.close_module(h1.value);
  TEST_CHECK(closed1.ok() && closed1.value && obs_counts.pre_unmap == 1U &&
             obs_counts.retired == 1U);
  TEST_CHECK(conn.rules().remove_rule(rule_id.value).ok());

  const int fd2 = open_dlopen_target_fd(explicit_path);
  TEST_CHECK(fd2 >= 0);
  const auto h2 = conn.open_private_fd(fd2, "/private/libyukiconnector_dlopen_target.so");
  TEST_CHECK(close(fd2) == 0 && h2.ok());
  const auto plt_img = conn.plt_image_from_handle(h2.value);
  TEST_CHECK(plt_img.ok() && plt_img.value.instance_token != 0ULL &&
             plt_img.value.program_headers != nullptr);
  yukilinker_c_image_record rec2{};
  TEST_CHECK(yukilinker_c_handle_image(raw_linker, h2.value, &rec2) == YUKILINKER_C_OK);
  const auto plt_img_by_id = conn.plt_image_from_id(rec2.id);
  TEST_CHECK(plt_img_by_id.ok() &&
             plt_img_by_id.value.instance_token == plt_img.value.instance_token &&
             plt_img_by_id.value.program_headers == plt_img.value.program_headers);
  yukiplt_c_handle direct_h{};
  g_handle_direct_orig = nullptr;
  TEST_CHECK(yukiplt_c_hook_function(&plt_img.value, &fn_sel, fn_to_void(handle_direct_strlen),
                                     &g_handle_direct_orig, &direct_h, nullptr)
                 .code == YUKIPLT_C_SUCCESS);
  const auto m2 =
      yukilinker_c_lookup(raw_linker, h2.value, "yukiconnector_dlopen_measure_str", nullptr);
  TEST_CHECK(m2.found != 0U &&
             reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(m2.address))("abc") == 4003U);
  TEST_CHECK(yukiplt_c_unhook(&direct_h, nullptr, 0U).code == YUKIPLT_C_SUCCESS);
  TEST_CHECK(conn.close_module(h2.value).value);

  const auto fork_rule =
      conn.rules().add_function_rule(img_sel, fn_sel, mux_plt_strlen, g_mux_plt_originals, 8U);
  TEST_CHECK(fork_rule.ok());
  const uint32_t pre_fork_inits = obs_counts.pre_init;
  const pid_t pid = fork();
  TEST_CHECK(pid >= 0);
  if (pid == 0) {
    const int cfd = open_dlopen_target_fd(explicit_path);
    if (cfd < 0) _exit(31);
    const auto ch = conn.open_private_fd(cfd, "/private/libyukiconnector_dlopen_target.so");
    (void)close(cfd);
    if (!ch.ok() || obs_counts.pre_init != pre_fork_inits + 1U) _exit(32);
    const auto cm =
        yukilinker_c_lookup(raw_linker, ch.value, "yukiconnector_dlopen_get_ctor_strlen", nullptr);
    if (cm.found == 0U ||
        reinterpret_cast<GetCtorStrlenFn>(reinterpret_cast<uintptr_t>(cm.address))() != 1007U) {
      _exit(33);
    }
    _exit(0);
  }
  int wstatus = 0;
  TEST_CHECK(waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

  // Cross-fork premap -> child discard vs child activate with rebound observer + PLT rule.
  {
    const uint32_t premap_base_inits = obs_counts.pre_init;
    const uint32_t premap_base_unmaps = obs_counts.pre_unmap;
    const int pfd = open_dlopen_target_fd(explicit_path);
    TEST_CHECK(pfd >= 0);
    yukilinker_c_open_options popts{};
    popts.size = sizeof(popts);
    popts.backend = YUKILINKER_C_BACKEND_PRIVATE;
    popts.flags = RTLD_NOW | RTLD_LOCAL;
    popts.origin = "/private/libyukiconnector_dlopen_target.so";
    yukilinker_c_error perr{};
    const yukilinker_c_handle ph = yukilinker_c_premap_fd(raw_linker, pfd, &popts, &perr);
    TEST_CHECK(close(pfd) == 0 && ph.generation != 0ULL &&
               obs_counts.pre_init == premap_base_inits);
    const auto pre_plt = conn.plt_image_from_handle(ph);
    TEST_CHECK(!pre_plt.ok() && pre_plt.error.status == yukiconnector::Status::kBusy);
    const auto pre_sym =
        conn.resolve_symbol("libyukiconnector_dlopen_target.so", "yukiconnector_dlopen_mul");
    TEST_CHECK(!pre_sym.ok());

    const pid_t discard_child = fork();
    TEST_CHECK(discard_child >= 0);
    if (discard_child == 0) {
      const auto dropped = conn.close_module(ph);
      if (!dropped.ok() || !dropped.value || obs_counts.pre_init != premap_base_inits ||
          obs_counts.pre_unmap != premap_base_unmaps) {
        _exit(51);
      }
      if (!conn.shutdown().ok()) _exit(52);
      _exit(0);
    }
    TEST_CHECK(waitpid(discard_child, &wstatus, 0) == discard_child && WIFEXITED(wstatus) &&
               WEXITSTATUS(wstatus) == 0);

    const pid_t activate_child = fork();
    TEST_CHECK(activate_child >= 0);
    if (activate_child == 0) {
      yukilinker_c_error aerr{};
      if (yukilinker_c_activate(raw_linker, ph, &aerr) != YUKILINKER_C_OK) _exit(53);
      if (obs_counts.pre_init != premap_base_inits + 1U) _exit(54);
      const auto cplt = conn.plt_image_from_handle(ph);
      if (!cplt.ok() || cplt.value.instance_token == 0ULL) _exit(55);
      const auto cm =
          yukilinker_c_lookup(raw_linker, ph, "yukiconnector_dlopen_get_ctor_strlen", nullptr);
      if (cm.found == 0U ||
          reinterpret_cast<GetCtorStrlenFn>(reinterpret_cast<uintptr_t>(cm.address))() != 1007U) {
        _exit(56);
      }
      const auto closed_act = conn.close_module(ph);
      if (!closed_act.ok() || !closed_act.value ||
          obs_counts.pre_unmap != premap_base_unmaps + 1U) {
        _exit(57);
      }
      _exit(0);
    }
    TEST_CHECK(waitpid(activate_child, &wstatus, 0) == activate_child && WIFEXITED(wstatus) &&
               WEXITSTATUS(wstatus) == 0);

    const auto parent_drop = conn.close_module(ph);
    TEST_CHECK(parent_drop.ok() && parent_drop.value && obs_counts.pre_init == premap_base_inits &&
               obs_counts.pre_unmap == premap_base_unmaps);
  }

  TEST_CHECK(conn.rules().remove_rule(fork_rule.value).ok());
#else
  const int fd1 = open_dlopen_target_fd(explicit_path);
  TEST_CHECK(fd1 >= 0);
  const auto h1 = conn.open_private_fd(fd1, "/private/libyukiconnector_dlopen_target.so");
  TEST_CHECK(close(fd1) == 0 && h1.ok() && obs_counts.pre_init == 1U);
  const auto mul_sym =
      conn.resolve_symbol("libyukiconnector_dlopen_target.so", "yukiconnector_dlopen_mul");
  TEST_CHECK(mul_sym.ok() && mul_sym.value != nullptr);
  const auto closed1 = conn.close_module(h1.value);
  TEST_CHECK(closed1.ok() && closed1.value && obs_counts.pre_unmap == 1U &&
             obs_counts.retired == 1U);
#endif

  TEST_CHECK(conn.shutdown().ok());

  {
    HostObserverCounter default_counts{};
    HostObserverCounter override_counts{};
    yukiconnector::Config deferred_cfg{};
    deferred_cfg.flags = YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER |
                         YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER | YUKICONNECTOR_C_NO_OWNED_LINKER;
    deferred_cfg.host_observer.size = sizeof(deferred_cfg.host_observer);
    deferred_cfg.host_observer.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
    deferred_cfg.host_observer.context = &default_counts;
    deferred_cfg.host_observer.notify = count_host_observer;

    yukiconnector::Runtime deferred_rt;
    TEST_CHECK(deferred_rt.init(deferred_cfg).ok() && deferred_rt.raw_linker() == nullptr);

    yukilinker_c_image_observer_services override_obs{};
    override_obs.size = sizeof(override_obs);
    override_obs.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
    override_obs.context = &override_counts;
    override_obs.notify = count_host_observer;
    TEST_CHECK(deferred_rt.attach_linker(raw_linker, &override_obs).ok());
    const int fd_a = open_dlopen_target_fd(explicit_path);
    TEST_CHECK(fd_a >= 0);
    const auto h_a =
        deferred_rt.open_private_fd(fd_a, "/private/libyukiconnector_dlopen_target.so");
    TEST_CHECK(close(fd_a) == 0 && h_a.ok() && override_counts.pre_init == 1U &&
               default_counts.pre_init == 0U);
    TEST_CHECK(deferred_rt.close_module(h_a.value).value && override_counts.retired == 1U);
    TEST_CHECK(deferred_rt.detach_linker().ok());

    TEST_CHECK(deferred_rt.attach_linker(raw_linker, nullptr).ok());
    const int fd_b = open_dlopen_target_fd(explicit_path);
    TEST_CHECK(fd_b >= 0);
    const auto h_b =
        deferred_rt.open_private_fd(fd_b, "/private/libyukiconnector_dlopen_target.so");
    TEST_CHECK(close(fd_b) == 0 && h_b.ok() && override_counts.pre_init == 1U &&
               default_counts.pre_init == 1U);
    TEST_CHECK(deferred_rt.close_module(h_b.value).value && default_counts.retired == 1U);
    TEST_CHECK(deferred_rt.detach_linker().ok() && deferred_rt.shutdown().ok());
  }
}

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK && YUKIIHOOK_ARCH_SUPPORTED
yukiihook::OriginalSlot<UnaryFn> g_priv_ctor_orig;
yukiihook::OriginalSlot<AddFn> g_priv_add_orig;
std::atomic<bool> g_plt_block{false}, g_plt_entered{false}, g_plt_release{false};

__attribute__((noinline)) int hooked_priv_ctor_probe(int x) {
  return g_priv_ctor_orig.load()(x) + 500;
}

__attribute__((noinline)) int hooked_priv_add(int a, int b) {
  return g_priv_add_orig.load()(a, b) + 2000;
}

__attribute__((noinline)) size_t blocking_priv_plt_strlen(const char* s) {
  const auto* bonus = yukiihook::current_hook_data<const size_t>();
  const auto orig = yukiihook::current_original<StrlenFn>();
  TEST_CHECK(bonus != nullptr && orig != nullptr);
  if (g_plt_block.load(std::memory_order_acquire)) {
    g_plt_entered.store(true, std::memory_order_release);
    while (!g_plt_release.load(std::memory_order_acquire)) usleep(1000);
  }
  return orig(s) + *bonus;
}

struct PrivWorkerCtx {
  StrlenFn fn = nullptr;
  size_t result = 0U;
};

void test_three_way_fanout_and_two_phase_veto(yukilinker_c_runtime* raw_linker,
                                              const char* explicit_path) {
  HostObserverCounter obs_counts{};
  yukiconnector::Config cfg{};
  cfg.external_linker = raw_linker;
  cfg.host_observer.size = sizeof(cfg.host_observer);
  cfg.host_observer.version = YUKILINKER_C_IMAGE_OBSERVER_VERSION;
  cfg.host_observer.context = &obs_counts;
  cfg.host_observer.notify = count_host_observer;

  yukiconnector::Runtime conn;
  TEST_CHECK(conn.init(cfg).ok());

  auto sym_ctor =
      conn.hook_symbol("libyukiconnector_dlopen_target.so", "yukiconnector_dlopen_ctor_probe",
                       hooked_priv_ctor_probe, &g_priv_ctor_orig);
  yukiihook::SymbolHookOptions add_opts{};
  add_opts.auto_rehook = true;
  add_opts.install_options.safe_reclaim_proxy = true;
  auto sym_add = conn.hook_symbol("libyukiconnector_dlopen_target.so", "yukiconnector_dlopen_add",
                                  hooked_priv_add, &g_priv_add_orig, add_opts);
  TEST_CHECK(sym_ctor.ok() && sym_add.ok());

  yukiplt_c_image_selector img_sel{};
  img_sel.struct_size = sizeof(img_sel);
  img_sel.match = YUKIPLT_C_IMAGE_BASENAME;
  img_sel.name = "libyukiconnector_dlopen_target.so";
  const yukiplt_c_function_selector fn_sel = YUKIPLT_C_FUNCTION_SELECTOR("strlen");
  size_t bonus_1000 = 1000U;
  const auto crule = conn.rules().add_closure_rule(img_sel, fn_sel, blocking_priv_plt_strlen,
                                                   &bonus_1000, YUKIIHOOK_C_SLOT_SAFE_RECLAIM);
  TEST_CHECK(crule.ok());

  const int fd = open_dlopen_target_fd(explicit_path);
  TEST_CHECK(fd >= 0);
  const auto h = conn.open_private_fd(fd, "/private/libyukiconnector_dlopen_target.so");
  TEST_CHECK(close(fd) == 0 && h.ok() && obs_counts.pre_init == 1U);

  const auto ctor_res_sym =
      yukilinker_c_lookup(raw_linker, h.value, "yukiconnector_dlopen_get_ctor_result", nullptr);
  const auto ctor_str_sym =
      yukilinker_c_lookup(raw_linker, h.value, "yukiconnector_dlopen_get_ctor_strlen", nullptr);
  const auto add_sym =
      yukilinker_c_lookup(raw_linker, h.value, "yukiconnector_dlopen_add", nullptr);
  const auto meas_sym =
      yukilinker_c_lookup(raw_linker, h.value, "yukiconnector_dlopen_measure_str", nullptr);
  TEST_CHECK(ctor_res_sym.found != 0U && ctor_str_sym.found != 0U && add_sym.found != 0U &&
             meas_sym.found != 0U);

  auto get_ctor_res =
      reinterpret_cast<GetCtorResFn>(reinterpret_cast<uintptr_t>(ctor_res_sym.address));
  auto get_ctor_str =
      reinterpret_cast<GetCtorStrlenFn>(reinterpret_cast<uintptr_t>(ctor_str_sym.address));
  auto add_fn = reinterpret_cast<AddFn>(reinterpret_cast<uintptr_t>(add_sym.address));
  auto measure_fn = reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(meas_sym.address));

  TEST_CHECK(get_ctor_res() == 515 && get_ctor_str() == 1007U && add_fn(3, 4) == 2007 &&
             measure_fn("priv") == 1004U);

  g_plt_entered.store(false, std::memory_order_relaxed);
  g_plt_release.store(false, std::memory_order_relaxed);
  g_plt_block.store(true, std::memory_order_release);

  PrivWorkerCtx wctx{measure_fn, 0U};
  pthread_t tid{};
  TEST_CHECK(pthread_create(
                 &tid, nullptr,
                 [](void* raw) -> void* {
                   auto* ctx = static_cast<PrivWorkerCtx*>(raw);
                   ctx->result = ctx->fn("hold");
                   return nullptr;
                 },
                 &wctx) == 0);
  while (!g_plt_entered.load(std::memory_order_acquire)) usleep(1000);

  const auto vetoed = conn.close_module(h.value);
  TEST_CHECK(!vetoed.ok() && vetoed.error.status == yukiconnector::Status::kBusy && !vetoed.value);

  g_plt_block.store(false, std::memory_order_release);
  g_plt_release.store(true, std::memory_order_release);
  TEST_CHECK(pthread_join(tid, nullptr) == 0 && wctx.result == 1004U);
  TEST_CHECK(add_fn(3, 4) == 2007 && measure_fn("still_hooked") == 1012U);

  obs_counts.veto_pre_unmap = true;
  const auto host_vetoed = conn.close_module(h.value);
  obs_counts.veto_pre_unmap = false;
  TEST_CHECK(!host_vetoed.ok() && host_vetoed.error.status == yukiconnector::Status::kBusy &&
             !host_vetoed.value);
  TEST_CHECK(add_fn(3, 4) == 2007 && measure_fn("after_host_veto") == 1015U);

  const auto closed = conn.close_module(h.value);
  TEST_CHECK(closed.ok() && closed.value && obs_counts.retired == 1U &&
             sym_add.value.status().value.state == yukiihook::SymbolHookState::kPending);

  TEST_CHECK(sym_ctor.value.uninstall() == yukiihook::Error::kSuccess &&
             sym_add.value.uninstall() == yukiihook::Error::kSuccess);
  TEST_CHECK(conn.rules().remove_rule(crule.value).ok());
  yukiihook::drain_retired(true);
  TEST_CHECK(conn.shutdown().ok());
}

__attribute__((noinline)) size_t alt_provider_strlen(const char* s) { return std::strlen(s) + 50U; }

void test_heterogeneous_multi_image_closure_rule_splitting(yukilinker_c_runtime* raw_linker,
                                                           const char* explicit_path) {
  yukiconnector::Config cfg{};
  cfg.external_linker = raw_linker;
  yukiconnector::Runtime conn;
  TEST_CHECK(conn.init(cfg).ok());

  void* h_sys = open_fixture_dso("libyukiconnector_dlopen_target.so", explicit_path);
  TEST_CHECK(h_sys != nullptr);
  auto sys_measure = reinterpret_cast<StrlenFn>(
      reinterpret_cast<uintptr_t>(dlsym(h_sys, "yukiconnector_dlopen_measure_str")));
  TEST_CHECK(sys_measure != nullptr && sys_measure("abcd") == 4U);

  yukiplt_c_image sys_img{};
  TEST_CHECK(yukiplt_c_image_from_soname("libyukiconnector_dlopen_target.so", &sys_img).code ==
             YUKIPLT_C_SUCCESS);
  const yukiplt_c_function_selector fn_sel = YUKIPLT_C_FUNCTION_SELECTOR("strlen");

  void* orig_sys_strlen = nullptr;
  yukiplt_c_handle pre_h{};
  TEST_CHECK(yukiplt_c_hook_function(&sys_img, &fn_sel, fn_to_void(alt_provider_strlen),
                                     &orig_sys_strlen, &pre_h, nullptr)
                 .code == YUKIPLT_C_SUCCESS);
  TEST_CHECK(yukiplt_c_abandon(&pre_h).code == YUKIPLT_C_SUCCESS && sys_measure("abcd") == 54U);

  yukiplt_c_image_selector img_sel{};
  img_sel.struct_size = sizeof(img_sel);
  img_sel.match = YUKIPLT_C_IMAGE_BASENAME;
  img_sel.name = "libyukiconnector_dlopen_target.so";
  size_t bonus_700 = 700U;
  const auto crule = conn.rules().add_closure_rule(img_sel, fn_sel, plt_closure_strlen, &bonus_700);
  TEST_CHECK(crule.ok() && conn.rules().refresh().ok() && sys_measure("abcd") == 754U);

  const int fd1 = open_dlopen_target_fd(explicit_path);
  TEST_CHECK(fd1 >= 0);
  const auto h_p1 = conn.open_private_fd(fd1, "/priv1/libyukiconnector_dlopen_target.so");
  TEST_CHECK(close(fd1) == 0 && h_p1.ok());

  const int fd2 = open_dlopen_target_fd(explicit_path);
  TEST_CHECK(fd2 >= 0);
  yukilinker_c_open_options opts2{};
  opts2.size = sizeof(opts2);
  opts2.backend = YUKILINKER_C_BACKEND_PRIVATE;
  opts2.flags = RTLD_NOW;
  opts2.origin = "/priv2/libyukiconnector_dlopen_target.so";
  opts2.force_load = 1U;
  yukilinker_c_error lerr2{};
  const yukilinker_c_handle h_p2 = yukilinker_c_open_fd(raw_linker, fd2, &opts2, &lerr2);
  TEST_CHECK(close(fd2) == 0 && h_p2.generation != 0ULL);

  const auto m1 =
      yukilinker_c_lookup(raw_linker, h_p1.value, "yukiconnector_dlopen_measure_str", nullptr);
  const auto m2 =
      yukilinker_c_lookup(raw_linker, h_p2, "yukiconnector_dlopen_measure_str", nullptr);
  TEST_CHECK(m1.found != 0U && m2.found != 0U);
  auto p1_measure = reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(m1.address));
  auto p2_measure = reinterpret_cast<StrlenFn>(reinterpret_cast<uintptr_t>(m2.address));

  TEST_CHECK(sys_measure("abcd") == 754U && p1_measure("abcd") == 704U &&
             p2_measure("abcd") == 704U);
  TEST_CHECK(conn.rules().remove_rule(crule.value).ok());
  TEST_CHECK(sys_measure("abcd") == 54U && p1_measure("abcd") == 4U && p2_measure("abcd") == 4U);

  yukiplt_c_handle restore_h{};
  void* dummy_prev = nullptr;
  TEST_CHECK(
      yukiplt_c_hook_function(&sys_img, &fn_sel, orig_sys_strlen, &dummy_prev, &restore_h, nullptr)
          .code == YUKIPLT_C_SUCCESS);
  TEST_CHECK(yukiplt_c_abandon(&restore_h).code == YUKIPLT_C_SUCCESS && sys_measure("abcd") == 4U);

  TEST_CHECK(conn.close_module(h_p2).value && conn.close_module(h_p1.value).value);
  TEST_CHECK(dlclose(h_sys) == 0);
  yukiihook::drain_retired(true);
  TEST_CHECK(conn.shutdown().ok());
}
#endif
#endif  // YUKICONNECTOR_HAS_LINKER

#endif  // !YUKICONNECTOR_TEST_SHARED

void test_system_image_scope_wrapper() {
  const auto visited = [](int (*cb)(struct dl_phdr_info*, size_t, void*), void* data) noexcept {
    return cb(nullptr, 0U, data);
  };
  TEST_CHECK(yukiconnector::with_system_image_scope(visited, []() noexcept { return 0; }) == 0);
  const auto empty = [](int (*)(struct dl_phdr_info*, size_t, void*), void*) noexcept { return 0; };
  TEST_CHECK(yukiconnector::with_system_image_scope(empty, []() noexcept { return 0; }) == ENOENT);
  const auto failed = [](int (*)(struct dl_phdr_info*, size_t, void*), void*) noexcept {
    errno = EIO;
    return -1;
  };
  TEST_CHECK(yukiconnector::with_system_image_scope(failed, []() noexcept { return 0; }) == EIO);
}

#if !defined(YUKICONNECTOR_TEST_SHARED) && YUKICONNECTOR_HAS_PLT
using ProbePhdrFn = int (*)(void);

int g_cpp_unwind_intercepts = 0;
int g_cpp_unwind_logs = 0;

int cpp_unwind_iterate_phdr_replacement(int (*callback)(struct dl_phdr_info*, size_t, void*),
                                        void* data) {
  ++g_cpp_unwind_intercepts;
  return dl_iterate_phdr(callback, data);
}

void cpp_unwind_log_cb(void* user, int level, const char* msg) {
  (void)user;
  (void)level;
  (void)msg;
  ++g_cpp_unwind_logs;
}

void test_stealth_and_unwind_cpp_in_child(const char* explicit_path) {
  const pid_t child = fork();
  TEST_CHECK(child >= 0);
  if (child == 0) {
    yukiconnector::Config cfg{};
    cfg.flags = YUKICONNECTOR_C_MANAGE_NONE;
    yukiconnector::Runtime rt;
    TEST_CHECK(rt.init(cfg).ok());

    void* dso = open_fixture_dso("libyukiconnector_dlopen_target.so", explicit_path);
    TEST_CHECK(dso != nullptr);
    auto probe_phdr = reinterpret_cast<ProbePhdrFn>(
        reinterpret_cast<uintptr_t>(dlsym(dso, "yukiconnector_dlopen_probe_phdr")));
    TEST_CHECK(probe_phdr != nullptr);

    g_cpp_unwind_intercepts = 0;
    g_cpp_unwind_logs = 0;
    TEST_CHECK(probe_phdr() > 0 && g_cpp_unwind_intercepts == 0);

    yukiconnector::unwind_bridge::Config ucfg{};
    ucfg.struct_size = sizeof(ucfg);
    ucfg.iterate_phdr_replacement = fn_to_void(cpp_unwind_iterate_phdr_replacement);
    ucfg.log = cpp_unwind_log_cb;
    ucfg.log_user = &g_cpp_unwind_logs;
    TEST_CHECK(yukiconnector::unwind_bridge::configure(ucfg));

    yukiconnector::unwind_bridge::Binding b1{};
    TEST_CHECK(yukiconnector::unwind_bridge::attach(fn_to_void(probe_phdr), &b1));
    TEST_CHECK(b1.count == 1U && yukiconnector::unwind_bridge::has_active_hooks());
    TEST_CHECK(probe_phdr() > 0 && g_cpp_unwind_intercepts == 1 && g_cpp_unwind_logs >= 1);

    yukiconnector::unwind_bridge::Binding b2{};
    TEST_CHECK(yukiconnector::unwind_bridge::attach(fn_to_void(probe_phdr), &b2));
    TEST_CHECK(b2.count == 1U && b2.ids[0] == b1.ids[0]);
    TEST_CHECK(yukiconnector::unwind_bridge::detach(b1) && b1.count == 0U);
    TEST_CHECK(yukiconnector::unwind_bridge::has_active_hooks());
    TEST_CHECK(probe_phdr() > 0 && g_cpp_unwind_intercepts == 2);

    TEST_CHECK(yukiconnector::unwind_bridge::detach(b2) && b2.count == 0U);
    TEST_CHECK(!yukiconnector::unwind_bridge::has_active_hooks());
    TEST_CHECK(probe_phdr() > 0 && g_cpp_unwind_intercepts == 2);
    TEST_CHECK(yukiconnector::trim_idle_storage().ok());

    {
      yukiconnector::stealth::Operation op;
      TEST_CHECK(static_cast<bool>(op));
      TEST_CHECK(yukiconnector::stealth::capture_maps().ok());
      bool pending = false;
      yukiconnector::stealth::set_recovery(pending, true);
      TEST_CHECK(pending && yukiconnector::stealth::recovery_pending());
      yukiconnector::stealth::set_recovery(pending, false);
      TEST_CHECK(!pending && !yukiconnector::stealth::recovery_pending());

      // Exercise stealth::rebind() across direct, cached, same-replacement, and fallback paths.
      auto measure_fn = reinterpret_cast<StrlenFn>(
          reinterpret_cast<uintptr_t>(dlsym(dso, "yukiconnector_dlopen_measure_str")));
      auto target_img = yukiplt::find_image_containing(fn_to_void(measure_fn));
      TEST_CHECK(measure_fn != nullptr && static_cast<bool>(target_img) &&
                 measure_fn("hello") == 5U);
      static StrlenFn rebind_orig_a = nullptr;
      static StrlenFn rebind_orig_b = nullptr;
      auto hook_a = +[](const char* s) -> size_t {
        return reinterpret_cast<StrlenFn>(
                   yukiplt::load_original(reinterpret_cast<void* const*>(&rebind_orig_a)))(s) +
               10U;
      };
      auto hook_b = +[](const char* s) -> size_t {
        return reinterpret_cast<StrlenFn>(
                   yukiplt::load_original(reinterpret_cast<void* const*>(&rebind_orig_b)))(s) +
               20U;
      };
      auto hres = yukiplt::hook_symbol_named_cached(
          yukiconnector::stealth::maps_cache(), target_img.value(), "strlen", fn_to_void(hook_a),
          reinterpret_cast<void**>(&rebind_orig_a));
      TEST_CHECK(hres.ok() && measure_fn("hello") == 15U);

      // Direct (non-cache-window) rebind_diagnosed path.
      yukiplt::OperationDiagnostic rdiag{};
      TEST_CHECK(yukiconnector::stealth::rebind(hres.handle, fn_to_void(hook_b),
                                                reinterpret_cast<void**>(&rebind_orig_b), nullptr,
                                                0U, &rdiag)
                     .ok());
      TEST_CHECK(reinterpret_cast<void*>(rebind_orig_b) == fn_to_void(hook_a) &&
                 measure_fn("hello") == 35U);

      // Non-cache error (same replacement) preserves handle.
      rdiag = {};
      const auto same_err = yukiconnector::stealth::rebind(hres.handle, fn_to_void(hook_b), nullptr,
                                                           nullptr, 0U, &rdiag);
      TEST_CHECK(same_err.code == yukiplt::ErrorCode::kInvalidArgument &&
                 rdiag.cause == yukiplt::ErrorCause::kReplacementIsCurrent);

      TEST_CHECK(yukiconnector::stealth::unhook(hres.handle).ok() && measure_fn("hello") == 5U);
    }
    {
      yukiconnector::stealth::ExternalScope ext(1000U);
      TEST_CHECK(static_cast<bool>(ext) && ext.error() == 0);
    }

    // Exercise stealth::rebind() inside an active fork cache window (hit, non-cache error
    // preserving cache window, and invalidated-cache fallback to rebind_diagnosed).
    {
      auto measure_fn = reinterpret_cast<StrlenFn>(
          reinterpret_cast<uintptr_t>(dlsym(dso, "yukiconnector_dlopen_measure_str")));
      auto target_img = yukiplt::find_image_containing(fn_to_void(measure_fn));
      TEST_CHECK(measure_fn != nullptr && static_cast<bool>(target_img));
      static StrlenFn fork_orig_a = nullptr;
      static StrlenFn fork_orig_b = nullptr;
      auto hook_a = +[](const char* s) -> size_t {
        return reinterpret_cast<StrlenFn>(
                   yukiplt::load_original(reinterpret_cast<void* const*>(&fork_orig_a)))(s) +
               100U;
      };
      auto hook_b = +[](const char* s) -> size_t {
        return reinterpret_cast<StrlenFn>(
                   yukiplt::load_original(reinterpret_cast<void* const*>(&fork_orig_b)))(s) +
               200U;
      };
      yukiplt::HookHandle fh;
      {
        yukiconnector::stealth::Operation op;
        TEST_CHECK(static_cast<bool>(op) && yukiconnector::stealth::capture_maps().ok());
        auto r = yukiplt::hook_symbol_named_cached(yukiconnector::stealth::maps_cache(),
                                                   target_img.value(), "strlen", fn_to_void(hook_a),
                                                   reinterpret_cast<void**>(&fork_orig_a));
        TEST_CHECK(r.ok());
        fh = std::move(r.handle);
      }
      const pid_t rchild = yukiconnector::stealth::fork_process(rt.raw(), fork);
      TEST_CHECK(rchild >= 0);
      if (rchild == 0) {
        TEST_CHECK(yukiconnector::stealth::cache_window_active());
        {
          yukiconnector::stealth::Operation op;
          TEST_CHECK(static_cast<bool>(op));
          // Non-cache error keeps cache window active.
          yukiplt::OperationDiagnostic diag{};
          const auto same_err =
              yukiconnector::stealth::rebind(fh, fn_to_void(hook_a), nullptr, nullptr, 0U, &diag);
          TEST_CHECK(same_err.code == yukiplt::ErrorCode::kInvalidArgument &&
                     diag.cause == yukiplt::ErrorCause::kReplacementIsCurrent &&
                     yukiconnector::stealth::cache_window_active());
          // Cached rebind hit keeps cache window active.
          TEST_CHECK(yukiconnector::stealth::rebind(fh, fn_to_void(hook_b),
                                                    reinterpret_cast<void**>(&fork_orig_b))
                         .ok());
          TEST_CHECK(yukiconnector::stealth::cache_window_active() && measure_fn("hi") == 302U);
          // Invalidated fork cache falls back to rebind_diagnosed and invalidates cache window.
          yukiconnector::stealth::maps_cache() = {};
          void* prev = nullptr;
          TEST_CHECK(yukiconnector::stealth::rebind(fh, fn_to_void(hook_a), &prev).ok());
          TEST_CHECK(!yukiconnector::stealth::cache_window_active() && prev == fn_to_void(hook_b) &&
                     measure_fn("hi") == 102U);
          TEST_CHECK(yukiconnector::stealth::unhook(fh).ok() && measure_fn("hi") == 2U);
        }
        _exit(0);
      }
      int rchild_st = 0;
      TEST_CHECK(waitpid(rchild, &rchild_st, 0) == rchild && WIFEXITED(rchild_st) &&
                 WEXITSTATUS(rchild_st) == 0);
      {
        yukiconnector::stealth::Operation op;
        TEST_CHECK(static_cast<bool>(op) && yukiconnector::stealth::unhook(fh).ok() &&
                   measure_fn("hi") == 2U);
      }
    }

    // [P2-9]: invalidated fork cache falls back immediately to unhook_diagnosed without recovery.
    yukiconnector::unwind_bridge::Binding fb{};
    TEST_CHECK(yukiconnector::unwind_bridge::attach(fn_to_void(probe_phdr), &fb));
    const pid_t gc = yukiconnector::stealth::fork_process(rt.raw(), fork);
    TEST_CHECK(gc >= 0);
    if (gc == 0) {
      TEST_CHECK(yukiconnector::stealth::cache_window_active());
      {
        yukiconnector::stealth::Operation op(yukiconnector::stealth::Access::Recover);
        TEST_CHECK(static_cast<bool>(op));
        yukiconnector::stealth::maps_cache() = {};
      }
      TEST_CHECK(yukiconnector::unwind_bridge::detach(fb));
      TEST_CHECK(!yukiconnector::stealth::cache_window_active());
      TEST_CHECK(!yukiconnector::stealth::recovery_pending());
      _exit(0);
    }
    int gc_st = 0;
    TEST_CHECK(waitpid(gc, &gc_st, 0) == gc && WIFEXITED(gc_st) && WEXITSTATUS(gc_st) == 0);
    TEST_CHECK(yukiconnector::unwind_bridge::detach(fb));
    // [P0-2]: seal blocks nested ExternalScope as well as fresh entry.
    TEST_CHECK(yukiconnector::stealth::shutdown(rt.raw(), false));
    TEST_CHECK(rt.shutdown().ok());
    TEST_CHECK(dlclose(dso) == 0);
    {
      yukiconnector::stealth::ExternalScope outer(1000U);
      TEST_CHECK(static_cast<bool>(outer));
      {
        yukiconnector::stealth::Operation op(yukiconnector::stealth::Access::Install);
        TEST_CHECK(static_cast<bool>(op));
        op.seal();
      }
      yukiconnector::stealth::ExternalScope nested(1000U);
      TEST_CHECK(!static_cast<bool>(nested) && nested.error() == ECANCELED);
      TEST_CHECK(!yukiconnector::stealth::dispatch_allowed());
    }
    _exit(0);
  }
  int status = 0;
  TEST_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

int run_cpp_host_checks(const char* explicit_path) {
  (void)explicit_path;
  TEST_CHECK(yukiconnector::abi_version() == YUKICONNECTOR_C_ABI_VERSION);
  TEST_CHECK(yukiconnector::has_feature(yukiconnector::Feature::kForkCoordinator));
  TEST_CHECK(yukiconnector::has_feature(yukiconnector::Feature::kStealthSession) ==
             (YUKICONNECTOR_HAS_PLT != 0));
  TEST_CHECK(yukiconnector::has_feature(yukiconnector::Feature::kUnwindBridge) ==
             (YUKICONNECTOR_HAS_PLT != 0));
  test_system_image_scope_wrapper();

#if defined(YUKICONNECTOR_TEST_SHARED)
  yukiconnector::Runtime inactive;
  TEST_CHECK(!inactive.active());
  return 0;
#else
  (void)yukiconnector_test_file_backed_add(1, 2);

  // Fork-isolated tests run before parent touches YukiIhook or YukiLinker singletons.
#if YUKICONNECTOR_HAS_PLT
  test_stealth_and_unwind_cpp_in_child(explicit_path);
#endif
#if YUKICONNECTOR_HAS_IHOOK
  if (yukiihook::has_feature(yukiihook::Feature::kSymbolResolver)) {
    test_dispatcher_timeout_inheritance_in_child();
  }
#endif
#if YUKICONNECTOR_HAS_LINKER
  if (yukiconnector::has_feature(yukiconnector::Feature::kRuleDriver)) {
    test_owning_linker_busy_shutdown_in_child(explicit_path);
  }
#endif

#if YUKICONNECTOR_HAS_IHOOK
  const bool under_qemu = running_under_qemu_linux_user();
  if (under_qemu) {
    yukiihook::PatchBackend qemu_be{};
    qemu_be.kind = yukiihook::BackendKind::kKernel;
    qemu_be.patch_checked = [](uintptr_t addr, const void* expected, const void* replacement,
                               size_t len, uint32_t flags, void* ud) -> uint8_t {
      return yukiihook_c_userspace_patch_checked(addr, expected, replacement, len,
                                                 flags | YUKIIHOOK_C_PATCH_FLAG_QUIESCED, ud);
    };
    qemu_be.capabilities = yukiihook::BackendCapabilities::kNoUserspaceQuiesce;
    TEST_CHECK(yukiihook::set_backend(qemu_be) == yukiihook::Error::kSuccess);
  }
  test_ihook_convenience_forwarding();
#endif

#if YUKICONNECTOR_HAS_PLT
  if (yukiconnector::has_feature(yukiconnector::Feature::kRuleDriver)) {
    test_runtime_rules_and_slot_bridges();
  }
#endif

#if YUKICONNECTOR_HAS_LINKER
  const yukilinker_c_host_services svc = make_host_services();
  yukilinker_c_runtime* raw_linker = yukilinker_c_runtime_create(&svc);
  TEST_CHECK(raw_linker != nullptr);

  if (yukiconnector::has_feature(yukiconnector::Feature::kRuleDriver)) {
    test_linker_plt_mux_and_fork(raw_linker, explicit_path);
#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK && YUKIIHOOK_ARCH_SUPPORTED
    if (yukiihook::has_feature(yukiihook::Feature::kSymbolHook) &&
        yukiihook::has_feature(yukiihook::Feature::kSlotInterceptor)) {
      test_three_way_fanout_and_two_phase_veto(raw_linker, explicit_path);
      test_heterogeneous_multi_image_closure_rule_splitting(raw_linker, explicit_path);
    }
#endif
  }

  TEST_CHECK(yukilinker_c_runtime_destroy(raw_linker) == 1U);
#endif

#if YUKICONNECTOR_HAS_IHOOK
  yukiihook::linker_monitor_shutdown();
  if (under_qemu) {
    yukiihook::drain_retired(true);
    TEST_CHECK(yukiihook::reset_backend() == yukiihook::Error::kSuccess);
  }
  yukiihook::clear_records();
  yukiihook::drain_retired(true);
  TEST_CHECK(yukiihook::is_idle());
#endif
#if YUKICONNECTOR_HAS_PLT
  TEST_CHECK(yukiconnector::trim_idle_storage().ok());
#endif
  return 0;
#endif
}

}  // namespace

#if defined(YUKICONNECTOR_TEST_SHARED)
extern "C" __attribute__((visibility("default"))) int yukiconnector_consumer_entry() {
  return run_cpp_host_checks(nullptr);
}
#else
int main(int argc, char** argv) {
  const int rc = run_cpp_host_checks(argc > 1 ? argv[1] : nullptr);
  std::puts("PASS cpp_host");
  return rc;
}
#endif
