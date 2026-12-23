# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# The chip selects the transports its hardware has (PLAN.md 4): so far USB-Serial/JTAG.
idf_component_register(SRCS "src/usj_driver.c" "src/frame_out.c" "src/frame_in.c" INCLUDE_DIRS "include"
                       REQUIRES espiq_core bloc
                       PRIV_REQUIRES espiq_platform esp_driver_usb_serial_jtag esp_hal_systimer esp_hw_support
                                     hal soc freertos)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
