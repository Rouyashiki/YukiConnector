# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)

add_library(yukiconnector ${YUKICONNECTOR_LIBRARY_TYPE} ${YUKICONNECTOR_SOURCES})
add_library(YukiConnector::yukiconnector ALIAS yukiconnector)

target_compile_features(yukiconnector
  PRIVATE cxx_std_17
  INTERFACE $<BUILD_INTERFACE:cxx_std_17>)
set_target_properties(yukiconnector PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  C_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

target_include_directories(yukiconnector
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

set(_yc_warn_flags -Wall -Wextra -Wpedantic)
if(YUKICONNECTOR_WERROR)
  list(APPEND _yc_warn_flags -Werror)
endif()

target_compile_options(yukiconnector PRIVATE
  ${_yc_warn_flags}
  ${_yc_no_exceptions_options}
  -fno-rtti
  "$<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>"
  -funwind-tables
  "-ffile-prefix-map=${PROJECT_SOURCE_DIR}=/yukiconnector"
  "-ffile-prefix-map=${PROJECT_BINARY_DIR}=/yukiconnector/build"
  "$<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>"
  "$<$<NOT:$<CONFIG:Debug>>:-fdata-sections>"
  "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANG_AND_ID:CXX,Clang>>:-Oz>"
  "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANG_AND_ID:CXX,GNU>>:-Os>")
if(CMAKE_ANDROID_NDK)
  target_compile_options(yukiconnector PRIVATE "-ffile-prefix-map=${CMAKE_ANDROID_NDK}=/ndk")
endif()

if(YUKICONNECTOR_FCF_PROTECTION_FLAG)
  target_compile_options(yukiconnector PRIVATE ${YUKICONNECTOR_FCF_PROTECTION_FLAG})
endif()

if(YUKICONNECTOR_TARGET_IS_ARM64 AND YUKICONNECTOR_HAS_BRANCH_PROTECTION)
  target_compile_options(yukiconnector PRIVATE -mbranch-protection=standard)
endif()

include(CheckLinkerFlag)
if(NOT DEFINED YUKICONNECTOR_HAS_ICF_SAFE)
  check_linker_flag(CXX "-Wl,--icf=safe" YUKICONNECTOR_HAS_ICF_SAFE)
endif()

if(YUKICONNECTOR_STEALTH_EMBED)
  target_compile_options(yukiconnector PRIVATE
    -fno-stack-protector
    "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:-fno-c++-static-destructors>")
  # Keep unwind coverage on runtime.cpp (ObserverMux and fork dispatcher callbacks) while omitting
  # unwind tables on non-Debug leaf bridge units.
  set(_yc_no_unwind_sources
    "${PROJECT_SOURCE_DIR}/src/tracked_images.cpp"
    "${PROJECT_SOURCE_DIR}/src/linker_plt.cpp"
    "${PROJECT_SOURCE_DIR}/src/linker_ihook.cpp"
    "${PROJECT_SOURCE_DIR}/src/plt_ihook.cpp"
    "${PROJECT_SOURCE_DIR}/src/ihook_api.cpp"
    "${PROJECT_SOURCE_DIR}/src/system_unwind.cpp")
  set_property(SOURCE ${_yc_no_unwind_sources} APPEND PROPERTY COMPILE_OPTIONS
    "$<$<NOT:$<CONFIG:Debug>>:-fno-unwind-tables>;$<$<NOT:$<CONFIG:Debug>>:-fno-asynchronous-unwind-tables>")
  unset(_yc_no_unwind_sources)
endif()

if(YUKICONNECTOR_LTO)
  _yukiconnector_select_clang_lto_archiver()
  set(_yc_src_lto_flag "-flto=full")
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(_yc_src_lto_flag "-flto")
  endif()
  string(TOUPPER "${CMAKE_BUILD_TYPE}" _yc_src_cfg_upper)
  if(CMAKE_CONFIGURATION_TYPES)
    target_compile_options(yukiconnector PRIVATE
      "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<COMPILE_LANGUAGE:C,CXX>>:${_yc_src_lto_flag}>")
    target_link_options(yukiconnector PRIVATE
      "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_yc_src_lto_flag}>")
    if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "STATIC")
      target_link_options(yukiconnector INTERFACE
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:${_yc_src_lto_flag}>")
      if(YUKICONNECTOR_HAS_ICF_SAFE)
        target_link_options(yukiconnector INTERFACE
          "$<BUILD_INTERFACE:$<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Wl,--icf=safe>>")
      endif()
    endif()
  elseif(_yc_src_cfg_upper MATCHES "^(RELEASE|MINSIZEREL)$")
    target_compile_options(yukiconnector PRIVATE
      "$<$<COMPILE_LANGUAGE:C,CXX>:${_yc_src_lto_flag}>")
    target_link_options(yukiconnector PRIVATE "${_yc_src_lto_flag}")
    if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "STATIC")
      target_link_options(yukiconnector INTERFACE
        "$<BUILD_INTERFACE:${_yc_src_lto_flag}>"
        "$<INSTALL_INTERFACE:${_yc_src_lto_flag}>")
      if(YUKICONNECTOR_HAS_ICF_SAFE)
        target_link_options(yukiconnector INTERFACE
          "$<BUILD_INTERFACE:-Wl,--icf=safe>")
      endif()
    endif()
  endif()
  unset(_yc_src_cfg_upper)
  unset(_yc_src_lto_flag)
endif()

target_compile_definitions(yukiconnector
  PRIVATE
    "$<$<PLATFORM_ID:Linux>:_GNU_SOURCE=1>"
    "YUKICONNECTOR_ENABLE_RAW_ATFORK=$<BOOL:${YUKICONNECTOR_ENABLE_RAW_ATFORK}>"
    "YUKICONNECTOR_ENABLE_PLT_RULES=$<BOOL:${YUKICONNECTOR_ENABLE_PLT_RULES}>"
  PUBLIC
    "YUKICONNECTOR_HAS_LINKER=$<BOOL:${YUKICONNECTOR_ENABLE_LINKER}>"
    "YUKICONNECTOR_HAS_PLT=$<BOOL:${YUKICONNECTOR_ENABLE_PLT}>"
    "YUKICONNECTOR_HAS_IHOOK=$<BOOL:${YUKICONNECTOR_ENABLE_IHOOK}>")
if(NOT "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" STREQUAL "")
  target_compile_definitions(yukiconnector PRIVATE
    "YUKICONNECTOR_SYSTEM_PHDR_ITERATOR=${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}")
endif()

if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "STATIC")
  target_compile_definitions(yukiconnector PUBLIC YUKICONNECTOR_STATIC=1)
else()
  set_target_properties(yukiconnector PROPERTIES
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/yukiconnector.map")
  target_link_options(yukiconnector PRIVATE
    -Wl,-z,max-page-size=16384
    -Wl,-z,nodelete
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/yukiconnector.map"
    -Wl,--exclude-libs,ALL
    -Wl,-Bsymbolic-functions
    "$<$<NOT:$<CONFIG:Debug>>:-Wl,--gc-sections>"
    "$<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>,$<BOOL:${YUKICONNECTOR_HAS_ICF_SAFE}>>:-Wl,--icf=safe>")
  if(_YUKICONNECTOR_RESOLVED_CET_DIR)
    target_link_options(yukiconnector PRIVATE "-B${_YUKICONNECTOR_RESOLVED_CET_DIR}/")
    target_link_libraries(yukiconnector PRIVATE "${_YUKICONNECTOR_RESOLVED_CET_DIR}/libunwind.a")
    if(_yukiconnector_abi STREQUAL "x86")
      target_link_libraries(yukiconnector PRIVATE
        "${_YUKICONNECTOR_RESOLVED_CET_DIR}/libclang_rt.builtins-i686-android.a")
    endif()
    set_property(TARGET yukiconnector APPEND PROPERTY LINK_DEPENDS
      "${_YUKICONNECTOR_RESOLVED_CET_DIR}/crtbegin_so.o"
      "${_YUKICONNECTOR_RESOLVED_CET_DIR}/crtend_so.o"
      "${_YUKICONNECTOR_RESOLVED_CET_DIR}/yukiihook-cet-runtime.json"
      "${PROJECT_SOURCE_DIR}/cmake/CheckCetProperty.cmake")
    add_custom_command(TARGET yukiconnector POST_BUILD
      COMMAND "${CMAKE_COMMAND}" "-DREADELF=${CMAKE_READELF}"
        "-DFILE=$<TARGET_FILE:yukiconnector>" "-DABI=${_yukiconnector_abi}"
        -P "${PROJECT_SOURCE_DIR}/cmake/CheckCetProperty.cmake"
      VERBATIM)
    set(_yc_cet_package "${CMAKE_CURRENT_BINARY_DIR}/cet-package")
    configure_file("${_YUKICONNECTOR_RESOLVED_CET_DIR}/yukiihook-cet-runtime.json"
      "${_yc_cet_package}/yukiihook-cet-runtime.json" COPYONLY)
    install(FILES "${_yc_cet_package}/yukiihook-cet-runtime.json"
      DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/YukiConnector/runtime/${_yukiconnector_abi}"
      COMPONENT production)
    set(_yc_cet_licenses LICENSE-libunwind.txt)
    if(_yukiconnector_abi STREQUAL "x86")
      list(APPEND _yc_cet_licenses LICENSE-compiler-rt.txt)
    endif()
    foreach(_yc_cet_license IN LISTS _yc_cet_licenses)
      configure_file("${_YUKICONNECTOR_RESOLVED_CET_DIR}/${_yc_cet_license}"
        "${_yc_cet_package}/${_yc_cet_license}" COPYONLY)
      install(FILES "${_yc_cet_package}/${_yc_cet_license}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/YukiConnector" COMPONENT production)
    endforeach()
    unset(_yc_cet_license)
    unset(_yc_cet_licenses)
    unset(_yc_cet_package)
  endif()
endif()

target_link_libraries(yukiconnector PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(YUKICONNECTOR_ENABLE_LINKER)
  target_link_libraries(yukiconnector PUBLIC YukiLinker::runtime)
endif()
if(YUKICONNECTOR_ENABLE_PLT)
  target_link_libraries(yukiconnector PUBLIC YukiPLT::yukiplt)
endif()
if(YUKICONNECTOR_ENABLE_IHOOK)
  target_link_libraries(yukiconnector PUBLIC YukiIhook::yukiihook)
endif()

if(ANDROID)
  set(_yc_install_libdir "${CMAKE_INSTALL_LIBDIR}/${_yukiconnector_abi}")
  set(_yc_install_cmakedir "${CMAKE_INSTALL_LIBDIR}/cmake/YukiConnector")
  set(_yc_export_cmakedir "${_yc_install_cmakedir}/${_yukiconnector_abi}")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/android-api.txt" "${_yukiconnector_api}\n")
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/android-api.txt"
    DESTINATION "${_yc_export_cmakedir}" COMPONENT production)
else()
  set(_yc_install_libdir "${CMAKE_INSTALL_LIBDIR}")
  set(_yc_install_cmakedir "${CMAKE_INSTALL_LIBDIR}/cmake/YukiConnector")
  set(_yc_export_cmakedir "${_yc_install_cmakedir}")
  function(_yukiconnector_detect_install_host_arch out_ptr out_proc)
    include(CheckSourceCompiles)
    include(CMakePushCheckState)
    _yukiconnector_directory_probe_options(_yc_arch_opts)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_QUIET TRUE)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    get_property(_yc_multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_yc_multi)
      list(GET CMAKE_CONFIGURATION_TYPES 0 _yc_cfg)
    else()
      set(_yc_cfg "${CMAKE_BUILD_TYPE}")
    endif()
    set(CMAKE_TRY_COMPILE_CONFIGURATION "${_yc_cfg}")
    list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CMAKE_CONFIGURATION_TYPES)
    if(_yc_arch_opts)
      string(SHA256 _yc_arch_key "${_yc_arch_opts}")
      string(SUBSTRING "${_yc_arch_key}" 0 16 _yc_arch_key)
      set(_yc_arch_tgt "_yukiconnector_host_arch_${_yc_arch_key}")
      if(NOT TARGET ${_yc_arch_tgt})
        add_library(${_yc_arch_tgt} INTERFACE IMPORTED)
      endif()
      set_property(TARGET ${_yc_arch_tgt} PROPERTY INTERFACE_COMPILE_OPTIONS "${_yc_arch_opts}")
      set(CMAKE_REQUIRED_LIBRARIES ${_yc_arch_tgt})
    endif()
    set(_yc_lang CXX)
    if(NOT CMAKE_CXX_COMPILER_LOADED AND CMAKE_C_COMPILER_LOADED)
      set(_yc_lang C)
    endif()
    set(_yc_ptr "${CMAKE_SIZEOF_VOID_P}")
    foreach(_cand_ptr IN ITEMS 8 4)
      unset(_yc_probe_ptr CACHE)
      check_source_compiles(${_yc_lang}
        "typedef char yc_ptr_check[sizeof(void*) == ${_cand_ptr} ? 1 : -1];" _yc_probe_ptr)
      if(_yc_probe_ptr)
        set(_yc_ptr "${_cand_ptr}")
        unset(_yc_probe_ptr CACHE)
        break()
      endif()
      unset(_yc_probe_ptr CACHE)
    endforeach()
    set(_yc_proc "${CMAKE_SYSTEM_PROCESSOR}")
    foreach(_pair IN ITEMS
        "defined(__x86_64__) && defined(__ILP32__):x32"
        "defined(__x86_64__):x86_64"
        "defined(__i386__):i386"
        "defined(__aarch64__):aarch64"
        "defined(__arm__):arm"
        "defined(__riscv):riscv64")
      string(REPLACE ":" ";" _parts "${_pair}")
      list(GET _parts 0 _cond)
      list(GET _parts 1 _name)
      unset(_yc_probe_cpu CACHE)
      check_source_compiles(${_yc_lang} "
        #if !(${_cond})
        #error wrong cpu
        #endif
        int yc_cpu_check(void);" _yc_probe_cpu)
      if(_yc_probe_cpu)
        set(_yc_proc "${_name}")
        unset(_yc_probe_cpu CACHE)
        break()
      endif()
      unset(_yc_probe_cpu CACHE)
    endforeach()
    cmake_pop_check_state()
    set(${out_ptr} "${_yc_ptr}" PARENT_SCOPE)
    set(${out_proc} "${_yc_proc}" PARENT_SCOPE)
  endfunction()
  _yukiconnector_detect_install_host_arch(_yc_host_ptr _yc_host_proc)
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/host-arch.txt"
    "${_yc_host_ptr}\n${_yc_host_proc}\n")
  unset(_yc_host_ptr)
  unset(_yc_host_proc)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/host-arch.txt"
    DESTINATION "${_yc_export_cmakedir}" COMPONENT production)
endif()

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/features.cmake"
  "set(_YUKICONNECTOR_PKG_HAS_LINKER ${YUKICONNECTOR_ENABLE_LINKER})\n"
  "set(_YUKICONNECTOR_PKG_HAS_PLT ${YUKICONNECTOR_ENABLE_PLT})\n"
  "set(_YUKICONNECTOR_PKG_HAS_IHOOK ${YUKICONNECTOR_ENABLE_IHOOK})\n")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/features.cmake"
  DESTINATION "${_yc_export_cmakedir}" COMPONENT production)

install(TARGETS yukiconnector EXPORT YukiConnectorTargets
  RUNTIME DESTINATION "${_yc_install_libdir}" COMPONENT production
  ARCHIVE DESTINATION "${_yc_install_libdir}" COMPONENT production
  LIBRARY DESTINATION "${_yc_install_libdir}" COMPONENT production)
install(EXPORT YukiConnectorTargets NAMESPACE YukiConnector::
  DESTINATION "${_yc_export_cmakedir}" COMPONENT production)

configure_package_config_file(
  "${PROJECT_SOURCE_DIR}/cmake/YukiConnectorConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/YukiConnectorConfig.cmake"
  INSTALL_DESTINATION "${_yc_install_cmakedir}")

set(_yc_ver_compat SameMajorVersion)
if(PROJECT_VERSION_MAJOR EQUAL 0)
  set(_yc_ver_compat SameMinorVersion)
endif()
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/YukiConnectorBasicVersion.cmake"
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY ${_yc_ver_compat}
  ARCH_INDEPENDENT)
file(READ "${CMAKE_CURRENT_BINARY_DIR}/YukiConnectorBasicVersion.cmake" YUKICONNECTOR_VERSION_FILE)
string(FIND "${YUKICONNECTOR_VERSION_FILE}" "# if the installed or the using project don't have"
       _yc_arch_check)
if(_yc_arch_check GREATER -1)
  string(SUBSTRING "${YUKICONNECTOR_VERSION_FILE}" 0 ${_yc_arch_check} YUKICONNECTOR_VERSION_FILE)
endif()
configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/YukiConnectorConfigVersion.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/YukiConnectorConfigVersion.cmake" @ONLY)
install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/YukiConnectorConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/YukiConnectorConfigVersion.cmake"
  "${PROJECT_SOURCE_DIR}/cmake/YukiConnectorIhook.cmake"
  DESTINATION "${_yc_install_cmakedir}" COMPONENT production)

install(FILES
  "${PROJECT_SOURCE_DIR}/include/yukiconnector.h"
  "${PROJECT_SOURCE_DIR}/include/yukiconnector.hpp"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" COMPONENT production)
install(FILES "${PROJECT_SOURCE_DIR}/LICENSE"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/YukiConnector" COMPONENT production)
if(EXISTS "${PROJECT_SOURCE_DIR}/docs")
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/docs/"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/YukiConnector" COMPONENT production
    FILES_MATCHING PATTERN "*.md")
endif()
