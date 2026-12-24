# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# ESP32, included after project(): refuse any other IDF revision (PLAN.md 2.3).
if(NOT "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}" STREQUAL "${ESPIQ_IDF_VERSION}")
  message(FATAL_ERROR "esp32 needs ESP-IDF ${ESPIQ_IDF_VERSION}, found ${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR} "
                      "(IDF_PATH=$ENV{IDF_PATH})")
endif()

target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE "SHELL:-T ${CMAKE_CURRENT_LIST_DIR}/core1.ld")
set_property(TARGET ${CMAKE_PROJECT_NAME}.elf APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/core1.ld")
