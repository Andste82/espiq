/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 capabilities (PROTOCOL.md 5.2, 5.3): no streams yet (PLAN.md 10.1). */
#include "s31.h"

static const espiq_caps_t caps_usb = {0};

const espiq_caps_t *s31_caps(uint32_t baud) { return baud ? NULL : &caps_usb; }
