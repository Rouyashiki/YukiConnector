# Lifecycle, busy vetoes, and fork coordination

## Owning and borrowed YukiLinker runtimes

Each linked DSO copy of `YukiLinker::runtime` permits one terminal
`yukilinker_c_runtime` instance:

- **Borrowed mode (`cfg.external_linker != NULL` or `YUKICONNECTOR_C_NO_OWNED_LINKER`)**:
  YukiConnector attaches its observer multiplexer and `TrackedImageTable` to the
  caller's existing `yukilinker_c_runtime` (either immediately via
  `cfg.external_linker`, or later via `attach_linker` / `detach_linker` when
  `YUKICONNECTOR_C_NO_OWNED_LINKER` is set) and leaves that runtime alive on
  `Runtime::shutdown()`.
- **Owning mode (`cfg.external_linker == NULL`)**: YukiConnector creates the
  `yukilinker_c_runtime` (using `cfg.linker_services` or built-in Bionic
  `dlopen`/`android_dlopen_ext`/`dlsym`/`dlvsym`/`dl_iterate_phdr` services).
  `Runtime::shutdown()` pre-checks `yukilinker_c_query_stats` before detaching
  observers or providers; if any module handles or pending operations remain,
  shutdown fails non-destructively with `YUKICONNECTOR_C_BUSY` so the caller can
  close open modules and retry.

## Anonymous private images and two-phase PRE_UNMAP vetoes

`TrackedImageTable` caches in-memory `PT_PHDR` / `PT_LOAD` program-header pointers
and mapping bounds out of band on `PRE_INIT` and snapshot enumeration. Private
`file_backed = 0` modules remain inspectable and symbol-resolvable even if the
in-memory ELF header magic is zeroed after load, without re-entering
`yukilinker_c_snapshot_acquire` from inside an observer callback.

When `YukiLinker` dispatches `YUKILINKER_C_OBSERVER_PRE_UNMAP`, the multiplexer
executes a strict two-phase protocol:

1. **Dry-run busy check (zero state mutation)**: checks `YukiPLT` fork-draining
   status, in-flight `active_calls` on all tracked `SlotInterceptor`s bound to
   the closing `instance_token`, `YukiIhook` `PRE_UNMAP_CHECK` trampoline/proxy
   occupancy, and the optional `cfg.host_observer` callback. Any refusal returns
   `YUKILINKER_C_BUSY` while leaving both inline `.text` hooks and GOT/PLT hooks
   intact.
2. **Commit teardown**: detaches `YukiIhook` inline `SymbolHook`s (`PRE_UNMAP`)
   and `YukiPLT` GOT bindings (`notify_unloading`). Once `YukiLinker` completes
   `munmap` and dispatches `RETIRED`, YukiConnector notifies `UNMAPPED`, invokes
   `yukiplt_c_forget_image` and `prune_history`, forwards `RETIRED` to
   `host_observer`, and removes the `TrackedImageTable` entry.

## Ordered fork coordination

When `YUKICONNECTOR_C_MANAGE_ATFORK` is set (default) or armed later via
`enable_atfork` / `disable_atfork`, YukiConnector subscribes
both `YukiIhook` and `YukiPLT` in `HOST_DISPATCHER` mode (inheriting
`cfg.fork_timeout_ms`, or `fork_dispatcher->timeout_ms` when nonzero, or
`5000 ms` by default), exposes `fork_ready` to inspect aggregate pre/post-fork
health across managed engines, and enforces a deterministic cross-library order across
native `pthread_atfork`, an external `cfg.fork_dispatcher`, or manual
`prepare_fork` / `after_fork_{parent,child}` brackets:

1. **Prepare**: `unwind_bridge` (when `YukiPLT` is enabled) -> `YukiIhook` -> `YukiPLT` -> `YukiLinker`.
2. **Parent**: `YukiLinker` -> `YukiPLT` -> `YukiIhook` -> `unwind_bridge`.
3. **Child**: reset internal PID locks and `unwind_bridge` -> `YukiLinker` -> `YukiPLT` ->
   `YukiIhook` -> automatically rebind `yukilinker_c_image_observer_bind` so
   private module loads in the child continue driving `RuleDriver` and
   `ImageProvider`. Standalone `LinkerIhookBridge` callers perform the same
   child observer rebind via `yukiconnector_c_linker_ihook_after_fork_child` /
   `LinkerIhookBridge::after_fork_child()` after `yukilinker_c_after_fork(linker, 1)`.

## Stealth session gate and scoped unwind bridge

When `YukiPLT` is enabled (`Feature::kStealthSession`, `Feature::kUnwindBridge`),
embedded hosts can coordinate PLT/inline retirement and managed `fork()` without
duplicating session state:

- `stealth::Operation` and `stealth::ExternalScope` serialize mutation, recovery,
  retirement, and `fork()` admission while sharing a single `yukiplt::MapsCache`
  that automatically refreshes across `stealth::fork_process()` and invalidates on
  mapping changes.
- `stealth::fork_process()` coordinates `unwind_bridge` -> `YukiIhook` -> `YukiPLT` -> `YukiLinker`
  fork brackets alongside optional host fork hooks; it is mutually exclusive with
  `YUKICONNECTOR_C_MANAGE_ATFORK` (and `Runtime` instances using `pthread_atfork` or
  an external `fork_dispatcher`). `Runtime` (`pthread_atfork`, external `fork_dispatcher`,
  and manual `prepare_fork`) synchronizes `unwind_bridge` locking across `fork()`.
- `unwind_bridge::attach()` / `detach()` / `recover()` refcount PLT redirections of
  `dl_iterate_phdr` (and ARM32 `dl_unwind_find_exidx`) on `SYSTEM`-loaded module
  images and up to 3 external shared unwinder DSOs (probing `_Unwind_RaiseException`,
  `__cxa_throw`, `_Unwind_Resume`, and `__gxx_personality_v0`), blocking host retirement
  while hooks remain active or recovery is pending, and reclaiming idle storage in
  `yukiconnector_c_trim_idle_storage()`. Never call `unwind_bridge_*` from inside a
  `dlopen` constructor or a `dl_iterate_phdr` callback because it acquires the loader
  lock via `system_iterate_phdr` alongside internal bridge locking.

## Explicit RAII release

Following `YukiLinker` and `YukiPLT`, destructors of `Runtime`, `RuleDriver`,
`LinkerIhookBridge`, `PltClosureHook`, `PltChain`, `PltListenerHub`, and
`HybridHook` never perform fallible implicit unhook or unbind mutations; if an
owner is destroyed while still active, it abandons ownership safely so live
stubs and published original pointers are never freed under in-flight threads.
Call `shutdown()`, `destroy()`, or `uninstall()` explicitly and check the
returned `ErrorInfo`.
