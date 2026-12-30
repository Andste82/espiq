/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * From the sampler's sums to samples: a second-order CIC with any period, one to four halfbands. Samples have the scale
 * raw x 32.
 */
#ifndef ESPIQ_C6_FILTER_H
#define ESPIQ_C6_FILTER_H

#include "sampler.h"

#define C6_CHUNK_GROUPS  6u           /* filtered at once. Fewer cost more CPU, more let USB wait */
#define C6_GROUP_MAX     2048u        /* cycles; longer groups do not happen while the sampler works */
#define C6_CHUNK_OUT     (C6_CHUNK_GROUPS * C6_GROUP_MAX / 200u + 1u)     /* most values of a stage in one chunk */
#define C6_WIDE_TAPS     7u
#define C6_WIDE_STAGES   3u
#define C6_SHARP_TAPS    23u

typedef struct {                      /* all modulo 2^32 */
    uint32_t area;                    /* integral of the sums up to the current group */
    uint32_t last, diff;              /* the same at the last output, and its growth since the one before */
} c6_rail_t;

typedef struct {
    uint32_t period, shift;           /* of the CIC's output: time between two, and its scale */
    uint32_t halfbands;               /* 1 to C6_WIDE_STAGES + 1 */
    uint32_t next;                    /* time from the current group's first reading to the next output */
    c6_rail_t i, q;
    void (*idle)(void);               /* called after every second group, may be NULL */
    int32_t *end;                     /* where the next output goes */
    /* 0 or 1: first new input at which the halfband gives an output */
    uint32_t wide_start[C6_WIDE_STAGES], sharp_start;
    /* history, then new samples, I and Q in turn */
    int32_t wide[C6_WIDE_STAGES][2 * (C6_WIDE_TAPS - 1 + C6_CHUNK_OUT)];
    int32_t sharp[2 * (C6_SHARP_TAPS - 1 + C6_CHUNK_OUT)];
    int32_t out[2 * C6_CHUNK_OUT];
} c6_filter_t;

/* period: of the CIC's output in CPU cycles: 240, 320, 480, 640, and with one halfband 200, 240, 320, 384, 480. first:
 * cycles from the first reading of the segment's first group to the first output of the CIC. */
void c6_filter_reset(c6_filter_t *f, uint32_t period, uint32_t halfbands, uint32_t first);
/* Filters groups first to first + C6_CHUNK_GROUPS - 1; the one behind them has to be complete too. Returns the number
 * of samples in f->out. *cycles: how long the groups lasted; 0: the sampler did not work. */
uint32_t c6_filter_run(c6_filter_t *f, uint32_t first, uint32_t *cycles);
void c6_filter_convert(const int32_t *in, uint32_t n, uint8_t format, void *dst);

#endif
