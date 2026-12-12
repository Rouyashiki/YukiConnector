# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

include(CheckSourceCompiles)
include(CMakePushCheckState)

# Both revisions report 0.1.0 and C ABI 1. Probe the selected target's header,
# without linking a source target that has not been built yet.
function(_yukiconnector_check_ihook_api error_out)
  set(${error_out} "YukiConnector requires yukiihook_c_enumerate_image_symbols. Update YukiIhook or use the pinned submodule." PARENT_SCOPE)
  get_target_property(dirs YukiIhook::yukiihook INTERFACE_INCLUDE_DIRECTORIES)
  string(REGEX REPLACE "\\$<BUILD_INTERFACE:([^>]*)>" "\\1" dirs "${dirs}")
  foreach(dir IN LISTS dirs)
    if(dir MATCHES "^[$]<BUILD_INTERFACE:(.*)>$")
      set(dir "${CMAKE_MATCH_1}")
    endif()
    if(NOT EXISTS "${dir}/yukiihook.h")
      continue()
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${dir}/yukiihook.h")
    cmake_push_check_state(RESET)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    set(CMAKE_REQUIRED_INCLUDES "${dir}")
    if(CMAKE_C_COMPILER_LOADED)
      set(lang C)
    else()
      set(lang CXX)
    endif()
    # A reconfigure can change the target, prefix, or submodule in place.
    unset(_yc_has_image_enumeration CACHE)
    check_source_compiles(${lang} "
      #include <yukiihook.h>
      int main(void) { (void)&yukiihook_c_enumerate_image_symbols; return 0; }
    " _yc_has_image_enumeration)
    if(_yc_has_image_enumeration)
      set(${error_out} "" PARENT_SCOPE)
    endif()
    unset(_yc_has_image_enumeration CACHE)
    cmake_pop_check_state()
    return()
  endforeach()
endfunction()
