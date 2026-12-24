# C and C++ API

`<yukiconnector.h>` declares the version 1 C11 ABI (`yukiconnector_c_` prefix).
`<yukiconnector.hpp>` wraps the C11 entry points in header-only C++17 classes
and `Result<T>` values under `namespace yukiconnector` with `-fno-exceptions`
and `-fno-rtti` compatibility.

`yukiconnector_c_abi_version()` returns `1`. `yukiconnector_c_has_feature()`
queries active compile-time and target capabilities (`FEATURE_LINKER`,
`FEATURE_PLT`, `FEATURE_IHOOK`, `FEATURE_FORK_COORDINATOR`,
`FEATURE_OBSERVER_MUX`, `FEATURE_RULE_DRIVER`, `FEATURE_PLT_CLOSURE`,
`FEATURE_HYBRID_HOOK`, `FEATURE_STEALTH_SESSION`, `FEATURE_UNWIND_BRIDGE`).

## Unified error model

Every fallible C operation returns a `yukiconnector_c_status` (`YUKICONNECTOR_C_OK == 0`)
and optionally populates `yukiconnector_c_error_info`:

- `status`: normalized `yukiconnector_c_status` code.
- `source`: originating subsystem (`NONE`, `CONNECTOR`, `LINKER`, `PLT`, `IHOOK`).
- `raw_code`: unmodified error integer from the originating subsystem.
- `sys_errno`: preserved OS `errno` when reported by `YukiLinker` or `YukiPLT`.
- `stage`: subsystem failure stage (`yukilinker_c_stage` or `yukiihook_c_install_stage`).

Initialize option and configuration records with `yukiconnector_c_config_init`
and `yukiconnector_c_error_info_init` so `struct_size` matches the caller's header.

## Image symbol visitor contract

The `enumerate_image_symbols` C++ template checks at compile time that the
visitor accepts `(const yukiihook_c_symbol_info&, const char*, const char*)`
and can return a `bool` without throwing. Return `true` to continue or `false`
to stop. The `yukiihook_c_symbol_visit_fn` overload uses the C convention of
zero to continue and nonzero to stop. Its caller must prevent exceptions
from leaving the callback. Copy any strings needed beyond the callback.

## Runtime and standalone bridges

| Area | C entry points (`yukiconnector_c_*`) | C++17 wrappers (`yukiconnector::*`) |
| --- | --- | --- |
| Unified runtime | `create`, `destroy`, `enable_atfork`, `disable_atfork`, `fork_ready`, `prepare_fork`, `after_fork_parent`, `after_fork_child`, `trim_idle_storage` | `Runtime`, `Config`, `trim_idle_storage` |
| Private loader & lookup | `attach_linker`, `detach_linker`, `borrow_linker`, `is_owning_linker`, `open_private_path`, `open_private_fd`, `close_module`, `resolve_symbol`, `plt_image_from_handle`, `plt_image_from_id` | `Runtime::attach_linker`, `detach_linker`, `open_private_path`, `open_private_fd`, `close_module`, `resolve_symbol`, `plt_image_from_handle`, `plt_image_from_id` |
| Linker-Ihook provider | `linker_ihook_bind`, `linker_ihook_after_fork_child`, `linker_ihook_unbind` | `LinkerIhookBridge` |
| PLT rule driver | `rule_driver_create`, `rule_driver_destroy`, `rule_driver_borrow_rules`, `rule_driver_add_rule`, `rule_driver_add_function_rule`, `rule_driver_add_closure_rule`, `rule_driver_remove_rule`, `rule_driver_refresh`, `rule_driver_release_image`, `rule_driver_prune_history`, `rule_driver_track_slot`, `rule_driver_untrack_slot` | `RuleDriver`, `RuleDriverView` |
| Zero-`.text` PLT bridges | `plt_image_from_view`, `plt_install_closure*`, `plt_closure_load_original`, `plt_uninstall_closure`, `plt_abandon_closure`, `plt_chain_*`, `plt_listener_*` | `PltClosureHook`, `PltChain`, `PltListenerHub` |
| PLT-first hybrid hook | `hybrid_install`, `hybrid_load_original`, `hybrid_uninstall`, `hybrid_abandon` | `HybridHook` |
| Stealth session & managed fork | `stealth_operation_*`, `stealth_external_*`, `stealth_dispatch_allowed`, `stealth_set_recovery`, `stealth_recovery_pending`, `stealth_retirement_window_ready`, `stealth_maps_cache_opaque`, `stealth_capture_maps`, `stealth_invalidate_fork_cache`, `stealth_cache_window_active`, `stealth_shutdown`, `stealth_set_underlying_fork`, `stealth_underlying_fork`, `stealth_fork` | `stealth::{Operation, ExternalScope, dispatch_allowed, set_recovery, recovery_pending, retirement_window_ready, maps_cache, capture_maps, unhook, invalidate_fork_cache, cache_window_active, shutdown, set_underlying_fork, underlying_fork, fork_process}` |
| Scoped unwind bridge | `unwind_bridge_configure`, `unwind_bridge_attach`, `unwind_bridge_detach`, `unwind_bridge_recover`, `unwind_bridge_has_active_hooks`, `unwind_bridge_trim_idle_storage` | `unwind_bridge::{Config, Binding, configure, attach, detach, recover, has_active_hooks, trim_idle_storage}` |
| Zero-shadow-registry inline & symbol forwarding | `inline_install*`, `inline_uninstall`, `inline_chain_*`, `inline_drain_and_check_idle`, `inline_attach`, `inline_detach`, `symbol_install*`, `symbol_chain_add`, `symbol_attach`, `symbol_uninstall`, `resolve_image_symbol`, `enumerate_image_symbols`, `register_unwind_provider` (`x86_64`/`i386` only) | `inline_*`, `symbol_*`, `resolve_image_symbol`, `enumerate_image_symbols`, `register_unwind_provider` (`x86_64`/`i386` only), `Runtime::{hook,chain,attach}_{inline,symbol}*`, `Runtime::register_unwind_provider` (`x86_64`/`i386` only) |

Call and use `stealth::maps_cache()` / `yukiconnector_c_stealth_maps_cache_opaque()`
and `stealth::capture_maps()` / `yukiconnector_c_stealth_capture_maps()` only while
holding a `stealth::Operation` so cache access stays serialized against fork and
shutdown.

## Zero-shadow-registry forwarding and escape hatches

YukiConnector never duplicates `YukiPLT` or `YukiIhook` handle registries:

- `inline_*` and `symbol_*` forwarding entry points translate options (including
  automatic `stage` capture into `ErrorInfo` and `OriginalSlot<Fn>*` pre-publication)
  and return native `yukiihook::Hook`, `ChainNode`, `Listener`, and `SymbolHook`
  RAII handles directly.
- `RuleDriver::raw_rules()`, `Runtime::raw_linker()`, and
  `Runtime::plt_image_from_handle()` expose the underlying C handles so callers
  can invoke advanced `YukiLinker`, `YukiPLT`, or `YukiIhook` operations without
  wrapper indirection.
- Wildcard `RuleDriver::add_closure_rule` (`BASENAME`, `PATH`, `ANY`)
  automatically shares one `SlotInterceptor` across bindings resolving to the
  same target address and splits dedicated `SlotInterceptor`s whenever
  simultaneously live images bind the symbol to distinct provider addresses.
- On `x86_64` and `i386` (`#if YUKICONNECTOR_HAS_IHOOK && (YUKIIHOOK_ARCH_X64 || YUKIIHOOK_ARCH_X86)`),
  `yukiconnector_c_register_unwind_provider`, `yukiconnector::register_unwind_provider`,
  and `Runtime::register_unwind_provider` forward a system-loaded module's
  (main executable, system `dlopen` DSO, or the SDK's own image) hidden static
  `_Unwind_GetIP` / `_Unwind_SetGR` / `_Unwind_SetIP` / `_Unwind_Resume` table to
  `YukiIhook` with unified `ErrorInfo` mapping. Call the zero-argument C++ helper
  inside each system-loaded module that links a hidden static unwinder before
  publishing hooks through which its C++ exceptions may propagate. A successful
  registration pins that unwinder image for the lifetime of the SDK instance (no
  unregister operation is provided); private `YukiLinker` modules are outside the
  system loader table and return `YUKICONNECTOR_C_NOT_FOUND` (`Status::kNotFound`).
