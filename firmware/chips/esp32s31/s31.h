/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the S31 chip layer. */
#ifndef ESPIQ_S31_H
#define ESPIQ_S31_H

#include "espiq/hal.h"

espiq_err_t s31_init(void);
const espiq_caps_t *s31_caps(uint32_t baud);

#endif
