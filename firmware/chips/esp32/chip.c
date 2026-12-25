/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32 chip table (PLAN.md 3.1). */
#include "e32.h"

static const espiq_chip_t e32_chip = {
    .name = "esp32",
    .caps = e32_caps,
    .init = e32_init,
    .alive = e32_alive,
    .tune = e32_tune,
    .set_gain = e32_set_gain,
    .rx = &e32_rx_engine,
    .tx = &e32_tx_engine,
};

const espiq_chip_t *espiq_chip_get(void) { return &e32_chip; }
