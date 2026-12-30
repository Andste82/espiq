/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "filter.h"

#include <string.h>

#include "espiq/platform.h"

/* Times are in units of 4 CPU cycles, the period of the bus clock: every reading takes a whole number of them. */
#define UNIT         4u
#define STEP         (C6_READING_CYCLES / UNIT)
#define GROUP        (C6_GROUP_CYCLES / UNIT)
/* Inputs a restart loses between the last reading and the new start (§8.2). */
#define LOST         58

/* Halfbands in Q14: the even taps are 0, stored are those at the distances 1, 3, 5, ... from the centre. Stop band
 * 45 dB or better. Pass and stop relative to the input rate. The last one also brings the CIC's gain, which depends on
 * the period, to raw x 32: SCALED(h, g) for raw x g. */
#define SCALED(v, g) (int16_t)((v) * 32.0 / (g) + ((v) < 0 ? -0.5 : 0.5))
#define SHARP(g)  {SCALED(5161, g), SCALED(-1580, g), SCALED(796, g), SCALED(-431, g), SCALED(223, g), SCALED(-118, g)}
#define MIDDLE(g) {SCALED(4999, g), SCALED(-1169, g), SCALED(311, g)}
#define CENTRE(g) (int32_t)(8192 * 32.0 / (g) + 0.5)
static const int16_t hb_wide[] = {4755, -694};                              /* 0.1, 0.4 */
static const int16_t hb_sharp_28[] = SHARP(28.125), hb_sharp_25[] = SHARP(25);                 /* 0.2, 0.3 */
static const int16_t hb_middle_28[] = MIDDLE(28.125), hb_middle_25[] = MIDDLE(25);             /* 0.15, 0.35 */
static const int16_t hb_middle_36[] = MIDDLE(36), hb_middle_39[] = MIDDLE(39.0625);
#define SIDE(h) (sizeof (h) / sizeof (h)[0])
_Static_assert(C6_WIDE_TAPS == 4 * SIDE(hb_wide) - 1, "hb_wide length");
_Static_assert(C6_SHARP_TAPS == 4 * SIDE(hb_sharp_28) - 1, "hb_sharp length");

void c6_filter_reset(c6_filter_t *f, uint32_t period, uint32_t halfbands, uint32_t first)
{
    memset(f, 0, sizeof *f);
    f->period = period / UNIT;
    f->halfbands = halfbands;
    f->next = first / UNIT;
    f->shift = f->period > 128u ? 17 : f->period > 96u ? 16 : f->period > 64u ? 15 : f->period > 50u ? 14 : 13;
}

/* The CIC. With S the sum of all inputs up to a time, linear between two readings, and I the integral of S, its output
 * is the second difference of I at times one period apart. So S is interpolated only there; the readings in between
 * are just added. All values are modulo 2^32.
 *
 * The gain is 128 * period^2. The shift makes it raw x 28.125 for periods of 60 and 120, raw x 25 for 80 and 160,
 * raw x 36 for 96, raw x 39.06 for 50. */
typedef struct { uint32_t i, q; } pair_t;

static void ESPIQ_HOT group(c6_filter_t *f, const c6_group_t *here, const c6_group_t *behind, uint32_t length,
                            bool restart)
{
    const c6_sum_t *const s = here->sum;
    /* A longer group has been slowed down everywhere in the same way; with a restart nothing is known. */
    uint32_t half_step = STEP / 2u, inverse = (1u << 16) / STEP + 1u, curve = 32768u / STEP;
    if (!restart && length > GROUP + 7u) {
        half_step += (length - GROUP + C6_READINGS + 1u) / (2u * (C6_READINGS + 1u));
        inverse = 32768u / half_step + 1u;
        curve = 16384u / half_step;
    }
    const uint32_t regular = 2u * half_step * (C6_READINGS - 1u);

    /* I from the first reading to each one is half a step times these */
    pair_t area[C6_READINGS];
    uint32_t sum_i = 0, sum_q = 0, at_i = (uint32_t)s[0].i, at_q = (uint32_t)s[0].q;
#pragma GCC unroll 8
    for (uint32_t k = 0; k < C6_READINGS - 1u; k++) {
        area[k] = (pair_t){sum_i, sum_q};
        const uint32_t v_i = (uint32_t)s[k + 1].i, v_q = (uint32_t)s[k + 1].q;
        sum_i += at_i + v_i;
        sum_q += at_q + v_q;
        at_i = v_i;
        at_q = v_q;
    }

    const uint32_t period = f->period, shift = f->shift;
    uint32_t t = f->next, last_i = f->i.last, last_q = f->q.last, diff_i = f->i.diff, diff_q = f->q.diff;
    const uint32_t area_i = f->i.area, area_q = f->q.area;
    int32_t *out = f->end;
#define OUTPUT(now_i, now_q)                                                                                           \
        do {                                                                                                           \
            const uint32_t n_i = (now_i), n_q = (now_q), d_i = n_i - last_i, d_q = n_q - last_q;                       \
            out[0] = (int32_t)(d_i - diff_i) >> shift;                                                                 \
            out[1] = (int32_t)(d_q - diff_q) >> shift;                                                                 \
            last_i = n_i; last_q = n_q; diff_i = d_i; diff_q = d_q;                                                    \
            out += 2;                                                                                                  \
            t += period;                                                                                               \
        } while (0)
    while (t < regular) {
        const uint32_t k = t * inverse >> 16, x = t - 2u * half_step * k;
        const int32_t w = (int32_t)(x * x * curve >> 8);         /* x^2 / (2 * step) in Q8 */
        const c6_sum_t *a = s + k;
        const pair_t *p = area + k;
        OUTPUT(area_i + p->i * half_step + (uint32_t)a[0].i * x + (uint32_t)(((a[1].i - a[0].i) >> 6) * w >> 2),
               area_q + p->q * half_step + (uint32_t)a[0].q * x + (uint32_t)(((a[1].q - a[0].q) >> 6) * w >> 2));
    }

    /* The way to the next group. The inputs lost at a restart had the mean of those behind it. */
    const uint32_t gap = length - regular, to_i = area_i + sum_i * half_step, to_q = area_q + sum_q * half_step;
    int32_t rise_i = behind->sum[0].i, rise_q = behind->sum[0].q;
    if (restart) {
        const int32_t missing = (LOST << 12) / (int32_t)(gap - LOST);
        rise_i += (rise_i >> 6) * missing >> 6;
        rise_q += (rise_q >> 6) * missing >> 6;
    } else {
        rise_i -= (int32_t)at_i;
        rise_q -= (int32_t)at_q;
    }
    rise_i >>= 6;
    rise_q >>= 6;
    if (t < length) {
        curve = 32768u / gap;
        do {
            const uint32_t x = t - regular;
            const int32_t w = (int32_t)(x * x * curve >> 8);
            OUTPUT(to_i + at_i * x + (uint32_t)(rise_i * w >> 2), to_q + at_q * x + (uint32_t)(rise_q * w >> 2));
        } while (t < length);
    }
    uint32_t end_i = to_i + at_i * gap + (uint32_t)(rise_i * (int32_t)gap) * 32u;
    uint32_t end_q = to_q + at_q * gap + (uint32_t)(rise_q * (int32_t)gap) * 32u;
    t -= length;
    if (restart) {
        /* From here on the readings are lower by a constant. So I is lower by a line, taken as 0 at the next output:
         * then it changes only the value before that and the growth. */
        const uint32_t down_i = at_i + ((uint32_t)rise_i << 6) - (uint32_t)behind->sum[0].i;
        const uint32_t down_q = at_q + ((uint32_t)rise_q << 6) - (uint32_t)behind->sum[0].q;
        end_i += down_i * t;
        end_q += down_q * t;
        last_i += down_i * period;
        last_q += down_q * period;
        diff_i -= down_i * period;
        diff_q -= down_q * period;
    }
    f->i = (c6_rail_t){end_i, last_i, diff_i};
    f->q = (c6_rail_t){end_q, last_q, diff_q};
    f->next = t;
    f->end = out;
}

/* Returns how many outputs came from the groups. */
static uint32_t ESPIQ_HOT to_periods(c6_filter_t *f, uint32_t first, int32_t *start, uint32_t *cycles)
{
    uint32_t total = 0;
    f->end = start;
    for (uint32_t g = first; g < first + C6_CHUNK_GROUPS; g++) {
        const c6_group_t *here = C6_RING + g % C6_GROUPS, *behind = C6_RING + (g + 1u) % C6_GROUPS;
        const uint32_t length = ((behind->time - here->time) & 0xffffu) / UNIT;
        if (length > C6_GROUP_MAX / UNIT) {
            *cycles = 0;
            return 0;
        }
        group(f, here, behind, length, (g + 1u) % C6_SEGMENT == 0);
        if ((g - first) % 2u && f->idle) f->idle();
        total += length;
    }
    *cycles = total * UNIT;
    return (uint32_t)(f->end - start) / 2u;
}

/* One halfband, decimating by 2. x holds 4 * side - 2 samples of history, then n new ones. Inlined with a constant
 * table, so the tap loop unrolls. Returns the number of outputs. */
static inline __attribute__((always_inline)) uint32_t halfband(const int16_t *h, uint32_t side, int32_t centre,
                                                               int32_t *x, uint32_t *start, uint32_t n, int32_t *out)
{
    const uint32_t history = 4 * side - 2;
    int32_t *o = out;
    const int32_t *c = x + 2 * (*start + history / 2), *const end = x + 2 * (n + history / 2);
    for (; c < end; c += 4) {
        int32_t i = c[0] * centre + 8192, q = c[1] * centre + 8192;
#pragma GCC unroll 8
        for (uint32_t k = 0; k < side; k++) {
            const int d = 2 * (2 * (int)k + 1);
            i += h[k] * (c[-d] + c[d]);
            q += h[k] * (c[1 - d] + c[1 + d]);
        }
        o[0] = i >> 14;
        o[1] = q >> 14;
        o += 2;
    }
    *start = (uint32_t)(c - end) / 2u;
    const int32_t *from = x + 2 * n;
    for (int32_t *to = x, *const stop = x + 2 * history; to < stop; to += 2, from += 2) {
        to[0] = from[0];
        to[1] = from[1];
    }
    return (uint32_t)(o - out) / 2;
}

uint32_t ESPIQ_HOT c6_filter_run(c6_filter_t *f, uint32_t first, uint32_t *cycles)
{
    const uint32_t period = f->period;
    int32_t *const last_in = f->sharp + 2 * (4 * (f->halfbands > 1u ? SIDE(hb_sharp_28) : SIDE(hb_middle_28)) - 2);
    int32_t *in = f->halfbands > 1u ? f->wide[0] + 2 * (C6_WIDE_TAPS - 1) : last_in;
    uint32_t n = to_periods(f, first, in, cycles);
    for (uint32_t k = 0; k + 1u < f->halfbands; k++) {
        int32_t *const next = k + 2u < f->halfbands ? f->wide[k + 1u] + 2 * (C6_WIDE_TAPS - 1) : last_in;
        n = halfband(hb_wide, SIDE(hb_wide), 8192, f->wide[k], &f->wide_start[k], n, next);
    }
#define LAST(h, g) halfband(h, SIDE(h), CENTRE(g), f->sharp, &f->sharp_start, n, f->out)
    if (f->halfbands > 1u) return period % 60u ? LAST(hb_sharp_25, 25) : LAST(hb_sharp_28, 28.125);
    return period % 60u == 0 ? LAST(hb_middle_28, 28.125) : period == 80u ? LAST(hb_middle_25, 25)
           : period == 96u ? LAST(hb_middle_36, 36) : LAST(hb_middle_39, 39.0625);
#undef LAST
}

static inline int32_t clamp(int32_t v, int32_t limit) { return v < -limit - 1 ? -limit - 1 : v > limit ? limit : v; }

void ESPIQ_HOT c6_filter_convert(const int32_t *in, uint32_t n, uint8_t format, void *dst)
{
    if (format == ESPIQ_FMT_CI8) {
        for (int8_t *o = dst, *const end = o + 2 * n; o < end; o += 2, in += 2) {
            int32_t i = (in[0] + 64) >> 7, q = (in[1] + 64) >> 7;
            if (__builtin_expect(((uint32_t)(i + 128) | (uint32_t)(q + 128)) > 255u, 0)) {
                i = clamp(i, 127);
                q = clamp(q, 127);
            }
            o[0] = (int8_t)i;
            o[1] = (int8_t)q;
        }
    } else {
        for (int16_t *o = dst, *const end = o + 2 * n; o < end;) *o++ = (int16_t)clamp(*in++, 32767);
    }
}
