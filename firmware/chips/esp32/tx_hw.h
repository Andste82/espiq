/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * What the loops of core 1 touch of the hardware to transmit: the converter's register and the cycle counter. The host
 * tests put a recorder in its place.
 */
#ifndef ESPIQ_E32_TX_HW_H
#define ESPIQ_E32_TX_HW_H

#include <stdint.h>

#include "chip_regs.h"

#ifdef ESP_PLATFORM
#include "esp_cpu.h"

static inline __attribute__((always_inline)) uint32_t e32_hw_cycles(void) { return esp_cpu_get_cycle_count(); }
static inline __attribute__((always_inline)) void e32_hw_convert(uint32_t word) { reg_write(E32_TX_SAMPLE_REG, word); }
#else
uint32_t e32_hw_cycles(void);
void e32_hw_convert(uint32_t word);
#endif

#endif
