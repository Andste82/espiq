/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The receiver of the ESP32 (firmware/chips/esp32/rx.c, rx_loop.c) on a simulated dump engine with its two banks.
 * The reference filters the whole input in one piece, so it knows nothing of banks, turns and frames: every sample the
 * receiver delivers has to equal the reference at its index, whatever happened before, but for the slowly moving mean
 * that the receiver takes away.
 */
#include <math.h>
#include <string.h>

#include "e32.h"
#include "rx.h"
#include "rx_hw.h"
#include "rx_model.h"
#include "test.h"

#define PI 3.14159265358979323846
#define SETTLE_WORDS 10000u            /* a tuned receiver delivers nonsense for 0.6 ms */
#define TURNS_MAX 700u
#define WORDS_MAX (TURNS_MAX * E32_TURN_WORDS)
#define POOL 76u

/* ---------- parts of the chip that are not under test ---------- */

volatile bool e32_core1_stop;
volatile uint8_t e32_gain_changes;
static uint8_t filter;
bool e32_core1_busy(void) { return false; }
void e32_core1_run(void (*loop)(void)) { CHECK(loop == e32_rx_loop); e32_core1_stop = false; }
void e32_core1_join(uint32_t limit_us) { (void)limit_us; e32_core1_stop = true; }
void e32_set_filter(uint8_t code) { filter = code; }
uint32_t e32_owner_base(void) { return 0x5000; }
espiq_err_t e32_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **w)
{
    (void)p; (void)n; (void)w;
    return ESPIQ_OK;
}

/* ---------- the simulated engine ---------- */

static uint32_t (*signal_at)(uint32_t w);
static struct {
    uint64_t now, begin;               /* cycles */
    uint64_t word;                     /* next one to be written */
    uint32_t mode, next_mode;
    uint64_t next_from;                /* the word from which on next_mode counts */
    bool runs, dead;
    uint32_t turns, turns_end;
    uint32_t calls;                    /* of the cycle counter since the exchange */
    uint32_t load;                     /* cycles of the current turn's work */
    uint64_t bad_from, bad_to;         /* words while the receiver is tuned */
} sim;
static uint32_t banks[2][E32_BANK_WORDS];
static uint32_t rnd_state;
static void (*each_turn)(void);        /* core 0 */

static uint32_t rnd(void)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return rnd_state >> 8;
}

static uint32_t hash(uint32_t x)
{
    x = (x ^ x >> 15) * 0x2c1b3c6du;
    x = (x ^ x >> 12) * 0x297a2d39u;
    return x ^ x >> 15;
}

static void advance(uint32_t cycles)
{
    sim.now += cycles;
    if (!sim.runs || sim.dead) return;
    for (const uint64_t end = (sim.now - sim.begin) / E32_WORD_CYCLES; sim.word < end; sim.word++) {
        if (sim.word >= sim.next_from) sim.mode = sim.next_mode;
        const uint32_t w = (uint32_t)sim.word, at = w % E32_BANK_WORDS;
        const uint32_t v = sim.word >= sim.bad_from && sim.word < sim.bad_to ? hash(w ^ 0x55555555u) : signal_at(w);
        if (sim.mode == E32_BANKS_LOWER) banks[0][at] = v;
        else if (sim.mode == E32_BANKS_UPPER) banks[1][at] = v;
    }
}

uint32_t *e32_hw_bank(uint32_t upper) { return banks[upper]; }
uint32_t e32_hw_index(void) { advance(15 + rnd() % 15u); return (uint32_t)(sim.word % E32_BANK_WORDS); }

uint32_t e32_hw_cycles(void)
{
    if (sim.runs && ++sim.calls == 2) advance(sim.load);       /* the turn's work, in one piece */
    advance(2);
    return (uint32_t)sim.now;
}

void e32_hw_owner(uint32_t base, uint32_t mode)
{
    CHECK_EQ(base, 0x5000);
    sim.next_mode = mode;
    if (!sim.runs) { sim.mode = mode; return; }
    advance(0);
    sim.next_from = sim.word + 2u + rnd() % 3u;
    advance(8u * E32_WORD_CYCLES);             /* the loop needs longer than this until it reads the bank's end */
    sim.calls = 0;
    sim.load = 90000u + rnd() % 25000u;
    if (++sim.turns >= sim.turns_end) e32_core1_stop = true;
    each_turn();
}

void e32_hw_start(void)
{
    sim.runs = true;
    sim.begin = sim.now;
    sim.word = 0;
    sim.next_from = 0;
    advance(4800);
}

void e32_hw_stop(void) { sim.runs = false; }

/* ---------- reference ---------- */

static int16_t cic_i[WORDS_MAX / 16u], cic_q[WORDS_MAX / 16u];     /* [k]: words 16 (k - 1) .. 16 k - 1 */
static int16_t mid_i[WORDS_MAX / 64u], mid_q[WORDS_MAX / 64u];     /* behind the first of two filters */
static uint32_t turns_made;

static void make_reference(uint32_t turns)
{
    e32_cic_t s = {0, 0};
    uint32_t w[16] = {0};
    turns_made = turns;
    for (uint32_t k = 0; k < turns * E32_TURN_CIC; k++) {
        if (k) for (uint32_t j = 0; j < 16; j++) w[j] = signal_at(16u * (k - 1u) + j);
        e32_cic16_model(&s, w, 1, &cic_i[k], &cic_q[k]);
    }
}

static int32_t plain_fir(const int16_t *x, int64_t from, const int16_t *h, uint32_t taps, uint32_t shift)
{
    int64_t sum = 0;
    for (uint32_t k = 0; k < taps; k++) if (from + k >= 0) sum += (int32_t)x[from + k] * h[k];
    return (int32_t)(sum >> shift);
}

/* The first filter over everything; with the coefficients of the stream that was begun. */
static void make_mid(void)
{
    const uint32_t taps = e32_rx_cfg.first_taps, d = e32_rx_cfg.first_d;
    if (!taps) return;
    for (uint32_t k = 0; k < turns_made * E32_TURN_CIC / d; k++) {
        const int32_t i = plain_fir(cic_i, (int64_t)k * d - taps, e32_rx_first[0] + 1, taps, 16);
        const int32_t q = plain_fir(cic_q, (int64_t)k * d - taps, e32_rx_first[0] + 1, taps, 16);
        mid_i[k] = (int16_t)i;
        mid_q[k] = (int16_t)q;
        CHECK(mid_i[k] == i && mid_q[k] == q);
    }
}

/* Sample index of one rail before the DC removal, raw * 512 */
static int32_t reference(bool q, uint32_t index)
{
    const int16_t *x = e32_rx_cfg.first_taps ? q ? mid_q : mid_i : q ? cic_q : cic_i;
    return plain_fir(x, (int64_t)index * e32_rx_cfg.d - e32_rx_cfg.taps, e32_rx_last[0] + 1, e32_rx_cfg.taps, 12);
}

/* ---------- core 0 ---------- */

static struct { espiq_block_t head; uint8_t payload[1024 + 8]; } blocks[POOL];
static espiq_block_t *spare[POOL];
static uint32_t n_spare;
static struct {
    uint64_t next;                     /* index behind the last sample received */
    uint32_t samples, gaps, lost, largest, full_max;
    uint16_t number;                   /* of the last block */
    uint32_t base;                     /* samples before number 0: the receiver settles, the mean is found */
    bool seen;
    bool compare;
    uint32_t paused;                   /* turns core 0 sleeps */
    /* the mean the receiver takes away, as the last sample showed it */
    int32_t mean[2];
    uint32_t unknown[2];               /* samples since then; 0: not seen at all */
    uint32_t age;                      /* samples in it, at least */
} got;
static const espiq_rx_frames_t *engine;

/* One rail: the reference y, raw * 512, and what arrived. The mean may move from sample to sample by no more than its
 * filter allows; a wrong sample would move it by far more. */
static bool plausible(int rail, int32_t y, int32_t v)
{
    const int32_t step = e32_rx_cfg.ci8 ? 256 : 16, most = e32_rx_cfg.ci8 ? 127 : 32767;
    /* it weighs a sample with 1 / age, in powers of two */
    const uint32_t memory = 1u << e32_rx_cfg.dc_log2,
        age = got.age < memory ? 1u << (31 - __builtin_clz(got.age)) : memory;
    const int32_t mean = y - v * step, reach = 400 * 512;             /* no input is further from its mean */
    const int64_t slack = 3 * step / 2 + (int64_t)got.unknown[rail] * reach / age;
    const bool known = got.unknown[rail] != 0;
    if (v >= most || v <= -most) {                                    /* cut: only a bound */
        if (known) got.unknown[rail]++;
        return !known || (v > 0 ? mean >= got.mean[rail] - slack : mean <= got.mean[rail] + slack);
    }
    const bool ok = !known || llabs((int64_t)mean - got.mean[rail]) <= slack;
    got.mean[rail] = mean;
    got.unknown[rail] = 1;
    return ok;
}

static void check_block(espiq_block_t *b)
{
    const uint8_t *p = (const uint8_t *)(b + 1);
    CHECK(b->n <= e32_rx_cfg.frame_samples);
    if (!got.seen) CHECK_EQ(b->index, 0);
    else {
        const uint32_t gap = b->index - (uint32_t)got.next;
        CHECK(gap < 1u << 20);
        if (gap) got.gaps++;
        got.lost += gap;
        if (gap > got.largest) got.largest = gap;
    }
    if (!got.seen || b->first != got.number) got.age = e32_rx_cfg.turn / e32_rx_cfg.d;      /* a new mean */
    if (!got.seen || b->index != (uint32_t)got.next) got.unknown[0] = got.unknown[1] = 0;
    got.seen = true;
    got.next = b->index + b->n;
    got.samples += b->n;
    got.number = b->first;
    CHECK(!(b->first & 1u));
    int wrong = 0;
    for (uint32_t k = 0; got.compare && k < b->n; k++) {
        const int32_t i = reference(false, got.base + b->index + k);
        const int32_t q = reference(true, got.base + b->index + k);
        int16_t v[2];
        if (e32_rx_cfg.ci8) { v[0] = (int8_t)p[2 * k]; v[1] = (int8_t)p[2 * k + 1]; }
        else memcpy(v, p + 4 * k, 4);
        wrong += !plausible(0, i, v[0]) || !plausible(1, q, v[1]);
        got.age++;
    }
    CHECK_EQ(wrong, 0);
}

static void core0(void)
{
    if (got.paused) { got.paused--; return; }
    uint32_t n = 0;
    for (espiq_block_t *b; (b = engine->take()); n++) {
        check_block(b);
        memset(b + 1, 0x77, 1024);
        spare[n_spare++] = b;
    }
    if (n > got.full_max) got.full_max = n;
    while (n_spare && engine->give(spare[n_spare - 1u])) n_spare--;
}

static void begin(uint32_t num, uint32_t den, uint8_t format, uint32_t frame, uint32_t turns)
{
    const espiq_profile_t p = {.rate_num = num, .rate_den = den};
    const espiq_rx_frames_cfg_t cfg = {.format = format, .frame_samples = (uint16_t)frame};
    memset(&sim, 0, sizeof sim);
    memset(&got, 0, sizeof got);
    memset(banks, 0x5a, sizeof banks);
    sim.now = 0xfff00000u;                     /* the counter wraps during the test */
    sim.bad_from = sim.bad_to = ~0ull;
    sim.turns_end = turns;
    got.compare = true;
    each_turn = core0;
    n_spare = 0;
    for (uint32_t k = 0; k < POOL; k++) spare[n_spare++] = &blocks[k].head;
    CHECK_EQ(engine->start(&p, &cfg), ESPIQ_OK);
    CHECK_EQ(filter, E32_FILTER_STREAM);
    make_mid();
    const uint32_t span = e32_rx_cfg.first_taps + e32_rx_cfg.taps * e32_rx_cfg.first_d;
    const uint32_t memory = (span + E32_TURN_CIC) / E32_TURN_CIC;
    got.base = ((4u + memory) * e32_rx_cfg.turn + e32_rx_cfg.d - 1u) / e32_rx_cfg.d;
}

static void end(void)
{
    uint32_t left = 0;
    engine->stop();
    each_turn = core0;
    core0();                                   /* the full ones that are still to come */
    for (espiq_block_t *b; (b = engine->reclaim());) left++;
    CHECK_EQ(left + n_spare, POOL);            /* every block came back */
    CHECK_EQ(sim.mode, E32_BANKS_CPU);
}

/* ---------- signals ---------- */

/* Noise, an offset and a slow tone; the bits above the sample are random. */
static uint32_t sig_mixed(uint32_t w)
{
    const uint32_t r = hash(w);
    const int32_t i = 120 + (int32_t)(r & 127u) + (int32_t)(200 * cos(2 * PI * 5000 / 16e6 * w));
    const int32_t q = -90 + (int32_t)(r >> 7 & 127u) + (int32_t)(200 * sin(2 * PI * 5000 / 16e6 * w));
    const uint32_t v = (uint32_t)(q & 1023) | (uint32_t)(i & 1023) << 10 | (r & 0xfff00000u);
    return v == 0xa5a0055au ? v ^ 1u << 31 : v;
}
static uint32_t sig_zero(uint32_t w) { return hash(w) & 0x7ff00000u; }
static uint32_t sig_full(uint32_t w) { (void)w; return 0x200u << 10 | 0x1ffu; }       /* I -512, Q +511 */

static double tone_hz, tone_amp;
static uint32_t sig_tone(uint32_t w)
{
    const double a = 2 * PI * fmod(tone_hz / 16e6 * w, 1.0), dither = (hash(w) & 1023u) / 1024.0;
    const int32_t i = (int32_t)floor(tone_amp * cos(a) + dither), q = (int32_t)floor(tone_amp * sin(a) + 1 - dither);
    return (uint32_t)(q & 1023) | (uint32_t)(i & 1023) << 10;
}

static const struct { uint32_t num, den, format, frame; } rates[] = {
    {125000, 3, ESPIQ_FMT_CI8, 512},  {250000, 3, ESPIQ_FMT_CI8, 512},    {62500, 3, ESPIQ_FMT_CI16, 256},
    {62500, 3, ESPIQ_FMT_CI8, 512},   {125000, 1, ESPIQ_FMT_CI8, 512},    {62500, 1, ESPIQ_FMT_CI16, 256},
    {125000, 3, ESPIQ_FMT_CI16, 256}, {500000, 3, ESPIQ_FMT_CI8, 512},    {250000, 1, ESPIQ_FMT_CI16, 256},
    {500000, 3, ESPIQ_FMT_CI8, 37},   {62500, 1, ESPIQ_FMT_CI8, 1},       {1000000, 3, ESPIQ_FMT_CI8, 512},
};
#define N_RATES (sizeof rates / sizeof rates[0])
#define BEGIN(r, turns) begin(rates[r].num, rates[r].den, (uint8_t)rates[r].format, rates[r].frame, turns)

/* ---------- tests ---------- */

static void test_kernel_model(void)
{
    /* an impulse at every place: the triangular weights, together 128 */
    uint32_t w[48], sum = 0;
    for (uint32_t at = 0; at < 32; at++) {
        int16_t i[3], q[3];
        e32_cic_t s = {0, 0};
        for (uint32_t k = 0; k < 48; k++) w[k] = hash(k) & 0xfff00000u;
        w[at] |= 256u << 10;
        e32_cic16_model(&s, w, 3, i, q);
        const uint32_t weight = at < 16 ? at / 2u + 1u : 15u - at / 2u;
        CHECK_EQ(i[1], (int)(weight * 256u >> 2));
        CHECK_EQ(q[1], 0);
        sum += weight;
    }
    CHECK_EQ(sum, 128);
    /* both coefficient sets give the same result */
    static int16_t x[E32_TAPS_MAX + 16], set[2][E32_COEF_LEN];
    int16_t half[80];
    for (uint32_t k = 0; k < sizeof x / sizeof x[0]; k++) x[k] = (int16_t)hash(k);
    for (uint32_t k = 0; k < 80; k++) half[k] = (int16_t)(hash(k + 5000u) % 20000u);
    e32_rx_coefs(set, half, 160);
    for (uint32_t k = 0; k < 8; k += 2)
        CHECK_EQ(e32_fir_model(x + k + 1, set[0], 40, 14), e32_fir_model(x + k, set[1], 41, 14));
}

static void test_gap_free(void)
{
    signal_at = sig_mixed;
    make_reference(140);
    for (uint32_t r = 0; r < N_RATES; r++) {
        BEGIN(r, 130);
        e32_rx_loop();
        end();
        CHECK_EQ(got.gaps, 0);
        CHECK_EQ(e32_rx_overruns, 0);
        CHECK_EQ(e32_rx_stats.harvests, 130);
        CHECK(e32_rx_stats.words_max <= 8);
        const double want = 122.0 * e32_rx_cfg.turn / e32_rx_cfg.d;       /* 8 turns: start, last frame */
        CHECK(got.samples > want - rates[r].frame && got.samples < want + 5.0 * e32_rx_cfg.turn / e32_rx_cfg.d);
    }
}

static uint32_t stall_at, stall_words;
static void core0_stall(void)
{
    core0();
    if (sim.turns == stall_at) sim.load = 100000u + stall_words * E32_WORD_CYCLES;
}

static void test_overrun(void)
{
    signal_at = sig_mixed;
    make_reference(140);
    for (uint32_t r = 0; r < N_RATES; r++)
        for (uint32_t k = 0; k < 16; k++) {
            BEGIN(r, 60);
            each_turn = core0_stall;
            stall_at = 20u + k % 3u;
            stall_words = 1700u + k * 1970u;           /* up to four turns; 1396 are what the turn has left */
            e32_rx_loop();
            CHECK_EQ(e32_rx_overruns, 1);
            CHECK_EQ(e32_rx_stats.overruns, 1);
            const uint32_t missed = (stall_words + 6666u) / E32_TURN_WORDS;
            end();
            CHECK_EQ(got.gaps, 1);
            /* missed turns and the memory of the filter, to within a turn */
            const uint32_t turn = e32_rx_cfg.turn / e32_rx_cfg.d + 1u;
            CHECK(got.largest >= missed * (turn - 2u));
            CHECK(got.largest <= (missed + 5u) * turn);
        }
}

static void test_starved(void)
{
    signal_at = sig_mixed;
    make_reference(560);
    for (uint32_t r = 4; r < N_RATES; r++) {
        if (rates[r].frame < 100) continue;
        BEGIN(r, 550);
        const uint32_t pause = 34u * rates[r].frame * e32_rx_cfg.d / e32_rx_cfg.turn + 60u;   /* 33 blocks gone */
        core0();                               /* hands out the empty blocks */
        got.paused = pause;
        e32_rx_loop();
        CHECK_EQ(e32_rx_overruns, 0);
        end();
        if (pause < 500u) {
            CHECK_EQ(got.full_max, E32_RX_EMPTY);
            CHECK_EQ(got.gaps, 1);
            CHECK_EQ(got.lost % rates[r].frame, 0);
        }
    }
}

static uint32_t holds_at[4], holds_n, hold_longer;
static uint32_t numbers_seen;
static uint16_t last_number;
static void core0_tune(void)
{
    core0();
    if (got.number != last_number) { last_number = got.number; numbers_seen++; }
    for (uint32_t k = 0; k < holds_n; k++) {
        if (sim.turns == holds_at[k]) {
            engine->hold(true);
            const uint64_t from = sim.word + rnd() % 6000u;      /* during the turn's work */
            sim.bad_from = from;
            sim.bad_to = from + (hold_longer ? 3u * E32_TURN_WORDS : 4000u) + SETTLE_WORDS;
            if (!hold_longer) CHECK_EQ(engine->hold(false), 2 * (k + 1u));
        }
        if (hold_longer && sim.turns == holds_at[k] + 3u) CHECK_EQ(engine->hold(false), 2 * (k + 1u));
    }
}

static void test_tune(void)
{
    signal_at = sig_mixed;
    make_reference(140);
    for (uint32_t r = 0; r < N_RATES; r++)
        for (hold_longer = 0; hold_longer < 2; hold_longer++)
            for (uint32_t seed = 0; seed < 4; seed++) {
                BEGIN(r, 100);
                each_turn = core0_tune;
                last_number = 0;
                numbers_seen = 0;
                holds_n = 2;
                holds_at[0] = 25;
                holds_at[1] = 60;
                e32_rx_loop();
                end();
                if (got.number != last_number) numbers_seen++;
                CHECK_EQ(numbers_seen, 2);
                CHECK_EQ(got.number, 4);
                CHECK_EQ(got.gaps, 2);
                CHECK_EQ(e32_rx_overruns, 0);
                /* 8 turns at most without the hold itself */
                CHECK(got.largest <= (8u + 3u * hold_longer) * (e32_rx_cfg.turn / e32_rx_cfg.d + 1u));
            }
}

static uint32_t dc_turns;
static double dc_sum[2], dc_peak;
static uint32_t dc_n;
static void core0_dc(void)
{
    for (espiq_block_t *b; (b = engine->take());) {
        const int16_t *v = (const int16_t *)(const void *)(b + 1);
        for (uint32_t k = 0; k < b->n; k++) {
            if (sim.turns > dc_turns) {
                dc_sum[0] += v[2 * k];
                dc_sum[1] += v[2 * k + 1];
                dc_n++;
            }
            if (fabs((double)v[2 * k]) > dc_peak) dc_peak = fabs((double)v[2 * k]);
        }
        spare[n_spare++] = b;
    }
    while (n_spare && engine->give(spare[n_spare - 1u])) n_spare--;
}

static void test_levels(void)
{
    /* nothing in, nothing out */
    signal_at = sig_zero;
    make_reference(60);
    BEGIN(5, 60);
    e32_rx_loop();
    end();
    CHECK_EQ(reference(false, 500), 0);
    /* the largest input fits: raw * 512 before the output, cut to 127 in ci8 */
    signal_at = sig_full;
    make_reference(60);
    for (uint32_t r = 0; r < N_RATES; r++) {
        BEGIN(r, 60);
        e32_rx_loop();
        end();
        CHECK(abs(reference(false, 500) + 512 * 512) <= 1 && abs(reference(true, 500) - 511 * 512) <= 1);
    }
    /* a tone on a large offset */
    signal_at = sig_mixed;
    for (uint32_t r = 5; r < 7; r++) {
        BEGIN(r, TURNS_MAX);
        got.compare = false;
        each_turn = core0_dc;
        dc_turns = 200;
        dc_sum[0] = dc_sum[1] = dc_peak = 0;
        dc_n = 0;
        e32_rx_loop();
        engine->stop();
        while (engine->reclaim()) {}
        CHECK(dc_n > 5000);
        CHECK(fabs(dc_sum[0] / dc_n) < 40 && fabs(dc_sum[1] / dc_n) < 40);       /* the offset is 183 * 32 = 5856 */
        CHECK(dc_peak > 200 * 32 && dc_peak < 260 * 32 + 1500);
    }
}

#define TONE_TURNS 12u

/* Level of a tone at the output, in dB against the input, from the plain reference */
static double response(uint32_t r, double hz)
{
    tone_hz = hz;
    signal_at = sig_tone;
    make_reference(TONE_TURNS);
    double re = 0, im = 0, w = 0;
    make_mid();
    const uint32_t first = (e32_rx_cfg.taps + e32_rx_cfg.first_taps / e32_rx_cfg.first_d) / e32_rx_cfg.d + 2u;
    const uint32_t n = TONE_TURNS * e32_rx_cfg.turn / e32_rx_cfg.d - first;
    const double fo = (double)rates[r].num / rates[r].den;
    for (uint32_t k = 0; k < n; k++) {
        const double win = 0.5 - 0.5 * cos(2 * PI * (k + 0.5) / n), a = -2 * PI * fmod(hz / fo * (first + k), 1.0);
        const double i = reference(false, first + k), q = reference(true, first + k);
        re += win * (i * cos(a) - q * sin(a));
        im += win * (i * sin(a) + q * cos(a));
        w += win;
    }
    return 20 * log10(sqrt(re * re + im * im) / w / (tone_amp * 512) + 1e-9);
}

static void test_response(void)
{
    static const struct { uint32_t r; double usable, fold; } want[] = {
        {0, 37900, 58}, {1, 77500, 50}, {2, 18100, 58}, {4, 116200, 47}, {5, 58700, 58}, {7, 150000, 43},
        {8, 220000, 35}, {11, 293300, 30},
    };
    tone_amp = 480;
    for (uint32_t k = 0; k < sizeof want / sizeof want[0]; k++) {
        const uint32_t r = want[k].r;
        const double fo = (double)rates[r].num / rates[r].den, edge = want[k].usable / 2;
        BEGIN(r, 1);
        const double mid = response(r, fo / 50);
        CHECK(fabs(mid) < 0.05);
        CHECK(fabs(response(r, edge) - mid) < 0.05);
        CHECK(fabs(response(r, -edge) - mid) < 0.05);
        /* a tone above the centre stays above it: the mirror side has nothing (checked by the phase in response()) */
        for (uint32_t m = 1; m < 6; m++) {
            CHECK(response(r, m * fo - edge) < -want[k].fold);
            CHECK(response(r, -(m * fo - edge * 0.96)) < -want[k].fold);
        }
        CHECK(response(r, 1e6 + edge / 3) < -want[k].fold);
        CHECK(response(r, 7e6 - edge / 3) < -want[k].fold);
    }
}

static void test_faults(void)
{
    signal_at = sig_mixed;
    make_reference(60);
    const espiq_profile_t p = {.rate_num = 100000, .rate_den = 1};
    const espiq_rx_frames_cfg_t cfg = {.format = ESPIQ_FMT_CI16, .frame_samples = 256};
    CHECK_EQ(engine->start(&p, &cfg), ESPIQ_ERR_NOT_SUPPORTED);
    engine->stop();
    CHECK(!engine->reclaim());
    BEGIN(0, 50);
    sim.dead = true;                           /* the engine does not start: the loop must end */
    e32_rx_loop();
    uint32_t overruns;
    CHECK_EQ(engine->status(&overruns), ESPIQ_ERR_HW);
    end();
    BEGIN(0, 50);                              /* and it works again */
    e32_rx_loop();
    CHECK_EQ(engine->status(&overruns), ESPIQ_OK);
    end();
    CHECK(got.samples > 700);
}

int main(void)
{
    engine = e32_rx_engine.frames;
    rnd_state = getenv("SEED") ? (uint32_t)atoi(getenv("SEED")) : 1u;
    RUN(test_kernel_model);
    RUN(test_gap_free);
    RUN(test_overrun);
    RUN(test_starved);
    RUN(test_tune);
    RUN(test_levels);
    RUN(test_response);
    RUN(test_faults);
    return test_summary();
}
