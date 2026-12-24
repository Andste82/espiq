/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 dump engine: the owner of the banks, and raw bursts (snapshots). Facts: docs/HARDWARE-ACCESS-ESP32.md §3.
 */
#include "chip_regs.h"
#include "e32.h"
#include "esp_rom_sys.h"
#include "espiq/platform.h"
#include "soc/dport_access.h"

#define LIMIT_US 3000u         /* the longest burst takes 1024 us */

uint32_t e32_owner_base(void) { return DPORT_READ_PERI_REG(E32_OWNER_REG) & ~E32_OWNER_MASK; }

void e32_bank_mode(uint32_t mode)
{
    DPORT_WRITE_PERI_REG(E32_OWNER_REG, e32_owner_base() | mode << E32_OWNER_SHIFT);
}

/* Rate bits and the filter that protects the rate: §7.2. */
static uint32_t select_rate(uint32_t rate)
{
    e32_set_filter(rate >= 80000000u ? 32u : rate >= 40000000u ? 64u : E32_FILTER_STREAM);
    return rate >= 80000000u ? 0u : rate >= 40000000u ? E32_DUMP_40M : E32_DUMP_16M;
}

espiq_err_t e32_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    if (n < 1 || n > E32_SNAPSHOT_MAX) return ESPIQ_ERR_RANGE;
    const uint32_t ctrl = select_rate(p->native_num / p->native_den) | n;
    reg_write(E32_DUMP_CTRL_REG, 0);
    e32_bank_mode(E32_BANKS_BOTH);
    /* Only the pulse is masked: the engine stops by itself, and the UART cannot wait as long as a burst takes. */
    const uint32_t state = espiq_irq_mask();
    reg_write(E32_DUMP_CTRL_REG, ctrl | E32_DUMP_RUN);
    reg_write(E32_DUMP_CTRL_REG, ctrl | E32_DUMP_RUN | E32_DUMP_TRIGGER);
    reg_write(E32_DUMP_CTRL_REG, ctrl | E32_DUMP_RUN);
    espiq_irq_restore(state);
    uint32_t left = LIMIT_US / 10u;
    while (!(reg_read(E32_DUMP_CTRL_REG) & E32_DUMP_DONE) && --left) esp_rom_delay_us(10);
    reg_write(E32_DUMP_CTRL_REG, 0);
    esp_rom_delay_us(10);
    e32_bank_mode(E32_BANKS_CPU);
    *words = (const uint32_t *)E32_BANKS_START;
    return left ? ESPIQ_OK : ESPIQ_ERR_HW;
}
