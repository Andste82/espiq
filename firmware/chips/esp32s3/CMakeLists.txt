# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# The ESP32-S3 chip layer. WHOLE_ARCHIVE keeps memory.c's reservation, which nothing references by name.
if(ESPIQ_SELFTEST)
  set(selftest "selftest.c")
endif()
idf_component_register(SRCS "chip.c" "radio.c" "caps.c" "core1.c" "rx.c" "rx_loop.c" "tx.c" "tx_loop.c" "kernels.S"
                            "memory.c" ${selftest}
                       INCLUDE_DIRS "."
                       REQUIRES espiq_hal
                       PRIV_REQUIRES espiq_proto espiq_platform espiq_dsp esp_rom esp_phy esp_wifi esp_hw_support
                                     nvs_flash heap soc freertos
                       LDFRAGMENTS "linker.lf"
                       WHOLE_ARCHIVE)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/memory_guard.ld")
