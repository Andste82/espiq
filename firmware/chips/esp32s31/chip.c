/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32-S31 chip table (PLAN.md 3.1). */
#include "s31.h"

static const espiq_chip_t s31_chip = {
    .name = "esp32s31",
    .caps = s31_caps,
    .init = s31_init,
};

const espiq_chip_t *espiq_chip_get(void) { return &s31_chip; }
