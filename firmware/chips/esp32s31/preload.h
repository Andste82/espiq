/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The preload unit of the data cache (docs/HARDWARE-ACCESS-ESP32S31.md §7). A cache line of PSRAM that the CPU has to
 * wait for costs about 190 cycles; this unit fetches lines while the CPU does something else. There is only one, so
 * during a stream it belongs to one core:
 *   RX, native rate   core 0, which writes the blocks
 *   otherwise         core 1
 */
#ifndef ESPIQ_S31_PRELOAD_H
#define ESPIQ_S31_PRELOAD_H

#include "chip_regs.h"
#include "soc/cache_reg.h"

#define S31_PRELOAD_MOST 16320u        /* bytes at a time */

static inline __attribute__((always_inline)) bool s31_preload_done(void)
{
    return reg_read(CACHE_L1_DCACHE_PRELOAD_CTRL_REG) & CACHE_L1_DCACHE_PRELOAD_DONE;
}

/* The lines that hold the n bytes at p; does nothing if the unit is busy. */
static inline __attribute__((always_inline)) void s31_preload(const void *p, uint32_t n)
{
    if (!s31_preload_done()) return;
    const uint32_t from = (uint32_t)(uintptr_t)p & ~(S31_CACHE_LINE - 1u);
    const uint32_t end = ((uint32_t)(uintptr_t)p + n + S31_CACHE_LINE - 1u) & ~(S31_CACHE_LINE - 1u);
    reg_write(CACHE_L1_DCACHE_PRELOAD_ADDR_REG, from);
    reg_write(CACHE_L1_DCACHE_PRELOAD_SIZE_REG, end - from);
    reg_write(CACHE_L1_DCACHE_PRELOAD_CTRL_REG, CACHE_L1_DCACHE_PRELOAD_ENA);
}

/* Takes the lines that lie completely in the n bytes at p without reading them from PSRAM: for a buffer that will be
 * overwritten as a whole. */
static inline __attribute__((always_inline)) void s31_claim(const void *p, uint32_t n)
{
    const uint32_t from = ((uint32_t)(uintptr_t)p + S31_CACHE_LINE - 1u) & ~(S31_CACHE_LINE - 1u);
    const uint32_t end = ((uint32_t)(uintptr_t)p + n) & ~(S31_CACHE_LINE - 1u);
    while (!s31_preload_done()) { }
    reg_write(CACHE_L1_DCACHE_PRELOAD_ADDR_REG, from);
    reg_write(CACHE_L1_DCACHE_PRELOAD_SIZE_REG, end - from);
    reg_write(CACHE_L1_DCACHE_PRELOAD_CTRL_REG, CACHE_L1_DCACHE_PRELOAD_ENA | CACHE_L1_DCACHE_PRELOAD_MODE);
}

#endif
