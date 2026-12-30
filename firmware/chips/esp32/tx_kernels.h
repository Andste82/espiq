/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The hot loops of the transmitter: its two FIRs, the second one with level and limit, and the lines of core 1. The
 * models are what they compute, bit by bit; they replace the assembly on the host and check it on the chip
 * (selftest.c).
 */
#ifndef ESPIQ_E32_TX_KERNELS_H
#define ESPIQ_E32_TX_KERNELS_H

#include <stdint.h>

#define E32_TX_TAPS_1   64u            /* most of the first filter, for each of its two values per sample */
/* A row of its coefficients: 1..taps; the first and the last one are loaded, but not used */
#define E32_TX_ROW_1(taps) ((taps) + 2u)
#define E32_TX_TAPS     8u             /* per point */
#define E32_TX_ROW      (E32_TX_TAPS + 2u)     /* coefficients of a point: 1..8; 0 and 9 are loaded, but not used */

/* Straight lines, what core 1 computes: raw * 2^22 plus one half for the rounding. Every line starts where the last one
 * ended, so no error adds up. */
#define E32_TX_HALF 0x200000
typedef struct { int32_t i, q, di, dq; } e32_tx_line_t;         /* begins with {E32_TX_HALF, E32_TX_HALF, 0, 0} */

static inline int32_t e32_tx_part(uint32_t steps) { return (int32_t)(0xffffffffu / steps); }

static inline uint32_t e32_tx_step_model(e32_tx_line_t *l)
{
    const uint32_t word = (uint32_t)l->i >> 22 | (uint32_t)l->q >> 22 << 10;
    l->i += l->di;
    l->q += l->dq;
    return word;
}

static inline void e32_tx_line_model(e32_tx_line_t *l, uint32_t point, int32_t part)
{
    l->di = (int32_t)((int64_t)((int32_t)(point << 16) + E32_TX_HALF - l->i) * part >> 32);
    l->dq = (int32_t)((int64_t)((int32_t)(point & 0xffff0000u) + E32_TX_HALF - l->q) * part >> 32);
}

/* Two values from one window of samples, 1/2^14 of the sum: xi and xq, the oldest first, h: two rows of coefficients,
 * all aligned to 4 bytes. Beyond 16 bits they are cut off. Every value goes to oi[0] and oi[second], the next one
 * behind it; oq likewise. The magnitudes of a row add up to less than 2^16. */
void e32_tx_pair(const int16_t *xi, const int16_t *xq, const int16_t *h, int16_t *oi, int16_t *oq, uint32_t second,
                 uint32_t taps);

static inline void e32_tx_pair_model(const int16_t *xi, const int16_t *xq, const int16_t *h, int16_t *oi, int16_t *oq,
                                     uint32_t second, uint32_t taps)
{
    for (uint32_t v = 0; v < 2; v++, h += E32_TX_ROW_1(taps)) {
        int32_t i = 0, q = 0;
        for (uint32_t k = 0; k < taps; k++) {
            i += xi[k] * h[k + 1u];
            q += xq[k] * h[k + 1u];
        }
        i >>= 14;
        q >>= 14;
        oi[v] = oi[v + second] = (int16_t)(i > 32767 ? 32767 : i < -32768 ? -32768 : i);
        oq[v] = oq[v + second] = (int16_t)(q > 32767 ? 32767 : q < -32768 ? -32768 : q);
    }
}

/* n >= 1 points from one window of samples: xi and xq, the oldest first, aligned to 4 bytes; h: n rows of coefficients,
 * aligned too. gain: 2^-28 of its product with the sum. top: limit of both rails. Points: I + Q * 2^16.
 * The magnitudes of a row add up to less than 2^16, so that every sum fits into 32 bits. */
void e32_tx_points(const int16_t *xi, const int16_t *xq, const int16_t *h, uint32_t n, int32_t gain, int32_t top,
                   uint32_t *out);

static inline void e32_tx_points_model(const int16_t *xi, const int16_t *xq, const int16_t *h, uint32_t n,
                                       int32_t gain, int32_t top, uint32_t *out)
{
    for (; n; n--, h += E32_TX_ROW) {
        int32_t v[2] = {0, 0};
        for (uint32_t k = 0; k < E32_TX_TAPS; k++) {
            v[0] += xi[k] * h[k + 1u];
            v[1] += xq[k] * h[k + 1u];
        }
        for (uint32_t r = 0; r < 2; r++) {
            v[r] = (int32_t)(((int64_t)v[r] * (gain * 16)) >> 32);
            v[r] = v[r] > top ? top : v[r] < -top ? -top : v[r];
        }
        *out++ = ((uint32_t)v[0] & 0xffffu) | (uint32_t)v[1] << 16;
    }
}

#endif
