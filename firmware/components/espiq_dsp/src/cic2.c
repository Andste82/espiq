/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Second-order CIC decimator, R = 32, for packed 10-bit I/Q words.
 *
 * Budget: 12 cycles per word at 20 MSa/s and 240 MHz. The same algorithm took 9.0 on the ESP32-C5
 * (HARDWARE-ACCESS-C5.md 8.3); a plain loop with four separate integrators took 13.7.
 *
 * The trick: u = (word & 0xfffff) ^ 0x80200 turns both fields into offset binary (value + 512). One integrator pair
 * then runs on the whole u, which is P = I + 1024 * Q, and a second pair on I alone. After the combs
 * Q = (P - I) >> 10. This is exact: the CIC gain is 32^2, so both outputs are at most 1023 * 1024 < 2^20 and P stays
 * below 2^31. The integrators wrap modulo 2^32, which the combs cancel. The offset leaves as 512 * 1024.
 */
#include <string.h>

#include "espiq/dsp.h"
#include "espiq/platform.h"

#define FIELDS 0xfffffu        /* I and Q; gain index and status bits above are dropped */
#define TO_OFFSET 0x80200u     /* flips both sign bits */
#define OFFSET_OUT 524288      /* 512 * 32^2 */

static inline __attribute__((always_inline)) void step_offset(espiq_cic2_t *r, uint32_t u)
{
    r->i0 += u & 0x3ffu;
    r->p0 += u;
    r->i1 += r->i0;
    r->p1 += r->p0;
}

static inline __attribute__((always_inline)) void step(espiq_cic2_t *r, uint32_t word)
{
    step_offset(r, (word & FIELDS) ^ TO_OFFSET);
}

static inline __attribute__((always_inline)) void emit(espiq_cic2_t *r, int32_t *out)
{
    uint32_t di = r->i1 - r->ci0, dp = r->p1 - r->cp0;
    r->ci0 = r->i1;
    r->cp0 = r->p1;
    uint32_t i = di - r->ci1, p = dp - r->cp1;
    r->ci1 = di;
    r->cp1 = dp;
    out[0] = (int32_t)i - OFFSET_OUT;
    out[1] = (int32_t)((p - i) >> 10) - OFFSET_OUT;
}

uint32_t ESPIQ_HOT espiq_cic2_run(espiq_cic2_t *s, const uint32_t *words, uint32_t n, int32_t *out)
{
    espiq_cic2_t r = *s;       /* a local copy the compiler keeps in registers */
    int32_t *o = out;

    while (n && r.phase) {     /* complete the block the last call left open */
        step(&r, *words++);
        n--;
        if (++r.phase == 32) {
            emit(&r, o);
            o += 2;
            r.phase = 0;
        }
    }
    for (; n >= 32; n -= 32) {
#pragma GCC unroll 32      /* no loop branch per 8 words: 8.6 instead of 8.9 cycles per word on the C5 */
        for (int k = 0; k < 32; k++) step(&r, words[k]);
        words += 32;
        emit(&r, o);
        o += 2;
    }
    for (; n; n--, r.phase++) step(&r, *words++);

    *s = r;
    return (uint32_t)(o - out) / 2;
}

/* Packed words: one addition serves both channels, 3 instructions per word instead of 8. Within a group of 8 words the
 * sums stay below 2^16 (36 * 1023), so I does not run into Q. After each group both go to integrators of their own.
 * Those of Q are known modulo 2^22 only, because they come from P = I + 1024 * Q; the outputs need 20 bits. */
uint32_t ESPIQ_HOT espiq_cic2_run_packed(espiq_cic2_t *s, const uint32_t *words, uint32_t n, int32_t *out)
{
    int32_t *o = out;
    for (; n && s->phase; n--, words++) {
        step_offset(s, (*words & 0x3ffu) | *words >> 16 << 10);
        if (++s->phase == 32) {
            emit(s, o);
            o += 2;
            s->phase = 0;
        }
    }
    uint32_t i0 = s->i0, i1 = s->i1, ci0 = s->ci0, ci1 = s->ci1;
    uint32_t q0 = (s->p0 - i0) >> 10, q1 = (s->p1 - i1) >> 10, cq0 = (s->cp0 - ci0) >> 10, cq1 = (s->cp1 - ci1) >> 10;
    for (; n >= 32; n -= 32) {
#pragma GCC unroll 4
        for (int g = 0; g < 4; g++) {
            uint32_t a = 0, b = 0;
#pragma GCC unroll 8
            for (int k = 0; k < 8; k++) {
                a += words[8 * g + k];
                b += a;
            }
            i1 += 8 * i0 + (b & 0xffffu);
            q1 += 8 * q0 + (b >> 16);
            i0 += a & 0xffffu;
            q0 += a >> 16;
        }
        words += 32;
        const uint32_t di = i1 - ci0, dq = q1 - cq0;
        o[0] = (int32_t)(di - ci1) - OFFSET_OUT;
        o[1] = (int32_t)((dq - cq1) << 10 >> 10) - OFFSET_OUT;
        o += 2;
        ci0 = i1;
        cq0 = q1;
        ci1 = di;
        cq1 = dq;
    }
    *s = (espiq_cic2_t){i0, i1, i0 + (q0 << 10), i1 + (q1 << 10),
                        ci0, ci1, ci0 + (cq0 << 10), ci1 + (cq1 << 10), s->phase};
    for (; n; n--, s->phase++, words++) step_offset(s, (*words & 0x3ffu) | *words >> 16 << 10);
    return (uint32_t)(o - out) / 2;
}

void espiq_cic2_init(espiq_cic2_t *s)
{
    /* The impulse response is 63 words long, so two blocks of zero samples bring the offset into the combs. Without
     * them the first two outputs would carry a start transient. */
    static const uint32_t zeros[64];
    int32_t discard[4];
    memset(s, 0, sizeof *s);
    espiq_cic2_run(s, zeros, 64, discard);
}
