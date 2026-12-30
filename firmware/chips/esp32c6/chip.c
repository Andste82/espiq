/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32-C6 chip table (PLAN.md 3.1). */
#include "c6.h"

static const espiq_chip_t c6_chip = {
    .name = "esp32c6",
    .caps = c6_caps,
    .init = c6_init,
    .tune = c6_tune,
    .set_gain = c6_set_gain,
    .rx = &c6_rx_engine,
    .tx = &c6_tx_engine,
};

const espiq_chip_t *espiq_chip_get(void) { return &c6_chip; }
