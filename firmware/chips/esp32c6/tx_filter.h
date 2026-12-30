/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * From samples to the words of the playback engine at 40 MSa/s (C6 §10.4): 4 CPU cycles per word.
 */
#ifndef ESPIQ_C6_TX_FILTER_H
#define ESPIQ_C6_TX_FILTER_H

#include <stdint.h>

#define C6_TX_SIDE 6u
#define C6_TX_BLOCK 32u               /* most samples per c6_tx_fast() */

typedef struct {
    int32_t x[2 * C6_TX_SIDE - 1];    /* the last samples, I + Q * 2^16 */
    int32_t last;                     /* the point the next ramp starts from, raw x 64 */
} c6_tx_filter_t;

/* n samples in ci8 (NULL: silence) to n * 4 * hold2 words: a halfband doubles the rate, then ramps of 4 steps. hold2:
 * words in two steps, 24, 25 or 32. gain: espiq_tx_gain(). relay (may be NULL) is called every second sample. */
void c6_tx_fast(c6_tx_filter_t *f, const int8_t *in, uint32_t n, int32_t gain, uint32_t hold2, void (*relay)(void),
                uint32_t *words);
/* Ramps of 4 steps from each of n points of espiq_tx_interp() to the next one: n * 4 * hold words. hold: 16 or 32. */
void c6_tx_ramps(const int32_t *points, uint32_t n, uint32_t hold, uint32_t *words);

#endif
