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

#define S31_GROUP_A           0x2f040000u
#define S31_GROUP_B           0x2f060000u
#define S31_GROUP_B_WORDS     27628u       /* up to what the ROM may use */

/* §2.3 owner of the RF-SRAM [HW]; 0 = the CPU */
#define S31_GATE_REG          0x20586114u
#define S31_GATE_A            0x00ff0000u  /* the radio writes group A */
#define S31_GATE_B            0xff000000u
#define S31_GATE_BOTH         0xffff0000u

/* §3.3, §3.6 dump engine [HW] */
#define S31_DUMP_CTRL_REG     0x20109004u
#define S31_DUMP_RUN          (1u << 31)
#define S31_DUMP_TRIGGER      (1u << 19)
#define S31_DUMP_RESET        (1u << 18)
#define S31_DUMP_RING         (1u << 17)
#define S31_DUMP_OURS         0x803fffffu  /* the other bits keep the value they have after the reset of the block */
#define S31_DUMP_MODE_REG     0x20109008u
#define S31_DUMP_MODE_MASK    0x01fe0000u
#define S31_DUMP_SOURCE_IQ    (3u << 17)
#define S31_DUMP_DIVIDER_S    21
#define S31_DUMP_POINTER      0x1ffffu     /* read: words written */
/* §3.7 bank rotation [HW]: the ring has two halves, the first one in group A, the second one in group B */
#define S31_HALF              8192u
#define S31_HALF_A            S31_GROUP_A
#define S31_HALF_B            (S31_GROUP_B + 4u * S31_HALF)
#define S31_PLAY_REG          0x2010900cu
#define S31_PLAY_RUN          (1u << 31)
#define S31_PLAY_LOOP         (1u << 19)
#define S31_PLAY_MAX          16384u       /* words; the count is in the low bits */
#define S31_LANES_REG         0x20109018u
#define S31_LANES_MASK        0x00ffffffu
#define S31_LANES_IQ          (1u << 24 | 27u << 18 | 26u << 12 | 25u << 6 | 24u)

/* §3.2, §3.8 clocks and front end for the dump engine [HW] */
#define S31_FE_DUMP_MODE_REG  0x201008ccu
#define S31_FE_DUMP_MODE_MASK 0x00780000u
#define S31_AGC_DUMP_REG      0x201070b8u
#define S31_AGC_DUMP_MASK     7u
#define S31_FE_CTRL_REG       0x20100800u
#define S31_FE_CTRL_DUMP      (1u << 2)
#define S31_TCM_POWER_REG     0x2058603cu
#define S31_TCM_CLOCK_ON      1u
#define S31_CLOCK_REG         0x20109c04u
#define S31_CLOCK_80M         (1u << 21)   /* the dump engine divides 80 MHz; without it 32 MHz */
#define S31_CLOCK_KEEP        0x001fe000u  /* read as 0, but have to be 1 (§5.1) */
#define S31_CLOCK_FORCE_REG   0x20109c08u
#define S31_CLOCK_FORCE_DUMP  (1u << 31)
#define S31_CLOCK_STATE_REG   0x20109c0cu
#define S31_CLOCK_STATE_MASK  0xff00f000u
#define S31_CLOCK_STATE       0x44004000u
#define S31_MODEM_RESET_REG   0x20109c10u
#define S31_RESET_DUMP        (1u << 31)
#define S31_CLOCK1_REG        0x20109c14u
#define S31_CLOCK1_FE         0xe400u

/* §3.7 packet watchdog of the PHY: resets the baseband every 139 ms if no packets come [HW] */
#define S31_PACKET_WDT0_REG   0x20107c3cu
#define S31_PACKET_WDT1_REG   0x20107c40u
#define S31_PACKET_WDT_MASK   (3u << 30)

/* §6.5 without this bit of the Wi-Fi MAC the gain index does not reach the analog part [HW] */
#define S31_MAC_GAIN_REG      0x20104ddcu
#define S31_MAC_GAIN_EN       (1u << 4)

/* §6.2, §6.4 analog registers of the RF PLL [HW] */
#define S31_ANALOG_HOST       1u
#define S31_PLL_BLOCK         0x62u
#define S31_PLL_CAP_REG       1u           /* bits 7:0 of the capacitor */
#define S31_PLL_CAP_HIGH_REG  2u
#define S31_PLL_CAP_HIGH      (1u << 6)    /* bit 8 */
#define S31_PLL_CAP_MAX       511
#define S31_PLL_MANUAL_REG    11u
#define S31_PLL_MANUAL        (1u << 6)
#define S31_PLL_STATUS_REG    12u          /* comparator in bits 3:2 */
#define S31_PLL_LOCKED        0u
#define S31_PLL_MORE          1u           /* needs more capacitance */
#define S31_PLL_LESS          2u

/* §6.5 analog filters, for I and Q alike [HW]: 0 = widest, 63 = narrowest */
#define S31_FILTER_BLOCK      0x67u
#define S31_FILTER_RX_REG_I   4u
#define S31_FILTER_TX_REG_I   12u
#define S31_FILTER_MASK       63u
#define S31_FILTER_54MHZ      0u
#define S31_FILTER_30MHZ      16u
#define S31_FILTER_13MHZ      60u

/* §5.1 transmitter [HW] */
#define S31_TX_STATE_REG      0x20100890u
#define S31_TX_STATE_MASK     0xf00u
#define S31_TX_MUTE           0x800u
#define S31_TX_PLAY           0xe00u
#define S31_TX_TONE_I_REG     0x2010041cu
#define S31_TX_TONE_Q_REG     0x20100420u
#define S31_TX_TONE           (1u << 18)
#define S31_TX_FRONT_REG      0x201070dcu
#define S31_TX_FRONT_RX       (1u << 16)
#define S31_PBUS_PA           5u, 1u       /* block and mode of the output stage, value: */
#define S31_PBUS_PA_ON        0x1c0u       /* and the setting in bits 5:0 */
#define S31_PHY_TX_DCO        168u         /* bytes into phy_param, 8 per step of the baseband gain */
/* §5.7 correction of the mirror image [HW] */
#define S31_TX_IQ_REG         0x20100c0cu
#define S31_TX_IQ_MASK        0x7fffu
#define S31_TX_IQ_ON          (1u << 13)
#define S31_PHY_TX_IQ         208u         /* bytes into phy_param: gain, then phase */

/* §6.5 gain [HW] */
#define S31_GAIN_REG          0x2010702cu
#define S31_GAIN_MASK         0xff800000u
#define S31_GAIN_INDEX_S      24
#define S31_GAIN_FORCE        (1u << 23)
#define S31_GAIN_INDEX_MAX    71

/* §3.7, §7 cache of the PSRAM: IDF names, soc/cache_reg.h. Lines of 64 bytes [HW] */
#define S31_CACHE_LINE        64u
#define S31_CACHE_MAP_DATA    16u          /* CACHE_SYNC_MAP_REG: the data cache */

static inline uint32_t reg_read(uint32_t addr) { return *(volatile uint32_t *)addr; }
static inline void reg_write(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }
static inline void reg_set(uint32_t addr, uint32_t mask, uint32_t v) { reg_write(addr, (reg_read(addr) & ~mask) | v); }

#endif
