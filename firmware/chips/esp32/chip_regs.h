/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 registers and memory constants used by ESPIQ. Every value names its source tag and the section of
 * docs/HARDWARE-ACCESS-ESP32.md. Plain integer literals, so the reservation macro can use them.
 */
#ifndef ESPIQ_E32_REGS_H
#define ESPIQ_E32_REGS_H

#include <stdint.h>

/* §2.1 dump banks in SRAM1 [HW] */
#define E32_BANKS_START      0x3ffe8000
#define E32_BANKS_END        0x3fff8000
#define E32_BANK_WORDS       8192u

/* §3.1 dump engine [HW] */
#define E32_DUMP_CTRL_REG    0x60033d90u
#define E32_DUMP_RUN         (1u << 31)
#define E32_DUMP_TRIGGER     (1u << 19)
#define E32_DUMP_DONE        (1u << 18)
#define E32_DUMP_RING        (1u << 17)
#define E32_DUMP_16M         (1u << 16)
#define E32_DUMP_40M         (1u << 15)      /* neither: 80 MSa/s */
#define E32_DUMP_INDEX_REG   0x60033d94u
#define E32_SNAPSHOT_MAX     16380u

/* §3.2 owner of the banks [HW]; the other bits of the register belong to the IDF */
#define E32_OWNER_REG        0x3ff000a8u
#define E32_OWNER_SHIFT      5
#define E32_OWNER_MASK       (3u << E32_OWNER_SHIFT)
enum {
    E32_BANKS_CPU = 0,       /* both belong to the CPU */
    E32_BANKS_UPPER = 1,     /* the engine writes the upper one */
    E32_BANKS_LOWER = 2,
    E32_BANKS_BOTH = 3,      /* both, as one buffer */
};

/* §6 receiver on [HW] */
#define E32_FE_FORCE_REG     0x3ff460a0u
#define E32_FE_FORCE_RX      (3u << 8)

/* §7.1 receive gain [HW] */
#define E32_GAIN_REG         0x3ff5c02cu
#define E32_GAIN_FORCE       (1u << 23)      /* cleared: AGC */
#define E32_GAIN_INDEX_SHIFT 24
#define E32_GAIN_INDEX_MIN   28              /* the level follows from here on */
#define E32_GAIN_INDEX_MAX   72              /* highest calibrated index */
#define E32_GAIN_STEP_CDB    90

/* §6, §7.2 analog registers: block, host, register [HW] */
#define E32_ANA_HOST         1
#define E32_ANA_PLL          0x62            /* register 0, bit 7: search for the capacitor */
#define E32_ANA_PLL_SEARCH   0x80u
#define E32_ANA_FILTER       0x67            /* registers 1 and 2 (I, Q): bit 7 set, code in bits 6:0 */
#define E32_ANA_FILTER_SET   0x80u

/* §10.2 the converter's input while the transmit chain is on: I in bits 9:0, Q in 19:10 [HW]. At this address a write
 * takes 12 cycles, at 0x600050d0 18. */
#define E32_TX_SAMPLE_REG    0x3ff450d0u

/* §10.4 the output stage in ram_pbus_force_test(): block; mode 1, value 0 to 127 [HW] */
#define E32_PBUS_PA          5u

/* §10.1 0.24 dB per step, 0 is the loudest. Above 84 the vendor's calculation can overflow to full power [RE, HW]. */
#define E32_TX_BACKOFF       80u
_Static_assert(E32_TX_BACKOFF <= 84, "full power");

static inline uint32_t reg_read(uint32_t addr) { return *(volatile uint32_t *)(uintptr_t)addr; }
static inline void reg_write(uint32_t addr, uint32_t v) { *(volatile uint32_t *)(uintptr_t)addr = v; }

#endif
