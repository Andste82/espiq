/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq_platform: the few device services generic code needs (PLAN.md 3): cycle counter, interrupt masking for hot
 * loops, hot-code placement, device identity, reboot, the watchdog for transmitting.
 *
 * Host builds (tests) see only the placement macros, espiq_cycles() and an empty interrupt mask; the rest is
 * device-only.
 */
#ifndef ESPIQ_PLATFORM_H
#define ESPIQ_PLATFORM_H

#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_cpu.h"
#include "freertos/FreeRTOS.h"
#include "espiq/hal.h"

/* Code that runs in a hot loop goes to IRAM: flash cache misses there cost far more than the loop's budget. Never
 * inlined, or it would silently follow its caller into flash. Small helpers of such code are always_inline instead. */
#define ESPIQ_HOT IRAM_ATTR __attribute__((noinline))
/* Rarely used buffers go to PSRAM: internal RAM is needed for hot code and task stacks. */
#define ESPIQ_COLD EXT_RAM_BSS_ATTR

static inline uint32_t espiq_cycles(void) { return esp_cpu_get_cycle_count(); }
#define ESPIQ_CYCLES_PER_MS (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1000u)

/* Masks interrupts on this core; returns the state for espiq_irq_restore(). For masked hot loops (PLAN.md 6.2). */
static inline uint32_t espiq_irq_mask(void) { return portSET_INTERRUPT_MASK_FROM_ISR(); }
static inline void espiq_irq_restore(uint32_t state) { portCLEAR_INTERRUPT_MASK_FROM_ISR(state); }

/* Fills the chip-independent part of the device information: chip id and revision, firmware and build strings,
 * serial (base MAC), reference clock, boot id (random, never 0), reset reason. Called once at boot. */
void espiq_platform_info(espiq_device_info_t *info);

/* The RTC watchdog for everything that radiates: resets the chip, and with it the transmitter, if it is not fed for ms.
 * It needs no interrupts. domain: what a reset has to include so that the transmitter is off afterwards. */
typedef enum { ESPIQ_RESET_SYSTEM, ESPIQ_RESET_RTC } espiq_reset_t;
void espiq_watchdog_start(uint32_t ms, espiq_reset_t domain);
void espiq_watchdog_feed(void);
void espiq_watchdog_stop(void);

/* Resets the chip (mode 0). Does not return. */
void espiq_platform_reboot(uint8_t mode);

#else

#define ESPIQ_HOT
#define ESPIQ_COLD
#define ESPIQ_CYCLES_PER_MS 240000u
static inline uint32_t espiq_cycles(void) { return 0; }
static inline uint32_t espiq_irq_mask(void) { return 0; }
static inline void espiq_irq_restore(uint32_t state) { (void)state; }

#endif

#endif
