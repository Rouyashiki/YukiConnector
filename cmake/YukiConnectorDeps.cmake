# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

function(_yukiconnector_resolve_tri_option _opt_name _eligible _ineligible_reason _out_var)
  string(TOUPPER "${${_opt_name}}" _val)
  if(_val STREQUAL "AUTO")
    if(${_eligible})
      set(${_out_var} ON PARENT_SCOPE)
    else()
      set(${_out_var} OFF PARENT_SCOPE)
    endif()
  elseif(_val MATCHES "^(ON|TRUE|1|YES)$")
    if(NOT ${_eligible})
      message(FATAL_ERROR "${_opt_name}=ON is unsupported on this target: ${_ineligible_reason}")
    endif()
    set(${_out_var} ON PARENT_SCOPE)
  elseif(_val MATCHES "^(OFF|FALSE|0|NO)$")
    set(${_out_var} OFF PARENT_SCOPE)
  else()
    message(FATAL_ERROR "${_opt_name} must be AUTO, ON, or OFF (got '${${_opt_name}}')")
  endif()
endfunction()

function(_yukiconnector_locate_component_source _label _override_var _submod_name _sibling_name _out_dir)
  if(DEFINED ${_override_var} AND NOT "${${_override_var}}" STREQUAL "")
    if(NOT EXISTS "${${_override_var}}/CMakeLists.txt")
      message(FATAL_ERROR
        "${_override_var} points to '${${_override_var}}', which has no CMakeLists.txt")
    endif()
    set(${_out_dir} "${${_override_var}}" PARENT_SCOPE)
    return()
  endif()

  set(_cand_submod "${PROJECT_SOURCE_DIR}/third_party/${_submod_name}")
  if(EXISTS "${_cand_submod}/CMakeLists.txt")
    set(${_out_dir} "${_cand_submod}" PARENT_SCOPE)
    return()
  endif()

  set(_cand_sibling "${PROJECT_SOURCE_DIR}/../${_sibling_name}")
  if(EXISTS "${_cand_sibling}/CMakeLists.txt")
    get_filename_component(_cand_sibling_abs "${_cand_sibling}" ABSOLUTE)
    set(${_out_dir} "${_cand_sibling_abs}" PARENT_SCOPE)
    return()
  endif()

  set(${_out_dir} "" PARENT_SCOPE)
endfunction()

set(_yc_linker_eligible OFF)
set(_yc_linker_reason "YukiLinker requires Android NDK")
set(_yc_plt_eligible ON)
set(_yc_plt_reason "")
set(_yc_ihook_eligible ON)
set(_yc_ihook_reason "")

if(ANDROID)
  set(_yc_supported_abis arm64-v8a armeabi-v7a x86_64 x86 riscv64)
  if(NOT _yukiconnector_abi IN_LIST _yc_supported_abis)
    message(FATAL_ERROR "Unsupported Android ABI for YukiConnector: '${_yukiconnector_abi}'")
  endif()

  if(_yukiconnector_abi STREQUAL "x86")
    set(_yc_linker_eligible OFF)
    set(_yc_linker_reason "YukiLinker does not support 32-bit x86 Android ABI")
  elseif(_yukiconnector_abi STREQUAL "riscv64")
    if(_yukiconnector_api GREATER_EQUAL 37)
      set(_yc_linker_eligible ON)
    else()
      set(_yc_linker_reason "YukiLinker on riscv64 requires Android API 37+ (got ${_yukiconnector_api})")
    endif()
  else()
    if(_yukiconnector_api GREATER_EQUAL 26)
      set(_yc_linker_eligible ON)
    else()
      set(_yc_linker_reason "YukiLinker requires Android API 26+ (got ${_yukiconnector_api})")
    endif()
  endif()

  if(_yukiconnector_abi MATCHES "^(arm64-v8a|armeabi-v7a)$")
    set(_yc_ihook_eligible ON)
  else()
    set(_yc_ihook_eligible OFF)
    set(_yc_ihook_reason
      "YukiIhook on Android supports arm64-v8a and armeabi-v7a only (got ${_yukiconnector_abi})")
  endif()
endif()

_yukiconnector_resolve_tri_option(
  YUKICONNECTOR_WITH_LINKER _yc_linker_eligible "${_yc_linker_reason}" YUKICONNECTOR_ENABLE_LINKER)
_yukiconnector_resolve_tri_option(
  YUKICONNECTOR_WITH_PLT _yc_plt_eligible "${_yc_plt_reason}" YUKICONNECTOR_ENABLE_PLT)
_yukiconnector_resolve_tri_option(
  YUKICONNECTOR_WITH_IHOOK _yc_ihook_eligible "${_yc_ihook_reason}" YUKICONNECTOR_ENABLE_IHOOK)

set(_YUKICONNECTOR_RESOLVED_ENABLE_LINKER "${YUKICONNECTOR_ENABLE_LINKER}" CACHE INTERNAL "")
set(_YUKICONNECTOR_RESOLVED_ENABLE_PLT "${YUKICONNECTOR_ENABLE_PLT}" CACHE INTERNAL "")
set(_YUKICONNECTOR_RESOLVED_ENABLE_IHOOK "${YUKICONNECTOR_ENABLE_IHOOK}" CACHE INTERNAL "")

if(NOT YUKICONNECTOR_ENABLE_LINKER AND NOT YUKICONNECTOR_ENABLE_PLT AND NOT YUKICONNECTOR_ENABLE_IHOOK)
  message(FATAL_ERROR "YukiConnector requires at least one enabled backend component")
endif()

if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "SHARED" AND YUKICONNECTOR_ENABLE_LINKER)
  message(FATAL_ERROR
    "YUKICONNECTOR_LIBRARY_TYPE=SHARED is incompatible with YUKICONNECTOR_ENABLE_LINKER=ON: "
    "YukiLinker::runtime uses hidden DSO-local symbols and single-Core ownership, which would "
    "duplicate state across libyukiconnector.so and consumers. Use YUKICONNECTOR_LIBRARY_TYPE=STATIC "
    "when YukiLinker is enabled, or set YUKICONNECTOR_WITH_LINKER=OFF for SHARED PLT/Ihook builds.")
endif()

set(_yc_lto_flag "-flto=full")
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  set(_yc_lto_flag "-flto")
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" _yc_cfg_upper)
set(_yc_single_lto_active OFF)
if(NOT CMAKE_CONFIGURATION_TYPES AND _yc_cfg_upper MATCHES "^(RELEASE|MINSIZEREL)$")
  set(_yc_single_lto_active ON)
endif()

function(_yc_promote_imported_global _yc_tgt _yc_out_can_alias)
  get_target_property(_yc_aliased "${_yc_tgt}" ALIASED_TARGET)
  if(_yc_aliased)
    set(_yc_resolved "${_yc_aliased}")
  else()
    set(_yc_resolved "${_yc_tgt}")
  endif()
  get_target_property(_yc_imp "${_yc_resolved}" IMPORTED)
  if(_yc_imp)
    get_target_property(_yc_glob "${_yc_resolved}" IMPORTED_GLOBAL)
    if(NOT _yc_glob)
      get_target_property(_yc_bindir "${_yc_resolved}" BINARY_DIR)
      if(_yc_bindir STREQUAL "${CMAKE_CURRENT_BINARY_DIR}")
        set_target_properties("${_yc_resolved}" PROPERTIES IMPORTED_GLOBAL TRUE)
        set(${_yc_out_can_alias} TRUE PARENT_SCOPE)
        return()
      endif()
      set(${_yc_out_can_alias} FALSE PARENT_SCOPE)
      return()
    endif()
  endif()
  set(${_yc_out_can_alias} TRUE PARENT_SCOPE)
endfunction()

function(_yc_expose_linker_alias _yc_alias _yc_target)
  if(TARGET "${_yc_alias}")
    return()
  endif()
  get_target_property(_yc_aliased "${_yc_target}" ALIASED_TARGET)
  if(_yc_aliased)
    set(_yc_resolved "${_yc_aliased}")
  else()
    set(_yc_resolved "${_yc_target}")
  endif()
  _yc_promote_imported_global("${_yc_resolved}" _yc_can_alias)
  if(_yc_can_alias)
    add_library("${_yc_alias}" ALIAS "${_yc_resolved}")
  else()
    add_library("${_yc_alias}" INTERFACE IMPORTED GLOBAL)
    target_link_libraries("${_yc_alias}" INTERFACE "${_yc_resolved}")
  endif()
endfunction()

# 1. YukiLinker
if(YUKICONNECTOR_ENABLE_LINKER)
  enable_language(ASM)
  if(NOT TARGET YukiLinker::runtime)
    set(YUKICONNECTOR_LINKER_SOURCE_DIR "" CACHE PATH "Optional path to YukiLinker source tree")
    _yukiconnector_locate_component_source(
      "YukiLinker" YUKICONNECTOR_LINKER_SOURCE_DIR "yukilinker" "YukiLinker" _yc_linker_dir)
    if(_yc_linker_dir STREQUAL "")
      find_package(YukiLinker 1 CONFIG QUIET)
      if(TARGET YukiLinker::runtime)
        _yc_promote_imported_global(YukiLinker::runtime _yc_rt_ok)
        unset(_yc_rt_ok)
      endif()
      if(TARGET YukiLinker::headers)
        _yc_promote_imported_global(YukiLinker::headers _yc_hdr_ok)
        unset(_yc_hdr_ok)
      endif()
    else()
      set(YUKILINKER_BUILD_BOOTSTRAP "${YUKICONNECTOR_BUILD_LINKER_BOOTSTRAP}" CACHE BOOL
        "Build YukiLinker bootstrap loader" FORCE)
      add_subdirectory("${_yc_linker_dir}" "${CMAKE_CURRENT_BINARY_DIR}/deps/yukilinker")
      if(YUKICONNECTOR_STEALTH_EMBED AND TARGET yukilinker_runtime)
        target_compile_options(yukilinker_runtime PRIVATE
          "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANG_AND_ID:CXX,Clang>>:-Oz>"
          "$<$<NOT:$<CONFIG:Debug>>:-g0>")
      endif()
      if(YUKICONNECTOR_STEALTH_EMBED AND TARGET yukilinker_anonymous_core)
        target_compile_options(yukilinker_anonymous_core PRIVATE
          "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANG_AND_ID:CXX,Clang>>:-Oz>"
          "$<$<NOT:$<CONFIG:Debug>>:-g0>"
          "$<$<COMPILE_LANGUAGE:C,CXX>:-fno-stack-protector>"
          "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:-fno-c++-static-destructors>")
      endif()
      if(YUKICONNECTOR_STEALTH_EMBED AND TARGET yukilinker_exception_bridge)
        target_compile_options(yukilinker_exception_bridge PRIVATE
          "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANG_AND_ID:CXX,Clang>>:-Oz>"
          "$<$<AND:$<NOT:$<CONFIG:Debug>>,$<COMPILE_LANGUAGE:C,CXX>>:-g0>"
          "$<$<COMPILE_LANGUAGE:C,CXX>:-fno-stack-protector>"
          "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:-fno-c++-static-destructors>")
      endif()
      if(YUKICONNECTOR_LTO AND TARGET yukilinker_runtime)
        if(CMAKE_CONFIGURATION_TYPES)
          target_compile_options(yukilinker_runtime PRIVATE
            "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANGUAGE:C,CXX>>:${_yc_lto_flag}>")
          target_link_options(yukilinker_runtime INTERFACE
            "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_yc_lto_flag}>")
        elseif(_yc_single_lto_active)
          target_compile_options(yukilinker_runtime PRIVATE
            "$<$<COMPILE_LANGUAGE:C,CXX>:${_yc_lto_flag}>")
          target_link_options(yukilinker_runtime INTERFACE
            "$<BUILD_INTERFACE:${_yc_lto_flag}>"
            "$<INSTALL_INTERFACE:${_yc_lto_flag}>")
        endif()
      endif()
      if(YUKICONNECTOR_LTO AND TARGET yukilinker_anonymous_core)
        if(CMAKE_CONFIGURATION_TYPES)
          target_compile_options(yukilinker_anonymous_core PRIVATE
            "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANGUAGE:C,CXX>>:${_yc_lto_flag}>")
          target_link_options(yukilinker_anonymous_core INTERFACE
            "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_yc_lto_flag}>")
        elseif(_yc_single_lto_active)
          target_compile_options(yukilinker_anonymous_core PRIVATE
            "$<$<COMPILE_LANGUAGE:C,CXX>:${_yc_lto_flag}>")
          target_link_options(yukilinker_anonymous_core INTERFACE
            "$<BUILD_INTERFACE:${_yc_lto_flag}>"
            "$<INSTALL_INTERFACE:${_yc_lto_flag}>")
        endif()
      endif()
    endif()
    if(NOT TARGET YukiLinker::runtime)
      message(FATAL_ERROR
        "YukiConnector could not resolve YukiLinker::runtime (checked target, third_party/yukilinker, ../YukiLinker, and find_package)")
    endif()
  endif()
  if(NOT TARGET YukiConnector::linker_bootstrap)
    set(_yc_boot_target "")
    if(TARGET yukilinker_bootstrap)
      set(_yc_boot_target yukilinker_bootstrap)
    elseif(TARGET YukiLinker::yukilinker_bootstrap)
      set(_yc_boot_target YukiLinker::yukilinker_bootstrap)
    elseif(TARGET YukiLinker::bootstrap)
      set(_yc_boot_target YukiLinker::bootstrap)
    endif()
    if(_yc_boot_target)
      _yc_expose_linker_alias(YukiConnector::linker_bootstrap "${_yc_boot_target}")
    endif()
    unset(_yc_boot_target)
  endif()
  if(NOT TARGET YukiConnector::linker_anonymous_core)
    set(_yc_anon_target "")
    if(TARGET yukilinker_anonymous_core)
      set(_yc_anon_target yukilinker_anonymous_core)
    elseif(TARGET YukiLinker::yukilinker_anonymous_core)
      set(_yc_anon_target YukiLinker::yukilinker_anonymous_core)
    elseif(TARGET YukiLinker::anonymous_core)
      set(_yc_anon_target YukiLinker::anonymous_core)
    endif()
    if(_yc_anon_target)
      _yc_expose_linker_alias(YukiConnector::linker_anonymous_core "${_yc_anon_target}")
    endif()
    unset(_yc_anon_target)
  endif()
endif()

# 2. YukiPLT
if(YUKICONNECTOR_ENABLE_PLT)
  if(NOT TARGET YukiPLT::yukiplt)
    set(YUKICONNECTOR_PLT_SOURCE_DIR "" CACHE PATH "Optional path to YukiPLT source tree")
    _yukiconnector_locate_component_source(
      "YukiPLT" YUKICONNECTOR_PLT_SOURCE_DIR "yukiplt" "YukiPLT" _yc_plt_dir)
    if(_yc_plt_dir STREQUAL "")
      find_package(YukiPLT CONFIG QUIET)
    else()
      set(YUKIPLT_LIBRARY_TYPE "${YUKICONNECTOR_LIBRARY_TYPE}" CACHE STRING "YukiPLT library type" FORCE)
      set(YUKIPLT_LTO OFF CACHE BOOL "Enable Full LTO for YukiPLT" FORCE)
      if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        set(YUKIPLT_RELEASE_OPTIMIZATION "Oz" CACHE STRING "Release optimization" FORCE)
      endif()
      if(ANDROID)
        include(GNUInstallDirs)
        set(_yc_saved_install_libdir "${CMAKE_INSTALL_LIBDIR}")
        set(CMAKE_INSTALL_LIBDIR "${_yc_saved_install_libdir}/${_yukiconnector_abi}")
        add_subdirectory("${_yc_plt_dir}" "${CMAKE_CURRENT_BINARY_DIR}/deps/yukiplt")
        set(CMAKE_INSTALL_LIBDIR "${_yc_saved_install_libdir}")
        unset(_yc_saved_install_libdir)
      else()
        add_subdirectory("${_yc_plt_dir}" "${CMAKE_CURRENT_BINARY_DIR}/deps/yukiplt")
      endif()
      if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        target_compile_options(yukiplt PRIVATE
          "$<$<AND:$<CONFIG:MinSizeRel>,$<COMPILE_LANGUAGE:CXX>>:-Oz>")
      endif()
      if(YUKICONNECTOR_LTO)
        if(CMAKE_CONFIGURATION_TYPES)
          target_compile_options(yukiplt PRIVATE
            "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANGUAGE:C,CXX>>:${_yc_lto_flag}>")
          target_link_options(yukiplt PRIVATE
            "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_yc_lto_flag}>")
          if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "STATIC")
            target_link_options(yukiplt INTERFACE
              "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_yc_lto_flag}>")
          endif()
        elseif(_yc_single_lto_active)
          target_compile_options(yukiplt PRIVATE
            "$<$<COMPILE_LANGUAGE:C,CXX>:${_yc_lto_flag}>")
          target_link_options(yukiplt PRIVATE "${_yc_lto_flag}")
          if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "STATIC")
            target_link_options(yukiplt INTERFACE
              "$<BUILD_INTERFACE:${_yc_lto_flag}>"
              "$<INSTALL_INTERFACE:${_yc_lto_flag}>")
          endif()
        endif()
      endif()
      if(NOT "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" STREQUAL "")
        target_compile_definitions(yukiplt PRIVATE
          "YUKIPLT_SYSTEM_PHDR_ITERATOR=${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}")
      endif()
      if(YUKICONNECTOR_STEALTH_EMBED)
        target_compile_options(yukiplt PRIVATE
          -fno-stack-protector
          "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:-fno-c++-static-destructors>"
          "$<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>"
          "$<$<NOT:$<CONFIG:Debug>>:-fdata-sections>")
      endif()
    endif()
    if(NOT TARGET YukiPLT::yukiplt)
      message(FATAL_ERROR
        "YukiConnector could not resolve YukiPLT::yukiplt (checked target, third_party/yukiplt, ../YukiPLT, and find_package)")
    endif()
  endif()
  if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "SHARED")
    get_target_property(_yc_plt_target_type YukiPLT::yukiplt TYPE)
    if(_yc_plt_target_type STREQUAL "STATIC_LIBRARY")
      message(FATAL_ERROR
        "YUKICONNECTOR_LIBRARY_TYPE=SHARED requires YukiPLT::yukiplt to be SHARED_LIBRARY "
        "(got STATIC_LIBRARY), otherwise global Registry state would be duplicated across DSOs")
    endif()
  endif()
endif()

# 3. YukiIhook
if(YUKICONNECTOR_ENABLE_IHOOK)
  if(NOT TARGET YukiIhook::yukiihook)
    set(YUKICONNECTOR_IHOOK_SOURCE_DIR "" CACHE PATH "Optional path to YukiIhook source tree")
    _yukiconnector_locate_component_source(
      "YukiIhook" YUKICONNECTOR_IHOOK_SOURCE_DIR "yukiihook" "YukiIhook" _yc_ihook_dir)
    if(_yc_ihook_dir STREQUAL "")
      find_package(YukiIhook CONFIG QUIET)
    else()
      set(YUKIIHOOK_LIBRARY_TYPE "${YUKICONNECTOR_LIBRARY_TYPE}" CACHE STRING "YukiIhook library type" FORCE)
      set(YUKIIHOOK_PROFILE "${YUKICONNECTOR_IHOOK_PROFILE}" CACHE STRING "YukiIhook feature profile" FORCE)
      set(YUKIIHOOK_LTO "${YUKICONNECTOR_LTO}" CACHE BOOL "Enable Full LTO for YukiIhook" FORCE)
      # YukiIhook tracks explicit user options across profile changes. Keep overrides
      # out of that cache so AUTO restores the original settings on reconfigure.
      set(_yc_ihook_requested "")
      foreach(_yc_feature IN ITEMS SYMBOL_RESOLVER DEBUGDATA_XZ)
        if(NOT YUKICONNECTOR_IHOOK_${_yc_feature} STREQUAL "AUTO")
          set(_YUKIIHOOK_PARENT_ENABLE_${_yc_feature} "${YUKICONNECTOR_IHOOK_${_yc_feature}}")
          list(APPEND _yc_ihook_requested "${_yc_feature}")
        endif()
      endforeach()
      if(YUKICONNECTOR_STEALTH_EMBED)
        set(YUKIIHOOK_ENABLE_SIG_GUARD OFF CACHE BOOL
          "Enable SIGSEGV/SIGBUS/SIGILL fault guard handlers" FORCE)
        set(YUKIIHOOK_ENABLE_PTHREAD_TSD OFF CACHE BOOL
          "Enable pthread_key_t secondary fast-slot validation" FORCE)
        set(YUKIIHOOK_ENABLE_RAW_ATFORK OFF CACHE BOOL
          "Allow libc pthread_atfork registration in native fork mode" FORCE)
        set(YUKIIHOOK_ENABLE_VMA_NAMING OFF CACHE BOOL
          "Enable default anonymous VMA naming for pools and arenas" FORCE)
      elseif(NOT YUKICONNECTOR_ENABLE_RAW_ATFORK)
        set(YUKIIHOOK_ENABLE_RAW_ATFORK OFF CACHE BOOL
          "Allow libc pthread_atfork registration in native fork mode" FORCE)
      endif()
      if(NOT "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" STREQUAL "")
        set(YUKIIHOOK_SYSTEM_PHDR_ITERATOR "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" CACHE STRING
          "Optional custom dl_iterate_phdr-compatible symbol for system ELF enumeration" FORCE)
      endif()
      add_subdirectory("${_yc_ihook_dir}" "${CMAKE_CURRENT_BINARY_DIR}/deps/yukiihook")
      get_property(_yc_ihook_overrides DIRECTORY "${_yc_ihook_dir}" PROPERTY YUKIIHOOK_PARENT_OVERRIDES)
      foreach(_yc_feature IN LISTS _yc_ihook_requested)
        if(NOT _yc_feature IN_LIST _yc_ihook_overrides)
          message(FATAL_ERROR
            "YukiIhook at '${_yc_ihook_dir}' does not support the "
            "YUKICONNECTOR_IHOOK_${_yc_feature} override. Update the source tree. "
            "AUTO also requires yukiihook_c_enumerate_image_symbols.")
        endif()
      endforeach()
      if(YUKICONNECTOR_STEALTH_EMBED)
        target_compile_options(yukiihook PRIVATE
          -fno-exceptions
          -fno-rtti
          -fno-stack-protector
          "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:-fno-c++-static-destructors>"
          "$<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>"
          "$<$<NOT:$<CONFIG:Debug>>:-fdata-sections>")
      endif()
    endif()
    if(NOT TARGET YukiIhook::yukiihook)
      message(FATAL_ERROR
        "YukiConnector could not resolve YukiIhook::yukiihook (checked target, third_party/yukiihook, ../YukiIhook, and find_package)")
    endif()
  endif()
  include("${CMAKE_CURRENT_LIST_DIR}/YukiConnectorIhook.cmake")
  _yukiconnector_check_ihook_api(_yc_ihook_error)
  if(_yc_ihook_error)
    message(FATAL_ERROR "${_yc_ihook_error}")
  endif()
  unset(_yc_ihook_error)
  if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "SHARED")
    get_target_property(_yc_ihook_target_type YukiIhook::yukiihook TYPE)
    if(_yc_ihook_target_type STREQUAL "STATIC_LIBRARY")
      message(FATAL_ERROR
        "YUKICONNECTOR_LIBRARY_TYPE=SHARED requires YukiIhook::yukiihook to be SHARED_LIBRARY "
        "(got STATIC_LIBRARY), otherwise global engine state would be duplicated across DSOs")
    endif()
  endif()
endif()

unset(_yc_cfg_upper)
unset(_yc_single_lto_active)
unset(_yc_lto_flag)
