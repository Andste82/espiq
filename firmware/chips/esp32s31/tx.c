/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 transmit engine, the side of the control task on core 1 (docs/HARDWARE-ACCESS-ESP32S31.md §5): switches
 * the transmitter, starts loops, and supplies the loop on core 0 (tx_loop.c) with the samples of a stream.
 */
#include "tx.h"

#include <string.h>

#include "espiq/dsp.h"
#include "espiq/platform.h"
#include "phy_private.h"
#include "s31.h"

#define RAW_FULL       300           /* linear up to here (§5.7) */
#define RAW_LIMIT      511           /* all the converter has */
#define WATCHDOG_MS    1500u
#define BASEBAND       0u            /* §5.7: more only distorts */

#define LEAD           (S31_TX_BUFFERS * S31_HALF)
#define RING           (2u * S31_HALF)
#define SILENT_WORDS   1024u         /* behind a loop with repeats that fits as a whole: then their number is exact */
#define STOP_WORDS     256u          /* this far into the silence */

_Static_assert(sizeof s31_tx.buffer >= S31_PLAY_MAX * sizeof(uint32_t), "the new content of a loop");

static bool on, streaming, looping, repeating;
static espiq_tx_source_t source;
static int32_t gain;                 /* of the table in use */
_Alignas(16) uint8_t s31_work[S31_WORK_BYTES];
#define tables ((s31_tx_table_t *)(void *)s31_work)
_Static_assert(sizeof s31_work >= 2u * sizeof(s31_tx_table_t), "two tables");

/* ---------- transmitter (§5.1) ---------- */

static void s31_tx_off(void)
{
    if (!on) return;
    s31_tx.end = true;
    while (s31_core0_busy()) { }     /* if it does not end, only the watchdog helps */
    streaming = looping = repeating = false;
    s31_tx_mute();
    /* The order matters: the transmitter off and the receiver on before phy_pbus_workmode(). */
    phy_pbus_debugmode();
    phy_pbus_xpd_tx_off();
    phy_set_txclk_en(0);
    phy_pbus_xpd_rx_on(1);
    phy_set_rxclk_en(1);
    phy_pbus_workmode();
    on = false;
    espiq_watchdog_stop();
}

/* Samples of the converter per sample of the stream. */
static uint32_t up_of(const espiq_profile_t *p)
{
    return (uint32_t)((uint64_t)p->native_hz * p->rate_den / p->rate_num);
}

static espiq_err_t s31_tx_on(const espiq_profile_t *p, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    s31_tx_off();
    espiq_watchdog_start(WATCHDOG_MS, ESPIQ_RESET_RTC);
    on = true;
    s31_tx_mute();
    const espiq_err_t e = s31_tune(ESPIQ_SID_TX, hz, corr_ppb, actual_hz);
    if (e != ESPIQ_OK) return e;
    reg_set(S31_TX_TONE_I_REG, S31_TX_TONE, 0);
    reg_set(S31_TX_TONE_Q_REG, S31_TX_TONE, 0);
    phy_pbus_debugmode();
    phy_pbus_xpd_tx_on(0, BASEBAND);
    const uint8_t *dco = phy_param + S31_PHY_TX_DCO + 8u * phy_txbbgain_to_index(BASEBAND);
    phy_pbus_set_dco((const uint16_t *)(const void *)dco);
    phy_dac_rate_set(0);
    phy_set_txclk_en(1);
    phy_set_rxclk_en(0);
    reg_set(S31_TX_FRONT_REG, S31_TX_FRONT_RX, 0);
    reg_set(S31_TX_IQ_REG, S31_TX_IQ_MASK, S31_TX_IQ_ON | (phy_param[S31_PHY_TX_IQ] & 0x7fu) << 6 |
                                               (phy_param[S31_PHY_TX_IQ + 1u] & 0x3fu));
    s31_filter_for(p->native_hz);
    s31_tx.end = false;
    s31_tx.filtered = p->halfbands != 0;
    s31_tx_engine.prebuf_min = (LEAD + 2u * RING) / up_of(p) + (s31_tx.filtered ? S31_TX_FILTER_DELAY : 0u);
    s31_tx.cycles = ESPIQ_CYCLES_PER_MS * 1000u / p->native_hz;
    return s31_set_rate(p->native_hz) ? ESPIQ_OK : ESPIQ_ERR_ARG;
}

/* §5.7: the settings of the output stage that are of use, and their level over the lowest one. */
static const struct { uint8_t setting; uint16_t cdb; } stages[] = {
    {0, 0}, {1, 570}, {2, 930}, {3, 1190}, {4, 1420}, {6, 1680}, {12, 1980}, {20, 2270}, {28, 2530},
    {30, 2780}, {31, 2900}, {39, 3060}, {47, 3270}, {55, 3390}, {63, S31_TX_MOST_CDB}};

/* The lowest stage that reaches the level: it distorts least. The samples follow about 1 ms later. */
static int32_t s31_tx_power(int32_t cdb)
{
    uint32_t k = 0;
    while (k < sizeof stages / sizeof stages[0] - 1u && stages[k].cdb < cdb) k++;
    phy_pbus_force_test(S31_PBUS_PA, S31_PBUS_PA_ON + stages[k].setting);
    return cdb - stages[k].cdb;
}

/* ---------- loop (§5.3) ---------- */

/* Always plays from group A: data of the ROM lies in group B (§2.3). New content waits in the buffers for streams. */
static uint32_t *s31_loop_buffer(void)
{
    return looping ? (uint32_t *)(void *)s31_tx.buffer : (uint32_t *)S31_GROUP_A;
}

/* The engine plays the new content from group B while it comes into group A; its place in the loop goes on. */
static void ESPIQ_HOT exchange(uint32_t n)
{
    const uint32_t *from = (const uint32_t *)(const void *)s31_tx.buffer;
    memcpy((void *)S31_GROUP_B, from, n * sizeof *from);
    const uint32_t state = espiq_irq_mask();
    s31_tx_gate(S31_GATE_B);
    for (const uint32_t t = espiq_cycles(); espiq_cycles() - t < S31_GATE_CYCLES;) { }
    memcpy((void *)S31_GROUP_A, from, n * sizeof *from);
    s31_tx_gate(S31_GATE_A);
    espiq_irq_restore(state);
}

static espiq_err_t s31_loop_play(const espiq_profile_t *p, uint32_t n, uint32_t repeats)
{
    if (n < 2 || n > p->max_samples) return ESPIQ_ERR_ARG;
    if (looping) {
        exchange(n);
        return ESPIQ_OK;
    }
    uint32_t *buffer = (uint32_t *)S31_GROUP_A;
    s31_tx.words = n;
    s31_tx.length = (uint64_t)n * repeats;
    if (repeats && s31_tx.length + SILENT_WORDS <= S31_PLAY_MAX) {
        const uint32_t all = (uint32_t)s31_tx.length;
        for (uint32_t at = n; at < all; at += n) memcpy(buffer + at, buffer, n * sizeof *buffer);
        memset(buffer + all, 0, SILENT_WORDS * sizeof *buffer);
        s31_tx.words = all + SILENT_WORDS;
        s31_tx.length += STOP_WORDS;
    }
    looping = true;
    repeating = repeats != 0;
    if (repeating) return s31_core0_run(s31_tx_repeat_loop) ? ESPIQ_OK : ESPIQ_ERR_NO_RESOURCE;
    s31_tx_play(S31_GATE_A, n);
    return ESPIQ_OK;
}

static bool s31_loop_done(void) { return repeating && !s31_core0_busy(); }

/* ---------- continuous (§5.5) ---------- */

/* A table for the gain of now, once the loop has left the other one. */
static void follow_gain(void)
{
    const int32_t wanted = *source.gain;
    const s31_tx_table_t *used = atomic_load_explicit(&s31_tx.table, memory_order_relaxed);
    if (wanted == gain || used != atomic_load_explicit(&s31_tx.table_used, memory_order_acquire)) return;
    s31_tx_table_t *t = &tables[used == &tables[0]];
    for (uint32_t k = 0; k < 256; k++) {
        const int8_t both[2] = {(int8_t)k, 0};
        espiq_tx_raw(both, ESPIQ_FMT_CI8, 1, wanted, RAW_LIMIT, &t->i[k]);
        t->q[k] = t->i[k] << 10;
    }
    gain = wanted;
    atomic_store_explicit(&s31_tx.table, t, memory_order_release);
}

static void fill_buffers(void)
{
    uint32_t head = atomic_load_explicit(&s31_tx.head, memory_order_relaxed);
    const uint32_t buffers = s31_tx.filtered ? S31_TX_BUFFERS / 2u : S31_TX_BUFFERS;
    while (head - atomic_load_explicit(&s31_tx.tail, memory_order_acquire) < buffers) {
        uint8_t *to = s31_tx.buffer[head % buffers * (S31_TX_BUFFERS / buffers)];
        if (s31_tx.filtered) s31_tx_filter((uint32_t *)(void *)to);
        else for (uint32_t left = S31_HALF, k; left; left -= k, to += 2u * k) {
            const void *from = source.span(source.ctx, left, &k);
            if (from) memcpy(to, from, 2u * k);
            else memset(to, 0, 2u * k);
        }
        atomic_store_explicit(&s31_tx.head, ++head, memory_order_release);
    }
}

static void s31_tx_feed(void)
{
    espiq_watchdog_feed();
    if (!streaming) return;
    if (!s31_tx.filtered) follow_gain();
    fill_buffers();
}

static espiq_err_t s31_stream_start(const espiq_profile_t *p, const espiq_tx_source_t *s, uint32_t *latency)
{
    source = *s;
    if (source.format == ESPIQ_FMT_CI10) s31_tx.filtered = true;
    if (!s31_tx.filtered && source.format != ESPIQ_FMT_CI8) return ESPIQ_ERR_NOT_SUPPORTED;
    s31_tx.head = s31_tx.tail = 0;
    s31_tx.table = s31_tx.table_used = &tables[1];
    if (s31_tx.filtered) {
        s31_tx_filter_start(p, &source);
    } else {
        gain = ~*source.gain;
        follow_gain();
    }
    fill_buffers();
    streaming = true;
    *latency = (LEAD + RING) / up_of(p) + (s31_tx.filtered ? S31_TX_FILTER_DELAY : 0u);
    return s31_core0_run(s31_tx_stream_loop) ? ESPIQ_OK : ESPIQ_ERR_NO_RESOURCE;
}

espiq_tx_engine_t s31_tx_engine = {
    .raw_full = RAW_FULL,
    .raw_limit = RAW_LIMIT,
    .power = s31_tx_power,
    .on = s31_tx_on,
    .off = s31_tx_off,
    .feed = s31_tx_feed,
    .loop_buffer = s31_loop_buffer,
    .loop_play = s31_loop_play,
    .loop_done = s31_loop_done,
    .stream_start = s31_stream_start,
    .stats = &s31_tx_stats,
};
