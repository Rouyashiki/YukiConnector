// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include <dlfcn.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "yukiconnector.hpp"

#define UNWIND_CHECK(cond)                                                            \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                   \
    }                                                                                 \
  } while (false)

namespace {

struct UnwindPayload {
  int code;
};

struct ScopeCounter {
  int* counter;
  explicit ScopeCounter(int* c) noexcept : counter(c) {}
  ~ScopeCounter() { ++(*counter); }
  ScopeCounter(const ScopeCounter&) = delete;
  ScopeCounter& operator=(const ScopeCounter&) = delete;
};

using AddFn = int (*)(int, int);
using StrlenFn = size_t (*)(const char*);

extern "C" int yukiconnector_test_file_backed_add(int a, int b);

#if YUKICONNECTOR_HAS_IHOOK && (YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86)

yukiihook::OriginalSlot<AddFn> g_inline_orig;
int g_inline_dtor_count = 0;

__attribute__((noinline)) int throwing_inline_repl(int a, int b) {
  ScopeCounter guard(&g_inline_dtor_count);
  if (a < 0) {
    throw UnwindPayload{a * 100 - b};
  }
  return g_inline_orig.load()(a, b) + 500;
}

#if YUKICONNECTOR_HAS_PLT
void* open_fixture_dso(const char* base_name) {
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

int g_plt_dtor_count = 0;

__attribute__((noinline)) size_t throwing_plt_strlen(const char* s) {
  ScopeCounter guard(&g_plt_dtor_count);
  const auto* bonus = yukiihook::current_hook_data<const size_t>();
  const auto orig = yukiihook::current_original<StrlenFn>();
  UNWIND_CHECK(bonus != nullptr && orig != nullptr);
  if (s != nullptr && s[0] == '!') {
    throw UnwindPayload{777};
  }
  return orig(s) + *bonus;
}
#endif

#endif

}  // namespace

int main() {
#if YUKICONNECTOR_HAS_IHOOK && (YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86)
  yukiconnector::Config cfg{};
  cfg.flags = YUKICONNECTOR_C_NO_OWNED_LINKER;
  yukiconnector::Runtime conn;
  UNWIND_CHECK(conn.init(cfg).ok());
  UNWIND_CHECK(conn.register_unwind_provider().ok());

  g_inline_orig.clear();
  g_inline_dtor_count = 0;
  auto hook =
      conn.hook_inline(&yukiconnector_test_file_backed_add, &throwing_inline_repl, &g_inline_orig);
  UNWIND_CHECK(hook.ok());
  UNWIND_CHECK(yukiconnector_test_file_backed_add(3, 4) == 507);
  UNWIND_CHECK(g_inline_dtor_count == 1);

  int caught_code = 0;
  int caller_dtor_count = 0;
  try {
    ScopeCounter caller_guard(&caller_dtor_count);
    (void)yukiconnector_test_file_backed_add(-3, 9);
    UNWIND_CHECK(false);
  } catch (const UnwindPayload& p) {
    caught_code = p.code;
  }
  UNWIND_CHECK(caught_code == -309);
  UNWIND_CHECK(caller_dtor_count == 1 && g_inline_dtor_count == 2);

  // Confirm post-throw invocation and clean teardown after DWARF unwind.
  UNWIND_CHECK(yukiconnector_test_file_backed_add(6, 5) == 511);
  UNWIND_CHECK(g_inline_dtor_count == 3);
  UNWIND_CHECK(hook.value.uninstall() == yukiihook::Error::kSuccess);
  UNWIND_CHECK(yukiconnector_test_file_backed_add(6, 5) == 11);

#if YUKICONNECTOR_HAS_PLT
  if (yukiihook::has_feature(yukiihook::Feature::kSlotInterceptor)) {
    void* dso = open_fixture_dso("libyukiconnector_dlopen_target.so");
    UNWIND_CHECK(dso != nullptr);
    auto measure = reinterpret_cast<StrlenFn>(
        reinterpret_cast<uintptr_t>(dlsym(dso, "yukiconnector_dlopen_measure_str")));
    UNWIND_CHECK(measure != nullptr);

    size_t bonus = 200U;
    yukiconnector::PltClosureHook plt_hook;
    UNWIND_CHECK(plt_hook
                     .install_soname("libyukiconnector_dlopen_target.so", "strlen",
                                     &throwing_plt_strlen, &bonus)
                     .ok());
    g_plt_dtor_count = 0;
    UNWIND_CHECK(measure("abcd") == 204U && g_plt_dtor_count == 1);

    int plt_caught = 0;
    try {
      (void)measure("!boom");
      UNWIND_CHECK(false);
    } catch (const UnwindPayload& p) {
      plt_caught = p.code;
    }
    UNWIND_CHECK(plt_caught == 777 && g_plt_dtor_count == 2);
    UNWIND_CHECK(measure("ok") == 202U && g_plt_dtor_count == 3);
    UNWIND_CHECK(plt_hook.uninstall().ok());
    UNWIND_CHECK(measure("ok") == 2U);
    UNWIND_CHECK(dlclose(dso) == 0);
  }
#endif

  UNWIND_CHECK(conn.shutdown().ok());
  yukiihook::drain_retired(true);
  UNWIND_CHECK(yukiihook::is_idle());
#endif
  std::puts("PASS ihook_unwind");
  return 0;
}
