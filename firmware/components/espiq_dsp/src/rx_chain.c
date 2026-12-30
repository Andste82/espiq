/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The receive chain behind the CIC2: second CIC2, halfbands, conversion to the wire format.
 *
 * Budget: the CIC2 leaves about 3 cycles per raw word at 20 MSa/s and 240 MHz. The same chain with two halfbands took
 * 1.51 cycles per raw word on the ESP32-C5 (HARDWARE-ACCESS-ESP32C5.md 8.5).
 *
 * Scaling: all stages after the second CIC2 work at raw * 32 (full scale 2^14). The halfbands' absolute coefficient
 * sums are below 1.52, so their Q14 accumulators stay below 2^30.
 */
#include <string.h>

#include "espiq/dsp.h"
#include "espiq/platform.h"

/* Halfband coefficients in Q14 (HARDWARE-ACCESS-ESP32C5.md 8.5). The centre tap is 0.5 and the even taps are zero,
 * so only the side taps at the distances 1, 3, 5, ... are stored. */
static const int16_t hb_wide[] = {4755, -694};                              /* pass 0.1, stop 0.4 of the input rate */
static const int16_t hb_sharp[] = {5161, -1580, 796, -431, 223, -118};      /* pass 0.2, stop 0.3 of the input rate */

_Static_assert(ESPIQ_HB_WIDE_TAPS == 4 * sizeof hb_wide / sizeof hb_wide[0] - 1, "hb_wide length");
_Static_assert(ESPIQ_HB_SHARP_TAPS == 4 * sizeof hb_sharp / sizeof hb_sharp[0] - 1, "hb_sharp length");

/* One halfband, decimating by 2. x holds 4 * side - 2 pairs of history followed by n new pairs. Always
 * inlined with a constant table, so the tap loop unrolls into constant multiplications. Returns the output pairs. */
static inline __attribute__((always_inline)) uint32_t halfband(const int16_t *h, uint32_t side, int32_t *x,
                                                               uint32_t *start, uint32_t n, int32_t *out)
{
    const uint32_t history = 4 * side - 2;
    int32_t *o = out;
    uint32_t j = *start;
    for (; j < n; j += 2) {
        const int32_t *c = x + 2 * (j + history / 2);          /* centre tap */
        int32_t i = c[0] * 8192 + 8192, q = c[1] * 8192 + 8192;   /* 0.5 in Q14, plus rounding */
#pragma GCC unroll 8
        for (uint32_t k = 0; k < side; k++) {
            const int d = 2 * (2 * (int)k + 1);
            i += h[k] * (c[-d] + c[d]);
            q += h[k] * (c[1 - d] + c[1 + d]);
        }
        *o++ = i >> 14;
        *o++ = q >> 14;
    }
    *start = j - n;
    memmove(x, x + 2 * n, 2 * history * sizeof *x);
    return (uint32_t)(o - out) / 2;
}

/* Second CIC2, R = 1 << r2_log2, and scaling from raw * 512 * R^2 to raw * 32. Together with the first CIC2 this is
 * exactly one CIC2 with the product of both rates. */
static inline uint32_t cic_low(espiq_rx_chain_t *c, const int32_t *in, uint32_t n, int32_t *out)
{
    /* r1 = 12 has the gain 288 instead of 512: times 32 / (288 * r2^2) in Q16. At most 288 * 512 * 7282 < 2^31. */
    const bool r12 = c->cfg.r1 == 12;
    const uint32_t r2 = 1u << c->cfg.r2_log2, shift = r12 ? 16u : 4u + 2u * c->cfg.r2_log2;
    const int32_t round = 1 << (shift - 1), mul = !r12 ? 1 : r2 == 1 ? 7282 : 1820;
    int32_t *o = out;
    if (r2 == 1) {
        for (uint32_t k = 0; k < 2 * n; k++) out[k] = (in[k] * mul + round) >> shift;
        return n;
    }
    __typeof__(c->cic_low) s = c->cic_low;
    for (; n; n--, in += 2) {
        s.i0 += (uint32_t)in[0];
        s.q0 += (uint32_t)in[1];
        s.i1 += s.i0;
        s.q1 += s.q0;
        if (++s.phase < r2) continue;
        s.phase = 0;
        uint32_t di = s.i1 - s.ci0, dq = s.q1 - s.cq0;
        s.ci0 = s.i1;
        s.cq0 = s.q1;
        *o++ = ((int32_t)(di - s.ci1) * mul + round) >> shift;
        *o++ = ((int32_t)(dq - s.cq1) * mul + round) >> shift;
        s.ci1 = di;
        s.cq1 = dq;
    }
    c->cic_low = s;
    return (uint32_t)(o - out) / 2;
}

/* Raw words between two calls of idle(). A multiple of 48 and 64, so the first decimator stays in its fast loop. */
#define PIECE 384u

bool espiq_rx_chain_init(espiq_rx_chain_t *c, const espiq_rx_chain_cfg_t *cfg)
{
    const bool r_ok = cfg->r1 == 16 ? cfg->r2_log2 <= 3 : cfg->r1 == 12 && cfg->r2_log2 <= 1;
    if (!r_ok || cfg->halfbands > 2 || cfg->format > ESPIQ_FMT_CI8) return false;
    memset(c, 0, sizeof *c);
    c->cfg = *cfg;
    espiq_cic2_init(&c->cic, cfg->r1);
    return true;
}

uint32_t ESPIQ_HOT espiq_rx_push(espiq_rx_chain_t *c, const uint32_t *words, uint32_t n, bool pairs)
{
    /* Each stage writes straight behind the history of the next one, so nothing is copied in between. */
    int32_t *wide_in = c->wide + 2 * (ESPIQ_HB_WIDE_TAPS - 1);
    int32_t *sharp_in = c->sharp + 2 * (ESPIQ_HB_SHARP_TAPS - 1);
    const uint32_t halfbands = c->cfg.halfbands;

    uint32_t m = 0;
    while (n) {
        const uint32_t k = n < PIECE || !c->cfg.idle ? n : PIECE;
        m += pairs ? espiq_cic2_run_pairs(&c->cic, words, k / 2, c->out + 2 * m)
                   : espiq_cic2_run(&c->cic, words, k, c->out + 2 * m);
        words += pairs ? k / 2 : k;
        n -= k;
        if (c->cfg.idle) c->cfg.idle();
    }
    n = m;
    n = cic_low(c, c->out, n, halfbands == 2 ? wide_in : halfbands == 1 ? sharp_in : c->out);
    if (halfbands == 2)
        n = halfband(hb_wide, sizeof hb_wide / sizeof hb_wide[0], c->wide, &c->wide_start, n, sharp_in);
    if (halfbands >= 1) {
        n = halfband(hb_sharp, sizeof hb_sharp / sizeof hb_sharp[0], c->sharp, &c->sharp_start, n, c->out);
        if (c->cfg.idle) c->cfg.idle();
    }
    return n;
}

static inline int32_t clamp(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

void ESPIQ_HOT espiq_rx_convert(const espiq_rx_chain_t *c, uint32_t first, uint32_t n, void *dst)
{
    const int32_t *in = c->out + 2 * first;
    const int32_t sign = c->cfg.mirrored ? -1 : 1;
    if (c->cfg.format == ESPIQ_FMT_CI8) {
        int8_t *o = dst;
        for (; n; n--, in += 2) {
            *o++ = (int8_t)clamp((in[0] + 64) >> 7, -128, 127);
            *o++ = (int8_t)clamp((sign * in[1] + 64) >> 7, -128, 127);
        }
    } else {
        int16_t *o = dst;
        for (; n; n--, in += 2) {
            *o++ = (int16_t)clamp(in[0], -32768, 32767);
            *o++ = (int16_t)clamp(sign * in[1], -32768, 32767);
        }
    }
}

void espiq_raw_convert(const uint32_t *words, uint32_t n, bool mirrored, uint8_t format, void *dst)
{
    const int32_t sign = mirrored ? -1 : 1;
    for (uint32_t k = 0; k < n; k++) {
        int32_t i = (int32_t)(words[k] << 22) >> 22, q = sign * ((int32_t)(words[k] << 12) >> 22);
        if (format == ESPIQ_FMT_CI8) {        /* raw * 32 >> 7 */
            ((int8_t *)dst)[2 * k] = (int8_t)clamp((i + 2) >> 2, -128, 127);
            ((int8_t *)dst)[2 * k + 1] = (int8_t)clamp((q + 2) >> 2, -128, 127);
        } else {
            ((int16_t *)dst)[2 * k] = (int16_t)(i * 32);
            ((int16_t *)dst)[2 * k + 1] = (int16_t)(q * 32);
        }
    }
}
