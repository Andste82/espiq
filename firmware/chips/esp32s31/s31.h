/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the S31 chip layer. */
#ifndef ESPIQ_S31_H
#define ESPIQ_S31_H

#include "espiq/hal.h"

espiq_err_t s31_init(void);
espiq_err_t s31_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
espiq_err_t s31_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
/* The analog filter, S31_FILTER_… (§6.5). Stays after a retune. */
void s31_filter(uint32_t code);
/* Clocks and state of the dump engine. Once, after the radio is up. */
void s31_dump_init(void);
extern const espiq_rx_engine_t s31_rx_engine;
const espiq_caps_t *s31_caps(uint32_t baud);

#endif
