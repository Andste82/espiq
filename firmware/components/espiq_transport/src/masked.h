/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Interrupts off for a whole receive stream (PLAN.md 6.2). FreeRTOS catches up on every missed tick in one interrupt,
 * ≈ 0.5 µs each: after minutes the next retune would lose > 100 ms of samples. So its counter stands still meanwhile.
 * esp_timer has its own counter. */
#ifndef ESPIQ_MASKED_H
#define ESPIQ_MASKED_H

#include "esp_private/systimer.h"
#include "espiq/platform.h"
#include "hal/systimer_ll.h"

static inline uint32_t espiq_stream_mask(void)
{
    const uint32_t state = espiq_irq_mask();
    systimer_ll_enable_counter(&SYSTIMER, SYSTIMER_COUNTER_OS_TICK, false);
    return state;
}

static inline void espiq_stream_unmask(uint32_t state)
{
    systimer_ll_enable_counter(&SYSTIMER, SYSTIMER_COUNTER_OS_TICK, true);
    espiq_irq_restore(state);
}

#endif
