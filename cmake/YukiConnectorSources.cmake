# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

# This manifest is also usable by source-embedding hosts.
set(YUKICONNECTOR_INCLUDE_DIRS
  "${CMAKE_CURRENT_LIST_DIR}/../include"
  "${CMAKE_CURRENT_LIST_DIR}/../src"
)

set(YUKICONNECTOR_SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/../src/runtime.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/tracked_images.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/linker_plt.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/linker_ihook.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/plt_ihook.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/ihook_api.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/stealth_session.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/system_unwind.cpp"
)

# Keep host translation units independent when sources share a target.
if(NOT CMAKE_SCRIPT_MODE_FILE)
  set(_yc_no_exceptions_options -fno-exceptions
    "$<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_LIST_DIR}/../src/no_exceptions.hpp>")
  set_property(SOURCE ${YUKICONNECTOR_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
    ${_yc_no_exceptions_options})
endif()

function(yukiconnector_apply_embedded_source_options target)
  if(TARGET "${target}" AND DEFINED YUKICONNECTOR_SOURCES)
    set_property(SOURCE ${YUKICONNECTOR_SOURCES} TARGET_DIRECTORY "${target}" APPEND PROPERTY
      COMPILE_OPTIONS
      -fno-exceptions
      "$<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../src/no_exceptions.hpp>")
  endif()
endfunction()

set(_yc_src_abi "${CMAKE_ANDROID_ARCH_ABI}")
if(NOT _yc_src_abi)
  set(_yc_src_abi "${ANDROID_ABI}")
endif()
set(_yc_src_api "${ANDROID_NATIVE_API_LEVEL}")
if(NOT _yc_src_api AND DEFINED ANDROID_PLATFORM_LEVEL AND NOT "${ANDROID_PLATFORM_LEVEL}" STREQUAL "")
  set(_yc_src_api "${ANDROID_PLATFORM_LEVEL}")
endif()
if(NOT _yc_src_api AND "${ANDROID_PLATFORM}" MATCHES "([0-9]+)$")
  set(_yc_src_api "${CMAKE_MATCH_1}")
endif()
if(NOT _yc_src_api AND DEFINED CMAKE_ANDROID_API AND NOT "${CMAKE_ANDROID_API}" STREQUAL "")
  set(_yc_src_api "${CMAKE_ANDROID_API}")
endif()
if(NOT _yc_src_api AND DEFINED CMAKE_SYSTEM_VERSION AND "${CMAKE_SYSTEM_VERSION}" MATCHES "^[0-9]+$")
  set(_yc_src_api "${CMAKE_SYSTEM_VERSION}")
endif()

set(_yc_src_auto_linker 0)
set(_yc_src_auto_ihook 1)
if(ANDROID)
  if(_yc_src_abi STREQUAL "riscv64")
    if(_yc_src_api MATCHES "^[0-9]+$" AND _yc_src_api GREATER_EQUAL 37)
      set(_yc_src_auto_linker 1)
    endif()
  elseif(NOT _yc_src_abi STREQUAL "x86")
    if(_yc_src_api MATCHES "^[0-9]+$" AND _yc_src_api GREATER_EQUAL 26)
      set(_yc_src_auto_linker 1)
    endif()
  endif()
  if(NOT _yc_src_abi MATCHES "^(arm64-v8a|armeabi-v7a)$")
    set(_yc_src_auto_ihook 0)
  endif()
endif()

function(_yc_src_resolve_backend _enable_var _resolved_var _with_var _target_name _auto_val _out_var)
  if(DEFINED ${_enable_var})
    if(${_enable_var})
      set(${_out_var} 1 PARENT_SCOPE)
    else()
      set(${_out_var} 0 PARENT_SCOPE)
    endif()
    return()
  endif()
  if(TARGET yukiconnector AND DEFINED ${_resolved_var})
    if(${_resolved_var})
      set(${_out_var} 1 PARENT_SCOPE)
    else()
      set(${_out_var} 0 PARENT_SCOPE)
    endif()
    return()
  endif()
  if(DEFINED ${_with_var})
    string(TOUPPER "${${_with_var}}" _wval)
    if(_wval MATCHES "^(ON|TRUE|1|YES)$")
      set(${_out_var} 1 PARENT_SCOPE)
      return()
    elseif(_wval MATCHES "^(OFF|FALSE|0|NO)$")
      set(${_out_var} 0 PARENT_SCOPE)
      return()
    endif()
  endif()
  if(TARGET ${_target_name})
    set(${_out_var} 1 PARENT_SCOPE)
  else()
    set(${_out_var} ${_auto_val} PARENT_SCOPE)
  endif()
endfunction()

_yc_src_resolve_backend(YUKICONNECTOR_ENABLE_LINKER _YUKICONNECTOR_RESOLVED_ENABLE_LINKER
  YUKICONNECTOR_WITH_LINKER YukiLinker::runtime ${_yc_src_auto_linker} _yc_src_has_linker)
_yc_src_resolve_backend(YUKICONNECTOR_ENABLE_PLT _YUKICONNECTOR_RESOLVED_ENABLE_PLT
  YUKICONNECTOR_WITH_PLT YukiPLT::yukiplt 1 _yc_src_has_plt)
_yc_src_resolve_backend(YUKICONNECTOR_ENABLE_IHOOK _YUKICONNECTOR_RESOLVED_ENABLE_IHOOK
  YUKICONNECTOR_WITH_IHOOK YukiIhook::yukiihook ${_yc_src_auto_ihook} _yc_src_has_ihook)

set(_yc_src_stealth_default 1)
if(DEFINED YUKICONNECTOR_STEALTH_EMBED AND YUKICONNECTOR_STEALTH_EMBED)
  set(_yc_src_stealth_default 0)
endif()

set(_yc_src_raw_atfork ${_yc_src_stealth_default})
if(DEFINED YUKICONNECTOR_ENABLE_RAW_ATFORK)
  if(YUKICONNECTOR_ENABLE_RAW_ATFORK)
    set(_yc_src_raw_atfork 1)
  else()
    set(_yc_src_raw_atfork 0)
  endif()
endif()
set(_yc_src_plt_rules ${_yc_src_stealth_default})
if(DEFINED YUKICONNECTOR_ENABLE_PLT_RULES)
  if(YUKICONNECTOR_ENABLE_PLT_RULES)
    set(_yc_src_plt_rules 1)
  else()
    set(_yc_src_plt_rules 0)
  endif()
endif()

set(YUKICONNECTOR_EMBED_DEFINITIONS
  "YUKICONNECTOR_STATIC=1"
  "YUKICONNECTOR_HAS_LINKER=${_yc_src_has_linker}"
  "YUKICONNECTOR_HAS_PLT=${_yc_src_has_plt}"
  "YUKICONNECTOR_HAS_IHOOK=${_yc_src_has_ihook}"
  "YUKICONNECTOR_ENABLE_RAW_ATFORK=${_yc_src_raw_atfork}"
  "YUKICONNECTOR_ENABLE_PLT_RULES=${_yc_src_plt_rules}"
)
if(DEFINED YUKICONNECTOR_SYSTEM_PHDR_ITERATOR AND NOT "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" STREQUAL "")
  list(APPEND YUKICONNECTOR_EMBED_DEFINITIONS
    "YUKICONNECTOR_SYSTEM_PHDR_ITERATOR=${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}")
endif()

unset(_yc_src_abi)
unset(_yc_src_api)
unset(_yc_src_auto_linker)
unset(_yc_src_auto_ihook)
unset(_yc_src_stealth_default)
unset(_yc_src_has_linker)
unset(_yc_src_has_plt)
unset(_yc_src_has_ihook)
unset(_yc_src_raw_atfork)
unset(_yc_src_plt_rules)
