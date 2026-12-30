/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the C6 chip layer. */
#ifndef ESPIQ_C6_H
#define ESPIQ_C6_H

#include "espiq/hal.h"

espiq_err_t c6_init(void);
espiq_err_t c6_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
espiq_err_t c6_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
/* The analog filter, C6_FILTER_… (§7.2). Stays after a retune. */
void c6_filter(uint32_t code);
extern const espiq_rx_engine_t c6_rx_engine;
#define C6_TX_MOST_CDB 3470            /* the highest setting of the output stage over the lowest one (§10.2) */
extern const espiq_tx_engine_t c6_tx_engine;
espiq_err_t c6_tx_init(void);

typedef struct { uint32_t pll_khz; bool divided; } c6_lo_t;    /* pll_khz: before the 5/6 divider (§6.3) */
void c6_lo(uint64_t hz, int32_t corr_ppb, c6_lo_t *lo, uint64_t *actual_hz);
void c6_pll_divider(bool on);
void c6_set_pll(const c6_lo_t *lo);  /* moves the LO, whatever is switched on */
void c6_modem_clocks(void);          /* §3.2 step 1: before every use of the dump engine */
const espiq_caps_t *c6_caps(uint32_t baud);

#endif
