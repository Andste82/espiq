/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 transmit engine: the transmit chain, its watchdog, and what the core asks of an engine. There is no usable
 * playback engine (docs/HARDWARE-ACCESS-ESP32.md §10.5): core 1 writes every sample. Streams: tx_filter.c, tx_loop.c.
 */
#include "tx.h"

#include "chip_regs.h"
#include "e32.h"
#include "esp_phy_cert_test.h"
#include "esp_rom_sys.h"
#include "espiq/platform.h"
#include "phy_private.h"

#define RAW_FULL        100             /* §10.4: below 60 the carrier's leakage counts, above 100 the distortion */
#define RAW_LIMIT       160
#define WATCHDOG_MS     1000u
#define ALIVE_MS        3000u          /* while not transmitting; reports may hold up the control loop for 1 s */
#define WATCHDOG_FEED   (400u * ESPIQ_CYCLES_PER_MS)
#define STOP_LIMIT_US   1000u          /* a loop looks at the stop flag every group of steps, 3 us at most */
#define PREBUF_MIN      1536u          /* the ring at 8 points per sample, and two frames of 512 */
#define FEED_POINTS     1024u          /* per call: short enough for the commands in between */
#define CPU_HZ          (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1000000u)

static bool chain_on, streaming, loop_playing;
static uint32_t channel;
static uint32_t bank;                  /* the one that plays, for loops */
static uint32_t beat_seen, t_fed, t_last;
static espiq_tx_stats_t stats;

static inline uint32_t *bank_words(uint32_t b) { return (uint32_t *)E32_BANKS_START + b * E32_BANK_WORDS; }

/* ---------- watchdog ---------- */

/* The PHY library waits for its hardware without a limit, and an erratum can block the bus of both cores (§2.4). So the
 * watchdog runs always, not only while transmitting: a chip that hangs comes back by itself. */
void e32_guard(void)
{
    espiq_watchdog_start(ALIVE_MS, ESPIQ_RESET_RTC);
    t_fed = espiq_cycles();
}

void e32_alive(void)
{
    if (chain_on || espiq_cycles() - t_fed < WATCHDOG_FEED) return;     /* transmitting: only tx_feed() */
    espiq_watchdog_feed();
    t_fed = espiq_cycles();
}

/* ---------- transmit chain (§10.1) ---------- */

static void tx_off(void)
{
    if (streaming || loop_playing) e32_core1_join(STOP_LIMIT_US);
    if (streaming) {
        stats.segments = atomic_load(&e32_tx_played);
        stats.late = e32_tx_dry + e32_tx_late;
        stats.margin_min = (int32_t)e32_tx_least;
    }
    streaming = loop_playing = false;
    if (!chain_on) return;
    reg_write(E32_TX_SAMPLE_REG, 0);
    esp_phy_wifi_tx_tone(0, channel, E32_TX_BACKOFF);
    esp_phy_tx_contin_en(false);
    esp_phy_test_start_stop(0);
    rom_stop_tx_tone(0);
    rom_pbus_xpd_tx_off();
    rom_pbus_workmode();
    chain_on = false;
    e32_guard();
}

/* The vendor's test tone switches the chain on; when the tone ends, the converter plays its register. */
static espiq_err_t tx_on(const espiq_profile_t *p, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)p;
    tx_off();
    e32_lo_t lo;
    if (!e32_lo(hz, corr_ppb, &lo)) return ESPIQ_ERR_RANGE;
    const int32_t nearest = ((int32_t)lo.mhz - 2407 + 2) / 5;
    channel = nearest < 1 ? 1u : nearest > 13 ? 13u : (uint32_t)nearest;
    e32_bank_mode(E32_BANKS_CPU);
    espiq_watchdog_start(WATCHDOG_MS, ESPIQ_RESET_RTC);
    t_fed = espiq_cycles();
    chain_on = true;
    e32_receiver_lost();
    esp_phy_test_start_stop(3);
    esp_phy_tx_contin_en(true);
    esp_phy_wifi_tx_tone(1, channel, E32_TX_BACKOFF);
    rom_stop_tx_tone(1);
    reg_write(E32_TX_SAMPLE_REG, 0);
    if (!e32_is_channel(&lo)) e32_set_lo(&lo);
    *actual_hz = lo.actual_hz;
    return ESPIQ_OK;
}

/* §10.4: the settings of the output stage that are of use, and their level over 0 dB. */
static const struct { uint8_t setting; uint16_t cdb; } stages[] = {
    {1, 0}, {2, 300}, {3, 480}, {5, 680}, {7, 1080}, {11, 1500}, {15, 1640}, {31, 2220}, {47, 2640}, {63, 2850},
    {95, 3230}, {111, 3330}, {127, E32_TX_MOST_CDB}};

/* The lowest stage that reaches the level: it distorts least. The samples follow when the ring has played. */
static int32_t tx_power(int32_t cdb)
{
    uint32_t k = 0;
    while (k < sizeof stages / sizeof stages[0] - 1u && stages[k].cdb < cdb) k++;
    ram_pbus_force_test(E32_PBUS_PA, 1, stages[k].setting);
    return cdb - stages[k].cdb;
}

/* While core 1 plays, the watchdog lives on its beat: if either core hangs, the transmitter goes off. Not in every
 * call: the watchdog is behind the slow clock's bus, where a write holds up those of core 1 for a few points. */
static void tx_feed(void)
{
    const uint32_t t0 = espiq_cycles();
    if (t0 - t_fed > WATCHDOG_FEED) {
        const uint32_t beat = atomic_load(&e32_tx_played) + e32_tx_dry + e32_tx_beat;
        if (!e32_core1_busy() || beat != beat_seen) espiq_watchdog_feed();
        beat_seen = beat;
        t_fed = t0;
    }
    if (!streaming) return;
    e32_tx_fill(FEED_POINTS);
    stats.cycles_busy += espiq_cycles() - t0;
    stats.cycles_total += t0 - t_last;
    t_last = t0;
}

/* ---------- playing ---------- */

static espiq_err_t stream_start(const espiq_profile_t *p, const espiq_tx_source_t *source, uint32_t *latency)
{
    if (e32_core1_busy()) return ESPIQ_ERR_STATE;
    e32_tx_ring = bank_words(0);
    const espiq_err_t e = e32_tx_filter_start(p, source, RAW_LIMIT);
    if (e != ESPIQ_OK) return e;
    e32_tx_fill(E32_TX_RING);
    *latency = e32_tx_latency();
    stats = (espiq_tx_stats_t){0};
    t_last = espiq_cycles();
    streaming = true;
    e32_core1_run(e32_tx_loop);
    return ESPIQ_OK;
}

static uint32_t *loop_buffer(void) { return bank_words(loop_playing ? bank ^ 1u : bank); }

static espiq_err_t loop_play(const espiq_profile_t *p, uint32_t n, uint32_t repeats)
{
    if (loop_playing) {                /* the same samples at another level: the place in the buffer stays */
        bank ^= 1u;
        atomic_thread_fence(memory_order_seq_cst);
        e32_tx_words = bank_words(bank);
        atomic_thread_fence(memory_order_seq_cst);
        esp_rom_delay_us(2);           /* core 1 has left the old buffer */
        return ESPIQ_OK;
    }
    if (n < 1 || n > E32_TX_LOOP_MAX || CPU_HZ % p->rate_num || p->rate_den != 1) return ESPIQ_ERR_ARG;
    if (e32_core1_busy()) return ESPIQ_ERR_STATE;
    e32_tx_words = bank_words(bank);
    e32_tx_words_n = n;
    e32_tx_repeats = repeats;
    e32_tx_cycles = CPU_HZ / p->rate_num;
    e32_tx_over = false;
    loop_playing = true;
    e32_core1_run(e32_tx_burst);
    return ESPIQ_OK;
}

static bool loop_done(void) { return e32_tx_over; }

const espiq_tx_engine_t e32_tx_engine = {
    .raw_full = RAW_FULL,
    .raw_limit = RAW_LIMIT,
    .prebuf_min = PREBUF_MIN,
    .power = tx_power,
    .on = tx_on,
    .off = tx_off,
    .feed = tx_feed,
    .loop_buffer = loop_buffer,
    .loop_play = loop_play,
    .loop_done = loop_done,
    .stream_start = stream_start,
    .stats = &stats,
};
