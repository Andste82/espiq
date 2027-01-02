/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Core 1 works for one job at a time: the loop of a receive or of a transmit stream. The file lies in RAM (linker.lf).
 */
#include "s3.h"

#include "esp_rom_sys.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static TaskHandle_t task;
static void (*volatile work)(void);
volatile bool s3_core1_stop;

static void core1_main(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        work();
        __atomic_store_n(&work, NULL, __ATOMIC_RELEASE);
    }
}

/* The highest priority: otherwise the tick could give the core to another task in the middle of a stream. */
bool s3_core1_init(void)
{
    return xTaskCreatePinnedToCore(core1_main, "stream", 3072, NULL, configMAX_PRIORITIES - 1, &task, 1) == pdPASS;
}

void s3_core1_run(void (*job)(void))
{
    s3_core1_stop = false;
    __atomic_store_n(&work, job, __ATOMIC_RELEASE);
    xTaskNotifyGive(task);
}

bool s3_core1_busy(void) { return __atomic_load_n(&work, __ATOMIC_ACQUIRE) != NULL; }

void s3_core1_join(uint32_t limit_us)
{
    s3_core1_stop = true;
    for (uint32_t us = 0; s3_core1_busy(); us += 10u) {
        if (us > limit_us) esp_restart();      /* at once: the tick may stand still, so nothing may wait for it */
        esp_rom_delay_us(10);
    }
}
