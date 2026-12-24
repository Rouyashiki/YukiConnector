# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

cmake_minimum_required(VERSION 3.22)

function(check_options dir profile resolver xz expected_resolver expected_xz)
  set(build "${CMAKE_CURRENT_BINARY_DIR}/ihook-options/${dir}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}/.." -B "${build}"
      -G "${host_generator}" "-DCMAKE_MAKE_PROGRAM=${host_make}"
      "-DCMAKE_C_COMPILER=${host_cc}" "-DCMAKE_CXX_COMPILER=${host_cxx}"
      "-DYUKICONNECTOR_IHOOK_SOURCE_DIR=${ihook_source}"
      "-DCMAKE_C_FLAGS=${host_c_flags}"
      "-DCMAKE_CXX_FLAGS=${host_cxx_flags} -fexceptions"
      -DYUKICONNECTOR_WITH_PLT=OFF "-DYUKICONNECTOR_IHOOK_PROFILE=${profile}"
      "-DYUKICONNECTOR_IHOOK_SYMBOL_RESOLVER=${resolver}"
      "-DYUKICONNECTOR_IHOOK_DEBUGDATA_XZ=${xz}" ${ARGN}
    COMMAND_ERROR_IS_FATAL ANY)

  # Check all C++ commands, including the last exception flag after parent flags.
  foreach(target IN ITEMS yukiihook yukiconnector)
    file(STRINGS "${build}/compile_commands.json" commands
      REGEX "\"command\".*CMakeFiles/${target}[.]dir/.*[.]cpp")
    if(NOT commands)
      message(FATAL_ERROR "No C++ compile commands for ${target}")
    endif()
    foreach(command IN LISTS commands)
      string(REGEX MATCHALL "-f(no-)?exceptions" flags "${command}")
      list(POP_BACK flags effective)
      if(NOT effective STREQUAL "-fno-exceptions")
        message(FATAL_ERROR "Expected ${target} to disable exceptions, got ${command}")
      endif()
      if(target STREQUAL "yukiconnector" AND NOT command MATCHES "no_exceptions[.]hpp")
        message(FATAL_ERROR "Missing Connector exception guard in ${command}")
      endif()
      if(target STREQUAL "yukiihook" AND
         (NOT command MATCHES "YUKIIHOOK_ENABLE_SYMBOL_RESOLVER=${expected_resolver}" OR
          NOT command MATCHES "YUKIIHOOK_ENABLE_DEBUGDATA_XZ=${expected_xz}"))
        message(FATAL_ERROR
          "${dir} ${profile} ${resolver}/${xz} expected ${expected_resolver}/${expected_xz}, got ${command}")
      endif()
    endforeach()
  endforeach()
endfunction()

# Reset just the dependency's options and profile history on repeated CTest runs.
set(reset "-U*YUKIIHOOK_*")
check_options(lite LITE AUTO AUTO 0 0 ${reset})
check_options(full FULL AUTO AUTO 1 1 ${reset})
check_options(reuse LITE ON ON 1 1 ${reset} -DCMAKE_BUILD_TYPE=Debug)
check_options(reuse LITE AUTO ON 0 0)
check_options(reuse LITE ON AUTO 1 0 -DCMAKE_BUILD_TYPE=Release)
check_options(reuse LITE AUTO AUTO 0 0)
check_options(reuse LITE ON AUTO 1 0)
check_options(reuse LITE OFF ON 0 0)
check_options(reuse FULL AUTO AUTO 1 1)
check_options(reuse FULL OFF OFF 1 0)
check_options(reuse FULL AUTO AUTO 1 1)
check_options(reuse CORE AUTO ON 1 1)
check_options(reuse CORE AUTO AUTO 1 0)
check_options(reuse LITE AUTO AUTO 0 0)

# Direct options must survive even when the connector overrides them on the same run.
check_options(reuse LITE OFF OFF 0 0
  -DYUKIIHOOK_ENABLE_SYMBOL_RESOLVER=ON -DYUKIIHOOK_ENABLE_DEBUGDATA_XZ=ON)
check_options(reuse LITE AUTO AUTO 1 1)
check_options(reuse FULL AUTO OFF 1 0)
check_options(reuse LITE AUTO AUTO 1 1)

# Clearing one direct option restores only that feature's profile default.
check_options(reuse LITE AUTO AUTO 1 0 -UYUKIIHOOK_ENABLE_DEBUGDATA_XZ)
check_options(reuse FULL AUTO AUTO 1 1)
check_options(reuse LITE AUTO AUTO 1 0)
check_options(reuse FULL AUTO AUTO 1 1 -UYUKIIHOOK_ENABLE_SYMBOL_RESOLVER)
check_options(reuse LITE AUTO AUTO 0 0)

# A typed option can match the previous profile default and still be intentional.
check_options(reuse FULL AUTO AUTO 1 0 -DYUKIIHOOK_ENABLE_DEBUGDATA_XZ:BOOL=OFF)
check_options(fresh FULL AUTO AUTO 1 0 ${reset} -DYUKIIHOOK_ENABLE_DEBUGDATA_XZ:BOOL=OFF)
check_options(reuse LITE OFF OFF 0 0 -DYUKIIHOOK_ENABLE_SYMBOL_RESOLVER:BOOL=ON)
check_options(reuse LITE AUTO AUTO 1 0)
check_options(reuse FULL AUTO AUTO 1 0)
check_options(reuse LITE AUTO AUTO 0 0 -UYUKIIHOOK_ENABLE_SYMBOL_RESOLVER)
check_options(reuse FULL AUTO AUTO 1 1 -UYUKIIHOOK_ENABLE_DEBUGDATA_XZ)

# A previous release used different help text for an automatic option.
set(old_help "${CMAKE_CURRENT_BINARY_DIR}/ihook-options/old-help.cmake")
file(WRITE "${old_help}" [=[
set_property(CACHE YUKIIHOOK_ENABLE_SYMBOL_HOOK PROPERTY HELPSTRING
  "Enable ELF symbol resolution and deferred linker monitoring")
]=])
check_options(reuse LITE AUTO AUTO 0 0 -C "${old_help}")

# Changing the source in a previously successful build must invalidate the API probe.
set(legacy "${CMAKE_CURRENT_BINARY_DIR}/ihook-options/legacy")
file(MAKE_DIRECTORY "${legacy}/include")
file(WRITE "${legacy}/include/yukiihook.h" "int yukiihook_c_resolve_image_symbol(void);\n")
file(WRITE "${legacy}/CMakeLists.txt" [=[
add_library(yukiihook INTERFACE)
add_library(YukiIhook::yukiihook ALIAS yukiihook)
target_include_directories(yukiihook INTERFACE "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
]=])
execute_process(
  COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}/.."
    -B "${CMAKE_CURRENT_BINARY_DIR}/ihook-options/reuse"
    "-DCMAKE_C_FLAGS=${host_c_flags}"
    "-DCMAKE_CXX_FLAGS=${host_cxx_flags}"
    "-DYUKICONNECTOR_IHOOK_SOURCE_DIR=${legacy}"
    -DYUKICONNECTOR_IHOOK_SYMBOL_RESOLVER=AUTO -DYUKICONNECTOR_IHOOK_DEBUGDATA_XZ=AUTO
  RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(status EQUAL 0 OR NOT diagnostic MATCHES "yukiihook_c_enumerate_image_symbols")
  message(FATAL_ERROR "Expected an image enumeration configuration error, got: ${diagnostic}")
endif()
if(target_is_x86)
  file(WRITE "${legacy}/include/yukiihook.h" "int yukiihook_c_enumerate_image_symbols(void);\n")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}/.."
      -B "${CMAKE_CURRENT_BINARY_DIR}/ihook-options/reuse"
      "-DCMAKE_C_FLAGS=${host_c_flags}"
      "-DCMAKE_CXX_FLAGS=${host_cxx_flags}"
      "-DYUKICONNECTOR_IHOOK_SOURCE_DIR=${legacy}"
      -DYUKICONNECTOR_IHOOK_SYMBOL_RESOLVER=AUTO -DYUKICONNECTOR_IHOOK_DEBUGDATA_XZ=AUTO
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
  if(status EQUAL 0 OR NOT diagnostic MATCHES "yukiihook_c_register_unwind_provider")
    message(FATAL_ERROR "Expected an unwind provider configuration error on x86, got: ${diagnostic}")
  endif()
endif()
check_options(reuse LITE AUTO AUTO 0 0)
