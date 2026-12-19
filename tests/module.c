// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#ifdef _FORTIFY_SOURCE
#undef _FORTIFY_SOURCE
#endif
#define _FORTIFY_SOURCE 0

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>

#define YC_EXPORT __attribute__((visibility("default"), noinline))

#if defined(YC_FIXTURE_TARGET)

YC_EXPORT int yukiconnector_test_file_backed_add(int a, int b) {
  volatile int x = a;
  volatile int y = b;
  volatile int z = x + y;
  z += 0;
  return z;
}

#if defined(__arm__)
YC_EXPORT __attribute__((target("arm"))) int yukiconnector_test_a32_fn(int x) {
  volatile int acc = x + 11;
  acc += 2;
  return acc;
}
#endif

#elif defined(YC_FIXTURE_MODULE)

#include <link.h>
#include <string.h>

#if defined(__clang__)
#define YC_DATA_EXPORT __attribute__((visibility("default"), no_sanitize("hwaddress")))
#else
#define YC_DATA_EXPORT __attribute__((visibility("default")))
#endif

static int g_ctor_result = 0;
static size_t g_ctor_strlen = 0;
static int g_local_arr[8] = {10, 20, 30, 40, 50, 60, 70, 80};

YC_DATA_EXPORT int yukiconnector_dlopen_tagged_global = 5150;
YC_DATA_EXPORT int* yukiconnector_dlopen_arr_end = &g_local_arr[8];

YC_EXPORT int yukiconnector_dlopen_read_globals(void) {
  return yukiconnector_dlopen_tagged_global + g_local_arr[0] + yukiconnector_dlopen_arr_end[-1];
}

YC_EXPORT int yukiconnector_dlopen_ctor_probe(int x) {
  volatile int v = x + 5;
  v += 0;
  return v;
}

YC_EXPORT int yukiconnector_dlopen_get_ctor_result(void) { return g_ctor_result; }
YC_EXPORT size_t yukiconnector_dlopen_get_ctor_strlen(void) { return g_ctor_strlen; }
YC_EXPORT size_t yukiconnector_dlopen_measure_str(const char* s) { return strlen(s); }

YC_EXPORT int yukiconnector_dlopen_add(int a, int b) {
  volatile int x = a;
  volatile int y = b;
  return x + y;
}

YC_EXPORT int yukiconnector_dlopen_mul(int a, int b) {
  volatile int x = a;
  volatile int y = b;
  return x * y;
}

static int yukiconnector_dlopen_phdr_cb(struct dl_phdr_info* info, size_t size, void* data) {
  int* count = (int*)data;
  (void)info;
  (void)size;
  if (count != NULL) {
    (*count)++;
  }
  return 0;
}

YC_EXPORT int yukiconnector_dlopen_probe_phdr(void) {
  int count = 0;
  (void)dl_iterate_phdr(yukiconnector_dlopen_phdr_cb, &count);
  return count;
}

__attribute__((constructor)) static void yukiconnector_dlopen_ctor(void) {
  const char* volatile sample = "yukiplt";
  g_ctor_result = yukiconnector_dlopen_ctor_probe(10);
  g_ctor_strlen = strlen(sample);
}

#elif defined(YC_FIXTURE_PROBE)

#include "yukiconnector.h"

YC_EXPORT uint32_t yukiconnector_embed_probe_entry(void) { return yukiconnector_c_abi_version(); }

#endif
