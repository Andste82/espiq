/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32 chip table (PLAN.md 3.1). */
#include "e32.h"

static espiq_err_t e32_acquire_radio(uint8_t sid)
{
    (void)sid;
    return ESPIQ_OK;   /* the end of a TX stream hands the radio back to the receiver */
}

static const espiq_chip_t e32_chip = {
    .name = "esp32",
    .caps = e32_caps,
    .init = e32_init,
    .alive = e32_alive,
    .tune = e32_tune,
    .set_gain = e32_set_gain,
    .set_corrections = e32_set_corrections,
    .acquire_radio = e32_acquire_radio,
    .rx = &e32_rx_engine,
    .tx = &e32_tx_engine,
};

const espiq_chip_t *espiq_chip_get(void) { return &e32_chip; }
