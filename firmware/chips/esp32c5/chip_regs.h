/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 registers and memory constants used by ESPIQ. Every value names its source tag and the section of
 * docs/HARDWARE-ACCESS-ESP32C5.md. Plain integer literals, so linker scripts and the reservation macro can use them.
 */
#ifndef ESPIQ_C5_REGS_H
#define ESPIQ_C5_REGS_H

#include <stdint.h>

/* §2.1 HP SRAM banks [HW] */
#define C5_BANK1_START        0x40820000
#define C5_BANK1_END          0x40840000
#define C5_BANK_LOWER_HALF    0x10000      /* bytes below the upper half; usable while the CPU owns the bank (§2.2) */
#define C5_BANK1_UPPER        0x40830000   /* §3.3: the half a snapshot is written to */
#define C5_BANK2_START        0x40840000
#define C5_ROM_RESERVED_START 0x4085f4f8   /* §2.2: up to 0x40860000 ROM heap state; never write [HW] */

/* §3.3 most words of one snapshot [HW] */
#define C5_SNAPSHOT_MAX       16380

/* §3.2 SRAM owner register [HW]; 0 = both banks belong to the CPU */
#define C5_SRAM_OWNER_REG     0x60095004u

#define C5_OWNER_BANK1        0x10200u     /* upper half of bank 1 to the engine */
#define C5_OWNER_BANK2        0x10400u
#define C5_OWNER_BOTH         0x10600u     /* the same words into both */
#define C5_BANK2_UPPER        0x40850000

/* §3.1, §3.4 dump engine as a ring [HW] */
#define C5_DUMP_CTRL_REG      0x600a9004u
#define C5_DUMP_CTRL_RING     (1u << 17)
#define C5_DUMP_CTRL_RUN      (1u << 31)
#define C5_DUMP_MODE_REG      0x600a9008u
#define C5_DUMP_INDEX_MASK    0x1ffffu
#define C5_RING_WORDS         15000u
#define C5_DUMP_BURST         8u           /* the engine writes 8 words at a time */

/* §2.5 clocks of the modem's blocks [IDF] modem_syscon_reg.h, effect [HW] */
#define C5_MODEM_CLK_CONF1_REG 0x600a9c14u
#define C5_MODEM_CLK_WIFIMAC   (1u << 9)

/* §7.1 RX gain [HW] */
#define C5_GAIN_INDEX_MAX     81           /* highest calibrated index per the register's [14:8] field */
#define C5_GAIN_AGC_INDEX     82           /* phy_force_rx_gain(0, 82) re-enables the AGC */

/* §10.3, §10.4 playback engine [HW]; its source and divider share the dump engine's mode register */
#define C5_PLAY_REG              0x600a900cu
#define C5_PLAY_RUN              (1u << 31)
#define C5_PLAY_LOOP             (1u << 19)
#define C5_PLAY_HALF             (1u << 17)   /* 40 instead of 80 MSa/s; no slower rate exists */
#define C5_PLAY_MAX              15678u       /* words that fit into the upper half of either bank */
#define C5_DUMP_MODE_SOURCE_MASK 0x01fe0000u
#define C5_DUMP_SOURCE_PLAY      (3u << 17)
#define C5_TX_SCALE_REG          0x600a0c04u
/* §7.2 analog filter: capacitor codes, 0 is the widest */
#define C5_ANALOG_HOST           1u
#define C5_FILTER_BLOCK          0x67u
#define C5_FILTER_REG_I          6u
#define C5_FILTER_REG_Q          7u
#define C5_FILTER_MASK           0x3fu
#define C5_FILTER_40MHZ          0u
#define C5_FILTER_24MHZ          40u
#define C5_TX_IQ_REG             0x600a0c0cu
#define C5_TX_IQ_MASK            0x00007fffu
#define C5_TX_IQ_ON              0x00002000u    /* values [5:0] and [12:6]; with bit 14 they have no effect */
#define C5_TX_SCALE_MASK         0x00ffff00u
#define C5_TX_SCALE              0x000f0f00u
/* §10.5 the output stage in phy_pbus_force_test(): block, and the value for mode 1 with the setting in bits 5:0 [HW] */
#define C5_PBUS_PA_2G            6u
#define C5_PBUS_PA_5G            10u
#define C5_PBUS_PA_ON            0x1c0u
#define C5_TX_BACKOFF            200          /* 0.25 dB; only for the moment of the test tone (§10.2) */

/* §6.2 RF PLL offset field in the PHY's private state [RE]/[HW] */
#define C5_PHY_PARAM_PLL_OFFSET_KHZ 30     /* byte offset of an int16, kHz */

static inline uint32_t reg_read(uint32_t addr) { return *(volatile uint32_t *)addr; }
static inline void reg_write(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

#endif
