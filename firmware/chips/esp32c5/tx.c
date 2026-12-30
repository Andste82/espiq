/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 TX engine (docs/HARDWARE-ACCESS-ESP32C5.md §10): the playback engine reads raw words from one of the two
 * capture banks and starts again at the end of the buffer.
 *
 * Loop: one buffer, no CPU at all.
 * Continuous: the engine goes round a ring that exists in both banks. It reads bank A while the CPU writes what comes
 * next, for the same ring positions onward, into bank B; then the banks change places. Around the hand-off both banks
 * hold the same words, so it may happen anywhere in that overlap and leaves no trace. A timer interrupt does it.
 */
#include <string.h>

#include "c5.h"
#include "chip_regs.h"
#include "driver/gptimer.h"
#include "esp_phy_cert_test.h"
#include "esp_rom_sys.h"
#include "espiq/dsp.h"
#include "espiq/platform.h"
#include "phy_private.h"

/* §10.5: linear up to about 150 of 511 */
#define RAW_FULL       150
#define RAW_LIMIT      200
#define DOUBLE_MIN     12u           /* points espiq_tx_double() needs; a shorter loop is written several times */
/* The engine cannot count, so a timer stops it. Repeats that fit are written one behind the other with silence at the
 * end, and the timer strikes there: then their number is exact. */
#define SILENT_WORDS   2048u         /* 26 us at 80 MSa/s */
#define STOP_WORDS     512u          /* this far into the silence */
#define WATCHDOG_MS    1500u
#define TIMER_HZ       40000000u

#define RING_WORDS     15360u        /* a multiple of every ramp length; fits below the ROM's area in bank 2 */
/* Overlap and segment are multiples of every ramp length; the shorter overlap, 19 us, for those that divide it. */
#define OVERLAP_SHORT  768u
#define OVERLAP_LONG   960u
#define SEGMENT(over)  (RING_WORDS / 2u - (over) / 2u)
#define EARLY_WORDS    96u           /* the hand-off is due this far into the overlap: it only ever comes later */
/* USB-Serial/JTAG holds one packet. As long as it waits there, the host cannot send the next one, so the interrupt
 * looks every 4 us: 833 kB/s leave 8 us per packet. */
#define RELAY_WORDS    384u
#define RELAY_SAMPLES  8u
#define MIN_RAMP       24u           /* words per filtered sample at the highest rate */
#define MAX_KEPT       (OVERLAP_LONG / MIN_RAMP + 1u + ESPIQ_TX_UP)

static gptimer_handle_t timer;
static bool timer_on;
static bool chain_on;
static uint32_t chain_mhz, scale_before, mode_before;
static volatile bool loop_over;
static bool loop_playing;
static uint32_t bank;                /* the one the engine reads */
static espiq_tx_stats_t tx_stats;

static struct {
    void (*pull)(void *ctx, uint32_t n, int32_t *out);     /* of espiq_tx_source_t */
    void (*relay)(void);
    void *ctx;
    uint32_t ramp, hold2, steps_log2;        /* words per filtered sample = hold2 << steps_log2 >> 1 */
    uint32_t overlap, segment;       /* words */
    uint32_t cycles_per_word;
    uint32_t next;                   /* ring position behind the words written so far */
    uint32_t kept_n;
    uint32_t ticks;                  /* of the timer, per segment */
    uint64_t alarm;                  /* the next hand-off */
    uint32_t t_last;                 /* cycle count at the last interrupt */
    int64_t lead;                    /* cycles until the engine reaches next */
    int32_t kept[MAX_KEPT];          /* points from the next overlap on */
} st;

static inline uint32_t *bank_words(uint32_t b) { return (uint32_t *)(b ? C5_BANK2_UPPER : C5_BANK1_UPPER); }

static inline void set_owner(uint32_t owner)
{
    __asm__ volatile("fence rw,rw" ::: "memory");      /* the CPU's last stores first */
    reg_write(C5_SRAM_OWNER_REG, owner);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

static inline uint32_t owner_of(uint32_t b) { return b ? C5_OWNER_BANK2 : C5_OWNER_BANK1; }

/* ---------- transmitter ---------- */

static void timer_stop(void)
{
    if (timer_on) gptimer_stop(timer);
    timer_on = false;
}

static void c5_tx_off(void)
{
    timer_stop();
    reg_write(C5_PLAY_REG, 0);
    set_owner(0);
    loop_playing = false;
    if (!chain_on) return;
    chain_on = false;
    reg_write(C5_TX_SCALE_REG, scale_before);
    reg_write(C5_DUMP_MODE_REG, mode_before);
    esp_phy_wifi_tx_tone(0, chain_mhz, C5_TX_BACKOFF);
    esp_phy_tx_contin_en(false);
    esp_phy_test_start_stop(0);
    espiq_watchdog_stop();
}

/* §10.5: the correction of the mirror image, measured by the PHY at its start: one for 2.4 GHz, one for each of 7
 * channels at 5 GHz. */
static void correct_image(uint32_t mhz)
{
    static const uint16_t channels[C5_PHY_TX_IQ_CHANNELS] = {5240, 5320, 5560, 5640, 5755, 5835, 5885};
    const uint8_t *cal = phy_param + C5_PHY_TX_IQ_2G;
    if (mhz > 4000u) {
        uint32_t k = 0;
        while (k < C5_PHY_TX_IQ_CHANNELS - 1u && 2u * mhz > (uint32_t)channels[k] + channels[k + 1u]) k++;
        cal = phy_param + C5_PHY_TX_IQ_5G + 2u * k;
    }
    reg_write(C5_TX_IQ_REG, (reg_read(C5_TX_IQ_REG) & ~C5_TX_IQ_MASK) | C5_TX_IQ_ON | (cal[1] & 0x7fu) << 6 |
                            (cal[0] & 0x3fu));
}

/* §10.2: the vendor's test tone switches the chain on; stopping the tone hands the DAC to the data path. */
static espiq_err_t c5_tx_on(const espiq_profile_t *p, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)p;
    c5_tx_off();
    espiq_watchdog_start(WATCHDOG_MS, ESPIQ_RESET_SYSTEM);
    chain_mhz = c5_set_lo(hz, corr_ppb, actual_hz);
    mode_before = reg_read(C5_DUMP_MODE_REG);
    scale_before = reg_read(C5_TX_SCALE_REG);
    chain_on = true;
    esp_phy_test_start_stop(3);
    esp_phy_tx_contin_en(true);
    esp_phy_wifi_tx_tone(1, chain_mhz, C5_TX_BACKOFF);
    phy_stop_tx_tone(1);
    reg_write(C5_TX_SCALE_REG, (scale_before & ~C5_TX_SCALE_MASK) | C5_TX_SCALE);
    correct_image(chain_mhz);
    return ESPIQ_OK;
}

/* §10.5: the settings of the output stage that are of use, and their level over 0 dB. */
typedef struct { uint8_t setting; uint16_t cdb; } stage_t;
static const stage_t stages_2g[] = {{0, 0}, {1, 630}, {2, 1000}, {3, 1230}, {4, 1350}, {6, 1660}, {12, 2050},
    {20, 2390}, {28, 2640}, {30, 2900}, {31, 3030}, {39, 3280}, {47, 3430}, {55, 3640}, {63, C5_TX_MOST_CDB}};
static const stage_t stages_5g[] = {{1, 330}, {2, 900}, {4, 1480}, {8, 2100}, {16, 2560}, {25, 3020}, {31, 3260},
    {47, 3600}, {63, C5_TX_MOST_CDB}};

/* The lowest stage that reaches the level: it distorts least. The samples follow when the ring has played. */
static int32_t c5_tx_power(int32_t cdb)
{
    const bool high = chain_mhz > 4000u;
    const stage_t *s = high ? stages_5g : stages_2g;
    while (s->cdb < cdb && s->setting < 63u) s++;
    phy_pbus_force_test(high ? C5_PBUS_PA_5G : C5_PBUS_PA_2G, 1, C5_PBUS_PA_ON + s->setting);
    return cdb - s->cdb;
}

static void c5_tx_feed(void) { espiq_watchdog_feed(); }

/* ---------- the playback engine ---------- */

static espiq_err_t set_rate(const espiq_profile_t *p, uint32_t *play)
{
    const uint32_t rate = p->native_hz;
    *play = C5_PLAY_RUN | C5_PLAY_LOOP;
    switch (rate) {
    case 80000000: break;
    case 40000000: *play |= C5_PLAY_HALF; break;
    default: return ESPIQ_ERR_ARG;
    }
    reg_write(C5_DUMP_MODE_REG, (reg_read(C5_DUMP_MODE_REG) & ~C5_DUMP_MODE_SOURCE_MASK) | C5_DUMP_SOURCE_PLAY);
    return ESPIQ_OK;
}

static uint32_t *c5_loop_buffer(void) { return bank_words(loop_playing ? bank ^ 1u : bank); }

static espiq_err_t timer_at(uint64_t ticks)
{
    const gptimer_alarm_config_t alarm = {.alarm_count = ticks};
    if (gptimer_set_raw_count(timer, 0) != ESP_OK || gptimer_set_alarm_action(timer, &alarm) != ESP_OK)
        return ESPIQ_ERR_HW;
    timer_on = true;
    return ESPIQ_OK;
}

static espiq_err_t c5_loop_play(const espiq_profile_t *p, uint32_t n, uint32_t repeats)
{
    const uint32_t up = (uint32_t)((uint64_t)p->native_hz * p->rate_den / p->rate_num);
    if (n < 2 || (up != 1 && up != 2) || n * up > C5_PLAY_MAX) return ESPIQ_ERR_ARG;
    uint32_t words = n, *buffer = c5_loop_buffer();
    if (up == 2) {                   /* the engine itself has no 20 MSa/s */
        for (; words < DOUBLE_MIN; words *= 2) memcpy(buffer + words, buffer, words * sizeof *buffer);
        espiq_tx_double(buffer, words, RAW_LIMIT);
        words *= 2;
    }
    uint64_t length = (uint64_t)n * up * repeats;          /* until the timer */
    if (repeats && length + SILENT_WORDS <= C5_PLAY_MAX) {
        const uint32_t all = (uint32_t)length;
        for (uint32_t at = words, k; at < all; at += k) {
            k = all - at < words ? all - at : words;
            memcpy(buffer + at, buffer, k * sizeof *buffer);
        }
        memset(buffer + all, 0, SILENT_WORDS * sizeof *buffer);
        words = all + SILENT_WORDS;
        length += STOP_WORDS;
    }
    if (loop_playing) {              /* the other bank holds the new content; the position goes on */
        bank ^= 1u;
        set_owner(owner_of(bank));
        return ESPIQ_OK;
    }
    uint32_t play;
    const espiq_err_t e = set_rate(p, &play);
    if (e != ESPIQ_OK) return e;
    loop_over = false;
    if (repeats) {
        const espiq_err_t et = timer_at(length * (TIMER_HZ / 1000000u) / (p->native_hz / 1000000u));
        if (et != ESPIQ_OK) return et;
    }
    st.pull = NULL;           /* the timer ends the loop */
    set_owner(owner_of(bank));
    reg_write(C5_PLAY_REG, 0);
    const uint32_t state = espiq_irq_mask();
    reg_write(C5_PLAY_REG, play | words);
    if (repeats) gptimer_start(timer);
    espiq_irq_restore(state);
    loop_playing = true;
    return ESPIQ_OK;
}

static bool c5_loop_done(void) { return loop_over; }

/* Writes the overlap and the next segment into bank b, which belongs to the CPU, so its lower half is free too: it
 * holds the filtered samples meanwhile. */
static void ESPIQ_HOT write_segment(uint32_t b, uint32_t overlap)
{
    const uint32_t ramps = (overlap + st.segment) / st.ramp, need = ramps + 1;
    uint32_t *ring = bank_words(b), have = st.kept_n;
    int32_t *points = (int32_t *)((b ? C5_BANK2_UPPER : C5_BANK1_UPPER) - C5_BANK_LOWER_HALF);
    for (uint32_t k = 0; k < have; k++) points[k] = st.kept[k];
    while (have < need) {
        uint32_t n = (need - have + ESPIQ_TX_UP - 1) / ESPIQ_TX_UP;
        if (n > RELAY_SAMPLES) n = RELAY_SAMPLES;
        st.pull(st.ctx, n, points + have);
        have += n * ESPIQ_TX_UP;
        if (st.relay) st.relay();
    }
    const uint32_t from = (st.next + RING_WORDS - overlap) % RING_WORDS;
    for (uint32_t done = 0, at = from, n; done < ramps; done += n) {
        n = (RING_WORDS - at) / st.ramp;
        if (n > ramps - done) n = ramps - done;
        if (n * st.ramp > RELAY_WORDS) n = st.ramp < RELAY_WORDS ? RELAY_WORDS / st.ramp : 1u;
        espiq_tx_ramps(points + done, n, st.steps_log2, st.hold2, ring + at);
        at += n * st.ramp;
        if (at == RING_WORDS) at = 0;
        if (st.relay) st.relay();
    }
    st.next = (from + ramps * st.ramp) % RING_WORDS;

    const uint32_t gone = ramps - st.overlap / st.ramp;
    st.kept_n = have - gone;
    for (uint32_t k = 0; k < st.kept_n; k++) st.kept[k] = points[k + gone];
}

static bool ESPIQ_HOT timer_event(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *ctx)
{
    (void)e; (void)ctx;
    if (!st.pull) {
        reg_write(C5_PLAY_REG, 0);
        loop_over = true;
        return false;
    }
    bank ^= 1u;
    set_owner(owner_of(bank));
    st.alarm += st.ticks;
    const gptimer_alarm_config_t next = {.alarm_count = st.alarm};
    gptimer_set_alarm_action(t, &next);
    const uint32_t now = espiq_cycles(), passed = now - st.t_last;
    st.t_last = now;
    st.lead -= passed;
    const int32_t margin = (int32_t)(st.lead / (int32_t)st.cycles_per_word);
    if (margin < tx_stats.margin_min) tx_stats.margin_min = margin;
    if (margin < 0) tx_stats.late++;
    st.lead += (int64_t)st.segment * st.cycles_per_word;
    write_segment(bank ^ 1u, st.overlap);
    tx_stats.segments++;
    tx_stats.cycles_busy += espiq_cycles() - now;
    tx_stats.cycles_total += passed;
    return false;
}

static espiq_err_t c5_stream_start(const espiq_profile_t *p, const espiq_tx_source_t *source, uint32_t *latency)
{
    uint32_t play;
    const uint32_t native = p->native_hz;
    const espiq_err_t e = set_rate(p, &play);
    if (e != ESPIQ_OK) return e;
    /* words per point */
    st.ramp = (uint32_t)((uint64_t)native * p->rate_den / p->rate_num / ESPIQ_TX_UP);
    if (st.ramp < MIN_RAMP || (uint64_t)st.ramp * p->rate_num * ESPIQ_TX_UP != (uint64_t)native * p->rate_den ||
        RING_WORDS % st.ramp || (OVERLAP_SHORT % st.ramp && OVERLAP_LONG % st.ramp))
        return ESPIQ_ERR_ARG;
    st.steps_log2 = 2;
    st.overlap = OVERLAP_SHORT % st.ramp ? OVERLAP_LONG : OVERLAP_SHORT;
    st.segment = SEGMENT(st.overlap);
    while (st.ramp >> st.steps_log2 > 12 && st.steps_log2 < 4) st.steps_log2++;
    st.hold2 = st.ramp * 2u >> st.steps_log2;
    st.pull = source->pull;
    st.relay = source->relay;
    st.ctx = source->ctx;
    st.cycles_per_word = esp_rom_get_cpu_ticks_per_us() * 1000000u / native;
    st.next = st.kept_n = 0;
    bank = 0;
    tx_stats = (espiq_tx_stats_t){.margin_min = INT32_MAX};
    set_owner(0);
    write_segment(0, 0);
    write_segment(1, st.overlap);

    /* The first hand-off early in the first overlap, then one per segment. All clocks come from one PLL. The
     * counter runs on: the automatic reload loses 2.4 ticks each time, and the hand-off would drift out of the overlap.
     * */
    st.ticks = st.segment * (TIMER_HZ / 1000000u) / (native / 1000000u);
    st.alarm = st.ticks - (st.overlap - EARLY_WORDS) * (TIMER_HZ / 1000000u) / (native / 1000000u);
    const espiq_err_t et = timer_at(st.alarm);
    if (et != ESPIQ_OK) return et;
    set_owner(owner_of(0));
    reg_write(C5_PLAY_REG, 0);
    const uint32_t state = espiq_irq_mask();
    reg_write(C5_PLAY_REG, play | RING_WORDS);
    gptimer_start(timer);
    st.t_last = espiq_cycles();
    st.lead = (int64_t)st.segment * st.cycles_per_word;
    espiq_irq_restore(state);
    *latency = (2 * RING_WORDS) / (st.ramp * ESPIQ_TX_UP) + 1;
    return ESPIQ_OK;
}

espiq_err_t c5_tx_init(void)
{
    const gptimer_config_t cfg = {.clk_src = GPTIMER_CLK_SRC_PLL_F80M, .direction = GPTIMER_COUNT_UP,
                                  .resolution_hz = TIMER_HZ, .intr_priority = 3};
    const gptimer_event_callbacks_t on = {.on_alarm = timer_event};
    if (gptimer_new_timer(&cfg, &timer) != ESP_OK || gptimer_register_event_callbacks(timer, &on, NULL) != ESP_OK ||
        gptimer_enable(timer) != ESP_OK)
        return ESPIQ_ERR_HW;
    return ESPIQ_OK;
}

const espiq_tx_engine_t c5_tx_engine = {
    .raw_full = RAW_FULL,
    .raw_limit = RAW_LIMIT,
    .power = c5_tx_power,
    .on = c5_tx_on,
    .off = c5_tx_off,
    .feed = c5_tx_feed,
    .loop_buffer = c5_loop_buffer,
    .loop_play = c5_loop_play,
    .loop_done = c5_loop_done,
    .stream_start = c5_stream_start,
    .stats = &tx_stats,
};
