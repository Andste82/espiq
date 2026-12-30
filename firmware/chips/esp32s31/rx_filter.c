/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The filter for the fast rates of the receiver, in the control task on core 1: up to four halfbands with the vector
 * unit. Core 0 puts the raw samples into a ring of two halves, here they become blocks for the transport.
 */
#include <string.h>

#include "espiq/platform.h"
#include "halfband.h"
#include "preload.h"
#include "rx.h"

#define CHUNK 256u                     /* raw samples at a time */

s31_rx_ring_t s31_rx_ring;

static uint32_t stages, bytes, frame;
/* The last stage is the sharp halfband. The first one reads the ring; here is the input of the others, split like that,
 * with the history in front. */
typedef struct {
    int16_t side[S31_RX_STAGES - 1u][2u * S31_HB_SHARP_PAST + CHUNK / 2u];
    int16_t centre[S31_RX_STAGES - 1u][2u * S31_HB_SHARP_PAST + CHUNK / 2u];
    int16_t out[CHUNK];                      /* output of a stage */
} filter_t;
_Static_assert(sizeof s31_work >= sizeof(filter_t), "the filter");
#define fir ((filter_t *)(void *)s31_work)
static espiq_block_t *block;                 /* the open one */
static uint32_t at;                          /* raw samples of the half at tail that are used up */
static uint32_t expected, rest, next;        /* raw index; raw samples behind the last sample; index of the next one */
static uint16_t number;

void s31_rx_filter_start(uint32_t halfbands, uint32_t frame_samples, uint8_t format)
{
    memset(fir, 0, sizeof *fir);
    memset(&s31_rx_ring, 0, sizeof s31_rx_ring);
    stages = halfbands;
    frame = frame_samples;
    bytes = format == ESPIQ_FMT_CI8 ? 2u : 4u;
    block = NULL;
    at = expected = rest = next = 0;
    number = 0;
}

/* CHUNK raw samples from sample number from of a half on. */
static const int16_t *ESPIQ_HOT filter(uint32_t half, uint32_t from)
{
    const int16_t *side = (const int16_t *)(const void *)(s31_rx_part(half, 0) + from / 2u);
    const int16_t *centre = (const int16_t *)(const void *)(s31_rx_part(half, 1) + from / 2u);
    int16_t *work = fir->out;
    uint32_t n = CHUNK / 2u;                 /* outputs of the stage */
    for (uint32_t k = 0;; n /= 2u) {
        /* Raw samples come times 64. Half of that is ci16 already, and leaves room for what the filters overshoot. */
        const uint32_t shift = k ? 14u : 15u;
        if (++k == stages) {
            s31_hb_sharp(side - 2u * S31_HB_SHARP_PAST, centre - 2u * S31_HB_SHARP_PAST, work, n / 4u, shift);
            break;
        }
        s31_hb_wide(side - 2u * S31_HB_WIDE_PAST, centre - 2u * S31_HB_WIDE_PAST, work, n / 4u, shift);
        /* The input of the next stage lies behind its history, the end of the last input. */
        const uint32_t past = 2u * (k + 1u == stages ? S31_HB_SHARP_PAST : S31_HB_WIDE_PAST);
        int16_t *next_side = fir->side[k - 1u], *next_centre = fir->centre[k - 1u];
        memcpy(next_side, next_side + n, past * sizeof(int16_t));
        memcpy(next_centre, next_centre + n, past * sizeof(int16_t));
        side = next_side + past;
        centre = next_centre + past;
        s31_hb_split(work, next_side + past, next_centre + past, n / 8u);
    }
    if (bytes == 2u) s31_ci8(work, (int8_t *)work, n / 8u);
    return work;
}

/* The end of a half is the history of the next one. */
static void ESPIQ_HOT carry_over(uint32_t half)
{
    for (uint32_t part = 0; part < 2u; part++)
        memcpy(s31_rx_part((half + 1u) % S31_RX_HALVES, part) - S31_RX_PAST,
               s31_rx_part(half, part) + S31_HALF / 2u - S31_RX_PAST, S31_RX_PAST * sizeof(uint32_t));
}

/* The next block, with its cache lines. Early: the preload unit is idle now, later it loads what USB sends next. */
static void ESPIQ_HOT open_block(void)
{
    block = espiq_spsc_take(&s31_rx_empty);
    if (!block) return;
    block->n = 0;
    s31_claim(block + 1, frame * bytes);
}

static espiq_block_t *ESPIQ_HOT finish_block(void)
{
    espiq_block_t *b = block;
    open_block();
    return b;
}

/* The next full block, or one that a gap has cut off. */
espiq_block_t *ESPIQ_HOT s31_rx_filter_take(void)
{
    const uint32_t made = CHUNK >> stages;
    for (uint32_t tail; tail = atomic_load_explicit(&s31_rx_ring.tail, memory_order_relaxed),
                        tail != atomic_load_explicit(&s31_rx_ring.head, memory_order_acquire);) {
        const uint32_t k = tail % S31_RX_HALVES;
        if (!at && (s31_rx_ring.half[k].index != expected || s31_rx_ring.half[k].number != number)) {
            if (block && block->n) return finish_block();
            const uint64_t lost = (uint64_t)rest + (s31_rx_ring.half[k].index - expected);
            next += (uint32_t)(lost >> stages);
            rest = (uint32_t)lost & ((1u << stages) - 1u);
            expected = s31_rx_ring.half[k].index;
            number = s31_rx_ring.half[k].number;
        }
        if (!block) open_block();
        const int16_t *out = filter(k, at);
        if (block) {
            if (!block->n) {
                block->index = next;
                block->first = number;
            }
            memcpy((uint8_t *)(block + 1) + block->n * bytes, out, made * bytes);
            block->n = (uint16_t)(block->n + made);
        }                                    /* without a block they are lost, the index runs on */
        next += made;
        at += CHUNK;
        if (at == S31_HALF) {
            at = 0;
            expected += S31_HALF;
            carry_over(k);
            atomic_store_explicit(&s31_rx_ring.tail, tail + 1u, memory_order_release);
        }
        if (block && block->n == frame) return finish_block();
    }
    return NULL;
}

espiq_block_t *s31_rx_filter_reclaim(void)
{
    espiq_block_t *b = block;
    block = NULL;
    return b;
}
