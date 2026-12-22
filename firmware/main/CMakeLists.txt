# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
idf_build_get_property(target IDF_TARGET)
idf_component_register(SRCS "main.c"
                       PRIV_REQUIRES espiq_core espiq_transport espiq_platform ${target} freertos esp_timer)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
