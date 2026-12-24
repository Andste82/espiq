# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
idf_component_register(SRCS "src/core.c" "src/caps.c" "src/stream.c" "src/rx_frames.c" "src/tx.c" INCLUDE_DIRS "include"
                       REQUIRES espiq_proto espiq_hal espiq_dsp PRIV_REQUIRES espiq_platform)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
