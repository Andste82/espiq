/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Transmit interpolation: from the stream's rate to the raw words of a fast playback engine.
 *
 * Budget (ESP32-C5): the engine plays tens of M words/s and the CPU runs at 240 MHz, so there are only a few cycles per
 * word. That is only possible because the last stage computes one value and stores it several times.
 */
#include <math.h>
#include <string.h>

#include "espiq/dsp.h"
#include "espiq/platform.h"

/* The halfbands of the receive chain (rx_chain.c), used the other way round: same tables, gain 2. */
static const int16_t hb_wide[] = {4755, -694};
static const int16_t hb_sharp[] = {5161, -1580, 796, -431, 223, -118};
#define SIDE(h) (sizeof (h) / sizeof (h)[0])

int32_t espiq_tx_gain(int32_t raw, int32_t cdb)
{
    /* sample * gain >> 4 = raw * 2^16. The filters amplify the worst input to 5.4 times full scale at most (sums of
     * their coefficients), so the product stays below 2^31. */
    return (int32_t)lrintf((float)raw * (16.0f * 65536.0f / ESPIQ_TX_FULL_SCALE) * powf(10.0f, (float)cdb / 2000.0f));
}

void espiq_tx_interp_init(espiq_tx_interp_t *c, int32_t gain, int32_t limit)
{
    memset(c, 0, sizeof *c);
    c->gain = gain;
    c->limit = limit;
}

/* Interpolates by 2. x holds 2 * side - 1 samples of history followed by n new ones; every input gives two outputs: the
 * sample in the middle of the filter, and the value between it and the next one. */
static inline __attribute__((always_inline)) void up2(const int16_t *h, uint32_t side, int32_t *x, uint32_t n,
                                                      int32_t *out)
{
    const int32_t *c = x + 2 * (side - 1);
    for (uint32_t m = n; m; m--, c += 2, out += 4) {
        int32_t i = 4096, q = 4096;
#pragma GCC unroll 8
        for (uint32_t k = 0; k < side; k++) {
            const int d = 2 * (int)k;
            i += h[k] * (c[-d] + c[2 + d]);
            q += h[k] * (c[1 - d] + c[3 + d]);
        }
        out[0] = c[0];
        out[1] = c[1];
        out[2] = i >> 13;
        out[3] = q >> 13;
    }
    for (uint32_t k = 0; k < 2 * (2 * side - 1); k++) x[k] = x[k + 2 * n];
}

static inline int32_t limited(int32_t v, int32_t max) { return v > max ? max : v < -max ? -max : v; }

void ESPIQ_HOT espiq_tx_interp(espiq_tx_interp_t *c, const int16_t *in, uint32_t n, int32_t *points)
{
    const int32_t gain = c->gain, max = c->limit << 6;
    int32_t *sharp = c->sharp + 2 * (2 * SIDE(hb_sharp) - 1), *wide = c->wide + 2 * (2 * SIDE(hb_wide) - 1);
    int32_t out[2 * ESPIQ_TX_UP * ESPIQ_TX_BLOCK];
    for (uint32_t k = 0; k < 2 * n; k++) sharp[k] = in ? in[k] : 0;
    up2(hb_sharp, SIDE(hb_sharp), c->sharp, n, wide);
    up2(hb_wide, SIDE(hb_wide), c->wide, 2 * n, out);
    for (uint32_t k = 0; k < ESPIQ_TX_UP * n; k++)
        points[k] = limited((out[2 * k] * gain) >> 14, max) + limited((out[2 * k + 1] * gain) >> 14, max) * 65536;
}

/* ---------- the same for 8-bit samples ----------
 *
 * One 32-bit word holds both rails, I + Q * 2^16, so one operation serves both. That needs products below 2^15 and
 * therefore small coefficients. These were searched for: images -42 dB, pass band within 0.2 dB. */
static const int8_t hb8_sharp[] = {72, -22, 11, -6, 3, -2};    /* the sample in the middle: 114 */
static const int8_t hb8_wide[] = {49, -7};                     /* 84 */
#define SHARP8 114
#define WIDE8  84

static inline __attribute__((always_inline)) int32_t between(const int8_t *h, uint32_t side, const int32_t *c)
{
    int32_t v = 0;
#pragma GCC unroll 8
    for (uint32_t k = 0; k < side; k++) v += h[k] * (c[-(int)k] + c[1 + k]);
    return v;
}

static inline int32_t rail_i(int32_t v) { return (int16_t)v; }
static inline int32_t rail_q(int32_t v) { return (v + 0x8000) >> 16; }

static inline int32_t with_gain(int32_t v, int32_t gain)
{
    return ((rail_i(v) * gain + (1 << 20)) >> 21) + ((rail_q(v) * gain + (1 << 20)) >> 21) * 65536;
}

/* Bit 15 or 31 is set if a rail is beyond the limit, which both holds for either rail. */
static inline uint32_t beyond(int32_t v, uint32_t both) { return (both + (uint32_t)v) | (both - (uint32_t)v); }

void ESPIQ_HOT espiq_tx_interp8(espiq_tx_interp_t *c, const int8_t *in, uint32_t n, int32_t *points)
{
    enum { S1 = SIDE(hb8_sharp), S2 = SIDE(hb8_wide) };
    /* c->gain is raw * 64 for full scale, which is SHARP8 * 128 here; the wide filter then multiplies by WIDE8. */
    const int32_t gain = (c->gain * 219) >> 7, max = c->limit << 6;    /* 219 / 128 = 2^21 / (114 * 128 * 84) */
    int32_t *x = c->sharp, *y = c->wide;
    for (uint32_t k = 0; k < n; k++) x[2 * S1 - 1 + k] = in ? in[2 * k] + in[2 * k + 1] * 65536 : 0;
    for (uint32_t k = 0; k < n; k++) {
        y[2 * S2 - 1 + 2 * k] = with_gain(SHARP8 * x[S1 - 1 + k], gain);
        y[2 * S2 + 2 * k] = with_gain(between(hb8_sharp, S1, x + S1 - 1 + k), gain);
    }
    /* Beyond the limit happens only near full scale, so one test serves all points. */
    const uint32_t both = (uint32_t)max * 0x10001u;
    uint32_t over = 0;
    int32_t *o = points;
    for (const int32_t *p = y + S2 - 1, *end = p + 2 * n; p < end; p++, o += 2) {
        const int32_t a = WIDE8 * p[0], b = between(hb8_wide, S2, p);
        o[0] = a;
        o[1] = b;
        over |= beyond(a, both) | beyond(b, both);
    }
    if (over & 0x80008000u)
        for (; points < o; points++) *points = limited(rail_i(*points), max) + limited(rail_q(*points), max) * 65536;
    for (uint32_t k = 0; k < 2 * S1 - 1; k++) x[k] = x[k + n];
    for (uint32_t k = 0; k < 2 * S2 - 1; k++) y[k] = y[k + 2 * n];
}

/* n words. Every loop has to be unrolled: there are only a few cycles per word. A number the compiler knows needs no
 * loop, another one is a multiple of 5. */
static inline __attribute__((always_inline)) uint32_t *hold_word(uint32_t w, uint32_t n, uint32_t *words)
{
    if (__builtin_constant_p(n)) {
#pragma GCC unroll 16
        for (uint32_t k = 0; k < n; k++) words[k] = w;
        return words + n;
    }
    for (uint32_t *const end = words + n; words < end; words += 5)
        words[0] = words[1] = words[2] = words[3] = words[4] = w;
    return words;
}

static inline __attribute__((always_inline)) void ramps(const int32_t *s, uint32_t n, uint32_t steps_log2,
                                                        uint32_t hold2, uint32_t *words)
{
    /* A step in both rails at once: the offset keeps the rails positive while the difference is divided. */
    const uint32_t mask = (0xffffu >> steps_log2) * 0x10001u, offset = (0x8000u >> steps_log2) * 0x10001u;
    const uint32_t h0 = hold2 / 2u, h1 = hold2 - h0;
    for (; n; n--, s++) {
        const uint32_t d = ((((uint32_t)s[1] - (uint32_t)s[0] + 0x80008000u) >> steps_log2) & mask) - offset;
        uint32_t v = (uint32_t)s[0] + 0x00200020u;                 /* rounded */
#pragma GCC unroll 2
        for (uint32_t twice = 1u << steps_log2 >> 1; twice; twice--) {
            uint32_t w = ((v >> 6) & 0x3ffu) | ((v >> 12) & 0xffc00u);
            v += d;
            words = hold_word(w, h0, words);
            w = ((v >> 6) & 0x3ffu) | ((v >> 12) & 0xffc00u);
            v += d;
            words = hold_word(w, h1, words);
        }
    }
}

void ESPIQ_HOT espiq_tx_ramps(const int32_t *s, uint32_t n, uint32_t steps_log2, uint32_t hold2, uint32_t *words)
{
    /* Constant numbers let the compiler unroll everything; these are the ones that have to be fast. */
    if (hold2 == 12 && steps_log2 == 2) ramps(s, n, 2, 12, words);
    else if (hold2 == 15 && steps_log2 == 2) ramps(s, n, 2, 15, words);
    else if (hold2 == 20 && steps_log2 == 2) ramps(s, n, 2, 20, words);
    else if (hold2 == 24 && steps_log2 == 2) ramps(s, n, 2, 24, words);
    else if (hold2 == 15) ramps(s, n, steps_log2, 15, words);
    else if (hold2 == 20) ramps(s, n, steps_log2, 20, words);
    else ramps(s, n, steps_log2, hold2, words);
}

void espiq_tx_raw(const void *src, uint8_t format, uint32_t n, int32_t gain, int32_t limit, uint32_t *words)
{
    const bool wide = format == ESPIQ_FMT_CI16;
    for (uint32_t k = 0; k < n; k++) {
        const int32_t i = wide ? ((const int16_t *)src)[2 * k] : ((const int8_t *)src)[2 * k] * 128;
        const int32_t q = wide ? ((const int16_t *)src)[2 * k + 1] : ((const int8_t *)src)[2 * k + 1] * 128;
        const int32_t ri = limited((i * gain + (1 << 19)) >> 20, limit);
        const int32_t rq = limited((q * gain + (1 << 19)) >> 20, limit);
        words[k] = ((uint32_t)ri & 0x3ffu) | ((uint32_t)rq & 0x3ffu) << 10;
    }
}

void espiq_tx_double(uint32_t *words, uint32_t n, int32_t limit)
{
    enum { SIDES = SIDE(hb_sharp), SPAN = 2 * SIDES };
    /* Backwards, in place: word k moves to 2k. The originals around the gap being computed stay in near[]; those at
     * both ends of the buffer are needed again after they were overwritten. */
    uint32_t first[SPAN], last[SIDES], near[SPAN];         /* near[j] = word k + 1 - SIDES + j */
    for (uint32_t j = 0; j < SIDES; j++) last[j] = words[n - SIDES + j];
    for (uint32_t j = 0; j < SPAN; j++) first[j] = words[j];
    for (uint32_t j = 0; j < SPAN; j++) near[j] = words[(2 * n - SIDES + j) % n];
    for (uint32_t k = n; k-- > 0;) {
        int32_t i = 4096, q = 4096;
        for (uint32_t t = 0; t < SIDES; t++) {
            const uint32_t a = near[SIDES - 1 - t], b = near[SIDES + t];
            i += hb_sharp[t] * (((int32_t)(a << 22) >> 22) + ((int32_t)(b << 22) >> 22));
            q += hb_sharp[t] * (((int32_t)(a << 12) >> 22) + ((int32_t)(b << 12) >> 22));
        }
        const uint32_t here = near[SIDES - 1];
        for (uint32_t j = SPAN - 1; j; j--) near[j] = near[j - 1];
        const uint32_t next = (k + 2 * n - SIDES) % n;     /* joins near[] for word k - 1 */
        near[0] = next >= n - SIDES ? last[next - (n - SIDES)] : next < SPAN ? first[next] : words[next];
        words[2 * k] = here;
        words[2 * k + 1] = ((uint32_t)limited(i >> 13, limit) & 0x3ffu) |
                           ((uint32_t)limited(q >> 13, limit) & 0x3ffu) << 10;
    }
}
