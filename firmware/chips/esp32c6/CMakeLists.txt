# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# The ESP32-C6 chip layer. WHOLE_ARCHIVE keeps memory.c's reservation, which nothing references by name.
idf_component_register(SRCS "chip.c" "radio.c" "rx.c" "filter.c" "sampler.c" "tx.c" "tx_filter.c" "caps.c" "memory.c"
                       INCLUDE_DIRS "."
                       REQUIRES espiq_hal
                       PRIV_REQUIRES espiq_platform espiq_dsp esp_driver_gptimer esp_rom esp_phy esp_hw_support
                                     nvs_flash heap soc hal riscv
                       WHOLE_ARCHIVE)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/memory_guard.ld")
