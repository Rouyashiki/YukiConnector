# Build and integrate

Use CMake 3.22 or newer, Ninja, and Android NDK `30.0.16248370` (or Clang on
Linux). Configure a separate build directory for each Android ABI:

```sh
cmake -S . -B out/arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-31 \
  -DCMAKE_BUILD_TYPE=Release
cmake --build out/arm64
cmake --install out/arm64 --prefix "$PWD/out/install"
```

All supported Android ABIs can install into the same prefix. Exported targets,
`android-api.txt`, and `features.cmake` live under
`lib/cmake/YukiConnector/<abi>/`, while the public headers `yukiconnector.h` and
`yukiconnector.hpp` install directly under `include/`.

## Build options

| Option | Default | Effect |
| --- | --- | --- |
| `YUKICONNECTOR_WITH_LINKER` | `AUTO` | Enable `YukiLinker` integration (`AUTO`, `ON`, `OFF`) |
| `YUKICONNECTOR_WITH_PLT` | `AUTO` | Enable `YukiPLT` integration (`AUTO`, `ON`, `OFF`) |
| `YUKICONNECTOR_WITH_IHOOK` | `AUTO` | Enable `YukiIhook` integration (`AUTO`, `ON`, `OFF`) |
| `YUKICONNECTOR_LIBRARY_TYPE` | `STATIC` | `STATIC` archive or `SHARED` DSO (`SHARED` requires `YUKICONNECTOR_WITH_LINKER=OFF`) |
| `YUKICONNECTOR_BUILD_LINKER_BOOTSTRAP` | `OFF` | Also build `YukiLinker::bootstrap` when building `YukiLinker` from source |
| `YUKICONNECTOR_LTO` | `OFF` | Enable Full LTO for Release builds (propagated to `YukiPLT`, `YukiIhook`, and `YukiLinker`) |
| `YUKICONNECTOR_STEALTH_EMBED` | `OFF` | Configure static embedded profile for self-unmapping hosts (`PT_TLS == 0`, zero extra `pthread_key_create` / `pthread_atfork`, `LITE` `YukiIhook` default, no stack protector) |
| `YUKICONNECTOR_IHOOK_PROFILE` | `FULL` (`LITE` when `STEALTH_EMBED=ON`) | `YukiIhook` feature profile (`FULL`, `CORE`, `LITE`) when built from source |
| `YUKICONNECTOR_IHOOK_SYMBOL_RESOLVER` | `AUTO` | Override `YukiIhook` read-only ELF symbol resolver/enumeration (`AUTO`, `ON`, `OFF`) when built from source |
| `YUKICONNECTOR_IHOOK_DEBUGDATA_XZ` | `AUTO` | Override `YukiIhook` `.gnu_debugdata` XZ decompression (`AUTO`, `ON`, `OFF`) when built from source |
| `YUKICONNECTOR_ENABLE_RAW_ATFORK` | `ON` (`OFF` when `STEALTH_EMBED=ON`) | Allow `pthread_atfork` registration in native fork mode |
| `YUKICONNECTOR_ENABLE_PLT_RULES` | `ON` | Compile the managed `YukiPLT` rule driver (`OFF` omits `rule_driver_*` state for standalone stealth/unwind hosts) |
| `YUKICONNECTOR_SYSTEM_PHDR_ITERATOR` | `""` | Custom `dl_iterate_phdr`-compatible C identifier propagated to `YukiConnector`, `YukiPLT`, and `YukiIhook` |
| `YUKICONNECTOR_CET_RUNTIME_DIR` | `""` | Optional prepared Intel Android CET runtime overlay directory for `x86_64`/`x86` `SHARED` builds (propagated to `YukiIhook`, `YukiPLT`, and `libyukiconnector.so`) |
| `YUKICONNECTOR_WERROR` | `${PROJECT_IS_TOP_LEVEL}` | Treat compiler warnings as errors |

The bundled YukiPLT SDK compiles all its implementation files with
`-fno-exceptions` and leaves host exception settings unchanged. Static, shared
and embedded builds use the same checked, move-only C++ result storage.
`YUKIPLT_EMBEDDED=ON` requires a static POSIX build. Rebuild C++ consumers
with matching YukiPLT headers and the exported target. The C ABI remains v1.

For a source build, `AUTO` uses the selected profile and any explicit
`YUKIIHOOK_ENABLE_SYMBOL_RESOLVER` or `YUKIIHOOK_ENABLE_DEBUGDATA_XZ` settings.
Setting the corresponding Connector option to `ON` or `OFF` temporarily overrides
that choice. Switching back to `AUTO` in the same build directory restores it.
YukiIhook still enables the resolver when symbol hooks are enabled and disables
XZ when the resolver is disabled.

Older Connector builds wrote these overrides directly into YukiIhook's cache.
To restore profile defaults after upgrading, select `AUTO` and pass
`-UYUKIIHOOK_ENABLE_SYMBOL_RESOLVER` or `-UYUKIIHOOK_ENABLE_DEBUGDATA_XZ` for
each setting you want to reset. Other explicit settings remain in effect.

Every YukiIhook source tree or installed package must declare
`yukiihook_c_enumerate_image_symbols` (and `yukiihook_c_register_unwind_provider`
on `x86_64` / `i386`), including with both options at `AUTO`.
Configuration checks the selected header because older packages share the
same version number. Use a matching header and library from the pinned
submodule or a newer compatible SDK. Explicit Connector overrides also
require support for parent options.

On Android `x86_64` (API 26+) with `YukiLinker` enabled, `YukiConnector` binds
its `ImageProvider` into `YukiIhook`, enabling private and system symbol hooks
without relying on native Bionic linker hooks. When `YukiLinker` is disabled (for
example on 32-bit Android `x86` or API 23–25 builds), standalone deferred Bionic
`SymbolHook` monitoring follows `YukiIhook`'s Android API 31+ native linker
baseline while immediate inline hooks, `PltClosureHook`, `PltChain`,
`PltListenerHub`, and `HybridHook` remain available from API 23+.

Component source discovery checks an existing CMake target first, then an
explicit `YUKICONNECTOR_<COMPONENT>_SOURCE_DIR` cache path,
`third_party/<component>`, a sibling `../<Component>` checkout, and finally
`find_package`.

`YUKICONNECTOR_LIBRARY_TYPE=SHARED` rejects `YUKICONNECTOR_ENABLE_LINKER=ON` and
requires `YukiPLT::yukiplt` and `YukiIhook::yukiihook` to be shared libraries so
singleton runtime and registry state is never duplicated across DSOs.

## Package consumption

```cmake
cmake_minimum_required(VERSION 3.22)
project(MyCore LANGUAGES C CXX)
find_package(YukiConnector CONFIG REQUIRED)
add_library(core SHARED core.cpp)
target_link_libraries(core PRIVATE YukiConnector::yukiconnector)
```

When `YukiLinker` is enabled on Android, `YukiConnector::linker_anonymous_core`
is also exposed as an alias to `YukiLinker::anonymous_core` (and
`YukiConnector::linker_bootstrap` when `YUKICONNECTOR_BUILD_LINKER_BOOTSTRAP=ON`)
for self-mapped anonymous Core targets.

When cross-compiling with `android.toolchain.cmake`, pass
`-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH` so CMake searches host installation
prefixes alongside the NDK sysroot.

## Source consumption

Core targets that embed runtime translation units directly can include
`cmake/YukiConnectorSources.cmake` after adding the SDK subdirectory:

```cmake
add_subdirectory(path/to/YukiConnector sdk)
include(path/to/YukiConnector/cmake/YukiConnectorSources.cmake)
target_sources(core PRIVATE ${YUKICONNECTOR_SOURCES})
target_include_directories(core PRIVATE ${YUKICONNECTOR_INCLUDE_DIRS})
target_compile_definitions(core PRIVATE ${YUKICONNECTOR_EMBED_DEFINITIONS})
target_compile_options(core PRIVATE ${YUKICONNECTOR_EMBED_COMPILE_OPTIONS})
```

Include this manifest in the directory that creates the target (or call
`yukiconnector_apply_embedded_source_options(core)`). It applies
`-fno-exceptions` only to the YukiConnector source files while
`YUKICONNECTOR_EMBED_COMPILE_OPTIONS` forwards target-wide control-flow
protection flags (`-fcf-protection` on `x86_64`/`i386`,
`-mbranch-protection=standard` on `arm64`). Host files keep their own C++
exception and RTTI settings.

Link `core` against the enabled component targets (`YukiLinker::runtime`,
`YukiPLT::yukiplt`, `YukiIhook::yukiihook`), `Threads::Threads`, and
`${CMAKE_DL_LIBS}`.

## Native and consumer hosts

Configure `tests/` as an independent CMake project to build `c_host`, `cpp_host`,
and the fixture DSOs:

```sh
cmake -S tests -B out/tests -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build out/tests
ctest --test-dir out/tests --output-on-failure
```

Configure `tests/consumer/` to test either an installed prefix
(`-DYUKICONNECTOR_RUNTIME_FORM=package`) or direct source embedding
(`-DYUKICONNECTOR_RUNTIME_FORM=sources`) for `C` or `CXX` callers.
