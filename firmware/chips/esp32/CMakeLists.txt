# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# The ESP32 chip layer. WHOLE_ARCHIVE keeps memory.c's reservation, which nothing references by name.
if(ESPIQ_SELFTEST)
  set(selftest "selftest.c")
endif()
idf_component_register(SRCS "chip.c" "radio.c" "capture.c" "core1.c" "rx.c" "rx_loop.c" "rx_kernels.c"
                            "uart_driver.c"
                            "tx.c" "tx_filter.c" "tx_kernels.c" "tx_loop.c" "caps.c" "reset.c" "memory.c" ${selftest}
                       INCLUDE_DIRS "."
                       REQUIRES espiq_hal
                       PRIV_REQUIRES espiq_transport espiq_proto espiq_platform espiq_dsp esp_rom esp_timer
                                     esp_hal_gpio esp_phy esp_hw_support esp_hal_wdt esp_hal_uart nvs_flash heap soc hal freertos
                       LDFRAGMENTS "linker.lf"
                       WHOLE_ARCHIVE)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
if(ESPIQ_PANIC_TRACE)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE ESPIQ_PANIC_TRACE)
endif()
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/memory_guard.ld")
# reset.c: every way to restart has to go through the reset that switches the transmitter off
foreach(way esp_restart panicHandler xt_unhandled_exception esp_system_abort)
  target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${way}")
endforeach()
