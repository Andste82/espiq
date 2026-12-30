# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# ESP32-S31, included after project(): refuse any other IDF revision (PLAN.md 2.3).
if(NOT "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}" STREQUAL "${ESPIQ_IDF_VERSION}")
  message(FATAL_ERROR "esp32s31 needs ESP-IDF ${ESPIQ_IDF_VERSION}, found ${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR} "
                      "(IDF_PATH=$ENV{IDF_PATH})")
endif()
