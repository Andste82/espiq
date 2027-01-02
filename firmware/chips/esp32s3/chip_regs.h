/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Registers of the ESP32-S3 that ESP-IDF does not name. Sections: docs/HARDWARE-ACCESS-ESP32S3.md. */
#ifndef ESPIQ_S3_CHIP_REGS_H
#define ESPIQ_S3_CHIP_REGS_H

#include <stdint.h>

static inline __attribute__((always_inline)) uint32_t reg_read(uint32_t a)
{
    return *(volatile uint32_t *)(uintptr_t)a;
}
static inline __attribute__((always_inline)) void reg_write(uint32_t a, uint32_t v)
{
    *(volatile uint32_t *)(uintptr_t)a = v;
}

/* §2.1: the two banks ESPIQ uses */
#define S3_BANKS_START      0x3fcb0000u
#define S3_BANKS_END        0x3fcd0000u
#define S3_BANK_WORDS       16384u

/* §3.1 dump engine [RE], [HW] */
#define S3_DUMP_CTRL_REG    0x60033d5cu
#define S3_DUMP_RUN         (1u << 31)
#define S3_DUMP_TRIGGER     (1u << 19)
#define S3_DUMP_DONE        (1u << 18)
#define S3_DUMP_RING        (1u << 17)
#define S3_DUMP_16M         (1u << 16)
#define S3_DUMP_40M         (1u << 15)
#define S3_DUMP_INDEX_REG   0x60033d60u
#define S3_LANES_REG        0x60033d90u
#define S3_LANES_IQ         0x000c2040u

/* §10.2 playback [RE], [HW] */
#define S3_PLAY_REG         0x60033d64u
#define S3_PLAY_RUN         (1u << 31)
#define S3_PLAY_LOOP        (1u << 19)
#define S3_PLAY_80M         (1u << 15)
#define S3_PLAY_MAX         16383u

/* §3.1: bit n gives bank n to the engine, in both directions [IDF], [HW] */
#define S3_OWNER_REG        0x600c101cu
#define S3_OWNER_MASK       15u
#define S3_OWNER_0          1u
#define S3_OWNER_1          2u
#define S3_OWNER_BOTH       3u

/* §6.1, §6.3, §7.2: analog registers */
#define S3_ANA_HOST         1u
#define S3_ANA_PLL          0x62u
#define S3_ANA_PLL_WINDOW   12u      /* bits 3:2: 0 = the PLL is inside its window */
#define S3_ANA_DIVIDER      0x65u
#define S3_ANA_DIVIDER_REG  0u
#define S3_ANA_DIVIDER_ON   0x10u    /* LO = PLL / 1.2 */
#define S3_ANA_FILTER       0x67u
#define S3_ANA_FILTER_I     4u
#define S3_ANA_FILTER_Q     5u
#define S3_ANA_FILTER_MASK  0x3fu

#endif
