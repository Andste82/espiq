# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# BLOC (MIT, upstream/LICENSE) as an ESP-IDF component, with the ESPIQ configuration header.
idf_component_register(SRCS "upstream/bloc.c"
                       INCLUDE_DIRS "upstream/include" "config")
target_compile_definitions(${COMPONENT_LIB} PUBLIC "BLOC_CONFIG_HEADER=\"espiq_bloc_config.h\"")
