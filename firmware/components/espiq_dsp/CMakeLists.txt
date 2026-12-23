# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
idf_component_register(SRCS "src/cic2.c" "src/rx_chain.c" "src/tx_interp.c"
                       INCLUDE_DIRS "include" REQUIRES espiq_proto espiq_platform)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
