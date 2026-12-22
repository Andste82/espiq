/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The ESP32-C5 chip table (PLAN.md 3.1). The RX engine joins in phase 1, the TX engine in phase 3. */
#include "c5.h"

static espiq_err_t c5_acquire_radio(uint8_t sid)
{
    (void)sid;
    return ESPIQ_OK;   /* RX only so far; the half-duplex switch comes with TX */
}

static const espiq_chip_t c5_chip = {
    .name = "esp32c5",
    .caps = c5_caps,
    .init = c5_init,
    .tune = c5_tune,
    .set_gain = c5_set_gain,
    .acquire_radio = c5_acquire_radio,
};

const espiq_chip_t *espiq_chip_get(void) { return &c5_chip; }
