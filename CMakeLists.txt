# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

cmake_minimum_required(VERSION 3.22)

# Capture requested Android API level before project() loads the NDK toolchain.
set(_yukiconnector_requested_api "${ANDROID_PLATFORM}")
if(_yukiconnector_requested_api STREQUAL "")
  foreach(_yc_var IN ITEMS ANDROID_NATIVE_API_LEVEL CMAKE_ANDROID_API CMAKE_SYSTEM_VERSION)
    set(_yukiconnector_requested_api "${${_yc_var}}")
    if(NOT _yukiconnector_requested_api STREQUAL "")
      break()
    endif()
  endforeach()
endif()

project(YukiConnector VERSION 0.1.0 LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$")
  message(FATAL_ERROR "YukiConnector targets Linux and Android only")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(YUKICONNECTOR_WITH_LINKER "AUTO" CACHE STRING "Enable YukiLinker integration: AUTO, ON or OFF")
set(YUKICONNECTOR_WITH_PLT "AUTO" CACHE STRING "Enable YukiPLT integration: AUTO, ON or OFF")
set(YUKICONNECTOR_WITH_IHOOK "AUTO" CACHE STRING "Enable YukiIhook integration: AUTO, ON or OFF")
set_property(CACHE YUKICONNECTOR_WITH_LINKER PROPERTY STRINGS AUTO ON OFF)
set_property(CACHE YUKICONNECTOR_WITH_PLT PROPERTY STRINGS AUTO ON OFF)
set_property(CACHE YUKICONNECTOR_WITH_IHOOK PROPERTY STRINGS AUTO ON OFF)

set(YUKICONNECTOR_LIBRARY_TYPE "STATIC" CACHE STRING "YukiConnector library type: STATIC or SHARED")
set_property(CACHE YUKICONNECTOR_LIBRARY_TYPE PROPERTY STRINGS STATIC SHARED)
if(NOT YUKICONNECTOR_LIBRARY_TYPE MATCHES "^(STATIC|SHARED)$")
  message(FATAL_ERROR "YUKICONNECTOR_LIBRARY_TYPE must be STATIC or SHARED")
endif()

option(YUKICONNECTOR_LTO
  "Enable Full LTO for Release builds (propagated to YukiPLT, YukiIhook, and YukiLinker)" OFF)
option(YUKICONNECTOR_BUILD_LINKER_BOOTSTRAP "Build YukiLinker stage-one bootstrap DSO" OFF)
option(YUKICONNECTOR_WERROR "Treat compiler warnings as errors" ${PROJECT_IS_TOP_LEVEL})
option(YUKICONNECTOR_STEALTH_EMBED
  "Configure static embedded profile for self-unmapping/injected hosts (zero raw atfork/TSD/signal guards, LITE Ihook default, no stack protector)"
  OFF)

set(_yc_default_ihook_profile "FULL")
if(YUKICONNECTOR_STEALTH_EMBED)
  set(_yc_default_ihook_profile "LITE")
endif()
set(YUKICONNECTOR_IHOOK_PROFILE "${_yc_default_ihook_profile}" CACHE STRING
  "YukiIhook feature profile when built from source: FULL, CORE or LITE")
unset(_yc_default_ihook_profile)
set_property(CACHE YUKICONNECTOR_IHOOK_PROFILE PROPERTY STRINGS FULL CORE LITE)
if(NOT YUKICONNECTOR_IHOOK_PROFILE MATCHES "^(FULL|CORE|LITE)$")
  message(FATAL_ERROR "YUKICONNECTOR_IHOOK_PROFILE must be FULL, CORE or LITE")
endif()

set(YUKICONNECTOR_IHOOK_SYMBOL_RESOLVER "AUTO" CACHE STRING
  "Override YukiIhook read-only symbol resolver/enumeration when built from source: AUTO, ON or OFF")
set_property(CACHE YUKICONNECTOR_IHOOK_SYMBOL_RESOLVER PROPERTY STRINGS AUTO ON OFF)
if(NOT YUKICONNECTOR_IHOOK_SYMBOL_RESOLVER MATCHES "^(AUTO|ON|OFF)$")
  message(FATAL_ERROR "YUKICONNECTOR_IHOOK_SYMBOL_RESOLVER must be AUTO, ON or OFF")
endif()

set(YUKICONNECTOR_IHOOK_DEBUGDATA_XZ "AUTO" CACHE STRING
  "Override YukiIhook .gnu_debugdata XZ decompression when built from source: AUTO, ON or OFF")
set_property(CACHE YUKICONNECTOR_IHOOK_DEBUGDATA_XZ PROPERTY STRINGS AUTO ON OFF)
if(NOT YUKICONNECTOR_IHOOK_DEBUGDATA_XZ MATCHES "^(AUTO|ON|OFF)$")
  message(FATAL_ERROR "YUKICONNECTOR_IHOOK_DEBUGDATA_XZ must be AUTO, ON or OFF")
endif()

set(_yc_default_raw_atfork ON)
if(YUKICONNECTOR_STEALTH_EMBED)
  set(_yc_default_raw_atfork OFF)
endif()
option(YUKICONNECTOR_ENABLE_RAW_ATFORK
  "Allow libc pthread_atfork registration in native fork mode" ${_yc_default_raw_atfork})
unset(_yc_default_raw_atfork)

set(_yc_default_plt_rules ON)
if(YUKICONNECTOR_STEALTH_EMBED)
  set(_yc_default_plt_rules OFF)
endif()
option(YUKICONNECTOR_ENABLE_PLT_RULES
  "Enable managed YukiPLT RuleDriver lifecycle automation" ${_yc_default_plt_rules})
unset(_yc_default_plt_rules)

set(YUKICONNECTOR_SYSTEM_PHDR_ITERATOR "" CACHE STRING
  "Optional custom dl_iterate_phdr-compatible symbol for system ELF enumeration")
if(NOT "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" STREQUAL "" AND
   NOT "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
  message(FATAL_ERROR
    "YUKICONNECTOR_SYSTEM_PHDR_ITERATOR must be a valid C identifier (got '${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}')")
endif()

set(YUKICONNECTOR_CET_RUNTIME_DIR "" CACHE PATH
  "Optional prepared Intel Android CET runtime overlay for SHARED builds")

if(ANDROID)
  set(_yukiconnector_abi "${ANDROID_ABI}")
  if(_yukiconnector_abi STREQUAL "" AND DEFINED CMAKE_ANDROID_ARCH_ABI)
    set(_yukiconnector_abi "${CMAKE_ANDROID_ARCH_ABI}")
  endif()
  if(DEFINED ANDROID_PLATFORM_LEVEL AND NOT "${ANDROID_PLATFORM_LEVEL}" STREQUAL "")
    set(_yukiconnector_api "${ANDROID_PLATFORM_LEVEL}")
  elseif(DEFINED CMAKE_ANDROID_API AND NOT "${CMAKE_ANDROID_API}" STREQUAL "")
    set(_yukiconnector_api "${CMAKE_ANDROID_API}")
  else()
    set(_yukiconnector_api "${CMAKE_SYSTEM_VERSION}")
  endif()
  set(_yc_min_api 23)
  if(_yukiconnector_abi STREQUAL "riscv64")
    set(_yc_min_api 37)
  endif()
  if(NOT _yukiconnector_api MATCHES "^[0-9]+$" OR _yukiconnector_api LESS _yc_min_api)
    message(FATAL_ERROR
      "YukiConnector (${_yukiconnector_abi}) requires Android API ${_yc_min_api}+ (got ${_yukiconnector_api})")
  endif()
  if(DEFINED ANDROID_NDK_REVISION AND
     (_yukiconnector_api STREQUAL "${NDK_ABI_${_yukiconnector_abi}_MIN_OS_VERSION}" OR
      _yukiconnector_api STREQUAL "${NDK_MIN_PLATFORM_LEVEL}") AND
     NOT _yukiconnector_requested_api STREQUAL "" AND NOT _yukiconnector_requested_api STREQUAL "latest")
    string(REGEX REPLACE "^android-" "" _yc_req_num "${_yukiconnector_requested_api}")
    if(DEFINED NDK_PLATFORM_ALIAS_${_yc_req_num})
      string(REGEX REPLACE "^android-" "" _yc_req_num "${NDK_PLATFORM_ALIAS_${_yc_req_num}}")
    endif()
    if(NOT _yc_req_num MATCHES "^[0-9]+$" OR _yc_req_num LESS _yc_min_api)
      message(FATAL_ERROR
        "YukiConnector (${_yukiconnector_abi}) requires Android API ${_yc_min_api}+, requested ${_yc_req_num}")
    endif()
  endif()
endif()

include(CheckCXXSourceCompiles)
include(CheckCXXCompilerFlag)

if(NOT DEFINED YUKICONNECTOR_TARGET_IS_ARM64)
  set(_yc_saved_try_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  check_cxx_source_compiles("
#if !defined(__aarch64__)
#error not arm64
#endif
int yc_arm64_probe(void) { return 0; }
" YUKICONNECTOR_TARGET_IS_ARM64)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_yc_saved_try_type}")
  unset(_yc_saved_try_type)
endif()
if(YUKICONNECTOR_TARGET_IS_ARM64 AND NOT DEFINED YUKICONNECTOR_HAS_BRANCH_PROTECTION)
  set(_yc_saved_try_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  check_cxx_compiler_flag("-mbranch-protection=standard" YUKICONNECTOR_HAS_BRANCH_PROTECTION)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_yc_saved_try_type}")
  unset(_yc_saved_try_type)
endif()

include(cmake/YukiConnectorDeps.cmake)
include(cmake/YukiConnectorSources.cmake)
if(YUKICONNECTOR_FCF_PROTECTION_FLAG AND TARGET yukiplt)
  get_target_property(_yc_plt_imported yukiplt IMPORTED)
  if(NOT _yc_plt_imported)
    target_compile_options(yukiplt PRIVATE ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
  endif()
  unset(_yc_plt_imported)
endif()
add_subdirectory(src)
