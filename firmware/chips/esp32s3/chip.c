/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32-S3 chip table (PLAN.md 3.1). */
#include "s3.h"

static const espiq_chip_t s3_chip = {
    .name = "esp32s3",
    .caps = s3_caps,
    .init = s3_init,
    .tune = s3_tune,
    .set_gain = s3_set_gain,
    .rx = &s3_rx_engine,
    .tx = &s3_tx_engine,
};

const espiq_chip_t *espiq_chip_get(void) { return &s3_chip; }
