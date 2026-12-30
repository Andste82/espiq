/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * First decimator: adds the 10-bit I/Q words in pairs, then a second-order CIC with R = 12, 15 or 20 pairs.
 *
 * Budget: 12 cycles per raw word at 20 MSa/s and 240 MHz. Raw words take 7.6 on the ESP32-C5, words added in pairs by
 * the hardware 3.7 (HARDWARE-ACCESS-ESP32C5.md 8.3).
 *
 * Raw words: u = (word & 0xfffff) ^ 0x80200 turns both fields into offset binary (value + 512). One integrator pair
 * then runs on the whole u, which is P = I + 1024 * Q, and a second pair on I alone; Q = (P - I) >> 10.
 *
 * Pairs: with 16 bits per rail one addition serves both, 4 instructions per pair. Within a group of up to 7 pairs the
 * sums stay below 2^16 (28 * 2046), so I does not run into Q. After each group both go to integrators of their own.
 *
 * All integrators wrap, which the combs cancel. Q is known modulo 2^22 only, because it comes from P; an output is at
 * most 2046 * 20^2 < 2^20. The offset of 1024 per pair leaves as 1024 * R^2.
 */
#include <string.h>

#include "espiq/dsp.h"
#include "espiq/platform.h"

#define INLINE static inline __attribute__((always_inline))
#define FIELDS 0xfffffu            /* I and Q; gain index and status bits above are dropped */
#define TO_OFFSET 0x80200u         /* flips both sign bits of a raw word */
#define PAIR_OFFSET 0x04000400u    /* flips both sign bits of a pair */

/* Always inlined with a constant r, so the loops unroll completely. */
INLINE void emit(espiq_cic2_t *s, uint32_t r, int32_t *out)
{
    const uint32_t di = s->i1 - s->ci0, dq = s->q1 - s->cq0;
    out[0] = (int32_t)(di - s->ci1) - (int32_t)(1024u * r * r);
    out[1] = (int32_t)((dq - s->cq1) << 10 >> 10) - (int32_t)(1024u * r * r);
    s->ci0 = s->i1;
    s->cq0 = s->q1;
    s->ci1 = di;
    s->cq1 = dq;
}

/* One pair at a time, for the ends of a block. i and q in offset binary. */
INLINE bool step(espiq_cic2_t *s, uint32_t i, uint32_t q, int32_t *out)
{
    s->i0 += i;
    s->q0 += q;
    s->i1 += s->i0;
    s->q1 += s->q0;
    if (++s->phase < s->r) return false;
    s->phase = 0;
    emit(s, s->r, out);
    return true;
}

INLINE bool step_raw(espiq_cic2_t *s, uint32_t a, uint32_t b, int32_t *out)
{
    a ^= TO_OFFSET;
    b ^= TO_OFFSET;
    return step(s, (a & 0x3ffu) + (b & 0x3ffu), (a >> 10 & 0x3ffu) + (b >> 10 & 0x3ffu), out);
}

INLINE const uint32_t *raw_blocks(espiq_cic2_t *state, uint32_t r, const uint32_t *w, uint32_t n, int32_t *o)
{
    espiq_cic2_t s = *state;       /* a local copy the compiler keeps in registers */
    uint32_t p0 = s.i0 + (s.q0 << 10), p1 = s.i1 + (s.q1 << 10);
    for (; n >= 2 * r; n -= 2 * r, w += 2 * r, o += 2) {
#pragma GCC unroll 20
        for (uint32_t k = 0; k < r; k++) {
            const uint32_t u = (w[2 * k] & FIELDS) ^ TO_OFFSET, v = (w[2 * k + 1] & FIELDS) ^ TO_OFFSET;
            s.i0 += (u & 0x3ffu) + (v & 0x3ffu);
            p0 += u + v;
            s.i1 += s.i0;
            p1 += p0;
        }
        s.q1 = (p1 - s.i1) >> 10;
        emit(&s, r, o);
    }
    s.q0 = (p0 - s.i0) >> 10;
    *state = s;
    return w;
}

uint32_t ESPIQ_HOT espiq_cic2_run(espiq_cic2_t *s, const uint32_t *words, uint32_t n, int32_t *out)
{
    int32_t *o = out;
    if (n && s->half) {            /* the first word of a pair came with the last call */
        s->half = false;
        o += 2 * step_raw(s, s->first, *words++, o);
        n--;
    }
    for (; n >= 2 && s->phase; n -= 2, words += 2) o += 2 * step_raw(s, words[0], words[1], o);
    if (n >= 2 * s->r) {
        const uint32_t *end = s->r == 20 ? raw_blocks(s, 20, words, n, o)
                              : s->r == 15 ? raw_blocks(s, 15, words, n, o) : raw_blocks(s, 12, words, n, o);
        o += (uint32_t)(end - words) / s->r;
        n -= (uint32_t)(end - words);
        words = end;
    }
    for (; n >= 2; n -= 2, words += 2) step_raw(s, words[0], words[1], o);
    if (n) {
        s->first = *words;
        s->half = true;
    }
    return (uint32_t)(o - out) / 2;
}

INLINE void group(espiq_cic2_t *s, const uint32_t *w, uint32_t n)
{
    uint32_t a = 0, b = 0;
#pragma GCC unroll 8
    for (uint32_t k = 0; k < n; k++) {
        a += w[k] ^ PAIR_OFFSET;
        b += a;
    }
    s->i1 += n * s->i0 + (b & 0xffffu);
    s->q1 += n * s->q0 + (b >> 16);
    s->i0 += a & 0xffffu;
    s->q0 += a >> 16;
}

INLINE const uint32_t *pair_blocks(espiq_cic2_t *state, uint32_t r, const uint32_t *w, uint32_t n, int32_t *o)
{
    espiq_cic2_t s = *state;
    for (; n >= r; n -= r, w += r, o += 2) {
        if (r == 20) {
            group(&s, w, 7);
            group(&s, w + 7, 7);
            group(&s, w + 14, 6);
        } else if (r == 15) {
            group(&s, w, 5);
            group(&s, w + 5, 5);
            group(&s, w + 10, 5);
        } else {
            group(&s, w, 6);
            group(&s, w + 6, 6);
        }
        emit(&s, r, o);
    }
    *state = s;
    return w;
}

INLINE bool step_pair(espiq_cic2_t *s, uint32_t w, int32_t *out)
{
    w ^= PAIR_OFFSET;
    return step(s, w & 0xffffu, w >> 16, out);
}

uint32_t ESPIQ_HOT espiq_cic2_run_pairs(espiq_cic2_t *s, const uint32_t *pairs, uint32_t n, int32_t *out)
{
    int32_t *o = out;
    for (; n && s->phase; n--) o += 2 * step_pair(s, *pairs++, o);
    if (n >= s->r) {
        const uint32_t *end = s->r == 20 ? pair_blocks(s, 20, pairs, n, o)
                              : s->r == 15 ? pair_blocks(s, 15, pairs, n, o) : pair_blocks(s, 12, pairs, n, o);
        o += (uint32_t)(end - pairs) / s->r * 2;
        n -= (uint32_t)(end - pairs);
        pairs = end;
    }
    for (; n; n--) step_pair(s, *pairs++, o);
    return (uint32_t)(o - out) / 2;
}

void espiq_cic2_init(espiq_cic2_t *s, uint32_t r)
{
    /* The impulse response is 2 r - 1 pairs long, so two blocks of zero samples bring the offset into the combs.
     * Without them the first two outputs would carry a start transient. */
    static const uint32_t zeros[80];
    int32_t discard[4];
    memset(s, 0, sizeof *s);
    s->r = r;
    espiq_cic2_run(s, zeros, 4 * r, discard);
}
