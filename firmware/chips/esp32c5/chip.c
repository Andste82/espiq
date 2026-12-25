/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32-C5 chip table (PLAN.md 3.1). */
#include "c5.h"

static const espiq_chip_t c5_chip = {
    .name = "esp32c5",
    .caps = c5_caps,
    .init = c5_init,
    .tune = c5_tune,
    .set_gain = c5_set_gain,
    .rx = &c5_rx_engine,
    .tx = &c5_tx_engine,
};

const espiq_chip_t *espiq_chip_get(void) { return &c5_chip; }
