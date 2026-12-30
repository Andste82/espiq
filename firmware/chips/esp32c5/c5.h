/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the C5 chip layer. */
#ifndef ESPIQ_C5_H
#define ESPIQ_C5_H

#include "espiq/hal.h"

espiq_err_t c5_init(void);
espiq_err_t c5_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
espiq_err_t c5_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
/* Sets the kHz offset of the LO and returns the whole MHz that belong to it; the next channel setting applies both.
 * corr_ppb: PROTOCOL.md 5.4, FREQ_CORR. */
uint32_t c5_set_lo(uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
/* The analog filter in its 40 MHz mode with this capacitor code (§7.2), then back. Not while the ring runs. */
void c5_filter_wide(uint8_t code);
void c5_filter_normal(void);
void c5_rx_init(void);
espiq_err_t c5_tx_init(void);
#define C5_TX_MOST_CDB 3830            /* the highest setting of the output stage over the lowest one (§10.5) */
extern const espiq_tx_engine_t c5_tx_engine;
extern const espiq_rx_engine_t c5_rx_engine;
/* A retune while the ring runs hangs the chip (§6.1): pause returns whether it ran, then resume it afterwards. */
bool c5_ring_pause(void);
void c5_ring_resume(void);
const espiq_caps_t *c5_caps(uint32_t baud);

#endif
