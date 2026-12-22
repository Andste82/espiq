/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 RX engine. So far the snapshot through the vendor's dump function (docs/HARDWARE-ACCESS-C5.md §3.3); the
 * gap-free bank rotation (§3.6) follows.
 */
#include "c5.h"
#include "chip_regs.h"
#include "phy_private.h"

#define SENTINEL 0xa5a0055au   /* bits [31:28] = 10 with this exact I/Q: not a plausible sample */

static inline void reg_write(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

/* §5.1: the rate code of a native rate, or -1. */
static int rate_code(uint32_t hz)
{
    static const uint8_t msps[] = {80, 40, 20, 10, 8, 4};
    for (int k = 0; k < (int)sizeof msps; k++)
        if (hz == msps[k] * 1000000u) return k;
    return -1;
}

static espiq_err_t c5_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    const int code = rate_code(p->native_num / p->native_den);
    if (code < 0 || n < 1 || n > C5_SNAPSHOT_MAX) return ESPIQ_ERR_ARG;
    volatile uint32_t *buf = (volatile uint32_t *)C5_BANK1_UPPER;

    /* The CPU owns the bank here; the engine takes it inside adctrig. The last word shows whether the capture ran to
     * its end: adctrig itself gives up silently after a timeout. The engine needs a count of at least 2. */
    reg_write(C5_SRAM_OWNER_REG, 0);
    const uint32_t count = n < 2 ? 2 : n;
    buf[count - 1] = SENTINEL;
    adctrig(count - 1, 0, 0, (uint32_t)code * 2, 0, 0, 0, 0, 0);
    reg_write(C5_SRAM_OWNER_REG, 0);
    __asm__ volatile("fence rw,rw" ::: "memory");
    if (buf[count - 1] == SENTINEL) return ESPIQ_ERR_HW;
    *words = (const uint32_t *)C5_BANK1_UPPER;
    return ESPIQ_OK;
}

const espiq_rx_engine_t c5_rx_engine = {
    .mirrored = true,          /* §4.2 */
    .snapshot = c5_snapshot,
};
