# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

# This manifest is also usable by source-embedding hosts.
function(_yukiconnector_directory_probe_options result)
  if(CMAKE_SCRIPT_MODE_FILE)
    set(${result} "" PARENT_SCOPE)
    return()
  endif()
  get_directory_property(_options COMPILE_OPTIONS)
  set(_selected "")
  set(_match_re "(^|[; :,\"'])(-fcf-protection(=[^;>, \"']*)?|-m32|-m64|-mx32|-miamcu|-march=[^;>, \"']*|--target=[^;>, \"']*|-target|--sysroot=[^;>, \"']*|--sysroot|-B[^;>, \"']*|-B|--gcc-toolchain=[^;>, \"']*)($|[;>, \"'])")
  set(_pair_re "^(-target|--sysroot|-B)$")
  if(_options MATCHES "-fcf-protection|-m32|-m64|-mx32|-miamcu|-march=|--target=|-target|--sysroot|-B|--gcc-toolchain=")
    set(_depth 0)
    set(_group "")
    set(_take_next FALSE)
    foreach(_part IN LISTS _options)
      list(APPEND _group "${_part}")
      string(REGEX MATCHALL "\\$<|>" _tokens "${_part}")
      foreach(_token IN LISTS _tokens)
        if(_token STREQUAL "$<")
          math(EXPR _depth "${_depth} + 1")
        elseif(_depth GREATER 0)
          math(EXPR _depth "${_depth} - 1")
        endif()
      endforeach()
      if(_depth EQUAL 0)
        if(_take_next OR _group MATCHES "${_match_re}")
          list(APPEND _selected "${_group}")
          if(_group MATCHES "${_pair_re}")
            set(_take_next TRUE)
          else()
            set(_take_next FALSE)
          endif()
        else()
          set(_take_next FALSE)
        endif()
        set(_group "")
      endif()
    endforeach()
  endif()
  set(${result} "${_selected}" PARENT_SCOPE)
endfunction()

function(_yukiconnector_detect_x86_protection lang config result)
  include(CheckSourceCompiles)
  include(CMakePushCheckState)
  cmake_reset_check_state()
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  set(CMAKE_TRY_COMPILE_CONFIGURATION "${config}")
  list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CMAKE_CONFIGURATION_TYPES)
  set(${result} "" PARENT_SCOPE)

  string(TOUPPER "${config}" _upper)
  set(_base "CMAKE_${lang}_FLAGS")
  if(config STREQUAL "")
    set(_last_flags "${_base}")
  else()
    set(_last_flags "${_base}_${_upper}")
  endif()
  set(_inputs "${CMAKE_${lang}_COMPILER}" "${CMAKE_${lang}_COMPILER_VERSION}"
    "${CMAKE_${lang}_COMPILER_ARG1}" "${CMAKE_${lang}_COMPILER_TARGET}" "${CMAKE_SYSROOT}"
    "${CMAKE_SYSTEM_PROCESSOR}" "${ANDROID_ABI}" "${CMAKE_CONFIGURATION_TYPES}"
    "${config}" "${${_base}}" "${${_last_flags}}" "${_yc_dir_cet}")
  string(SHA256 _key "${_inputs}")
  string(SUBSTRING "${_key}" 0 16 _key)
  set(_probe "YUKICONNECTOR_${lang}_${_key}")
  if(_yc_dir_cet)
    set(_target "_yukiconnector_cet_${lang}_${_key}")
    if(NOT TARGET ${_target})
      add_library(${_target} INTERFACE IMPORTED)
    endif()
    set_property(TARGET ${_target} PROPERTY INTERFACE_COMPILE_OPTIONS "${_yc_dir_cet}")
    set(CMAKE_REQUIRED_LIBRARIES ${_target})
  endif()
  check_source_compiles(${lang} "
    #if (!defined(__i386__) && (!defined(__x86_64__) || defined(__ILP32__))) || defined(__iamcu__)
    #error not a supported x86 target
    #endif
    int yc_probe(void);" ${_probe}_X86)
  if(NOT ${_probe}_X86)
    return()
  endif()
  check_source_compiles(${lang} "
    #ifndef __x86_64__
    #error not an x86_64 target
    #endif
    int yc_probe(void);" ${_probe}_X64)
  if(NOT ${_probe}_X64)
    # Match YukiIhook IA-32 CET policy: enable IBT only and reset any prior return protection.
    set(_modes branch)
  else()
    check_source_compiles(${lang} "
      #if !defined(__CET__) || !(__CET__ & 2)
      #error no return protection
      #endif
      int yc_probe(void);" ${_probe}_RET)
    if(${_probe}_RET)
      set(_modes full)
    else()
      set(_modes full branch)
    endif()
  endif()

  set(_original "${${_last_flags}}")
  foreach(_mode IN LISTS _modes)
    if(NOT ${_probe}_X64)
      set(_probe_flags_str "-fcf-protection=none -fcf-protection=${_mode}")
      set(_probe_option "SHELL:-fcf-protection=none -fcf-protection=${_mode}")
      set(_cet_check "(__CET__ & 3) != 1")
      set(_probe_suffix "ia32_${_mode}")
    else()
      set(_mask 1)
      if(_mode STREQUAL "full")
        set(_mask 3)
      endif()
      set(_probe_flags_str "-fcf-protection=${_mode}")
      set(_probe_option "-fcf-protection=${_mode}")
      set(_cet_check "(__CET__ & ${_mask}) != ${_mask}")
      set(_probe_suffix "${_mode}")
    endif()
    if(_yc_dir_cet)
      set_property(TARGET ${_target} PROPERTY INTERFACE_COMPILE_OPTIONS
        "${_yc_dir_cet}" "${_probe_option}")
    else()
      set(${_last_flags} "${_original} ${_probe_flags_str}")
    endif()
    check_source_compiles(${lang} "
      #if !defined(__CET__) || ${_cet_check}
      #error missing CET protection
      #endif
      int yc_probe(void);" ${_probe}_${_probe_suffix})
    if(${_probe}_${_probe_suffix})
      set(${result} "${_probe_option}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
endfunction()

function(_yukiconnector_x86_compile_options)
  if(CMAKE_SCRIPT_MODE_FILE)
    set(YUKICONNECTOR_FCF_PROTECTION_FLAG "" PARENT_SCOPE)
    return()
  endif()
  get_property(_type CACHE YUKICONNECTOR_FCF_PROTECTION_FLAG PROPERTY TYPE)
  if(DEFINED YUKICONNECTOR_FCF_PROTECTION_FLAG AND NOT _type STREQUAL "INTERNAL")
    return()
  endif()
  set(_flags "")
  _yukiconnector_directory_probe_options(_yc_dir_cet)
  get_property(_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  foreach(_lang IN ITEMS C CXX)
    if(NOT CMAKE_${_lang}_COMPILER_LOADED)
      continue()
    endif()
    if(_multi_config)
      foreach(_config IN LISTS CMAKE_CONFIGURATION_TYPES)
        _yukiconnector_detect_x86_protection(${_lang} "${_config}" _flag)
        if(_flag)
          list(APPEND _flags "$<$<AND:$<COMPILE_LANGUAGE:${_lang}>,$<CONFIG:${_config}>>:${_flag}>")
        endif()
      endforeach()
    else()
      _yukiconnector_detect_x86_protection(${_lang} "${CMAKE_BUILD_TYPE}" _flag)
      if(_flag)
        list(APPEND _flags "$<$<COMPILE_LANGUAGE:${_lang}>:${_flag}>")
      endif()
    endif()
  endforeach()
  set(YUKICONNECTOR_FCF_PROTECTION_FLAG "${_flags}" CACHE INTERNAL
    "x86 control-flow protection compile options")
  set(YUKICONNECTOR_FCF_PROTECTION_FLAG "${_flags}" PARENT_SCOPE)
endfunction()
_yukiconnector_x86_compile_options()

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

if(NOT CMAKE_SCRIPT_MODE_FILE AND NOT DEFINED YUKICONNECTOR_TARGET_IS_ARM64 AND
   CMAKE_CXX_COMPILER_LOADED)
  include(CheckCXXSourceCompiles)
  include(CheckCXXCompilerFlag)
  set(_yc_src_saved_try_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  check_cxx_source_compiles("
#if !defined(__aarch64__)
#error not arm64
#endif
int yc_arm64_probe(void) { return 0; }
" YUKICONNECTOR_TARGET_IS_ARM64)
  if(YUKICONNECTOR_TARGET_IS_ARM64 AND NOT DEFINED YUKICONNECTOR_HAS_BRANCH_PROTECTION)
    check_cxx_compiler_flag("-mbranch-protection=standard" YUKICONNECTOR_HAS_BRANCH_PROTECTION)
  endif()
  set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_yc_src_saved_try_type}")
  unset(_yc_src_saved_try_type)
endif()

set(YUKICONNECTOR_EMBED_COMPILE_OPTIONS "")
if(YUKICONNECTOR_FCF_PROTECTION_FLAG)
  list(APPEND YUKICONNECTOR_EMBED_COMPILE_OPTIONS ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
endif()
if(DEFINED YUKICONNECTOR_TARGET_IS_ARM64 AND YUKICONNECTOR_TARGET_IS_ARM64 AND
   DEFINED YUKICONNECTOR_HAS_BRANCH_PROTECTION AND YUKICONNECTOR_HAS_BRANCH_PROTECTION)
  list(APPEND YUKICONNECTOR_EMBED_COMPILE_OPTIONS -mbranch-protection=standard)
endif()

function(yukiconnector_apply_embedded_source_options target)
  if(TARGET "${target}" AND DEFINED YUKICONNECTOR_SOURCES)
    set_property(SOURCE ${YUKICONNECTOR_SOURCES} TARGET_DIRECTORY "${target}" APPEND PROPERTY
      COMPILE_OPTIONS
      -fno-exceptions
      "$<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../src/no_exceptions.hpp>")
    if(YUKICONNECTOR_EMBED_COMPILE_OPTIONS)
      target_compile_options("${target}" PRIVATE ${YUKICONNECTOR_EMBED_COMPILE_OPTIONS})
    endif()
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
  if(NOT _yc_src_abi MATCHES "^(arm64-v8a|armeabi-v7a|x86_64|x86)$")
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
