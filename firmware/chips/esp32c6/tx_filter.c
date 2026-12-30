/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "tx_filter.h"

#include <string.h>

#include "espiq/platform.h"
#include "espiq/proto.h"

/* One word holds both rails, I + Q * 2^16, so one operation serves both. The halfband is that of espiq_tx_interp8():
 * the sample in the middle has 114, and the sum of all products stays below 2^15. */
#define H0 72
#define H1 (-22)
#define H2 11
#define H3 (-6)
#define H4 3
#define H5 (-2)
#define MIDDLE 114

/* 4 steps from a to b, raw x 64, stored h0 and h1 times in turn; if the compiler does not know the numbers, they are
 * multiples of 10, because there are only 4 cycles per word. The offsets keep the rails positive while they are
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
        if (__builtin_constant_p(hold)) {
#pragma GCC unroll 32
            for (uint32_t k = 0; k < hold; k++) w[k] = word;
            w += hold;
        } else {
            for (uint32_t *const end = w + hold; w < end; w += 10)
                w[0] = w[1] = w[2] = w[3] = w[4] = w[5] = w[6] = w[7] = w[8] = w[9] = word;
        }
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
        else if (hold2 == 30) fast(f, in, k, gain, 15, 15, relay, words);
        else fast(f, in, k, gain, 20, 20, relay, words);
        if (in) in += 2 * k;
        words += 4u * hold2 * k;
        n -= k;
    }
}

/* ---------- 16 bits: more than a packed product can hold, so the first halfband takes one rail at a time ---------- */

enum { HISTORY = 2 * C6_TX_SIDE - 1 };


static const int16_t hb_sharp[C6_TX_SIDE] = {5161, -1580, 796, -431, 223, -118};    /* Q13, that of espiq_tx_interp() */

static inline __attribute__((always_inline)) int32_t rail(int32_t v, int32_t gain, int32_t limit)
{
    v = (v * gain + (1 << 18)) >> 19;
    return __builtin_expect((uint32_t)(v + limit) > 2u * (uint32_t)limit, 0) ? (v < 0 ? -limit : limit) : v;
}

static inline __attribute__((always_inline)) void wide(c6_tx_wide_t *f, const int16_t *x, uint32_t n, int32_t gain,
                                                       int32_t limit, uint32_t hold, void (*relay)(void),
                                                       uint32_t *w)
{
    int32_t y0 = f->y[0], y1 = f->y[1], y2 = f->y[2], last = f->last;
    limit *= 2;                                                    /* y is raw x 2 */
    for (const int16_t *c = x + 2 * (C6_TX_SIDE - 1), *const end = c + 2 * n; c < end; c += 2) {
        int32_t i = 4096, q = 4096;
#pragma GCC unroll 8
        for (int k = 0; k < (int)C6_TX_SIDE; k++) {
            i += hb_sharp[k] * (c[-2 * k] + c[2 + 2 * k]);
            q += hb_sharp[k] * (c[1 - 2 * k] + c[3 + 2 * k]);
        }
        const int32_t fresh[2] = {rail(c[0], gain, limit) + rail(c[1], gain, limit) * 65536,
                                  rail(i >> 13, gain, limit) + rail(q >> 13, gain, limit) * 65536};
        /* The second halfband, 19 and -3 of 32, serves both rails at once: |sum| <= 44 * 2 * limit < 2^15. */
        for (uint32_t k = 0; k < 2; k++) {
            const int32_t y3 = fresh[k], a = 32 * y1, b = 19 * (y1 + y2) - 3 * (y0 + y3);
            w = ramp(last, a, hold, hold, w);
            w = ramp(a, b, hold, hold, w);
            last = b;
            y0 = y1;
            y1 = y2;
            y2 = y3;
        }
        if (relay) relay();
    }
    f->y[0] = y0;
    f->y[1] = y1;
    f->y[2] = y2;
    f->last = last;
}

void ESPIQ_HOT c6_tx_wide(c6_tx_wide_t *f, const void *in, uint8_t format, uint32_t n, int32_t gain, int32_t limit,
                          uint32_t hold, void (*relay)(void), uint32_t *words)
{
    const uint8_t *from = in;
    while (n) {
        const uint32_t k = n < C6_TX_BLOCK ? n : C6_TX_BLOCK;
        int16_t x[2 * (HISTORY + C6_TX_BLOCK)], *const fresh = x + 2 * HISTORY;
        memcpy(x, f->x, sizeof f->x);
        if (!in) {
            memset(fresh, 0, 4u * k);
        } else if (format == ESPIQ_FMT_CI8) {
            for (uint32_t v = 0; v < 2 * k; v++) fresh[v] = (int16_t)((int8_t)*from++ * 256);
        } else {
            memcpy(fresh, from, 4u * k);
            from += 4u * k;
        }
        if (hold == 12) wide(f, x, k, gain, limit, 12, relay, words);
        else if (hold == 15) wide(f, x, k, gain, limit, 15, relay, words);
        else if (hold == 20) wide(f, x, k, gain, limit, 20, relay, words);
        else wide(f, x, k, gain, limit, hold, relay, words);
        memcpy(f->x, x + 2 * k, sizeof f->x);
        words += 16u * hold * k;
        n -= k;
    }
}
