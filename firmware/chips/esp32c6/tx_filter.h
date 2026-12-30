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

typedef struct {
    int16_t x[2 * (2 * C6_TX_SIDE - 1)];     /* the last samples, I and Q in turn */
    int32_t y[3];                     /* the last values at twice the rate, raw x 2, I + Q * 2^16 */
    int32_t last;                     /* as above */
} c6_tx_wide_t;

/* n samples in ci8 (NULL: silence) to n * 4 * hold2 words: a halfband doubles the rate, then ramps of 4 steps. hold2:
 * words in two steps, 24, 25, 30 or 40. gain: espiq_tx_gain(). relay (may be NULL) is called every second sample. */
void c6_tx_fast(c6_tx_filter_t *f, const int8_t *in, uint32_t n, int32_t gain, uint32_t hold2, void (*relay)(void),
                uint32_t *words);
/* n samples in ci16 or ci8 (NULL: silence) to n * 16 * hold words: two halfbands, then ramps of 4 steps. hold: 12,
 * 15 or 20 are fast. limit: largest raw value between the halfbands. relay is called with every sample. */
void c6_tx_wide(c6_tx_wide_t *f, const void *in, uint8_t format, uint32_t n, int32_t gain, int32_t limit, uint32_t hold,
                void (*relay)(void), uint32_t *words);

#endif
