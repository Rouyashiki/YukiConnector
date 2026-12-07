# YukiConnector

A standalone integration and lifecycle orchestration SDK connecting `YukiLinker`,
`YukiPLT`, and `YukiIhook` behind a versioned C11 ABI (`<yukiconnector.h>`) and
header-only C++17 RAII wrappers (`<yukiconnector.hpp>`), without cross-coupling
the underlying libraries.

| Platform / ABI | `YukiLinker` | `YukiPLT` | `YukiIhook` | Minimum API |
| --- | --- | --- | --- | --- |
| Android `arm64-v8a`, `armeabi-v7a` | Optional (`AUTO` = `ON`, API 26+) | Optional (`AUTO` = `ON`) | Optional (`AUTO` = `ON`) | 23 (26 with `YukiLinker`) |
| Android `x86_64` | Optional (`AUTO` = `ON`, API 26+) | Optional (`AUTO` = `ON`) | Unsupported (`OFF`) | 23 (26 with `YukiLinker`) |
| Android `x86` | Unsupported (`OFF`) | Optional (`AUTO` = `ON`) | Unsupported (`OFF`) | 23 |
| Android `riscv64` | Optional (`AUTO` = `ON`, API 37+) | Optional (`AUTO` = `ON`) | Unsupported (`OFF`) | 37 |
| Linux Host | Unsupported (`OFF`) | Optional (`AUTO` = `ON`) | Optional (`AUTO` = `ON`) | — |

Each component can be trimmed at configure time with `YUKICONNECTOR_WITH_LINKER`,
`YUKICONNECTOR_WITH_PLT`, and `YUKICONNECTOR_WITH_IHOOK` (`AUTO`, `ON`, or `OFF`).
Each Android ABI installs under `lib/<abi>/` and shares one installation prefix.

```cmake
find_package(YukiConnector CONFIG REQUIRED)
target_link_libraries(core PRIVATE YukiConnector::yukiconnector)
```

YukiConnector coordinates owning or borrowed `YukiLinker` runtimes, out-of-band
anonymous private-image tracking, two-phase side-effect-free `PRE_UNMAP` busy
vetoes, ordered `pthread_atfork` and host-dispatcher fork bracketing, automatic
per-target-address `SlotInterceptor` splitting for heterogeneous multi-image
PLT closure rules, zero-`.text`-patch PLT chains and listeners, PLT-first
`HybridHook` inline fallback, and zero-shadow-registry inline/symbol forwarding.

- [Build and integrate](docs/building.md)
- [C and C++ API](docs/api.md)
- [Lifecycle, busy vetoes, and fork coordination](docs/lifecycle.md)

The standalone C11, C++17, and package/source consumer hosts live under `tests/`.

Licensed under [Apache-2.0](LICENSE).
