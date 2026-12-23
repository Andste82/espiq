# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
idf_component_register(SRCS "src/platform.c" INCLUDE_DIRS "include"
                       REQUIRES espiq_hal
                       PRIV_REQUIRES esp_hal_wdt esp_system esp_hw_support esp_app_format efuse esp_rom)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
