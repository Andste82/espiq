/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter's filters, in the control task on core 0: samples straight from the blocks of the transport, 4 to 16
 * points per sample into the ring of core 1.
 *
 * Two filters instead of one: the steep one runs at twice the input rate only, and the one that computes every point
 * can then be short. Budget: up to 1.14 M points/s, 210 cycles each, shared with the UART and the protocol. The hot
 * parts lie in RAM.
 */
#include "tx.h"
#include "tx_kernels.h"

#include "filters_tx.h"

#define TAPS      E32_TX_TAPS_1
#define BLOCK     64u                  /* most samples per call of the source */
#define IN_RAIL   (TAPS + BLOCK + 2u)
#define MID_RAIL  (E32_TX_TAPS + 2u * BLOCK + 2u)
_Static_assert(sizeof second_8 / sizeof second_8[0] == 2u * E32_TX_TAPS,
               "gen_filters.py");

static espiq_tx_source_t source;
static uint32_t up;
static int32_t limit;
static bool ci8;
uint32_t e32_tx_least;
static uint32_t taps;                  /* of the first filter: it takes the last ones of the TAPS there are */
static int16_t first[2u * E32_TX_ROW_1(TAPS)] __attribute__((aligned(4)));
static int16_t second[E32_TX_UP_MAX / 2u][E32_TX_ROW] __attribute__((aligned(4)));
/* The samples and the values between the filters: the history first, then the new ones. MAC16 loads aligned pairs, but
 * a window begins anywhere: every rail exists twice, [1] moved by one. */
static int16_t in_i[2][IN_RAIL] __attribute__((aligned(4))), in_q[2][IN_RAIL] __attribute__((aligned(4)));
static int16_t mid_i[2][MID_RAIL] __attribute__((aligned(4))), mid_q[2][MID_RAIL] __attribute__((aligned(4)));

static int16_t mirrored(const int16_t *half, uint32_t all, uint32_t at)
{
    return half[at < all / 2u ? at : all - 1u - at];
}

espiq_err_t e32_tx_filter_start(const espiq_profile_t *p, const espiq_tx_source_t *from, int32_t raw_limit)
{
    const e32_tx_filter_t *f = tx_filters, *const end = tx_filters + sizeof tx_filters / sizeof tx_filters[0];
    while (f < end && (uint64_t)f->rate_num * p->rate_den != (uint64_t)p->rate_num * f->rate_den) f++;
    if (f == end) return ESPIQ_ERR_NOT_SUPPORTED;
    source = *from;
    up = f->up;
    taps = f->taps;
    limit = raw_limit * 64;
    ci8 = from->format == ESPIQ_FMT_CI8;
    e32_tx_cycles = E32_TX_CYCLES;
    e32_tx_steps = f->steps;
    /* Value n of an input: h[n + m j] belongs to the input j before it, m values per input. The oldest comes first. */
    const uint32_t m = up / 2u;
    for (uint32_t n = 0; n < 2; n++)
        for (uint32_t j = 0; j < taps; j++)
            first[n * E32_TX_ROW_1(taps) + taps - j] = mirrored(f->first, 2u * taps, n + 2u * j);
    for (uint32_t n = 0; n < m; n++)
        for (uint32_t j = 0; j < E32_TX_TAPS; j++)
            second[n][E32_TX_TAPS - j] = mirrored(f->second, m * E32_TX_TAPS, n + m * j);
    for (uint32_t s = 0; s < 2; s++) {
        for (uint32_t k = 0; k < IN_RAIL; k++) in_i[s][k] = in_q[s][k] = 0;
        for (uint32_t k = 0; k < MID_RAIL; k++) mid_i[s][k] = mid_q[s][k] = 0;
    }
    atomic_store(&e32_tx_filled, 0u);
    atomic_store(&e32_tx_played, 0u);
    e32_tx_dry = e32_tx_late = 0;
    e32_tx_least = E32_TX_RING;
    return ESPIQ_OK;
}

static inline __attribute__((always_inline)) void put(int16_t *even, int16_t *odd, uint32_t at, int32_t v)
{
    even[at] = odd[at + 1u] = (int16_t)v;
}

/* n samples behind the history, full scale 16384; ci8 at full scale 128. in = NULL: silence. */
static inline __attribute__((always_inline)) void load(const void *in, uint32_t n)
{
    if (!in) {
        for (uint32_t k = TAPS; k < TAPS + n; k++) {
            put(in_i[0], in_i[1], k, 0);
            put(in_q[0], in_q[1], k, 0);
        }
    } else if (ci8) {
        const int8_t *p = in;
        for (uint32_t k = TAPS; k < TAPS + n; k++, p += 2) {
            put(in_i[0], in_i[1], k, p[0] * 128);
            put(in_q[0], in_q[1], k, p[1] * 128);
        }
    } else {
        const int16_t *p = in;
        for (uint32_t k = TAPS; k < TAPS + n; k++, p += 2) {
            put(in_i[0], in_i[1], k, p[0]);
            put(in_q[0], in_q[1], k, p[1]);
        }
    }
}

uint32_t e32_tx_fill(uint32_t points)
{
    uint32_t *const ring = e32_tx_ring;
    const uint32_t half = up / 2u;
    const int32_t top = limit;
    uint32_t filled = atomic_load_explicit(&e32_tx_filled, memory_order_relaxed), done = 0;
    const uint32_t there = filled - atomic_load_explicit(&e32_tx_played, memory_order_acquire);
    if (filled && there < e32_tx_least) e32_tx_least = there;
    for (;;) {
        const uint32_t room = E32_TX_RING - (filled - atomic_load_explicit(&e32_tx_played, memory_order_acquire));
        /* Only whole blocks: every call moves the histories, so a few samples at a time would cost twice the cycles. */
        if (room < BLOCK * up || points - done < BLOCK * up) return done;
        uint32_t n;
        const void *in = source.span(source.ctx, BLOCK, &n);
        load(in, n);
        for (uint32_t k = 0; k < n; k++) {
            const uint32_t from = k + 1u + TAPS - taps, odd = from & 1u;       /* the last samples up to this one */
            const uint32_t at = E32_TX_TAPS + 2u * k;
            /* What lies beyond twice the full scale is cut off here, long after the level's own limit. */
            e32_tx_pair(&in_i[odd][from + odd], &in_q[odd][from + odd], first, &mid_i[0][at], &mid_q[0][at],
                        MID_RAIL + 1u, taps);
        }
        const int32_t gain = *source.gain;
        for (uint32_t k = 0; k < 2u * n; k++) {                /* half divides the ring: no wrap within a call */
            const uint32_t from = k + 1u, odd = from & 1u;
            e32_tx_points(&mid_i[odd][from + odd], &mid_q[odd][from + odd], second[0], half, gain, top,
                          ring + (filled & (E32_TX_RING - 1u)));
            filled += half;
        }
        atomic_store_explicit(&e32_tx_filled, filled, memory_order_release);
        done += n * up;
        for (uint32_t k = 0; k < TAPS; k++) {
            put(in_i[0], in_i[1], k, in_i[0][n + k]);
            put(in_q[0], in_q[1], k, in_q[0][n + k]);
        }
        for (uint32_t k = 0; k < E32_TX_TAPS; k++) {
            put(mid_i[0], mid_i[1], k, mid_i[0][2u * n + k]);
            put(mid_q[0], mid_q[1], k, mid_q[0][2u * n + k]);
        }
    }
}

uint32_t e32_tx_latency(void) { return (E32_TX_RING + up - 1u) / up + TAPS + E32_TX_TAPS / 2u + 1u; }
