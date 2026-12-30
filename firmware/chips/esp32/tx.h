/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter of the ESP32 between its parts: tx.c switches the transmit chain, tx_filter.c filters in the control
 * task on core 0, tx_loop.c is the sample clock on core 1. The cores share one ring of points, a few counters and, only
 * while core 1 is free, everything else.
 *
 *   blocks of the transport -> FIR, two values per sample -> FIR, 8 or 16 points per sample -> level -> ring
 *   -> straight lines, at least 7 steps per point -> converter, 8 MSa/s
 */
#ifndef ESPIQ_E32_TX_H
#define ESPIQ_E32_TX_H

#include <stdatomic.h>

#include "espiq/hal.h"

#define E32_TX_UP_MAX   16u
#define E32_TX_CYCLES   30u            /* per step: the fastest that core 1 keeps at every step */
#define E32_TX_STEPS_MIN 5u            /* per point, at least */
#define E32_TX_RING     4096u          /* points, 3.6 ms or more; a power of two. In the lower dump bank */
#define E32_TX_LOOP_MAX 8192u          /* raw words; one bank each for the loop that plays and for the next one */

typedef struct {
    uint32_t rate_num, rate_den;
    const int16_t *first, *second;     /* first halves of their coefficients, in flash */
    uint8_t taps;                      /* of the first one, for each of its two values: a multiple of 4 */
    uint8_t up, steps;                 /* points per sample; steps per point: rate = 240 MHz / (up steps CYCLES) */
} e32_tx_filter_t;

/* ---------- core 0 to core 1 ---------- */

/* A point: I + Q * 2^16, each raw * 64. Both counters run freely. */
extern uint32_t *e32_tx_ring;
extern _Atomic uint32_t e32_tx_filled, e32_tx_played;
extern volatile uint32_t e32_tx_beat;  /* a loop's passes; a stream shows its life with the counters */
extern uint32_t e32_tx_cycles;         /* per step, or per word of a loop */
extern uint32_t e32_tx_steps;          /* per point */
extern volatile uint32_t *e32_tx_out;  /* where a stream's words go: the converter, or a word of the self test */

/* dry: points that were not there in time; late: points of which a write came more than half a step late. Core 1
 * counts; least, points left in the ring before it was filled again, comes from core 0. */
extern volatile uint32_t e32_tx_dry, e32_tx_late;
extern uint32_t e32_tx_least;

/* A buffer of raw words that is played repeats times, 0: until stopped. The pointer can be changed at any time: the
 * place in the buffer stays. */
extern const uint32_t *volatile e32_tx_words;
extern uint32_t e32_tx_words_n, e32_tx_repeats;
extern volatile bool e32_tx_over;

void e32_tx_loop(void);                /* both for e32_core1_run() */
void e32_tx_burst(void);

/* ---------- tx_filter.c ---------- */

/* Empties the ring and the filter's memory. NOT_SUPPORTED: no filter for this rate. Copies source. */
espiq_err_t e32_tx_filter_start(const espiq_profile_t *p, const espiq_tx_source_t *source, int32_t raw_limit);
/* Filters blocks of 64 samples until the ring has no room for another one, at most so many points. Returns their
 * number. Less than a block's points: nothing. */
uint32_t e32_tx_fill(uint32_t points);
/* Samples from the source to the converter, at most: the ring and the filter. */
uint32_t e32_tx_latency(void);

#endif
