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
  -fno-exceptions
  -fno-rtti
  "$<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>"
  -funwind-tables
  "-ffile-prefix-map=${PROJECT_SOURCE_DIR}=/yukiconnector"
  "-ffile-prefix-map=${PROJECT_BINARY_DIR}=/yukiconnector/build"
  "$<$<CONFIG:Release>:-ffunction-sections>"
  "$<$<CONFIG:Release>:-fdata-sections>"
  "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANG_AND_ID:CXX,Clang>>:-Oz>"
  "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANG_AND_ID:CXX,GNU>>:-Os>")
if(CMAKE_ANDROID_NDK)
  target_compile_options(yukiconnector PRIVATE "-ffile-prefix-map=${CMAKE_ANDROID_NDK}=/ndk")
endif()

if(YUKICONNECTOR_TARGET_IS_ARM64 AND YUKICONNECTOR_HAS_BRANCH_PROTECTION)
  target_compile_options(yukiconnector PRIVATE -mbranch-protection=standard)
endif()

if(YUKICONNECTOR_STEALTH_EMBED)
  target_compile_options(yukiconnector PRIVATE
    -Os
    -fno-stack-protector
    "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:-fno-c++-static-destructors>"
    -ffunction-sections
    -fdata-sections)
endif()

if(YUKICONNECTOR_LTO)
  target_compile_options(yukiconnector PRIVATE "$<$<CONFIG:Release>:-flto=full>")
  target_link_options(yukiconnector PRIVATE "$<$<CONFIG:Release>:-flto=full>")
  if(YUKICONNECTOR_LIBRARY_TYPE STREQUAL "STATIC")
    target_link_options(yukiconnector INTERFACE "$<$<CONFIG:Release>:-flto=full>")
  endif()
endif()

target_compile_definitions(yukiconnector
  PRIVATE
    "$<$<PLATFORM_ID:Linux>:_GNU_SOURCE=1>"
    "YUKICONNECTOR_ENABLE_RAW_ATFORK=$<BOOL:${YUKICONNECTOR_ENABLE_RAW_ATFORK}>"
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
    "$<$<CONFIG:Release>:-Wl,--gc-sections>")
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
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/host-arch.txt"
    "${CMAKE_SIZEOF_VOID_P}\n${CMAKE_SYSTEM_PROCESSOR}\n")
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
