/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the C5 chip layer. */
#ifndef ESPIQ_C5_H
#define ESPIQ_C5_H

#include "espiq/hal.h"

espiq_err_t c5_init(void);
espiq_err_t c5_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
espiq_err_t c5_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
/* Sets the kHz offset of the LO and returns the whole MHz that belong to it; the next channel setting applies both.
 * corr_ppb: PROTOCOL.md 5.5, FREQ_CORR. */
uint32_t c5_set_lo(uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
void c5_rx_init(void);
espiq_err_t c5_tx_init(void);
extern const espiq_tx_engine_t c5_tx_engine;
extern const espiq_rx_engine_t c5_rx_engine;
/* A retune while the ring runs hangs the chip (§6.1): pause returns whether it ran, then resume it afterwards. */
bool c5_ring_pause(void);
void c5_ring_resume(void);
const espiq_caps_t *c5_caps(uint8_t transport, uint32_t baud);

#endif
