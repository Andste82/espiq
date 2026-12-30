/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32-S31 chip table (PLAN.md 3.1). */
#include "s31.h"

static const espiq_chip_t s31_chip = {
    .name = "esp32s31",
    .caps = s31_caps,
    .init = s31_init,
    .tune = s31_tune,
    .set_gain = s31_set_gain,
    .rx = &s31_rx_engine,
    .tx = &s31_tx_engine,
};

const espiq_chip_t *espiq_chip_get(void) { return &s31_chip; }
