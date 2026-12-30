/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The filter of the transmitter, in the control task on core 1: from the rate of the stream up to 16 or 20 MSa/s with
 * the vector unit. The first stage is the sharp halfband. Where the ratio has a factor of 3, a filter for that comes
 * next. The others are wide halfbands. Every stage asks the one before it for its input.
 */
#include <string.h>

#include "espiq/platform.h"
#include "halfband.h"
#include "preload.h"
#include "tx.h"

#define STAGES     9u
#define PAST       S31_HB_SHARP_PAST
#define AHEAD      1024u               /* bytes to load in advance */
#define THIRD_PAST 5u                  /* samples of history of the filter times 3 */

typedef struct {
    int16_t *in, *out;                 /* PAST + block samples; what comes out, not in the last stage */
    uint32_t block, made;              /* samples in and out at a time */
    uint32_t left;                     /* samples of out that nobody has taken yet */
} stage_t;
static stage_t stage[STAGES];
static uint32_t stages, third;         /* number of the stage times 3; 0: none */
static const espiq_tx_source_t *from;
static uint32_t loaded;                /* number of the piece of PSRAM that was read last */
/* Samples into the last stage at a time, half as many into the one before it, and so on down to LEAST. Large
 * blocks cost less around the filters, and the last stages have most of the work. */
#define MOST  128u
#define LEAST 32u

/* Between two inputs lie two outputs: taps at the distances 1, 4, 7 and 2, 5, 8 thirds. Pass band 0.2, stop band from
 * 0.8 of the input rate on, 62 dB. Q14 */
static inline __attribute__((always_inline)) int32_t tap(const int16_t *x)
{
    return (13155 * x[0] + 6006 * x[2] - 2057 * x[-2] - 1224 * x[4] + 351 * x[-4] + 158 * x[6]) >> 14;
}

static inline __attribute__((always_inline)) int32_t tap_back(const int16_t *x)
{
    return (13155 * x[2] + 6006 * x[0] - 2057 * x[4] - 1224 * x[-2] + 351 * x[6] + 158 * x[-4]) >> 14;
}

static void ESPIQ_HOT times3(const int16_t *x, int16_t *out, uint32_t n)
{
    x += 4;                            /* the third one of the history */
    for (uint32_t k = 0; k < n; k++, x += 2, out += 6) {
        out[0] = x[0];
        out[1] = x[1];
        out[2] = (int16_t)tap(x);
        out[3] = (int16_t)tap(x + 1);
        out[4] = (int16_t)tap_back(x);
        out[5] = (int16_t)tap_back(x + 1);
    }
}

/* The next samples of the stream times the gain: raw times 16, which leaves room for what the filters overshoot. */
static void ESPIQ_HOT fetch(int16_t *out, uint32_t n)
{
    static _Alignas(16) int8_t bytes[2u * MOST];
    const bool ci8 = from->format == ESPIQ_FMT_CI8;
    const uint32_t size = ci8 ? 2u : 4u;
    uint8_t *to = ci8 ? (uint8_t *)bytes : (uint8_t *)out;
    for (uint32_t left = n, k; left; left -= k, to += k * size) {
        const void *p = from->span(from->ctx, left, &k);
        if (p) {
            /* The samples lie one behind the other in a slot of the USB driver. */
            const uint32_t piece = (uint32_t)(uintptr_t)p / AHEAD;
            if (piece != loaded) s31_preload((const uint8_t *)p + AHEAD, AHEAD);
            loaded = piece;
            memcpy(to, p, k * size);
        } else {
            memset(to, 0, k * size);
        }
    }
    const int16_t gain = (int16_t)*from->gain;             /* at most 19200, for 300 raw */
    if (ci8) s31_widen(bytes, out, n / 8u);
    s31_gain(out, out, n / 4u, &gain, ci8 ? 17u : 16u);
}

static uint32_t past_of(uint32_t k) { return !k ? S31_HB_SHARP_PAST : k == third ? THIRD_PAST : S31_HB_WIDE_PAST; }

/* One block through stage k. The last stage writes the finished samples. */
static void ESPIQ_HOT run(uint32_t k, int16_t *out)
{
    stage_t *s = &stage[k];
    const bool last = k + 1u == stages;
    const uint32_t past = 2u * past_of(k), n = s->block;
    memcpy(s->in, s->in + 2u * n, past * sizeof(int16_t));
    if (!k) {
        fetch(s->in + past, n);
    } else {
        stage_t *b = &stage[k - 1u];
        if (!b->left) run(k - 1u, b->out);
        memcpy(s->in + past, b->out + 2u * (b->made - b->left), 2u * n * sizeof(int16_t));
        b->left -= n;
    }
    s->left = s->made;
    if (!k) (last ? s31_up_sharp_loud : s31_up_sharp)(s->in, out, n / 4u);
    else if (k == third) times3(s->in, out, n);
    else (last ? s31_up_wide_loud : s31_up_wide)(s->in, out, n / 4u);
}

void s31_tx_filter_start(const espiq_profile_t *p, const espiq_tx_source_t *source)
{
    const uint32_t up = (uint32_t)((uint64_t)p->native_hz * p->rate_den / p->rate_num);
    third = up % 3u ? 0 : 1u;
    stages = p->halfbands + third;
    from = source;
    memset(s31_work, 0, sizeof s31_work);
    int16_t *room = (int16_t *)(void *)s31_work;
    for (uint32_t k = stages, block = MOST; k--; block = block > LEAST ? block / 2u : LEAST) {
        const uint32_t made = (third && k == third ? 3u : 2u) * block;
        stage[k] = (stage_t){.in = room, .block = block, .made = made};
        room += 2u * (PAST + block);
        if (k + 1u == stages) continue;
        stage[k].out = room;
        room += 2u * made;
    }
}
_Static_assert(MOST == 4u * LEAST && sizeof s31_work >= 4u * (STAGES * PAST + 5u * MOST / 2u +
                                                              (STAGES - 2u) * 3u * LEAST + LEAST), "the stages");

/* The next half of the ring. */
void ESPIQ_HOT s31_tx_filter(uint32_t *half)
{
    for (uint32_t k = 0; k < S31_HALF; k += 2u * MOST) run(stages - 1u, (int16_t *)(void *)(half + k));
}
