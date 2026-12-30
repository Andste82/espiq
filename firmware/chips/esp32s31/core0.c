/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The work for core 0: one job at a time, the bank rotation in either direction (PLAN.md 10.1).
 */
#include "s31.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static TaskHandle_t task;
static void (*volatile work)(void);

static void core0_main(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        work();
        __atomic_store_n(&work, NULL, __ATOMIC_RELEASE);
    }
}

bool s31_core0_run(void (*job)(void))
{
    /* The highest priority: otherwise the tick gives the core to another task (§3.7). */
    if (!task && xTaskCreatePinnedToCore(core0_main, "rotation", 3072, NULL, configMAX_PRIORITIES - 1, &task,
                                         0) != pdPASS)
        return false;
    if (s31_core0_busy()) return false;
    __atomic_store_n(&work, job, __ATOMIC_RELEASE);
    xTaskNotifyGive(task);
    return true;
}

bool s31_core0_busy(void) { return __atomic_load_n(&work, __ATOMIC_ACQUIRE) != NULL; }
