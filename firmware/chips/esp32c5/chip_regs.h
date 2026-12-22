/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 registers and memory constants used by ESPIQ. Every value names its source tag and the section of
 * docs/HARDWARE-ACCESS-C5.md. Plain integer literals, so linker scripts and the reservation macro can use them.
 */
#ifndef ESPIQ_C5_REGS_H
#define ESPIQ_C5_REGS_H

/* §2.1 HP SRAM banks [HW] */
#define C5_BANK1_START        0x40820000
#define C5_BANK1_END          0x40840000
#define C5_BANK1_UPPER        0x40830000   /* §3.3: the half a snapshot is written to */
#define C5_BANK2_START        0x40840000
#define C5_ROM_RESERVED_START 0x4085f4f8   /* §2.2: up to 0x40860000 ROM heap state; never write [HW] */

/* §3.3 most words of one snapshot [HW] */
#define C5_SNAPSHOT_MAX       16380

/* §3.2 SRAM owner register [HW]; 0 = both banks belong to the CPU */
#define C5_SRAM_OWNER_REG     0x60095004u

/* §7.1 RX gain [HW] */
#define C5_GAIN_INDEX_MAX     81           /* highest calibrated index per the register's [14:8] field */
#define C5_GAIN_AGC_INDEX     82           /* phy_force_rx_gain(0, 82) re-enables the AGC */

/* §6.2 RF PLL offset field in the PHY's private state [RE]/[HW] */
#define C5_PHY_PARAM_PLL_OFFSET_KHZ 30     /* byte offset of an int16, kHz */

#endif
