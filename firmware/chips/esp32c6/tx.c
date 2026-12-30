/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C6 TX engine (docs/HARDWARE-ACCESS-ESP32C6.md §10): the playback engine reads raw words from the start of one
 * of the two blocks and starts again at the end of the buffer.
 *
 * Loop: one buffer, no CPU at all.
 * Continuous: the engine goes round a ring that exists in both blocks. It reads one of them while the CPU writes what
 * comes next into the other; then the blocks change places. Around the hand-off both hold the same words, so it may
 * happen anywhere in that overlap and leaves no trace. A timer interrupt does it.
 */
#include <string.h>

#include "c6.h"
#include "chip_regs.h"
#include "driver/gptimer.h"
#include "esp_heap_caps.h"
#include "esp_phy_cert_test.h"
#include "espiq/dsp.h"
#include "espiq/platform.h"
#include "phy_private.h"
#include "tx_filter.h"

#define RAW_FULL       150           /* linear up to 300: the filter may overshoot (§10.2) */
#define RAW_LIMIT      200
#define WATCHDOG_MS    1500u
#define TIMER_HZ       40000000u     /* one tick per word at 40 MSa/s */
#define CYCLES_PER_WORD (ESPIQ_CYCLES_PER_MS / 40000u)
/* The engine cannot count, so a timer stops it. Repeats that fit are written one behind the other with silence at the
 * end, and the timer strikes there: then their number is exact. */
#define SILENT_WORDS   2048u         /* 26 us at 80 MSa/s */
#define STOP_WORDS     512u          /* this far into the silence */

#define OVERLAP_WORDS  896u          /* at least; 22 us */
#define OVERLAP_MOST   1920u         /* one sample at 20.8 kSa/s */
#define EARLY_WORDS    64u           /* the hand-off is due this far into the overlap: it only ever comes later */
#define FAST_WORDS     160u          /* per sample: up to here c6_tx_fast(), ci8 only */

static gptimer_handle_t timer;
static bool timer_on, chain_on, loop_playing;
static volatile bool loop_over;
static uint32_t bank;                /* the one the engine reads */
static espiq_tx_stats_t tx_stats;

static struct {
    espiq_tx_source_t source;
    uint32_t sample_words;
    uint32_t ring, overlap, segment; /* in samples; ring = segment + overlap */
    uint32_t at;                     /* sample position in the ring that is written next */
    uint64_t alarm;                  /* the next hand-off, in ticks */
    uint32_t t_last;                 /* cycle count at the last interrupt */
    int64_t lead;                    /* cycles until the engine reaches the end of what is written */
    bool stream;
    c6_tx_filter_t filter;
    c6_tx_wide_t wide;
} st;
/* OVERLAP_MOST words: the end of the last segment, for the other block. On the heap, because there is no room for it in
 * front of the blocks. */
static uint32_t *shared;

static inline uint32_t *bank_words(uint32_t b) { return (uint32_t *)(b ? C6_BLOCK2_START : C6_BLOCK1_START); }
static inline uint32_t owner_of(uint32_t b) { return b ? C6_OWNER_BLOCK2 : C6_OWNER_BLOCK1; }

static inline void set_owner(uint32_t owner)
{
    __asm__ volatile("fence rw,rw" ::: "memory");      /* the CPU's last stores first */
    reg_set(C6_SRAM_OWNER_REG, C6_OWNER_MASK, owner);
    (void)reg_read(C6_SRAM_OWNER_REG);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

/* ---------- transmitter ---------- */

static void timer_stop(void)
{
    if (timer_on) gptimer_stop(timer);
    timer_on = false;
}

static void c6_tx_off(void)
{
    timer_stop();
    reg_write(C6_PLAY_REG, 0);
    set_owner(0);
    loop_playing = false;
    if (!chain_on) return;
    chain_on = false;
    esp_phy_wifi_tx_tone(0, C6_SETUP_CHANNEL_MHZ, C6_TX_BACKOFF);
    espiq_watchdog_stop();
}

/* §10.1: the vendor's test tone switches the chain on; without the tone the DAC follows the playback engine. */
static espiq_err_t c6_tx_on(const espiq_profile_t *p, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)p;
    c6_tx_off();
    espiq_watchdog_start(WATCHDOG_MS, ESPIQ_RESET_SYSTEM);
    chain_on = true;
    c6_lo_t lo;
    c6_lo(hz, corr_ppb, &lo, actual_hz);
    c6_pll_divider(false);
    esp_phy_wifi_tx_tone(1, C6_SETUP_CHANNEL_MHZ, C6_TX_BACKOFF);
    reg_set(C6_TX_TONE_I_REG, C6_TX_TONE, 0);
    reg_set(C6_TX_TONE_Q_REG, C6_TX_TONE, 0);
    c6_set_pll(&lo);
    const uint32_t iq = (uint32_t)phy_param[C6_PHY_TX_IQ + 1u] << 8 | phy_param[C6_PHY_TX_IQ];
    reg_set(C6_TX_IQ_REG, C6_TX_IQ_MASK, C6_TX_IQ_ON | (iq & 0x7fu) << 6 | (iq >> 7 & 0x3fu));
    return ESPIQ_OK;
}

/* §10.2: the settings of the output stage that are of use, and their level over 0 dB. */
static const struct { uint8_t setting; uint16_t cdb; } stages[] = {
    {0, 0}, {1, 590}, {2, 1010}, {3, 1240}, {4, 1390}, {6, 1750}, {12, 1930}, {14, 2200}, {22, 2490}, {30, 2770},
    {31, 2850}, {39, 3030}, {47, 3240}, {55, 3340}, {63, C6_TX_MOST_CDB}};

/* The lowest stage that reaches the level: it distorts least. The samples follow when the ring has played. */
static int32_t c6_tx_power(int32_t cdb)
{
    uint32_t k = 0;
    while (k < sizeof stages / sizeof stages[0] - 1u && stages[k].cdb < cdb) k++;
    rom_pbus_force_test(C6_PBUS_PA, 1, C6_PBUS_PA_ON + stages[k].setting);
    return cdb - stages[k].cdb;
}

static void c6_tx_feed(void) { espiq_watchdog_feed(); }

/* ---------- the playback engine ---------- */

static void play(uint32_t rate, uint32_t words)
{
    c6_modem_clocks();
    set_owner(owner_of(bank));
    const uint32_t v = words | C6_PLAY_LOOP | (rate == 80000000u ? C6_PLAY_80M : 0u);
    reg_write(C6_PLAY_REG, 0);
    reg_write(C6_PLAY_REG, v);
    reg_write(C6_PLAY_REG, v | C6_PLAY_RUN);
}

static uint32_t *c6_loop_buffer(void) { return bank_words(loop_playing ? bank ^ 1u : bank); }

static espiq_err_t timer_at(uint64_t ticks)
{
    const gptimer_alarm_config_t alarm = {.alarm_count = ticks};
    if (gptimer_set_raw_count(timer, 0) != ESP_OK || gptimer_set_alarm_action(timer, &alarm) != ESP_OK)
        return ESPIQ_ERR_HW;
    timer_on = true;
    return ESPIQ_OK;
}

static espiq_err_t c6_loop_play(const espiq_profile_t *p, uint32_t n, uint32_t repeats)
{
    if (n < 2 || n > C6_PLAY_MAX) return ESPIQ_ERR_ARG;
    uint32_t words = n, *buffer = c6_loop_buffer();
    uint64_t length = (uint64_t)n * repeats;               /* until the timer */
    if (repeats && length + SILENT_WORDS <= C6_PLAY_MAX) {
        const uint32_t all = (uint32_t)length;
        for (uint32_t at = words, k; at < all; at += k) {
            k = all - at < words ? all - at : words;
            memcpy(buffer + at, buffer, k * sizeof *buffer);
        }
        memset(buffer + all, 0, SILENT_WORDS * sizeof *buffer);
        words = all + SILENT_WORDS;
        length += STOP_WORDS;
    }
    if (loop_playing) {              /* the other block holds the new content; the position goes on */
        bank ^= 1u;
        set_owner(owner_of(bank));
        return ESPIQ_OK;
    }
    loop_over = false;
    st.stream = false;               /* the timer ends the loop */
    if (repeats) {
        const espiq_err_t e = timer_at(length * TIMER_HZ / p->native_hz);
        if (e != ESPIQ_OK) return e;
    }
    const uint32_t state = espiq_irq_mask();
    play(p->native_hz, words);
    if (repeats) gptimer_start(timer);
    espiq_irq_restore(state);
    loop_playing = true;
    return ESPIQ_OK;
}

static bool c6_loop_done(void) { return loop_over; }

/* ---------- continuous ---------- */

/* The words of the next n samples. */
static void ESPIQ_HOT make(uint32_t n, uint32_t *words)
{
    const espiq_tx_source_t *s = &st.source;
    while (n) {
        uint32_t k;
        const void *in = s->span(s->ctx, n, &k);
        if (st.sample_words <= FAST_WORDS)
            c6_tx_fast(&st.filter, in, k, *s->gain, st.sample_words / 4u, s->relay, words);
        else
            c6_tx_wide(&st.wide, in, s->format, k, *s->gain, RAW_LIMIT, st.sample_words / 16u, s->relay, words);
        words += k * st.sample_words;
        n -= k;
    }
}

/* n samples into the ring of block b, new ones or from words. */
static void ESPIQ_HOT write_ring(uint32_t b, uint32_t n, const uint32_t *words)
{
    while (n) {
        const uint32_t k = n < st.ring - st.at ? n : st.ring - st.at;
        uint32_t *to = bank_words(b) + st.at * st.sample_words;
        if (words) {
            memcpy(to, words, k * st.sample_words * sizeof *to);
            words += k * st.sample_words;
        } else {
            make(k, to);
        }
        st.at = st.at + k == st.ring ? 0 : st.at + k;
        n -= k;
    }
}

/* The next segment into block b: it begins with the overlap, and its last samples are the next overlap. */
static void ESPIQ_HOT write_segment(uint32_t b)
{
    write_ring(b, st.overlap, shared);
    write_ring(b, st.segment - st.overlap, NULL);
    make(st.overlap, shared);
    const uint32_t at = st.at;
    write_ring(b, st.overlap, shared);
    st.at = at;                                            /* the other block goes on here */
}

static bool ESPIQ_HOT timer_event(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *ctx)
{
    (void)e; (void)ctx;
    if (!st.stream) {
        reg_write(C6_PLAY_REG, 0);
        loop_over = true;
        return false;
    }
    bank ^= 1u;
    set_owner(owner_of(bank));
    const uint32_t now = espiq_cycles(), passed = now - st.t_last, segment_words = st.segment * st.sample_words;
    st.alarm += segment_words;
    const gptimer_alarm_config_t next = {.alarm_count = st.alarm};
    gptimer_set_alarm_action(t, &next);
    st.t_last = now;
    st.lead -= passed;
    const int32_t margin = (int32_t)st.lead / (int32_t)CYCLES_PER_WORD;
    if (margin < tx_stats.margin_min) tx_stats.margin_min = margin;
    if (margin < 0) tx_stats.late++;
    st.lead += (int64_t)segment_words * CYCLES_PER_WORD;
    write_segment(bank ^ 1u);
    tx_stats.segments++;
    tx_stats.cycles_busy += espiq_cycles() - now;
    tx_stats.cycles_total += passed;
    return false;
}

static espiq_err_t c6_stream_start(const espiq_profile_t *p, const espiq_tx_source_t *source, uint32_t *latency)
{
    memset(&st, 0, sizeof st);
    st.source = *source;
    st.sample_words = (uint32_t)((uint64_t)p->native_hz * p->rate_den / p->rate_num);
    st.ring = C6_PLAY_MAX / st.sample_words;
    st.overlap = (OVERLAP_WORDS + st.sample_words - 1u) / st.sample_words;
    st.segment = st.ring - st.overlap;
    if (st.overlap * st.sample_words > OVERLAP_MOST) return ESPIQ_ERR_ARG;
    st.stream = true;
    tx_stats = (espiq_tx_stats_t){.margin_min = INT32_MAX};
    bank = 0;
    set_owner(0);
    make(st.overlap, shared);
    write_segment(0);
    write_segment(1);

    /* The first hand-off early in the first overlap, then one per segment. All clocks come from one PLL. */
    st.alarm = st.segment * st.sample_words + EARLY_WORDS;
    const espiq_err_t e = timer_at(st.alarm);
    if (e != ESPIQ_OK) return e;
    const uint32_t state = espiq_irq_mask();
    play(p->native_hz, st.ring * st.sample_words);
    gptimer_start(timer);
    st.t_last = espiq_cycles();
    st.lead = (int64_t)st.ring * st.sample_words * CYCLES_PER_WORD;
    espiq_irq_restore(state);
    *latency = 2u * st.ring;
    return ESPIQ_OK;
}

espiq_err_t c6_tx_init(void)
{
    shared = heap_caps_malloc(OVERLAP_MOST * sizeof *shared, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!shared) return ESPIQ_ERR_HW;
    const gptimer_config_t cfg = {.clk_src = GPTIMER_CLK_SRC_PLL_F80M, .direction = GPTIMER_COUNT_UP,
                                  .resolution_hz = TIMER_HZ, .intr_priority = 3};
    const gptimer_event_callbacks_t on = {.on_alarm = timer_event};
    if (gptimer_new_timer(&cfg, &timer) != ESP_OK || gptimer_register_event_callbacks(timer, &on, NULL) != ESP_OK ||
        gptimer_enable(timer) != ESP_OK)
        return ESPIQ_ERR_HW;
    return ESPIQ_OK;
}

const espiq_tx_engine_t c6_tx_engine = {
    .raw_full = RAW_FULL,
    .raw_limit = RAW_LIMIT,
    .prebuf_min = 512,
    .power = c6_tx_power,
    .on = c6_tx_on,
    .off = c6_tx_off,
    .feed = c6_tx_feed,
    .loop_buffer = c6_loop_buffer,
    .loop_play = c6_loop_play,
    .loop_done = c6_loop_done,
    .stream_start = c6_stream_start,
    .stats = &tx_stats,
};
