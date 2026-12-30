/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the C6 chip layer. */
#ifndef ESPIQ_C6_H
#define ESPIQ_C6_H

#include "espiq/hal.h"

espiq_err_t c6_init(void);
espiq_err_t c6_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
espiq_err_t c6_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
/* The narrow analog filter for the slower converter rates (§7.2). Stays after a retune. */
void c6_filter(bool narrow);
extern const espiq_rx_engine_t c6_rx_engine;
const espiq_caps_t *c6_caps(uint32_t baud);

#endif
