/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 registers and memory constants used by ESPIQ. Every value names its source tag and the section of
 * docs/HARDWARE-ACCESS-ESP32S31.md. Plain integer literals, so the reservation macro can use them.
 */
#ifndef ESPIQ_S31_REGS_H
#define ESPIQ_S31_REGS_H

#include <stdint.h>

/* §2.2 RF-SRAM [HW] */
#define S31_RF_SRAM_START     0x2f040000
#define S31_RF_SRAM_END       0x2f07f170   /* data of the ROM from here on; never write */

/* §2.3 owner of the RF-SRAM [HW]; 0 = the CPU */
#define S31_GATE_REG          0x20586114u

/* §6.5 without this bit of the Wi-Fi MAC the gain index does not reach the analog part [HW] */
#define S31_MAC_GAIN_REG      0x20104ddcu
#define S31_MAC_GAIN_EN       (1u << 4)

/* §6.2 analog registers: comparator of the RF PLL, 0 = locked [HW] */
#define S31_ANALOG_HOST       1u
#define S31_PLL_BLOCK         0x62u
#define S31_PLL_STATUS_REG    12u
#define S31_PLL_STATUS_MASK   0x0cu

/* §3.7, §7 cache of the PSRAM: IDF names, soc/cache_reg.h. Lines of 64 bytes [HW] */
#define S31_CACHE_LINE        64u
#define S31_CACHE_MAP_DATA    16u          /* CACHE_SYNC_MAP_REG: the data cache */

static inline uint32_t reg_read(uint32_t addr) { return *(volatile uint32_t *)addr; }
static inline void reg_write(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

#endif
