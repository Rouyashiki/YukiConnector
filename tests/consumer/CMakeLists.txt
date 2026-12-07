# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Rouyashiki <https://rouyashiki.org>

cmake_minimum_required(VERSION 3.22)
set(YUKICONNECTOR_CONSUMER_LANGUAGE CXX CACHE STRING "C or CXX")
project(YukiConnectorConsumer LANGUAGES C CXX)

set(YUKICONNECTOR_RUNTIME_FORM package CACHE STRING "package or sources")
set(YUKICONNECTOR_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." CACHE PATH "SDK source tree")
find_package(Threads REQUIRED)

if(YUKICONNECTOR_CONSUMER_LANGUAGE STREQUAL "C")
  set(_yc_consumer_host "${CMAKE_CURRENT_LIST_DIR}/../c_host.c")
elseif(YUKICONNECTOR_CONSUMER_LANGUAGE STREQUAL "CXX")
  set(_yc_consumer_host "${CMAKE_CURRENT_LIST_DIR}/../cpp_host.cpp")
else()
  message(FATAL_ERROR "YUKICONNECTOR_CONSUMER_LANGUAGE must be C or CXX")
endif()

add_library(core SHARED "${_yc_consumer_host}")
set_target_properties(core PROPERTIES
  C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
  CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
  C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_compile_definitions(core PRIVATE YUKICONNECTOR_TEST_SHARED=1 "$<$<PLATFORM_ID:Linux>:_GNU_SOURCE=1>")
target_compile_options(core PRIVATE -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
target_link_options(core PRIVATE -Wl,-z,max-page-size=16384 -Wl,--exclude-libs,ALL)

if(YUKICONNECTOR_RUNTIME_FORM STREQUAL "package")
  find_package(YukiConnector CONFIG REQUIRED)
  target_link_libraries(core PRIVATE YukiConnector::yukiconnector Threads::Threads ${CMAKE_DL_LIBS})
elseif(YUKICONNECTOR_RUNTIME_FORM STREQUAL "sources")
  add_subdirectory("${YUKICONNECTOR_SOURCE_ROOT}" sdk)
  include("${YUKICONNECTOR_SOURCE_ROOT}/cmake/YukiConnectorSources.cmake")
  target_sources(core PRIVATE ${YUKICONNECTOR_SOURCES})
  target_include_directories(core PRIVATE ${YUKICONNECTOR_INCLUDE_DIRS})
  target_compile_definitions(core PRIVATE ${YUKICONNECTOR_EMBED_DEFINITIONS})
  target_link_libraries(core PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  if(TARGET YukiLinker::runtime)
    target_link_libraries(core PRIVATE YukiLinker::runtime)
  endif()
  if(TARGET YukiPLT::yukiplt)
    target_link_libraries(core PRIVATE YukiPLT::yukiplt)
  endif()
  if(TARGET YukiIhook::yukiihook)
    target_link_libraries(core PRIVATE YukiIhook::yukiihook)
  endif()
else()
  message(FATAL_ERROR "YUKICONNECTOR_RUNTIME_FORM must be package or sources")
endif()
