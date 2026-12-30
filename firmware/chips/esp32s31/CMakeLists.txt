# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# The ESP32-S31 chip layer. WHOLE_ARCHIVE keeps memory.c's reservation, which nothing references by name.
if(ESPIQ_SELFTEST)
  set(selftest "selftest.c")
endif()
idf_component_register(SRCS "chip.c" "radio.c" "caps.c" "rx.c" "rx_loop.c" "rx_filter.c" "halfband.S"
                            "tx.c" "tx_loop.c" "tx_filter.c" "core0.c"
                            "memory.c" "usb_driver.c" "jtag_driver.c" ${selftest}
                       INCLUDE_DIRS "."
                       REQUIRES espiq_hal
                       PRIV_REQUIRES espiq_dsp espiq_transport espiq_platform bloc esp_tinyusb esp_phy
                                     esp_hw_support esp_system nvs_flash heap soc freertos
                       WHOLE_ARCHIVE)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_restart_noos")
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/memory_guard.ld")
