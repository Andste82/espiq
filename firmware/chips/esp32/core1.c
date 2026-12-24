/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Core 1 as the servant of one loop: the capture and filter of a receive stream, or the sample clock of a transmit
 * stream. While a loop runs, interrupts of core 1 are masked, so nothing may need it: no write to the flash, no
 * esp_ipc, no change of the cache. The file lies in RAM completely (linker.lf).
 */
#include "e32.h"
#include "esp_rom_sys.h"
#include "espiq/platform.h"
#include "freertos/task.h"

#define STACK_BYTES 3072u
#define PRIORITY    20u
#define TICK_CYCLES (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1000000u / configTICK_RATE_HZ)

volatile bool e32_core1_stop;
static void (*volatile loop_now)(void);
static volatile bool busy;
static StaticTask_t control;
static StackType_t stack[STACK_BYTES] __attribute__((aligned(16)));
static TaskHandle_t handle;

static void serve(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint32_t state = espiq_irq_mask();
        loop_now();
        /* FreeRTOS would make up for every missed tick in one long interrupt; only core 0 counts the time anyway. */
        __asm__ volatile("wsr.ccompare0 %0; rsync" ::"a"(espiq_cycles() + TICK_CYCLES));
        espiq_irq_restore(state);
        busy = false;
    }
}

void e32_core1_init(void)
{
    handle = xTaskCreateStaticPinnedToCore(serve, "core1", STACK_BYTES, NULL, PRIORITY, stack, &control, 1);
}

void e32_core1_run(void (*loop)(void))
{
    e32_core1_stop = false;
    loop_now = loop;
    busy = true;
    xTaskNotifyGive(handle);
}

bool e32_core1_busy(void) { return busy; }

void e32_core1_join(uint32_t limit_us)
{
    e32_core1_stop = true;
    for (uint32_t us = 0; busy; us += 10) {
        /* The loop may still write into buffers that are about to be used for something else. */
        if (us > limit_us) e32_reset();
        esp_rom_delay_us(10);
    }
}
