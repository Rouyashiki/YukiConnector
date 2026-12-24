# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

cmake_minimum_required(VERSION 3.22)
project(YukiConnectorHosts LANGUAGES C CXX)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
enable_testing()

add_subdirectory(.. sdk)
find_package(Threads REQUIRED)

set(_yc_test_is_x86 FALSE)
if(_YUKICONNECTOR_RESOLVED_ENABLE_IHOOK)
  include(CheckCXXSourceCompiles)
  include(CMakePushCheckState)
  _yukiconnector_directory_probe_options(_yc_test_probe_opts)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_QUIET TRUE)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  set(CMAKE_TRY_COMPILE_CONFIGURATION "${CMAKE_BUILD_TYPE}")
  if(_yc_test_probe_opts)
    add_library(_yc_test_x86_probe_opts INTERFACE IMPORTED)
    set_property(TARGET _yc_test_x86_probe_opts PROPERTY INTERFACE_COMPILE_OPTIONS
      "${_yc_test_probe_opts}")
    set(CMAKE_REQUIRED_LIBRARIES _yc_test_x86_probe_opts)
  endif()
  unset(_yc_probe_is_x86 CACHE)
  check_cxx_source_compiles("
    #if (!defined(__x86_64__) || defined(__ILP32__)) && !defined(__i386__)
    #error not x86
    #endif
    int yc_x86_test_probe(void) { return 0; }
  " _yc_probe_is_x86)
  if(_yc_probe_is_x86)
    set(_yc_test_is_x86 TRUE)
  endif()
  unset(_yc_probe_is_x86 CACHE)
  cmake_pop_check_state()
  unset(_yc_test_probe_opts)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING AND TARGET yukiihook
   AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
  get_directory_property(_ihook_source DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/sdk" DEFINITION _yc_ihook_dir)
  get_directory_property(_ihook_overrides DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/sdk" DEFINITION _yc_ihook_overrides)
  if(_ihook_source AND "SYMBOL_RESOLVER" IN_LIST _ihook_overrides AND "DEBUGDATA_XZ" IN_LIST _ihook_overrides)
    add_test(NAME ihook_options COMMAND "${CMAKE_COMMAND}"
      "-Dhost_generator=${CMAKE_GENERATOR}" "-Dhost_make=${CMAKE_MAKE_PROGRAM}"
      "-Dhost_cc=${CMAKE_C_COMPILER}" "-Dhost_cxx=${CMAKE_CXX_COMPILER}"
      "-Dhost_c_flags=${CMAKE_C_FLAGS}" "-Dhost_cxx_flags=${CMAKE_CXX_FLAGS}"
      "-Dtarget_is_x86=${_yc_test_is_x86}"
      "-Dihook_source=${_ihook_source}" -P "${CMAKE_CURRENT_SOURCE_DIR}/ihook_options.cmake")
  endif()
endif()

set(_yc_test_cxx_flags -Wall -Wextra -Wpedantic -Werror -UNDEBUG -fno-exceptions -fno-rtti
  -funwind-tables "$<$<CXX_COMPILER_ID:GNU>:-fno-ipa-ra;-fno-ipa-cp-clone>")
set(_yc_test_c_flags -Wall -Wextra -Wpedantic -Werror -UNDEBUG -funwind-tables
  "$<$<C_COMPILER_ID:GNU>:-fno-ipa-ra>")
add_compile_definitions("$<$<PLATFORM_ID:Linux>:_GNU_SOURCE=1>")

if(_YUKICONNECTOR_RESOLVED_ENABLE_IHOOK)
  # Exercise the inline error conversions without linking any runtime.
  add_executable(ihook_errors ihook_errors.cpp)
  set_target_properties(ihook_errors PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_features(ihook_errors PRIVATE cxx_std_17)
  target_compile_options(ihook_errors PRIVATE ${_yc_test_cxx_flags}
    ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
  target_include_directories(ihook_errors PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src"
    "$<TARGET_PROPERTY:yukiconnector,INTERFACE_INCLUDE_DIRECTORIES>")
  target_compile_definitions(ihook_errors PRIVATE
    YUKICONNECTOR_HAS_IHOOK=1 YUKICONNECTOR_HAS_LINKER=0 YUKICONNECTOR_HAS_PLT=0)
  add_test(NAME ihook_errors COMMAND ihook_errors)

  if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
     AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(_yc_visitor_abi_flags "")
    separate_arguments(_yc_raw_cxx_flags NATIVE_COMMAND "${CMAKE_CXX_FLAGS}")
    foreach(_yc_flag IN LISTS _yc_raw_cxx_flags)
      if(_yc_flag MATCHES "^(-m32|-m64|-mx32|-march=.+|--target=.+|--sysroot=.+)$")
        list(APPEND _yc_visitor_abi_flags "${_yc_flag}")
      endif()
    endforeach()
    unset(_yc_raw_cxx_flags)
    _yukiconnector_directory_probe_options(_yc_dir_abi_flags)
    foreach(_yc_flag IN LISTS _yc_dir_abi_flags)
      if(_yc_flag MATCHES "^(-m32|-m64|-mx32|-march=.+|--target=.+|--sysroot=.+)$")
        list(APPEND _yc_visitor_abi_flags "${_yc_flag}")
      endif()
    endforeach()
    unset(_yc_dir_abi_flags)
    foreach(_mode IN ITEMS noexcept throwing)
      add_test(NAME ihook_visitor_${_mode} COMMAND "${CMAKE_CXX_COMPILER}"
        ${_yc_visitor_abi_flags}
        -std=c++17 -fno-exceptions -fno-rtti -fsyntax-only
        "-I$<JOIN:$<TARGET_PROPERTY:ihook_errors,INCLUDE_DIRECTORIES>,;-I>"
        "-D$<JOIN:$<TARGET_PROPERTY:ihook_errors,COMPILE_DEFINITIONS>,;-D>"
        "-DYC_TEST_THROWING=$<STREQUAL:${_mode},throwing>"
        "${CMAKE_CURRENT_SOURCE_DIR}/ihook_visitor.cpp" COMMAND_EXPAND_LISTS)
    endforeach()
    unset(_yc_visitor_abi_flags)
    set_tests_properties(ihook_visitor_throwing PROPERTIES
      PASS_REGULAR_EXPRESSION "enumerate_image_symbols visitor must be noexcept")
  endif()
endif()

add_library(yukiconnector_test_target SHARED module.c)
set_target_properties(yukiconnector_test_target PROPERTIES
  C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(yukiconnector_test_target PRIVATE YC_FIXTURE_TARGET=1)
target_compile_options(yukiconnector_test_target PRIVATE ${_yc_test_c_flags}
  ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
target_link_options(yukiconnector_test_target PRIVATE
  -Wl,-z,max-page-size=16384 -Wl,-Bsymbolic -Wl,--strip-all)

foreach(_yc_mod IN ITEMS yukiconnector_dlopen_target yukiconnector_dlopen_peer)
  add_library(${_yc_mod} SHARED module.c)
  set_target_properties(${_yc_mod} PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
  target_compile_definitions(${_yc_mod} PRIVATE YC_FIXTURE_MODULE=1)
  target_compile_options(${_yc_mod} PRIVATE ${_yc_test_c_flags}
    ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
  target_link_libraries(${_yc_mod} PRIVATE ${CMAKE_DL_LIBS})
  target_link_options(${_yc_mod} PRIVATE -Wl,-z,max-page-size=16384 -Wl,-Bsymbolic)
endforeach()

add_executable(c_host c_host.c)
add_dependencies(c_host yukiconnector_dlopen_target)
set_target_properties(c_host PROPERTIES
  LINKER_LANGUAGE CXX C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON)
target_link_libraries(c_host PRIVATE
  YukiConnector::yukiconnector yukiconnector_test_target Threads::Threads ${CMAKE_DL_LIBS})
target_compile_options(c_host PRIVATE ${_yc_test_c_flags} ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
if(DEFINED YUKIIHOOK_ENABLE_VMA_NAMING)
  target_compile_definitions(c_host PRIVATE
    "YUKICONNECTOR_TEST_EXPECT_VMA_NAMING=$<BOOL:${YUKIIHOOK_ENABLE_VMA_NAMING}>")
endif()
add_test(NAME c_host COMMAND c_host)

add_executable(cpp_host cpp_host.cpp)
set_target_properties(cpp_host PROPERTIES
  CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON)
target_link_libraries(cpp_host PRIVATE
  YukiConnector::yukiconnector yukiconnector_test_target Threads::Threads ${CMAKE_DL_LIBS})
target_compile_options(cpp_host PRIVATE ${_yc_test_cxx_flags} ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
if(DEFINED YUKIIHOOK_ENABLE_VMA_NAMING)
  target_compile_definitions(cpp_host PRIVATE
    "YUKICONNECTOR_TEST_EXPECT_VMA_NAMING=$<BOOL:${YUKIIHOOK_ENABLE_VMA_NAMING}>")
endif()
if(YUKICONNECTOR_TARGET_IS_ARM64 AND YUKICONNECTOR_HAS_BRANCH_PROTECTION)
  target_compile_options(cpp_host PRIVATE -mbranch-protection=standard)
endif()
add_dependencies(cpp_host yukiconnector_dlopen_target yukiconnector_dlopen_peer)
add_test(NAME cpp_host COMMAND cpp_host)

if(_YUKICONNECTOR_RESOLVED_ENABLE_IHOOK AND _yc_test_is_x86)
  add_executable(ihook_unwind ihook_unwind.cpp)
  set_target_properties(ihook_unwind PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(ihook_unwind PRIVATE
    YukiConnector::yukiconnector yukiconnector_test_target Threads::Threads ${CMAKE_DL_LIBS})
  target_compile_options(ihook_unwind PRIVATE
    -Wall -Wextra -Wpedantic -Werror -UNDEBUG -fexceptions -fno-rtti -funwind-tables
    "$<$<CXX_COMPILER_ID:GNU>:-fno-ipa-ra;-fno-ipa-cp-clone>"
    ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
  add_dependencies(ihook_unwind yukiconnector_dlopen_target)
  add_test(NAME ihook_unwind COMMAND ihook_unwind)
endif()
unset(_yc_test_is_x86)

add_library(yukiconnector_embed_probe SHARED module.c)
set_target_properties(yukiconnector_embed_probe PROPERTIES
  LINKER_LANGUAGE CXX C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
target_compile_definitions(yukiconnector_embed_probe PRIVATE YC_FIXTURE_PROBE=1)
target_link_libraries(yukiconnector_embed_probe PRIVATE
  YukiConnector::yukiconnector Threads::Threads ${CMAKE_DL_LIBS})
target_compile_options(yukiconnector_embed_probe PRIVATE ${_yc_test_c_flags}
  ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
target_link_options(yukiconnector_embed_probe PRIVATE -Wl,-z,max-page-size=16384 -Wl,--exclude-libs,ALL)
