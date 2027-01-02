/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter's side of the control task on core 0: path, level, watchdog, loops, and the samples for the stream
 * that core 1 plays (tx_loop.c). Facts: docs/HARDWARE-ACCESS-ESP32S3.md §10. */
#include <string.h>

#include "tx.h"

#include "engine_hw.h"
#include "espiq/dsp.h"
#include "filters_tx.h"
#include "kernels.h"
#include "s3.h"
#ifndef ESP_PLATFORM
void espiq_watchdog_start(uint32_t ms, int domain);
void espiq_watchdog_feed(void);
void espiq_watchdog_stop(void);
enum { ESPIQ_RESET_SYSTEM };
#endif

#define RAW_FULL       200             /* §10.4 */
#define RAW_LIMIT      511
#define WATCHDOG_MS    1500u
#define STOP_LIMIT_US  3000u
#define PREBUF_MIN     1536u           /* the ring, and a frame of 512 */
#define SILENT_WORDS   1024u           /* behind a loop with repeats that fits as a whole: then their number is exact */
#define STOP_WORDS     512u            /* this far into the silence */

_Static_assert(sizeof(s3_tx_work_t) <= S3_WORK_BYTES, "S3_WORK_BYTES");
uint32_t s3_tx_up, s3_tx_line, s3_tx_n, s3_tx_words;
uint64_t s3_tx_length;
bool s3_tx_fast;
_Atomic uint32_t s3_tx_filled, s3_tx_taken, s3_tx_beat, s3_tx_bank;
_Atomic bool s3_tx_swap;
espiq_tx_stats_t s3_tx_stats;
static espiq_tx_source_t source;
static bool chain_on, streaming, looping, repeating;
static uint32_t beat_seen;

static void tx_off(void)
{
    if (s3_core1_busy()) s3_core1_join(STOP_LIMIT_US);
    s3_hw_stop();
    streaming = looping = repeating = false;
    if (!chain_on) return;
    s3_receiver_on();
    chain_on = false;
    espiq_watchdog_stop();
}

static espiq_err_t tx_on(const espiq_profile_t *p, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)p;
    tx_off();
    espiq_watchdog_start(WATCHDOG_MS, ESPIQ_RESET_SYSTEM);       /* §10.7: enough, and USB stays connected */
    chain_on = true;
    s3_tx_silence(1);                  /* until the samples are there; a loop is written to bank 0 */
    const espiq_err_t e = s3_transmitter_on(hz, corr_ppb, actual_hz);
    if (e != ESPIQ_OK) tx_off();
    return e;
}

/* ---------- loops ---------- */

static uint32_t *loop_buffer(void)
{
    if (!looping) return s3_hw_bank(0);
    while (repeating && s3_core1_busy() && atomic_load_explicit(&s3_tx_swap, memory_order_acquire)) { }  /* 1 ms */
    return s3_hw_bank(atomic_load_explicit(&s3_tx_bank, memory_order_relaxed) ^ 1u);
}

/* A loop with repeats that fits into a bank as a whole lies there as a whole, with silence behind it. */
static void unroll(uint32_t *buffer, uint32_t n)
{
    if (s3_tx_words == n) return;
    const uint32_t all = s3_tx_words - SILENT_WORDS;
    for (uint32_t at = n; at < all; at += n) memcpy(buffer + at, buffer, n * sizeof *buffer);
    memset(buffer + all, 0, SILENT_WORDS * sizeof *buffer);
}

static espiq_err_t loop_play(const espiq_profile_t *p, uint32_t n, uint32_t repeats)
{
    if (n < 2 || n > S3_PLAY_MAX) return ESPIQ_ERR_ARG;
    if (looping) {                     /* the other bank holds the new content; the place goes on */
        uint32_t *const other = loop_buffer();
        unroll(other, n);
        if (repeating) {
            atomic_store_explicit(&s3_tx_swap, true, memory_order_release);
            return ESPIQ_OK;
        }
        const uint32_t bank = atomic_load_explicit(&s3_tx_bank, memory_order_relaxed) ^ 1u;
        s3_hw_owner(S3_OWNER_BOTH);
        s3_hw_owner(bank ? S3_OWNER_1 : S3_OWNER_0);
        atomic_store_explicit(&s3_tx_bank, bank, memory_order_relaxed);
        return ESPIQ_OK;
    }
    if (s3_core1_busy()) return ESPIQ_ERR_STATE;
    atomic_store(&s3_tx_bank, 0u);
    atomic_store(&s3_tx_swap, false);
    s3_tx_words = n;
    s3_tx_length = (uint64_t)n * repeats;
    s3_tx_fast = p->native_hz == 80000000u;
    if (repeats && s3_tx_length + SILENT_WORDS <= S3_PLAY_MAX) {
        s3_tx_words = (uint32_t)s3_tx_length + SILENT_WORDS;
        s3_tx_length += STOP_WORDS;
    }
    unroll(s3_hw_bank(0), n);
    looping = true;
    repeating = repeats != 0;
    s3_hw_stop();                      /* the silence of tx_on() */
    s3_hw_owner(S3_OWNER_0);
    if (repeating) s3_core1_run(s3_tx_repeat);
    else s3_hw_play(n, s3_tx_fast);
    return ESPIQ_OK;
}

static bool loop_done(void) { return repeating && !s3_core1_busy(); }

/* ---------- streams ---------- */

static inline __attribute__((always_inline)) int16_t scaled(int32_t v, int32_t gain)
{
    const int32_t top = RAW_LIMIT * S3_TX_SCALE;
    v = v * gain >> 14;                /* espiq_tx_gain(): v * gain >> 4 is raw * 2^16 */
    return (int16_t)(v > top ? top : v < -top ? -top : v);
}

static void convert(const void *in, uint32_t n, int16_t *i, int16_t *q)
{
    const int32_t gain = *source.gain;
    if (!in) {
        memset(i, 0, n * sizeof *i);
        memset(q, 0, n * sizeof *q);
    } else if (source.format == ESPIQ_FMT_CI8) {
        for (const int8_t *p = in; n; n--, p += 2) {
            *i++ = scaled(p[0] * 128, gain);
            *q++ = scaled(p[1] * 128, gain);
        }
    } else {
        for (const int16_t *p = in; n; n--, p += 2) {
            *i++ = scaled(p[0], gain);
            *q++ = scaled(p[1], gain);
        }
    }
}

static void fill_ring(void)
{
    s3_tx_work_t *const w = (s3_tx_work_t *)(void *)s3_work;
    uint32_t filled = atomic_load_explicit(&s3_tx_filled, memory_order_relaxed);
    for (;;) {
        const uint32_t room = S3_TX_RING - (filled - atomic_load_explicit(&s3_tx_taken, memory_order_acquire));
        if (!room) return;
        const uint32_t at = filled & (S3_TX_RING - 1u), straight = S3_TX_RING - at;
        uint32_t n;
        const void *in = source.span(source.ctx, room < straight ? room : straight, &n);
        convert(in, n, w->ring[0] + at, w->ring[1] + at);
        filled += n;
        atomic_store_explicit(&s3_tx_filled, filled, memory_order_release);
    }
}

/* While core 1 plays, the watchdog lives on its beat: if either core hangs, the transmitter goes off. */
static void tx_feed(void)
{
    const uint32_t beat = atomic_load(&s3_tx_beat);
    if (!s3_core1_busy() || beat != beat_seen) espiq_watchdog_feed();
    beat_seen = beat;
    if (streaming) fill_ring();
}

static espiq_err_t stream_start(const espiq_profile_t *p, const espiq_tx_source_t *from, uint32_t *latency)
{
    const s3_tx_filter_t *f = tx_filters, *const end = tx_filters + sizeof tx_filters / sizeof tx_filters[0];
    while (f < end && (uint64_t)p->rate_num * f->up * f->line != (uint64_t)40000000u * p->rate_den) f++;
    if (f == end) return ESPIQ_ERR_NOT_SUPPORTED;
    if (s3_core1_busy()) return ESPIQ_ERR_STATE;
    source = *from;
    s3_tx_up = f->up;
    s3_tx_line = f->line;
    s3_tx_n = f->n;
    s3_tx_work_t *const w = (s3_tx_work_t *)(void *)s3_work;
    memset(w, 0, sizeof *w);
    memcpy(w->points, f->points, f->up * S3_TX_TAPS * sizeof w->points[0]);
    s3_ramp_table(w->line, f->line / 4u);
    atomic_store(&s3_tx_filled, 0u);
    atomic_store(&s3_tx_taken, 0u);
    s3_tx_stats = (espiq_tx_stats_t){.margin_min = INT32_MAX};
    fill_ring();
    *latency = S3_TX_RING + S3_TX_TAPS + 2u * f->n;
    streaming = true;
    s3_core1_run(s3_tx_loop);
    return ESPIQ_OK;
}

const espiq_tx_engine_t s3_tx_engine = {
    .raw_full = RAW_FULL,
    .raw_limit = RAW_LIMIT,
    .prebuf_min = PREBUF_MIN,
    .power = s3_transmitter_level,
    .on = tx_on,
    .off = tx_off,
    .feed = tx_feed,
    .loop_buffer = loop_buffer,
    .loop_play = loop_play,
    .loop_done = loop_done,
    .stream_start = stream_start,
    .stats = &s3_tx_stats,
};
