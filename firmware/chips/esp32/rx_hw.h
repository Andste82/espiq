/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * What the receive loop of core 1 touches of the hardware: the dump engine, the owner of the banks and the cycle
 * counter. The host tests put a simulated engine in its place.
 */
#ifndef ESPIQ_E32_RX_HW_H
#define ESPIQ_E32_RX_HW_H

#include <stdint.h>

#include "chip_regs.h"

#ifdef ESP_PLATFORM
#include "esp_cpu.h"
#include "esp_rom_sys.h"

static inline uint32_t *e32_hw_bank(uint32_t upper) { return (uint32_t *)E32_BANKS_START + upper * E32_BANK_WORDS; }
static inline uint32_t e32_hw_cycles(void) { return esp_cpu_get_cycle_count(); }
/* Words written so far, modulo the ring. */
static inline uint32_t e32_hw_index(void) { return reg_read(E32_DUMP_INDEX_REG) & (E32_BANK_WORDS - 1u); }
/* Only writes: a DPORT read next to a read of the other core can return a wrong value (erratum CPU-3.10). */
static inline void e32_hw_owner(uint32_t base, uint32_t mode)
{
    __asm__ volatile("memw" ::: "memory");       /* what was written to the bank is there before it is handed over */
    reg_write(E32_OWNER_REG, base | mode << E32_OWNER_SHIFT);
    __asm__ volatile("memw" ::: "memory");
}
/* 16 MSa/s into a ring of one bank's length; the index begins at 0. */
static inline void e32_hw_start(void)
{
    const uint32_t ctrl = E32_DUMP_16M | E32_DUMP_RING | E32_BANK_WORDS;
    reg_write(E32_DUMP_CTRL_REG, ctrl | E32_DUMP_DONE);
    reg_write(E32_DUMP_CTRL_REG, ctrl);
    reg_write(E32_DUMP_CTRL_REG, ctrl | E32_DUMP_RUN);
    esp_rom_delay_us(20);                        /* before, the index still shows the last capture */
}
static inline void e32_hw_stop(void)
{
    reg_write(E32_DUMP_CTRL_REG, 0);
    esp_rom_delay_us(5);
}
#else
uint32_t *e32_hw_bank(uint32_t upper);
uint32_t e32_hw_cycles(void);
uint32_t e32_hw_index(void);
void e32_hw_owner(uint32_t base, uint32_t mode);
void e32_hw_start(void);
void e32_hw_stop(void);
#endif

#endif
