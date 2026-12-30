/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "tx_filter.h"

#include "espiq/platform.h"

/* One word holds both rails, I + Q * 2^16, so one operation serves both. The halfband is that of espiq_tx_interp8():
 * the sample in the middle has 114, and the sum of all products stays below 2^15. */
#define H0 72
#define H1 (-22)
#define H2 11
#define H3 (-6)
#define H4 3
#define H5 (-2)
#define MIDDLE 114

/* 4 steps from a to b, raw x 64, stored h0 and h1 times in turn. The offsets keep the rails positive while they are
 * shifted. */
static inline __attribute__((always_inline)) uint32_t *ramp(int32_t a, int32_t b, uint32_t h0, uint32_t h1,
                                                            uint32_t *w)
{
    const uint32_t d = ((((uint32_t)b - (uint32_t)a + 0x80008000u) >> 2) & 0x3fff3fffu) - 0x20002000u;
    uint32_t v = (uint32_t)a + 0x00200020u;                        /* rounded */
#pragma GCC unroll 4
    for (uint32_t s = 0; s < 4; s++) {
        const uint32_t word = ((v >> 6) & 0x3ffu) | ((v >> 12) & 0xffc00u);
        const uint32_t hold = s & 1u ? h1 : h0;
        v += d;
#pragma GCC unroll 32
        for (uint32_t k = 0; k < hold; k++) w[k] = word;
        w += hold;
    }
    return w;
}

static inline int32_t with_gain(int32_t v, int32_t gain)
{
    return (((int16_t)v * gain + 8192) >> 14) + ((((v + 0x8000) >> 16) * gain + 8192) >> 14) * 65536;
}

static inline __attribute__((always_inline)) void fast(c6_tx_filter_t *f, const int8_t *in, uint32_t n, int32_t gain,
                                                       uint32_t h0, uint32_t h1, void (*relay)(void), uint32_t *w)
{
    int32_t x[2 * C6_TX_SIDE - 1 + C6_TX_BLOCK];
    int32_t *const fresh = x + 2 * C6_TX_SIDE - 1, last = f->last;
#pragma GCC unroll 16
    for (uint32_t k = 0; k < 2 * C6_TX_SIDE - 1; k++) x[k] = f->x[k];
    for (uint32_t k = 0; k < n; k++) fresh[k] = in ? in[2 * k] + in[2 * k + 1] * 65536 : 0;
    /* gain is raw * 64 for full scale, which is MIDDLE * 128 here: 2^14 / (114 * 128) = 575 / 512 */
    gain = (gain * 575) >> 9;
    for (const int32_t *c = x + C6_TX_SIDE - 1, *const end = c + n; c < end; c++) {
        const int32_t a = with_gain(MIDDLE * c[0], gain);
        const int32_t b = with_gain(H0 * (c[0] + c[1]) + H1 * (c[-1] + c[2]) + H2 * (c[-2] + c[3]) +
                                    H3 * (c[-3] + c[4]) + H4 * (c[-4] + c[5]) + H5 * (c[-5] + c[6]), gain);
        w = ramp(last, a, h0, h1, w);
        w = ramp(a, b, h0, h1, w);
        last = b;
        if (relay && ((uint32_t)(end - c) & 1u) == 1u) relay();
    }
    f->last = last;
#pragma GCC unroll 16
    for (uint32_t k = 0; k < 2 * C6_TX_SIDE - 1; k++) f->x[k] = x[k + n];
}

void ESPIQ_HOT c6_tx_fast(c6_tx_filter_t *f, const int8_t *in, uint32_t n, int32_t gain, uint32_t hold2,
                          void (*relay)(void), uint32_t *words)
{
    while (n) {
        const uint32_t k = n < C6_TX_BLOCK ? n : C6_TX_BLOCK;
        if (hold2 == 24) fast(f, in, k, gain, 12, 12, relay, words);
        else if (hold2 == 25) fast(f, in, k, gain, 12, 13, relay, words);
        else fast(f, in, k, gain, 16, 16, relay, words);
        if (in) in += 2 * k;
        words += 4u * hold2 * k;
        n -= k;
    }
}

void ESPIQ_HOT c6_tx_ramps(const int32_t *points, uint32_t n, uint32_t hold, uint32_t *words)
{
    if (hold == 16) for (; n; n--, points++) words = ramp(points[0], points[1], 16, 16, words);
    else for (; n; n--, points++) words = ramp(points[0], points[1], 32, 32, words);
}
