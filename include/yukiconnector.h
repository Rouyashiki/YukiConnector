// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#ifndef YUKICONNECTOR_H_
#define YUKICONNECTOR_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define YUKICONNECTOR_VERSION_MAJOR 0
#define YUKICONNECTOR_VERSION_MINOR 1
#define YUKICONNECTOR_VERSION_PATCH 0
#define YUKICONNECTOR_VERSION_STRING "0.1.0"
#define YUKICONNECTOR_C_ABI_VERSION 1U

#if !defined(YUKICONNECTOR_HAS_LINKER)
#if defined(__ANDROID__) && defined(__ANDROID_API__) && !defined(__i386__) && \
    ((defined(__riscv) && (__ANDROID_API__ >= 37)) ||                         \
     (!defined(__riscv) && (__ANDROID_API__ >= 26)))
#define YUKICONNECTOR_HAS_LINKER 1
#else
#define YUKICONNECTOR_HAS_LINKER 0
#endif
#endif

#if !defined(YUKICONNECTOR_HAS_PLT)
#define YUKICONNECTOR_HAS_PLT 1
#endif

#if !defined(YUKICONNECTOR_HAS_IHOOK)
#if (!defined(__ANDROID__) && (!defined(__x86_64__) || !defined(__ILP32__))) ||                 \
    defined(__aarch64__) || defined(__arm__) || (defined(__x86_64__) && !defined(__ILP32__)) || \
    defined(__i386__)
#define YUKICONNECTOR_HAS_IHOOK 1
#else
#define YUKICONNECTOR_HAS_IHOOK 0
#endif
#endif

#if defined(YUKICONNECTOR_STATIC) && ((1 - YUKICONNECTOR_STATIC - 1) != 0) && defined(__ELF__)
#define YUKICONNECTOR_API __attribute__((visibility("hidden")))
#elif defined(__GNUC__) || defined(__clang__)
#define YUKICONNECTOR_API __attribute__((visibility("default")))
#else
#define YUKICONNECTOR_API
#endif

#if YUKICONNECTOR_HAS_LINKER
#include "yukilinker.h"
#endif
#if YUKICONNECTOR_HAS_PLT
#include "yukiplt.h"
#endif
#if YUKICONNECTOR_HAS_IHOOK
#include "yukiihook.h"
#endif

#ifdef __cplusplus
extern "C" {
#define YUKICONNECTOR_C_NOEXCEPT noexcept
#else
#define YUKICONNECTOR_C_NOEXCEPT
#endif

// NOLINTBEGIN(modernize-use-using, modernize-redundant-void-arg)

/* ==============================================================================================
 * 1. ABI Version, Feature Discovery & Unified Error Info
 * ============================================================================================== */

enum yukiconnector_c_feature {
  YUKICONNECTOR_C_FEATURE_LINKER = 1,
  YUKICONNECTOR_C_FEATURE_PLT = 2,
  YUKICONNECTOR_C_FEATURE_IHOOK = 3,
  YUKICONNECTOR_C_FEATURE_RULE_DRIVER = 4,
  YUKICONNECTOR_C_FEATURE_OBSERVER_MUX = 5,
  YUKICONNECTOR_C_FEATURE_FORK_COORDINATOR = 6,
  YUKICONNECTOR_C_FEATURE_PLT_CLOSURE = 7,
  YUKICONNECTOR_C_FEATURE_HYBRID_HOOK = 8,
  YUKICONNECTOR_C_FEATURE_STEALTH_SESSION = 9,
  YUKICONNECTOR_C_FEATURE_UNWIND_BRIDGE = 10
};

enum yukiconnector_c_status {
  YUKICONNECTOR_C_OK = 0,
  YUKICONNECTOR_C_INVALID_ARGUMENT = 1,
  YUKICONNECTOR_C_NULL_POINTER = 2,
  YUKICONNECTOR_C_ALREADY_ACTIVE = 3,
  YUKICONNECTOR_C_NOT_ACTIVE = 4,
  YUKICONNECTOR_C_NOT_FOUND = 5,
  YUKICONNECTOR_C_ALREADY_HOOKED = 6,
  YUKICONNECTOR_C_BUSY = 7,
  YUKICONNECTOR_C_OUT_OF_MEMORY = 8,
  YUKICONNECTOR_C_PERMISSION_DENIED = 9,
  YUKICONNECTOR_C_UNSUPPORTED = 10,
  YUKICONNECTOR_C_PATCH_REJECTED = 11,
  YUKICONNECTOR_C_INDETERMINATE = 12,
  YUKICONNECTOR_C_FORK_IN_PROGRESS = 13,
  YUKICONNECTOR_C_FORK_CHILD_UNAVAILABLE = 14,
  YUKICONNECTOR_C_FEATURE_DISABLED = 15,
  YUKICONNECTOR_C_BUFFER_TOO_SMALL = 16
};

enum yukiconnector_c_error_source {
  YUKICONNECTOR_C_SOURCE_NONE = 0,
  YUKICONNECTOR_C_SOURCE_CONNECTOR = 1,
  YUKICONNECTOR_C_SOURCE_LINKER = 2,
  YUKICONNECTOR_C_SOURCE_PLT = 3,
  YUKICONNECTOR_C_SOURCE_IHOOK = 4
};

typedef struct yukiconnector_c_error_info {
  uint32_t struct_size;
  int32_t status;
  uint32_t source;
  int32_t raw_code;
  int32_t sys_errno;
  uint32_t stage;
} yukiconnector_c_error_info;

YUKICONNECTOR_API uint32_t yukiconnector_c_abi_version(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_has_feature(uint32_t feature) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API const char* yukiconnector_c_status_name(int32_t status) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API void yukiconnector_c_error_info_init(yukiconnector_c_error_info* info)
    YUKICONNECTOR_C_NOEXCEPT;

/* ==============================================================================================
 * 2. PLT RuleDriver (System & Private Image Lifecycle Automation)
 * ============================================================================================== */

#if YUKICONNECTOR_HAS_PLT
typedef struct yukiconnector_c_rule_driver yukiconnector_c_rule_driver;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_create(yukiconnector_c_rule_driver** out_drv,
                                                             yukiconnector_c_error_info* out_err)
    YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_destroy(
    yukiconnector_c_rule_driver* drv, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API yukiplt_c_rules* yukiconnector_c_rule_driver_borrow_rules(
    yukiconnector_c_rule_driver* drv) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API const yukiplt_c_rules* yukiconnector_c_rule_driver_borrow_rules_const(
    const yukiconnector_c_rule_driver* drv) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_add_rule(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image_selector* image_sel,
    const yukiplt_c_selector* sel, void* replacement, void** originals, size_t originals_capacity,
    uint64_t* out_rule_id, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_add_function_rule(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image_selector* image_sel,
    const yukiplt_c_function_selector* fn_sel, void* replacement, void** originals,
    size_t originals_capacity, uint64_t* out_rule_id,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_remove_rule(
    yukiconnector_c_rule_driver* drv, uint64_t rule_id,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_refresh(
    yukiconnector_c_rule_driver* drv, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_release_image(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image* image,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_prune_history(
    yukiconnector_c_rule_driver* drv, size_t* out_pruned,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

#if YUKICONNECTOR_HAS_IHOOK
/* rule_id == 0 checks against any active rule on the unloading image; a nonzero rule_id scopes
 * the busy veto strictly to images where that specific rule has a live binding. */
YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_track_slot(
    yukiconnector_c_rule_driver* drv, const yukiihook_c_slot_interceptor* slot,
    uint64_t rule_id) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_untrack_slot(
    yukiconnector_c_rule_driver* drv,
    const yukiihook_c_slot_interceptor* slot) YUKICONNECTOR_C_NOEXCEPT;

/* Creates an owned closure SlotInterceptor + grow-only original slot budget (max_bindings == 0
 * selects 64), registers a function rule, tracks active calls for PRE_UNMAP veto, and syncs
 * published original targets across image loads/reloads. Homogeneous bindings share one
 * SlotInterceptor; when simultaneously active images resolve the same symbol name to distinct
 * provider addresses (e.g., isolated private namespaces), RuleDriver automatically splits per
 * target address into dedicated SlotInterceptors. */
YUKICONNECTOR_API int32_t yukiconnector_c_rule_driver_add_closure_rule(
    yukiconnector_c_rule_driver* drv, const yukiplt_c_image_selector* image_sel,
    const yukiplt_c_function_selector* fn_sel, void* replacement, void* user_data,
    uint32_t slot_flags, size_t max_bindings, uint64_t* out_rule_id,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;
#endif
#endif  // YUKICONNECTOR_HAS_PLT

/* ==============================================================================================
 * 3. Standalone YukiLinker <-> YukiIhook ImageProvider Bridge
 * ============================================================================================== */

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK
typedef struct yukiconnector_c_linker_ihook_bridge yukiconnector_c_linker_ihook_bridge;

/* Standalone low-level YukiLinker <-> YukiIhook ImageProvider (and optional ImageObserver)
 * binding for callers that manage YukiLinker directly without a full yukiconnector_c_runtime. */
YUKICONNECTOR_API int32_t
yukiconnector_c_linker_ihook_bind(yukilinker_c_runtime* linker, int register_observer,
                                  yukiconnector_c_linker_ihook_bridge** out_bridge,
                                  yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

/* Resets fork-inherited TrackedImageTable state and rebinds YukiLinker's ImageObserver after the
 * host calls yukilinker_c_after_fork(linker, 1) in a forked child process. */
YUKICONNECTOR_API int32_t yukiconnector_c_linker_ihook_after_fork_child(
    yukiconnector_c_linker_ihook_bridge* bridge,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_linker_ihook_unbind(yukiconnector_c_linker_ihook_bridge* bridge,
                                    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;
#endif  // YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_IHOOK

/* ==============================================================================================
 * 4. YukiPLT x YukiIhook Composites (PltClosureHook, PltChain, PltListenerHub, HybridHook)
 * ============================================================================================== */

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
YUKICONNECTOR_API int32_t yukiconnector_c_plt_image_from_view(
    const yukiihook_c_image_view* view, yukiplt_c_image* out_image) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_view_from_plt_image(const yukiplt_c_image* image, const char* name, uint32_t flags,
                                    yukiihook_c_image_view* out_view) YUKICONNECTOR_C_NOEXCEPT;

typedef struct yukiconnector_c_plt_closure_hook {
  yukiplt_c_handle plt_handle;
  void* direct_original;
  yukiihook_c_slot_interceptor* slot;
  void** original_slot;
  yukiplt_c_error last_plt_error;
  int active;
} yukiconnector_c_plt_closure_hook;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_install_closure(
    yukiconnector_c_plt_closure_hook* out, const yukiplt_c_image* image,
    const yukiplt_c_function_selector* selector, void* replacement, void* user_data,
    uint32_t slot_flags, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_install_closure_named(
    yukiconnector_c_plt_closure_hook* out, const yukiplt_c_named_image* named_image,
    const yukiplt_c_function_selector* selector, void* replacement, void* user_data,
    uint32_t slot_flags, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_install_closure_soname(
    yukiconnector_c_plt_closure_hook* out, const char* soname, const char* symbol,
    void* replacement, void* user_data, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API void* yukiconnector_c_plt_closure_load_original(
    const yukiconnector_c_plt_closure_hook* hook) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_plt_uninstall_closure(yukiconnector_c_plt_closure_hook* hook,
                                      yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API void yukiconnector_c_plt_abandon_closure(yukiconnector_c_plt_closure_hook* hook)
    YUKICONNECTOR_C_NOEXCEPT;

typedef struct yukiconnector_c_plt_chain {
  yukiplt_c_handle plt_handle;
  yukiihook_c_slot_interceptor* slot;
  void** original_slot;
  yukiplt_c_error last_plt_error;
  int active;
} yukiconnector_c_plt_chain;

YUKICONNECTOR_API int32_t
yukiconnector_c_plt_chain_create(yukiconnector_c_plt_chain* out, const yukiplt_c_image* image,
                                 const yukiplt_c_function_selector* selector, uint32_t slot_flags,
                                 yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_chain_create_named(
    yukiconnector_c_plt_chain* out, const yukiplt_c_named_image* named_image,
    const yukiplt_c_function_selector* selector, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_chain_create_soname(
    yukiconnector_c_plt_chain* out, const char* soname, const char* symbol, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_chain_add(
    yukiconnector_c_plt_chain* chain, void* replacement, void* user_data, uint32_t node_flags,
    void** out_next_callable, yukiihook_c_chain_node** out_node,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_plt_chain_remove(yukiconnector_c_plt_chain* chain, yukiihook_c_chain_node* node,
                                 yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_chain_destroy(
    yukiconnector_c_plt_chain* chain, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API void yukiconnector_c_plt_chain_abandon(yukiconnector_c_plt_chain* chain)
    YUKICONNECTOR_C_NOEXCEPT;

typedef struct yukiconnector_c_plt_listener_hub {
  yukiplt_c_handle plt_handle;
  yukiihook_c_slot_interceptor* slot;
  void** original_slot;
  yukiplt_c_error last_plt_error;
  int active;
} yukiconnector_c_plt_listener_hub;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_listener_create(
    yukiconnector_c_plt_listener_hub* out, const yukiplt_c_image* image,
    const yukiplt_c_function_selector* selector, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_listener_create_named(
    yukiconnector_c_plt_listener_hub* out, const yukiplt_c_named_image* named_image,
    const yukiplt_c_function_selector* selector, uint32_t slot_flags,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_listener_create_soname(
    yukiconnector_c_plt_listener_hub* out, const char* soname, const char* symbol,
    uint32_t slot_flags, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_listener_add(
    yukiconnector_c_plt_listener_hub* hub, const yukiihook_c_invocation_listener* listener,
    yukiihook_c_listener** out_listener,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_listener_remove(
    yukiconnector_c_plt_listener_hub* hub, yukiihook_c_listener* listener,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_plt_listener_destroy(yukiconnector_c_plt_listener_hub* hub,
                                     yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API void yukiconnector_c_plt_listener_abandon(yukiconnector_c_plt_listener_hub* hub)
    YUKICONNECTOR_C_NOEXCEPT;

enum yukiconnector_c_hybrid_mode {
  YUKICONNECTOR_C_HYBRID_NONE = 0,
  YUKICONNECTOR_C_HYBRID_PLT = 1,
  YUKICONNECTOR_C_HYBRID_INLINE = 2
};

typedef struct yukiconnector_c_hybrid_hook {
  uint32_t mode;
  yukiplt_c_handle plt_handle;
  void* direct_original;
  void** original_slot;
  yukiihook_c_slot_interceptor* slot;
  yukiihook_c_hook* inline_hook;
  yukiplt_c_error last_plt_error;
} yukiconnector_c_hybrid_hook;

YUKICONNECTOR_API int32_t yukiconnector_c_hybrid_install(
    yukiconnector_c_hybrid_hook* out, const yukiplt_c_image* caller_image,
    const yukiplt_c_function_selector* selector, void* fallback_inline_target, void* replacement,
    void* user_data, uint32_t slot_flags, const yukiihook_c_install_options* inline_options,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API void* yukiconnector_c_hybrid_load_original(
    const yukiconnector_c_hybrid_hook* hook) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_hybrid_uninstall(yukiconnector_c_hybrid_hook* hook, uint32_t inline_unhook_mode,
                                 yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API void yukiconnector_c_hybrid_abandon(yukiconnector_c_hybrid_hook* hook)
    YUKICONNECTOR_C_NOEXCEPT;
#endif  // YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK

/* ==============================================================================================
 * 5. Unified Runtime, Observer Multiplexer & Fork Coordinator
 * ============================================================================================== */

typedef struct yukiconnector_c_runtime yukiconnector_c_runtime;

enum yukiconnector_c_manage_flags {
  YUKICONNECTOR_C_MANAGE_NONE = 0U,
  YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER = 1U << 0,
  YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER = 1U << 1,
  YUKICONNECTOR_C_MANAGE_PLT_RULES = 1U << 2,
  YUKICONNECTOR_C_MANAGE_ATFORK = 1U << 3,
  YUKICONNECTOR_C_MANAGE_PATCH_BACKEND = 1U << 4,
  YUKICONNECTOR_C_NO_OWNED_LINKER = 1U << 5,
  YUKICONNECTOR_C_MANAGE_DEFAULT = YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER |
                                   YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER |
                                   YUKICONNECTOR_C_MANAGE_PLT_RULES | YUKICONNECTOR_C_MANAGE_ATFORK
};

typedef struct yukiconnector_c_fork_callbacks {
  void (*prepare)(void* context);
  void (*parent)(void* context);
  void (*child)(void* context);
  void* context;
} yukiconnector_c_fork_callbacks;

typedef struct yukiconnector_c_fork_dispatcher {
  uint32_t struct_size;
  uint32_t timeout_ms;
  void* context;
  int (*subscribe)(void* host_context, const yukiconnector_c_fork_callbacks* callbacks,
                   uint64_t* out_subscription);
  int (*unsubscribe_and_drain)(void* host_context, uint64_t subscription);
} yukiconnector_c_fork_dispatcher;

typedef struct yukiconnector_c_config {
  uint32_t struct_size;
  uint32_t flags;
  uint32_t fork_timeout_ms;
  uint32_t reserved;

#if YUKICONNECTOR_HAS_LINKER
  /* If external_linker != NULL, Connector attaches in Borrowed mode (destroy detaches without
   * calling terminal yukilinker_c_runtime_destroy). Otherwise Connector creates an Owning runtime
   * using linker_services (or built-in default services when linker_services == NULL). */
  yukilinker_c_runtime* external_linker;
  const yukilinker_c_host_services* linker_services;
  yukilinker_c_image_observer_services host_observer;
#endif

#if YUKICONNECTOR_HAS_IHOOK
  const yukiihook_c_patch_backend* patch_backend;
#endif

  /* Optional custom fork subscription dispatcher. When NULL and MANAGE_ATFORK is set, Connector
   * coordinates YukiLinker/YukiPLT/YukiIhook through a single ordered pthread_atfork hook. */
  const yukiconnector_c_fork_dispatcher* fork_dispatcher;
} yukiconnector_c_config;

YUKICONNECTOR_API void yukiconnector_c_config_init(yukiconnector_c_config* cfg)
    YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_create(const yukiconnector_c_config* cfg, yukiconnector_c_runtime** out_rt,
                       yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_destroy(
    yukiconnector_c_runtime* rt, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

/* Manual controlled-fork brackets (valid when MANAGE_ATFORK is disabled on rt). */
YUKICONNECTOR_API int32_t yukiconnector_c_prepare_fork(
    yukiconnector_c_runtime* rt, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_after_fork_parent(
    yukiconnector_c_runtime* rt, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_after_fork_child(
    yukiconnector_c_runtime* rt, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_enable_atfork(
    yukiconnector_c_runtime* rt, const yukiconnector_c_fork_dispatcher* fork_dispatcher,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_disable_atfork(
    yukiconnector_c_runtime* rt, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_fork_ready(const yukiconnector_c_runtime* rt,
                                                     yukiconnector_c_error_info* out_err)
    YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_trim_idle_storage(yukiconnector_c_error_info* out_err)
    YUKICONNECTOR_C_NOEXCEPT;

#if YUKICONNECTOR_HAS_LINKER
YUKICONNECTOR_API int32_t
yukiconnector_c_attach_linker(yukiconnector_c_runtime* rt, yukilinker_c_runtime* linker,
                              const yukilinker_c_image_observer_services* host_observer,
                              yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_detach_linker(
    yukiconnector_c_runtime* rt, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API yukilinker_c_runtime* yukiconnector_c_borrow_linker(
    const yukiconnector_c_runtime* rt) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int yukiconnector_c_is_owning_linker(const yukiconnector_c_runtime* rt)
    YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_open_private_path(
    yukiconnector_c_runtime* rt, const char* path, uint32_t dlopen_flags, uint32_t file_backed,
    yukilinker_c_handle* out_handle, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_open_private_fd(
    yukiconnector_c_runtime* rt, int fd, const char* origin, uint32_t dlopen_flags,
    uint32_t file_backed, yukilinker_c_handle* out_handle,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_close_module(
    yukiconnector_c_runtime* rt, yukilinker_c_handle handle, uint32_t* out_unmapped,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_resolve_symbol(
    yukiconnector_c_runtime* rt, const char* lib_name, const char* sym_name,
    const char* sym_version, void** out_addr, size_t* out_size,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;
#endif

#if YUKICONNECTOR_HAS_PLT
YUKICONNECTOR_API yukiconnector_c_rule_driver* yukiconnector_c_borrow_rule_driver(
    yukiconnector_c_runtime* rt) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API yukiplt_c_rules* yukiconnector_c_borrow_plt_rules(yukiconnector_c_runtime* rt)
    YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API const yukiplt_c_rules* yukiconnector_c_borrow_plt_rules_const(
    const yukiconnector_c_runtime* rt) YUKICONNECTOR_C_NOEXCEPT;
#endif

#if YUKICONNECTOR_HAS_LINKER && YUKICONNECTOR_HAS_PLT
/* Converts a private YukiLinker module handle into a YukiPLT custom image descriptor backed by
 * stable in-memory Program Headers from Connector's TrackedImageTable. */
YUKICONNECTOR_API int32_t yukiconnector_c_plt_image_from_handle(
    yukiconnector_c_runtime* rt, yukilinker_c_handle handle, yukiplt_c_image* out_image,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_plt_image_from_id(
    yukiconnector_c_runtime* rt, yukilinker_c_image_id image_id, yukiplt_c_image* out_image,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;
#endif

#if YUKICONNECTOR_HAS_PLT
/* ==============================================================================================
 * 5b. Stealth Session Gate, MapsCache, Managed Fork & Scoped Unwind Bridge
 * ============================================================================================== */

enum yukiconnector_c_stealth_access {
  YUKICONNECTOR_C_STEALTH_INSTALL = 0,
  YUKICONNECTOR_C_STEALTH_RECOVER = 1,
  YUKICONNECTOR_C_STEALTH_RETIRE = 2,
  YUKICONNECTOR_C_STEALTH_FORK = 3
};

typedef struct yukiconnector_c_stealth_fork_hooks {
  uint32_t struct_size;
  void* user;
  int (*prepare)(void* user);
  void (*after_parent)(void* user);
  void (*after_child)(void* user);
  void (*post_child_callbacks)(void* user);
} yukiconnector_c_stealth_fork_hooks;

YUKICONNECTOR_API int yukiconnector_c_stealth_operation_enter(uint32_t access)
    YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API void yukiconnector_c_stealth_operation_leave(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API void yukiconnector_c_stealth_operation_seal(void) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int yukiconnector_c_stealth_external_enter(
    uint32_t timeout_ms, int* out_owner, int* out_error) YUKICONNECTOR_C_NOEXCEPT;
/* Must be called on the same thread that acquired *out_owner = 1. */
YUKICONNECTOR_API void yukiconnector_c_stealth_external_leave(int owner) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int yukiconnector_c_stealth_dispatch_allowed(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API void yukiconnector_c_stealth_set_recovery(int* owner_pending,
                                                            int pending) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_stealth_recovery_pending(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_stealth_retirement_window_ready(int private_tsd_live)
    YUKICONNECTOR_C_NOEXCEPT;

/* Call and use maps_cache_opaque / capture_maps only while holding a stealth operation
 * (serialized against fork and shutdown). */
YUKICONNECTOR_API void* yukiconnector_c_stealth_maps_cache_opaque(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int32_t yukiconnector_c_stealth_capture_maps(yukiplt_c_error* out_plt_err)
    YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API void yukiconnector_c_stealth_invalidate_fork_cache(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_stealth_cache_window_active(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_stealth_shutdown(
    yukiconnector_c_runtime* rt, int destroy_runtime) YUKICONNECTOR_C_NOEXCEPT;

typedef pid_t (*yukiconnector_c_fork_fn)(void);

YUKICONNECTOR_API void yukiconnector_c_stealth_set_underlying_fork(yukiconnector_c_fork_fn fn)
    YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API yukiconnector_c_fork_fn yukiconnector_c_stealth_underlying_fork(void)
    YUKICONNECTOR_C_NOEXCEPT;
/* Requires a runtime without an active native or host-dispatcher atfork registration. */
YUKICONNECTOR_API pid_t yukiconnector_c_stealth_fork(
    yukiconnector_c_runtime* rt, yukiconnector_c_fork_fn original_fork,
    const yukiconnector_c_stealth_fork_hooks* hooks) YUKICONNECTOR_C_NOEXCEPT;

typedef struct yukiconnector_c_unwind_bridge_config {
  uint32_t struct_size;
  void* iterate_phdr_replacement;
  void* find_exidx_replacement;
  void (*log)(void* user, int level, const char* msg);
  void* log_user;
} yukiconnector_c_unwind_bridge_config;

typedef struct yukiconnector_c_unwind_binding {
  uint64_t ids[4];
  uint8_t count;
  uint8_t reserved[7];
} yukiconnector_c_unwind_binding;

YUKICONNECTOR_API int yukiconnector_c_unwind_bridge_configure(
    const yukiconnector_c_unwind_bridge_config* cfg) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_unwind_bridge_attach(
    const void* module_anchor,
    yukiconnector_c_unwind_binding* out_binding) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_unwind_bridge_detach(yukiconnector_c_unwind_binding* binding)
    YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_unwind_bridge_recover(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API int yukiconnector_c_unwind_bridge_has_active_hooks(void) YUKICONNECTOR_C_NOEXCEPT;
YUKICONNECTOR_API void yukiconnector_c_unwind_bridge_trim_idle_storage(void)
    YUKICONNECTOR_C_NOEXCEPT;
#endif  // YUKICONNECTOR_HAS_PLT

/* ==============================================================================================
 * 6. Inline & Symbol Hook Convenience Forwarding (Zero Shadow Registry, Unified Error Info)
 * ============================================================================================== */

#if YUKICONNECTOR_HAS_IHOOK
YUKICONNECTOR_API int32_t yukiconnector_c_inline_install(
    void* target, void* replacement, const yukiihook_c_install_options* options,
    void** out_original, yukiihook_c_hook** out_hook,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_inline_install_closure(
    void* target, void* replacement, void* user_data, const yukiihook_c_install_options* options,
    void** out_original, yukiihook_c_hook** out_hook,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_inline_uninstall(yukiihook_c_hook* hook, uint32_t unhook_mode,
                                 yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_inline_chain_add(
    void* target, void* replacement, void* user_data, const yukiihook_c_install_options* options,
    void** out_next_callable, yukiihook_c_chain_node** out_node,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_inline_chain_remove(yukiihook_c_chain_node* node, uint32_t unhook_mode,
                                    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_inline_chain_hook(
    void* target, void* replacement, const yukiihook_c_install_options* options,
    void** out_original, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_inline_chain_unhook(void* target, void* replacement, uint32_t unhook_mode,
                                    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int yukiconnector_c_inline_drain_and_check_idle(int single_threaded)
    YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_inline_attach(
    void* target, const yukiihook_c_invocation_listener* listener,
    const yukiihook_c_install_options* options, yukiihook_c_listener** out_listener,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_inline_detach(yukiihook_c_listener* listener, uint32_t unhook_mode,
                              yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_symbol_install(const char* lib_name, const char* sym_name, void* replacement,
                               const yukiihook_c_symbol_hook_options* options, void** out_original,
                               yukiihook_c_symbol_hook** out_handle,
                               yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_symbol_install_closure(
    const char* lib_name, const char* sym_name, void* replacement, void* user_data,
    const yukiihook_c_symbol_hook_options* options, void** out_original,
    yukiihook_c_symbol_hook** out_handle,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_symbol_chain_add(const char* lib_name, const char* sym_name, void* replacement,
                                 void* user_data, const yukiihook_c_symbol_hook_options* options,
                                 void** out_next_callable, yukiihook_c_symbol_hook** out_handle,
                                 yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_symbol_attach(
    const char* lib_name, const char* sym_name, const yukiihook_c_invocation_listener* listener,
    const yukiihook_c_symbol_hook_options* options, yukiihook_c_symbol_hook** out_handle,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t
yukiconnector_c_symbol_uninstall(yukiihook_c_symbol_hook* handle, uint32_t unhook_mode,
                                 yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_resolve_image_symbol(
    const yukiihook_c_image_view* view, const char* sym_name, const char* sym_version,
    uint32_t flags, yukiihook_c_symbol_info* out_info,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

YUKICONNECTOR_API int32_t yukiconnector_c_enumerate_image_symbols(
    const yukiihook_c_image_view* view, uint32_t resolve_flags, yukiihook_c_symbol_visit_fn visitor,
    void* user_data, yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;

#if YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86
/* Optional Intel exception-unwinder registration for a system-loaded module (main executable,
 * system dlopen DSO, or the SDK's own image) linking a hidden static unwinder. Register before
 * publishing hooks through which that module's C++ exceptions may propagate; a successful
 * registration pins the unwinder image for the lifetime of the SDK instance (no unregister
 * operation is provided). Private YukiLinker modules are outside the system loader table and
 * return YUKICONNECTOR_C_NOT_FOUND. */
YUKICONNECTOR_API int32_t yukiconnector_c_register_unwind_provider(
    const yukiihook_c_unwind_provider* provider,
    yukiconnector_c_error_info* out_err) YUKICONNECTOR_C_NOEXCEPT;
#endif
#endif  // YUKICONNECTOR_HAS_IHOOK

// NOLINTEND(modernize-use-using, modernize-redundant-void-arg)

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // YUKICONNECTOR_H_
