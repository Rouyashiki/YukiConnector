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
)

set(_yc_src_has_linker 0)
if(DEFINED YUKICONNECTOR_ENABLE_LINKER AND YUKICONNECTOR_ENABLE_LINKER)
  set(_yc_src_has_linker 1)
endif()
set(_yc_src_has_plt 1)
if(DEFINED YUKICONNECTOR_ENABLE_PLT AND NOT YUKICONNECTOR_ENABLE_PLT)
  set(_yc_src_has_plt 0)
endif()
set(_yc_src_has_ihook 1)
if(DEFINED YUKICONNECTOR_ENABLE_IHOOK AND NOT YUKICONNECTOR_ENABLE_IHOOK)
  set(_yc_src_has_ihook 0)
endif()

set(_yc_src_raw_atfork 1)
if(DEFINED YUKICONNECTOR_ENABLE_RAW_ATFORK AND NOT YUKICONNECTOR_ENABLE_RAW_ATFORK)
  set(_yc_src_raw_atfork 0)
endif()

set(YUKICONNECTOR_EMBED_DEFINITIONS
  "YUKICONNECTOR_STATIC=1"
  "YUKICONNECTOR_HAS_LINKER=${_yc_src_has_linker}"
  "YUKICONNECTOR_HAS_PLT=${_yc_src_has_plt}"
  "YUKICONNECTOR_HAS_IHOOK=${_yc_src_has_ihook}"
  "YUKICONNECTOR_ENABLE_RAW_ATFORK=${_yc_src_raw_atfork}"
)
if(DEFINED YUKICONNECTOR_SYSTEM_PHDR_ITERATOR AND NOT "${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}" STREQUAL "")
  list(APPEND YUKICONNECTOR_EMBED_DEFINITIONS
    "YUKICONNECTOR_SYSTEM_PHDR_ITERATOR=${YUKICONNECTOR_SYSTEM_PHDR_ITERATOR}")
endif()

unset(_yc_src_has_linker)
unset(_yc_src_has_plt)
unset(_yc_src_has_ihook)
unset(_yc_src_raw_atfork)
