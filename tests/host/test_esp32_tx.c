/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter of the ESP32 (firmware/chips/esp32/tx_filter.c, tx_loop.c) with a recorder in place of the converter.
 * The reference filters the whole signal in one piece: it knows nothing of blocks, of the ring and of the two copies of
 * the samples, and every word the converter gets has to equal it.
 */
#include <math.h>
#include <string.h>

#include "e32.h"
#include "espiq/dsp.h"
#include "filters_tx.h"
#include "test.h"
#include "tx.h"
#include "tx_hw.h"

#define PI        3.14159265358979323846
#define N_RATES   (sizeof tx_filters / sizeof tx_filters[0])
#define SAMPLES   6000u
#define WORDS_MAX (SAMPLES * 16u * 24u)
#define LIMIT     160

volatile bool e32_core1_stop;

static uint32_t rnd_state = 1;
static uint32_t rnd(void)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return rnd_state >> 8;
}

/* ---------- the converter ---------- */

static uint32_t ring[E32_TX_RING];
static uint32_t words[WORDS_MAX + 1u], n_words, words_end;
static uint64_t now, first, worst;     /* cycles */
static void (*core0)(void);            /* called after every word */

uint32_t e32_hw_cycles(void) { now += 2; return (uint32_t)now; }

void e32_hw_convert(uint32_t word)
{
    if (!n_words) first = now;
    const uint64_t late = now - first - (uint64_t)n_words * e32_tx_cycles + 2u;
    /* Wraps if it is early: then it is huge. The silence after a stop does not wait for its time. */
    if (late > worst && !e32_core1_stop) worst = late;
    now += 12;
    if (n_words <= WORDS_MAX) words[n_words] = word;
    if (++n_words >= words_end) e32_core1_stop = true;
    if (core0) core0();
}

static void restart(uint32_t end)
{
    n_words = 0;
    worst = 0;
    words_end = end;
    e32_core1_stop = false;
    e32_tx_ring = ring;
}

/* ---------- the source: a signal in pieces of any length ---------- */

static int16_t sig[2 * SAMPLES];       /* full scale 16384 */
static bool silent[SAMPLES];           /* missing samples */
static int16_t wire16[2 * SAMPLES];
static int8_t wire8[2 * SAMPLES];
static uint32_t given;
static bool ci8, whole;
static volatile int32_t gain;

static const void *span(void *ctx, uint32_t most, uint32_t *n)
{
    CHECK(ctx == sig && most >= 1);
    uint32_t k = whole ? most : 1u + rnd() % most;
    if (given >= SAMPLES) { *n = k; return NULL; }
    if (k > SAMPLES - given) k = SAMPLES - given;
    uint32_t same = 1;
    while (same < k && silent[given + same] == silent[given]) same++;
    const uint32_t at = given;
    given += same;
    *n = same;
    if (silent[at]) return NULL;
    return ci8 ? (const void *)(wire8 + 2 * at) : (const void *)(wire16 + 2 * at);
}

static espiq_err_t begin(uint32_t r)
{
    const espiq_profile_t p = {.rate_num = tx_filters[r].rate_num, .rate_den = tx_filters[r].rate_den};
    const espiq_tx_source_t s = {.ctx = sig, .span = span, .gain = &gain,
                                 .format = ci8 ? ESPIQ_FMT_CI8 : ESPIQ_FMT_CI16};
    given = 0;
    for (uint32_t k = 0; k < 2 * SAMPLES; k++) {
        wire16[k] = sig[k];
        if (ci8) { wire8[k] = (int8_t)(sig[k] >> 7); sig[k] = (int16_t)(wire8[k] * 128); }
    }
    return e32_tx_filter_start(&p, &s, LIMIT);
}

/* ---------- reference ---------- */

static int16_t coefficient(const int16_t *half, uint32_t all, uint32_t at)
{
    return half[at < all / 2u ? at : all - 1u - at];
}

static int16_t mid[2][2 * SAMPLES];    /* the values between the filters */

static void first_filter(const e32_tx_filter_t *f)
{
    for (uint32_t r = 0; r < 2; r++)
        for (uint32_t m = 0; m < 2 * SAMPLES; m++) {
            int64_t sum = 0;
            for (uint32_t j = 0; j < f->taps && j <= m / 2u; j++) {
                const uint32_t n = m / 2u - j;
                if (!silent[n]) sum += (int64_t)sig[2 * n + r] * coefficient(f->first, 2u * f->taps, m % 2u + 2u * j);
            }
            CHECK(sum >= INT32_MIN && sum <= INT32_MAX);
            sum >>= 14;
            mid[r][m] = (int16_t)(sum > 32767 ? 32767 : sum < -32768 ? -32768 : sum);
        }
}

static int32_t point(const e32_tx_filter_t *f, uint32_t n, uint32_t r)         /* number n, raw * 64 */
{
    const uint32_t m = f->up / 2u;
    int64_t sum = 0;
    for (uint32_t j = 0; j < 8u && j <= n / m; j++)
        sum += (int64_t)mid[r][n / m - j] * coefficient(f->second, 8u * m, n % m + m * j);
    CHECK(sum >= INT32_MIN && sum <= INT32_MAX);
    const int32_t v = (int32_t)((sum * gain) >> 28), top = LIMIT * 64;
    return v > top ? top : v < -top ? -top : v;
}

/* Step k of the line from a to b in the point before it; the loop's lines may end up to a few 2^-22 beside b. */
static bool is_step(uint32_t bits, int32_t a, int32_t b, uint32_t k, uint32_t steps)
{
    const double v = (a + (double)(b - a) * k / steps) / 64;
    return fabs((int32_t)(bits << 22) / 4194304. - v) <= .5 + 1e-4;
}

static uint32_t compare(uint32_t r, uint32_t points)
{
    const e32_tx_filter_t *f = &tx_filters[r];
    uint32_t wrong = 0, at = f->steps;     /* the first point waits for one group */
    int32_t i0 = 0, q0 = 0;
    first_filter(f);
    for (uint32_t m = 0; m < points; m++) {
        const int32_t i1 = point(f, m, 0), q1 = point(f, m, 1);
        for (uint32_t k = 0; k < f->steps; k++, at++)
            wrong += !is_step(words[at], i0, i1, k, f->steps) || !is_step(words[at] >> 10, q0, q1, k, f->steps) ||
                     words[at] >> 20;
        i0 = i1;
        q0 = q1;
    }
    return wrong;
}

/* ---------- tests ---------- */

static void refill(void)
{
    static uint32_t wait;
    if (wait) { wait--; return; }
    e32_tx_fill(1024u + rnd() % 1500u);
    wait = rnd() % 4000u;              /* 1000 points: far less than the ring holds */
}

static void test_exact(void)
{
    core0 = refill;
    for (uint32_t r = 0; r < N_RATES; r++)
        for (uint32_t form = 0; form < 2; form++) {
            ci8 = form;
            whole = r & 1u;
            gain = r == 2 ? 1234 : 6400;
            for (uint32_t k = 0; k < SAMPLES; k++) {
                silent[k] = k > 2000 && (k / 37) % 5 == 0;
                /* noise far beyond full scale, then the largest input there is, then a usual level */
                const int32_t a = k < 1000 ? 32767 : 12000;
                const bool most = k >= 1000 && k < 1500;
                sig[2 * k] = (int16_t)(most ? k & 1 ? 32767 : -32768 : (int32_t)(rnd() % (2u * (uint32_t)a)) - a);
                sig[2 * k + 1] = (int16_t)(most ? -32768 : (int32_t)(rnd() % (2u * (uint32_t)a)) - a);
            }
            CHECK_EQ(begin(r), ESPIQ_OK);
            const uint32_t points = (SAMPLES - 100u) * tx_filters[r].up;
            const uint32_t steps = tx_filters[r].steps;
            restart(steps * (points + 1u));
            CHECK(e32_tx_fill(E32_TX_RING) > E32_TX_RING - 1024u && e32_tx_fill(E32_TX_RING) == 0);
            e32_tx_loop();
            CHECK_EQ(compare(r, points), 0);
            CHECK_EQ(words[steps * (points + 1u)], 0);                    /* silence at the end */
            CHECK_EQ(e32_tx_dry, 0);
            CHECK_EQ(e32_tx_late, 0);
            CHECK(e32_tx_least > 0 && e32_tx_least < E32_TX_RING);
            CHECK(worst <= 40);                                /* every word at its time */
        }
}

static void line(uint32_t skip, uint32_t n, double f, double *level)       /* raw amplitude; f in cycles per word */
{
    double re = 0, im = 0, sum = 0;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t w = words[skip + k];
        const double i = (int32_t)(w << 22) >> 22, q = (int32_t)(w << 12) >> 22;
        const double g = .5 - .5 * cos(2 * PI * (k + .5) / n), c = cos(2 * PI * f * k), s = -sin(2 * PI * f * k);
        re += g * (i * c - q * s);
        im += g * (i * s + q * c);
        sum += g;
    }
    *level = 20 * log10(hypot(re, im) / sum + 1e-9);
}

/* Tones over the usable band: level, side, mirror image and the images of the interpolation. */
static void test_tones(void)
{
    core0 = refill;
    ci8 = false;
    gain = espiq_tx_gain(100, 0);
    CHECK_EQ(gain, 6400);
    memset(silent, 0, sizeof silent);
    for (uint32_t r = 0; r < N_RATES; r++)
        for (int t = -2; t <= 2; t++) {
            const double edge = tx_filters[r].up == 4 ? .457 : .47;            /* of the usable band */
            const double f = t * edge / 2 + .0015, up = (double)tx_filters[r].steps * tx_filters[r].up;
            for (uint32_t k = 0; k < SAMPLES; k++) {
                sig[2 * k] = (int16_t)lrint(16384 * cos(2 * PI * f * k));
                sig[2 * k + 1] = (int16_t)lrint(16384 * sin(2 * PI * f * k));
            }
            CHECK_EQ(begin(r), ESPIQ_OK);
            const uint32_t skip = 200u * (uint32_t)up, n = 2000u * (uint32_t)up;       /* whole periods */
            restart(skip + n);
            e32_tx_fill(E32_TX_RING);
            e32_tx_loop();
            double level, other, most = -99;
            line(skip, n, f / up, &level);
            CHECK(fabs(level - 40) < .03);
            line(skip, n, -f / up, &other);
            CHECK(other < level - 60);
            for (int m = -16; m <= 16; m++) {
                if (!m) continue;
                line(skip, n, (f + m) / up, &other);
                if (other > most) most = other;
            }
            CHECK(most < level - (tx_filters[r].up == 4 ? 34.5 : 47.5));
        }
}

static void test_gain(void)
{
    core0 = NULL;
    whole = true;
    memset(silent, 0, sizeof silent);
    for (uint32_t k = 0; k < 2 * SAMPLES; k++) sig[k] = 16384;
    gain = 6400;
    CHECK_EQ(begin(3), ESPIQ_OK);           /* 8 points per sample, 8 steps per point */
    restart(8 * 6000);
    e32_tx_fill(4000);
    gain = espiq_tx_gain(100, -600);
    e32_tx_fill(4000);
    e32_tx_loop();
    CHECK_EQ(words[8 * 3500], 100u | 100u << 10);
    CHECK_EQ(words[8 * 4090], 50u | 50u << 10);
}

/* Core 0 stops: silence, counted, and the loop goes on when there is something again. */
static void late_core0(void)
{
    if (n_words == 8 * 3000 && atomic_load(&e32_tx_filled) == 2000u) {
        for (uint32_t k = 0; k < 500; k++) ring[2000u + k] = 640u;
        atomic_store(&e32_tx_filled, 2500u);
    }
}

static void test_dry(void)
{
    core0 = late_core0;
    CHECK_EQ(begin(3), ESPIQ_OK);
    for (uint32_t k = 0; k < 2000; k++) ring[k] = 640u;
    atomic_store(&e32_tx_filled, 2000u);
    restart(8 * 4000);
    e32_tx_loop();
    CHECK_EQ(words[8 * 1999], 10);
    CHECK_EQ(words[8 * 2002], 0);
    CHECK_EQ(words[8 * 3100], 10);
    CHECK_EQ(words[8 * 3600], 0);
    CHECK_EQ(e32_tx_dry, 1500);
    CHECK_EQ(e32_tx_least, E32_TX_RING);
    e32_tx_fill(8);
    CHECK_EQ(e32_tx_least, 0);
    CHECK_EQ(atomic_load(&e32_tx_played), 2500);
}

/* A sample has left the converter completely e32_tx_latency() after the filter took it. */
static void test_latency(void)
{
    core0 = NULL;
    memset(silent, 0, sizeof silent);
    gain = 6400;
    for (uint32_t r = 0; r < N_RATES; r++) {
        memset(sig, 0, sizeof sig);
        CHECK_EQ(begin(r), ESPIQ_OK);
        const uint32_t up = tx_filters[r].up, n = e32_tx_fill(E32_TX_RING) / up;
        CHECK_EQ(given, n);
        CHECK(n + tx_filters[r].taps + 4u < e32_tx_latency());
    }
    const espiq_profile_t other = {.rate_num = 100000, .rate_den = 1};
    CHECK_EQ(e32_tx_filter_start(&other, &(espiq_tx_source_t){0}, LIMIT), ESPIQ_ERR_NOT_SUPPORTED);
}

static uint32_t change_at;
static uint32_t loops[2][100];
static void change(void) { if (n_words == change_at) e32_tx_words = loops[1]; }

static void test_burst(void)
{
    for (uint32_t k = 0; k < 100; k++) { loops[0][k] = k + 1; loops[1][k] = k + 1001; }
    core0 = change;
    change_at = 0;
    e32_tx_words = loops[0];
    e32_tx_words_n = 100;
    e32_tx_repeats = 3;
    e32_tx_cycles = 60;
    e32_tx_over = false;
    restart(100000);
    e32_tx_burst();
    CHECK(e32_tx_over);
    CHECK_EQ(n_words, 301);
    for (uint32_t k = 0; k < 300; k++) CHECK_EQ(words[k], k % 100 + 1);
    CHECK_EQ(words[300], 0);
    CHECK(worst <= 40);
    /* endless, new content in the middle, stopped */
    change_at = 250;
    e32_tx_repeats = 0;
    e32_tx_over = false;
    restart(777);
    e32_tx_burst();
    CHECK(!e32_tx_over);
    CHECK_EQ(n_words, 778);
    for (uint32_t k = 0; k < 777; k++) CHECK_EQ(words[k], k % 100 + (k < 250 ? 1 : 1001));
    CHECK_EQ(words[777], 0);
}

int main(void)
{
    RUN(test_exact);
    RUN(test_tones);
    RUN(test_gain);
    RUN(test_dry);
    RUN(test_latency);
    RUN(test_burst);
    return test_summary();
}
