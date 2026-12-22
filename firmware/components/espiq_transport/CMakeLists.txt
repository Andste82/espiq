# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# The chip selects the transports its hardware has (PLAN.md 4); phase 0: USB-Serial/JTAG in driver mode.
idf_component_register(SRCS "src/usj_driver.c" INCLUDE_DIRS "include"
                       REQUIRES espiq_core bloc
                       PRIV_REQUIRES espiq_platform esp_driver_usb_serial_jtag freertos)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
