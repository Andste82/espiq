/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq_platform: the few device services generic code needs (PLAN.md 3): cycle counter, interrupt masking for hot
 * loops, hot-code placement, device identity, reboot. The RTC watchdog for transmitting paths joins in phase 3.
 *
 * Host builds (tests) see only ESPIQ_HOT and espiq_cycles(); the rest is device-only.
 */
#ifndef ESPIQ_PLATFORM_H
#define ESPIQ_PLATFORM_H

#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_cpu.h"
#include "freertos/FreeRTOS.h"
#include "espiq/hal.h"

/* Code that runs in a hot loop goes to IRAM: flash cache misses there cost far more than the loop's budget. */
#define ESPIQ_HOT IRAM_ATTR

static inline uint32_t espiq_cycles(void) { return esp_cpu_get_cycle_count(); }

/* Masks interrupts on this core; returns the state for espiq_irq_restore(). For masked hot loops (PLAN.md 6.2). */
static inline uint32_t espiq_irq_mask(void) { return portSET_INTERRUPT_MASK_FROM_ISR(); }
static inline void espiq_irq_restore(uint32_t state) { portCLEAR_INTERRUPT_MASK_FROM_ISR(state); }

/* Fills the chip-independent part of the device information: chip id and revision, firmware and build strings,
 * serial (base MAC), reference clock, boot id (random, never 0), reset reason. Called once at boot. */
void espiq_platform_info(espiq_device_info_t *info);

/* Resets the chip (mode 0). Does not return. */
void espiq_platform_reboot(uint8_t mode);

#else

#define ESPIQ_HOT
static inline uint32_t espiq_cycles(void) { return 0; }

#endif

#endif
