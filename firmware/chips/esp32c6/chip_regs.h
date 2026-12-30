/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C6 registers and memory constants used by ESPIQ. Every value names its source tag and the section of
 * docs/HARDWARE-ACCESS-ESP32C6.md. Plain integer literals, so linker scripts, assembler and the reservation macro can
 * use them.
 */
#ifndef ESPIQ_C6_REGS_H
#define ESPIQ_C6_REGS_H

/* §2.1 HP SRAM blocks [HW] */
#define C6_BLOCK1_START       0x40820000
#define C6_BLOCK2_START       0x40840000
#define C6_BLOCK3_START       0x40860000

/* §2.2 SRAM owner register [HW]; 0 = all blocks belong to the CPU */
#define C6_SRAM_OWNER_REG     0x60095004
#define C6_OWNER_MASK         0x10f00
#define C6_OWNER_BLOCK1       0x200
#define C6_OWNER_BLOCK2       0x400

/* §3.1, §3.2 dump engine [HW] */
#define C6_DUMP_CTRL_REG      0x600a9004
#define C6_DUMP_DIVIDER_S     15
#define C6_DUMP_CTRL_DONE     0x00040000
#define C6_DUMP_CTRL_TRIGGER  0x00080000
#define C6_DUMP_CTRL_RUN      0x80000000
#define C6_DUMP_MODE_REG      0x600a9008
#define C6_DUMP_SOURCE_MASK   0x00078000
#define C6_DUMP_SOURCE_IQ     0x00078000
#define C6_DUMP_LANES_REG     0x600a9014
#define C6_DUMP_LANES_MASK    0x01ffffff
#define C6_DUMP_LANES_IQ      0x000c2040
#define C6_DUMP_GATE_REG      0x600a20b4
#define C6_DUMP_GATE          0x1
#define C6_SNAPSHOT_MAX       16380

/* §3.2 modem clocks for the dump engine [HW] */
#define C6_MODEM_CLK_CONF_REG       0x600a9804
#define C6_MODEM_CLK_CONF1_REG      0x600a9814
#define C6_MODEM_CLK_FORCE_REG      0x600a980c

/* §10.1, §10.2 transmitter [HW] */
#define C6_PLAY_REG           0x600a900c
#define C6_PLAY_80M           0x00008000   /* else 40 MSa/s */
#define C6_PLAY_LOOP          0x00080000
#define C6_PLAY_RUN           0x80000000
#define C6_PLAY_MAX           16383
#define C6_TX_TONE_I_REG      0x600a0420
#define C6_TX_TONE_Q_REG      0x600a0424
#define C6_TX_TONE            0x00040000
#define C6_TX_IQ_REG          0x600a0450
#define C6_TX_IQ_MASK         0x00007fff
#define C6_TX_IQ_ON           0x00002000   /* values [5:0] and [12:6]; bit 14 would switch to others */
/* §10.2 the output stage in rom_pbus_force_test(): block, and the value for mode 1 with the setting in bits 5:0 [HW] */
#define C6_PBUS_PA            5u
#define C6_PBUS_PA_ON         0x1c0u
#define C6_TX_BACKOFF         84           /* of the vendor's tone while the chain goes on, quarter dB */
#define C6_SETUP_CHANNEL_MHZ  2412         /* §6.2: any Wi-Fi channel; the PLL is moved afterwards */

/* §8.1 IQ estimator [HW] */
#define C6_EST_MODE_REG       0x600a0470
#define C6_EST_MODE_MASK      0x0c000000
#define C6_EST_MODE           0x04000000
#define C6_EST_CTRL_REG       0x600a0474
#define C6_EST_CTRL_MASK      0x001fffff
#define C6_EST_CTRL           0x0011fffc   /* source 2, 32768 inputs, stopped */
#define C6_EST_ENABLE         0x1
#define C6_EST_START          0x2
#define C6_EST_SUM_REG        0x600a0488   /* sum of I, behind it the sum of Q */
#define C6_EST_INPUT_HZ       80000000

/* Copy unit for register backup (REGDMA) [IDF], used by the sampler */
#define C6_PCR_REGDMA_CONF_REG    0x600960f4   /* bit 0 clock, bit 1 reset */
#define C6_REGDMA_CONF_REG        0x60093000
#define C6_REGDMA_START           0x8
#define C6_REGDMA_TO_MEMORY       0x10
#define C6_REGDMA_CLK_REG         0x60093004
#define C6_REGDMA_LINK0_REG       0x6009300c

/* The sampler's clock: timer 0 of the MCPWM [IDF] */
#define C6_PCR_PWM_CONF_REG       0x6009609c   /* bit 0 clock, bit 1 reset */
#define C6_PCR_PWM_CLK_REG        0x600960a0
#define C6_PCR_PWM_CLK_160M       0x00500000   /* clock on, source PLL_F160M, divider 1 */
#define C6_PCR_PWM_CLK_MASK       0x007ff000
#define C6_PWM_CLK_CFG_REG        0x60014000
#define C6_PWM_TIMER0_CFG0_REG    0x60014004   /* [7:0] prescaler - 1, [23:8] period - 1 */
#define C6_PWM_TIMER0_CFG1_REG    0x60014008
#define C6_PWM_TIMER0_RUN_UP      0x0000000a
#define C6_PWM_TIMER0_STATUS_REG  0x60014010   /* [15:0] value */

/* §6.4 analog registers behind the PHY's I2C bus [HW] */
#define C6_PLL_BLOCK          0x62
#define C6_PLL_DIVIDER_REG    16
#define C6_PLL_DIVIDER        0x08         /* LO = PLL / 1.2 */
#define C6_FILTER_BLOCK       0x67
#define C6_FILTER_REG_I       4
#define C6_FILTER_REG_Q       5
#define C6_FILTER_MASK        0x3f
#define C6_FILTER_12MHZ       60           /* width between the -3 dB points */
#define C6_FILTER_28MHZ       18
#define C6_FILTER_40MHZ       8
#define C6_ANALOG_HOST        1

/* §7.1 RX gain [HW] */
#define C6_GAIN_INDEX_MAX     79
#define C6_GAIN_AGC_INDEX     40

#ifndef __ASSEMBLER__
#include <stdint.h>
static inline uint32_t reg_read(uint32_t addr) { return *(volatile uint32_t *)addr; }
static inline void reg_write(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }
static inline void reg_set(uint32_t addr, uint32_t mask, uint32_t v) { reg_write(addr, (reg_read(addr) & ~mask) | v); }
#endif

#endif
