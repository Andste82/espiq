# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# ESP32, included before project() (PLAN.md 5). Pins the IDF revision, adds the chip's components.
set(ESPIQ_IDF_VERSION "6.1")   # private PHY declarations in phy_private.h are for this revision
set(ESPIQ_TRANSPORT "uart")    # uart_driver.c on components/espiq_transport
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}")

option(ESPIQ_PANIC_TRACE "write cause and address of a crash to the UART before the reset" OFF)
option(ESPIQ_SELFTEST "compare the assembly kernels with their models after boot (selftest.c)" OFF)
if(ESPIQ_SELFTEST)
  add_compile_definitions(ESPIQ_SELFTEST)   # for main.c as well
endif()
