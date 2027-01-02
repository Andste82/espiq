/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter of the ESP32-S3 (firmware/chips/esp32s3/tx.c, tx_loop.c) with a simulated playback engine that goes
 * round the banks and records what it plays. The reference interpolates the whole signal in one piece. Nothing
 * radiates here.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "engine_hw.h"
#include "espiq/dsp.h"
#include "kernels.h"
#include "s3.h"
#include "test.h"
#include "tx.h"

#define PI 3.14159265358979323846
#define PLAYED_MAX 700000u

/* ---------- parts of the chip that are not under test ---------- */

_Alignas(16) uint8_t s3_work[S3_WORK_BYTES];
volatile bool s3_core1_stop;
static uint32_t receiver_on, watchdog;
static void (*job)(void);              /* a loop with repeats: the test runs it */
static void (*at_rest)(void);          /* what core 0 does meanwhile */
bool s3_core1_busy(void) { return job != NULL; }
void s3_core1_run(void (*next)(void))
{
    s3_core1_stop = false;
    if (next == s3_tx_repeat) job = next;
    else CHECK(next == s3_tx_loop);
}
void s3_core1_join(uint32_t limit_us) { (void)limit_us; }
void s3_receiver_on(void) { receiver_on++; }
int32_t s3_transmitter_level(int32_t cdb) { return cdb; }
static espiq_err_t on_result;
espiq_err_t s3_transmitter_on(uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)corr_ppb;
    *actual_hz = hz;
    return on_result;
}
void espiq_watchdog_start(uint32_t ms, int domain) { (void)ms; (void)domain; watchdog = 1; }
void espiq_watchdog_feed(void) { CHECK(watchdog); }
void espiq_watchdog_stop(void) { watchdog = 0; }

/* ---------- the simulated engine ---------- */

static uint32_t banks[2][S3_BANK_WORDS];
static uint32_t played[PLAYED_MAX], n_played;
static struct {
    uint64_t now, begin, word;
    uint32_t n, owner, turns, turns_end, calls, load, stall_at, stall;
    bool runs;
} sim;
static uint32_t rnd_state;
static uint32_t rnd(void)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return rnd_state >> 8;
}

static void advance(uint32_t cycles)
{
    sim.now += cycles;
    if (!sim.runs) return;
    for (const uint64_t end = (sim.now - sim.begin) / S3_TX_WORD_CYCLES; sim.word < end; sim.word++) {
        const uint32_t at = (uint32_t)(sim.word % sim.n), a = banks[0][at], b = banks[1][at];
        if (sim.owner == S3_OWNER_BOTH && !sim.stall && !at_rest) CHECK_EQ(a, b);      /* whichever it reads */
        if (n_played < PLAYED_MAX) played[n_played++] = sim.owner & S3_OWNER_0 ? a : b;
    }
}

uint32_t *s3_hw_bank(uint32_t b) { return banks[b]; }
uint32_t s3_hw_index(void) { return 0; }
uint32_t s3_hw_cycles(void)
{
    if (sim.runs && ++sim.calls == 1) advance(sim.turns == sim.stall_at ? sim.stall : sim.load);
    advance(2);
    return (uint32_t)sim.now;
}
void s3_hw_owner(uint32_t owners)
{
    advance(20);
    const bool handed = sim.runs && owners != S3_OWNER_BOTH;
    sim.owner = owners;
    if (!handed) return;
    sim.calls = 0;
    sim.load = 20000u + rnd() % 8000u;
    s3_tx_engine.feed();
    if (++sim.turns >= sim.turns_end) s3_core1_stop = true;
}
void s3_hw_capture(void) { CHECK(false); }
void s3_hw_play(uint32_t n, bool fast)
{
    CHECK(!fast && n <= S3_PLAY_MAX);
    sim.runs = true;
    sim.n = n;
    sim.word = 0;
    sim.begin = sim.now + 12;
    advance(12);
}
void s3_hw_stop(void) { sim.runs = false; sim.owner = 0; }
void s3_hw_rest(uint32_t *state)
{
    (void)state;
    advance(240000u);
    if (at_rest) at_rest();
}
void s3_hw_breathe(uint32_t *state) { (void)state; advance(rnd() % 3000u); }

/* ---------- the source ---------- */

static uint32_t taken, source_end;
static double tone, amplitude;
static uint8_t format;
static int16_t out16[2 * 64];
static int8_t out8[2 * 64];
static void sample(uint32_t k, double *i, double *q)
{
    *i = k < source_end ? amplitude * cos(2 * PI * tone * k) : 0;
    *q = k < source_end ? amplitude * sin(2 * PI * tone * k) : 0;
}
static const void *span(void *ctx, uint32_t most, uint32_t *n)
{
    (void)ctx;
    const uint32_t k = 1u + rnd() % 64u;
    *n = k < most ? k : most;
    if (taken >= source_end) { taken += *n; return NULL; }
    for (uint32_t j = 0; j < *n; j++) {
        double i, q;
        sample(taken + j, &i, &q);
        out16[2 * j] = (int16_t)lrint(i * 16384);
        out16[2 * j + 1] = (int16_t)lrint(q * 16384);
        out8[2 * j] = (int8_t)lrint(i * 127);
        out8[2 * j + 1] = (int8_t)lrint(q * 127);
    }
    taken += *n;
    return format == ESPIQ_FMT_CI8 ? (const void *)out8 : out16;
}

static const struct { uint32_t num, den; } rates[] = {{62500, 3}, {125000, 3}, {62500, 1}, {250000, 3}, {125000, 1},
                                                      {500000, 3}, {250000, 1}, {1000000, 3}};
#define N_RATES (sizeof rates / sizeof rates[0])
static volatile int32_t gain;

static void run(uint32_t r, uint8_t fmt, uint32_t turns)
{
    const espiq_profile_t p = {.rate_num = rates[r].num, .rate_den = rates[r].den, .native_hz = 40000000};
    const espiq_tx_source_t source = {.span = span, .gain = &gain, .format = fmt};
    uint32_t latency;
    memset(&sim, 0, sizeof sim);
    sim.now = 0xffff0000u;
    sim.turns_end = turns;
    n_played = taken = 0;
    format = fmt;
    gain = espiq_tx_gain(s3_tx_engine.raw_full, 0);
    watchdog = 1;
    CHECK_EQ(s3_tx_engine.stream_start(&p, &source, &latency), ESPIQ_OK);
    CHECK_EQ(latency, S3_TX_RING + 16u + 2u * s3_tx_n);
}

static int32_t rail(uint32_t w, uint32_t shift) { return (int32_t)(w << (22u - shift)) >> 22; }

/* Power at frequency f (of 40 MHz) in the recorded words n from begin on, in raw amplitude. */
static double at(double f, uint32_t begin, uint32_t n)
{
    double re = 0, im = 0, weight = 0;
    for (uint32_t k = 0; k < n; k++) {
        const double w = 0.5 - 0.5 * cos(2 * PI * (k + 0.5) / n), a = -2 * PI * fmod(f * k, 1.0);
        const double i = w * rail(played[begin + k], 0), q = w * rail(played[begin + k], 10);
        re += i * cos(a) - q * sin(a);
        im += i * sin(a) + q * cos(a);
        weight += w;
    }
    return hypot(re, im) / weight;
}

/* ---------- tests ---------- */

/* Every word against the filter in one piece, with the kernels' models: nothing is lost or doubled at any border. */
static void test_gap_free(void)
{
    static int16_t in[2][4000];
    source_end = ~0u;
    tone = 0.0937;
    amplitude = 0.95;
    for (uint32_t r = 0; r < N_RATES; r++) for (uint8_t fmt = 0; fmt < 2u; fmt++) {
        run(r, fmt ? ESPIQ_FMT_CI8 : ESPIQ_FMT_CI16, 50);
        s3_tx_loop();
        CHECK_EQ(s3_tx_stats.late, 0);
        CHECK_EQ(s3_tx_stats.segments, 50);
        const uint32_t up = s3_tx_up, line = s3_tx_line, samples = 40u * s3_tx_n;
        const s3_tx_work_t *const w = (const s3_tx_work_t *)(const void *)s3_work;
        CHECK(samples + 16u <= 4000u && n_played > samples * up * line);
        for (uint32_t k = 0; k < samples; k++) {
            double v[2];
            sample(k, &v[0], &v[1]);
            for (uint32_t rl = 0; rl < 2u; rl++) {
                const int32_t x = fmt ? (int32_t)lrint(v[rl] * 127) * 128 : (int32_t)lrint(v[rl] * 16384);
                in[rl][16u + k] = (int16_t)(x * gain >> 14);
            }
        }
        for (uint32_t rl = 0; rl < 2u; rl++) memset(in[rl], 0, 32);
        int16_t curve[2 * 81] = {0};
        static uint32_t words[80 * 24];
        uint32_t wrong = 0;
        for (uint32_t k = 0; k < samples; k++) {
            for (uint32_t rl = 0; rl < 2u; rl++) s3_phases_model(in[rl] + 1 + k, w->points, up, curve + 2 + rl, 15);
            s3_ramp_model(words, curve, up, line / 4u, w->line);
            curve[0] = curve[2 * up];
            curve[1] = curve[2 * up + 1];
            wrong += memcmp(words, played + S3_TX_BEHIND + k * up * line, up * line * 4u) != 0;
        }
        CHECK_EQ(wrong, 0);
    }
}

/* Level and images of a tone at the edge of the band. */
static void test_spectrum(void)
{
    source_end = ~0u;
    tone = 0.375;
    amplitude = 1;
    for (uint32_t r = 0; r < N_RATES; r++) {
        run(r, ESPIQ_FMT_CI16, 48);
        s3_tx_loop();
        const double rate = (double)rates[r].num / rates[r].den / 40e6;
        const uint32_t sample_words = s3_tx_up * s3_tx_line, begin = 20u * sample_words;
        const uint32_t n = (uint32_t)(160000u / sample_words) * sample_words;
        CHECK(n_played >= begin + n);
        const double wanted = at(0.375 * rate, begin, n);
        CHECK(fabs(20 * log10(wanted / s3_tx_engine.raw_full)) < 0.3);
        static const double images[] = {-1, 1, 2, -2, 5};
        for (uint32_t k = 0; k < 5u; k++)
            CHECK(20 * log10(at((0.375 + images[k]) * rate, begin, n) / wanted) < -48);
        CHECK(20 * log10(at(-0.375 * rate, begin, n) / wanted) < -50);
        for (int32_t k = -1; k <= 1; k += 2)
            CHECK(20 * log10(at(0.375 * rate + k / (double)s3_tx_line, begin, n) / wanted) < -46);
    }
}

/* Behind the last sample there is silence, and the chip's own zeros count as played. */
static void test_end(void)
{
    source_end = 500;
    tone = 0.1;
    amplitude = 0.9;
    run(5, ESPIQ_FMT_CI16, 60);
    s3_tx_loop();
    CHECK_EQ(s3_tx_stats.late, 0);
    const uint32_t last = (500u + 16u + 1u) * s3_tx_up * s3_tx_line;
    uint32_t loud = 0, before = 0;
    for (uint32_t k = last; k < n_played; k++) loud += played[k] != 0;
    for (uint32_t k = last - 30000u; k < last - 20000u; k++) before += played[k] != 0;
    CHECK_EQ(loud, 0);
    CHECK(before > 9000u);
    source_end = ~0u;
}

/* A turn that is not ready in time: a hole, then the signal goes on as before. */
static void test_late(void)
{
    amplitude = 0.9;
    tone = 0;                                  /* constant: what is not the level is a fault */
    for (uint32_t k = 0; k < 6; k++) {
        run(3, ESPIQ_FMT_CI16, 60);
        sim.stall_at = 20;
        sim.stall = (s3_tx_n * s3_tx_up * s3_tx_line) * S3_TX_WORD_CYCLES + 1000u + k * 20000u;
        s3_tx_loop();
        CHECK(s3_tx_stats.late >= 1 && s3_tx_stats.late <= 3);
        CHECK(s3_tx_stats.margin_min < 0);
        const uint32_t ring = 2u * s3_tx_n * s3_tx_up * s3_tx_line;
        uint32_t holes = 0, strange = 0;
        for (uint32_t j = 30000; j < n_played; j++) {
            holes += played[j] == 0;
            strange += played[j] != 0 && abs(rail(played[j], 0) - 180) > 2;
        }
        CHECK(holes > 0 && holes <= 2u * ring);
        CHECK_EQ(strange, 0);
    }
}

static void test_loops(void)
{
    const espiq_profile_t p = {.rate_num = 40000000, .rate_den = 1, .native_hz = 40000000};
    memset(&sim, 0, sizeof sim);
    CHECK_EQ(s3_tx_engine.loop_play(&p, 1, 0), ESPIQ_ERR_ARG);
    CHECK_EQ(s3_tx_engine.loop_play(&p, 16384, 0), ESPIQ_ERR_ARG);
    CHECK(s3_tx_engine.loop_buffer() == banks[0]);
    CHECK_EQ(s3_tx_engine.loop_play(&p, 1000, 0), ESPIQ_OK);
    CHECK(sim.runs && sim.owner == S3_OWNER_0 && sim.n == 1000);
    CHECK(s3_tx_engine.loop_buffer() == banks[1]);
    memcpy(banks[1], banks[0], sizeof banks[0]);
    CHECK_EQ(s3_tx_engine.loop_play(&p, 1000, 0), ESPIQ_OK);
    CHECK(sim.runs && sim.owner == S3_OWNER_1);
    CHECK(!s3_tx_engine.loop_done());
    s3_tx_engine.off();
    CHECK(!sim.runs && sim.owner == 0);
}

static const espiq_profile_t loop_profile = {.rate_num = 40000000, .rate_den = 1, .native_hz = 40000000};
static uint32_t rests, swap_at;

static void exchange(void)
{
    if (++rests != swap_at) return;
    uint32_t *const b = s3_tx_engine.loop_buffer();
    for (uint32_t k = 0; k < 1000u; k++) b[k] = 5000u + k;
    CHECK_EQ(s3_tx_engine.loop_play(&loop_profile, 1000, 7), ESPIQ_OK);
}

/* Repeats: their number, an exchange on the way, and silence at the end, also if an exchange comes too late. */
static void test_repeats(void)
{
    static const struct { uint32_t repeats, swap_at; } c[] = {{5, 0}, {15, 0}, {100, 0}, {600, 0}, {600, 1},
                                                              {600, 2}};
    for (uint32_t t = 0; t < sizeof c / sizeof c[0]; t++) {
        s3_tx_engine.off();
        memset(&sim, 0, sizeof sim);
        sim.turns_end = UINT32_MAX;                    /* an exchange is no turn of a stream */
        memset(banks, 0xff, sizeof banks);             /* old samples */
        n_played = rests = 0;
        swap_at = c[t].swap_at;
        at_rest = exchange;
        uint32_t *const b = s3_tx_engine.loop_buffer();
        for (uint32_t k = 0; k < 1000u; k++) b[k] = 1000u + k;
        CHECK_EQ(s3_tx_engine.loop_play(&loop_profile, 1000, c[t].repeats), ESPIQ_OK);
        CHECK(!s3_tx_engine.loop_done());
        job();
        job = NULL;
        CHECK(s3_tx_engine.loop_done());
        uint32_t wrong = 0, fresh = 0, length = 0;
        for (uint32_t k = 0; k < n_played; k++) {
            if (!played[k]) continue;
            length = k + 1u;
            const uint32_t base = played[k] >= 5000u ? 5000u : 1000u;
            fresh += base == 5000u;
            wrong += played[k] != base + k % 1000u;
        }
        CHECK_EQ(wrong, 0);
        CHECK((fresh != 0) == (swap_at != 0));
        if (c[t].repeats <= 15u) CHECK_EQ(length, c[t].repeats * 1000u);
        else CHECK(length >= c[t].repeats * 1000u && length < c[t].repeats * 1000u + 100u);
        /* a level set at the last moment, before the end is noticed */
        uint32_t *const late = s3_tx_engine.loop_buffer();
        for (uint32_t k = 0; k < 1000u; k++) late[k] = 7000u;
        CHECK_EQ(s3_tx_engine.loop_play(&loop_profile, 1000, c[t].repeats), ESPIQ_OK);
        n_played = 0;
        advance(60000u);
        CHECK(n_played > 9000u);
        for (uint32_t k = 0; k < n_played; k++) wrong += played[k] != 0;
        CHECK_EQ(wrong, 0);
        s3_tx_engine.off();
    }
    at_rest = NULL;
}

/* A short loop is exchanged as a whole, with the silence behind it. */
static void test_short_exchange(void)
{
    s3_tx_engine.off();
    memset(&sim, 0, sizeof sim);
    memset(banks, 0xff, sizeof banks);
    uint32_t *b = s3_tx_engine.loop_buffer();
    for (uint32_t k = 0; k < 1000u; k++) b[k] = 1000u + k;
    CHECK_EQ(s3_tx_engine.loop_play(&loop_profile, 1000, 5), ESPIQ_OK);
    b = s3_tx_engine.loop_buffer();
    CHECK(b == banks[1]);
    for (uint32_t k = 0; k < 1000u; k++) b[k] = 5000u + k;
    CHECK_EQ(s3_tx_engine.loop_play(&loop_profile, 1000, 5), ESPIQ_OK);
    for (uint32_t k = 0; k < s3_tx_words; k++) CHECK_EQ(b[k], k < 5000u ? 5000u + k % 1000u : 0u);
    job = NULL;
    s3_tx_engine.off();
}

static void test_chain(void)
{
    uint64_t hz;
    receiver_on = watchdog = 0;
    s3_tx_engine.off();
    CHECK_EQ(receiver_on, 0);
    CHECK_EQ(s3_tx_engine.on(NULL, 2440000000u, 0, &hz), ESPIQ_OK);
    CHECK(watchdog);
    CHECK(sim.runs && sim.owner == S3_OWNER_1);        /* silent, not the last word of an earlier signal */
    for (uint32_t k = 0; k < sim.n; k++) CHECK_EQ(banks[1][k], 0);
    s3_tx_engine.off();
    CHECK(receiver_on == 1 && !watchdog);
    on_result = ESPIQ_ERR_RANGE;               /* no lock: nothing stays on */
    CHECK_EQ(s3_tx_engine.on(NULL, 2440000000u, 0, &hz), ESPIQ_ERR_RANGE);
    CHECK(receiver_on == 2 && !watchdog);
}

int main(void)
{
    RUN(test_gap_free);
    RUN(test_spectrum);
    RUN(test_end);
    RUN(test_late);
    RUN(test_loops);
    RUN(test_repeats);
    RUN(test_short_exchange);
    RUN(test_chain);
    return test_summary();
}
