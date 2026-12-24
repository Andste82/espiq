# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# ESPIQ firmware, an ESP-IDF project driven by plain CMake and Ninja (PLAN.md 5). Use the presets:
#   cmake --preset esp32c5 && cmake --build --preset esp32c5
cmake_minimum_required(VERSION 3.22)
if(NOT IDF_TARGET)
  message(FATAL_ERROR "set IDF_TARGET (use a preset from CMakePresets.json)")
endif()
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/chips/${IDF_TARGET}/chip_pre.cmake")
  message(FATAL_ERROR "no chip directory for ${IDF_TARGET}")
endif()
set(PROJECT_VER "0.1.0-phase1")
include("${CMAKE_CURRENT_LIST_DIR}/chips/${IDF_TARGET}/chip_pre.cmake")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(ESPIQ_TRANSPORT "${ESPIQ_TRANSPORT}")   # from chip_pre.cmake, for components/espiq_transport
idf_build_set_property(MINIMAL_BUILD ON)   # only main and what it needs, not every IDF component
project(espiq)
include("${CMAKE_CURRENT_LIST_DIR}/chips/${IDF_TARGET}/chip_post.cmake")
