/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The transmit filters of espiq_dsp: level, images, limits. */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>

#include "espiq/dsp.h"
#include "test.h"

static uint32_t rnd(void)
{
    static uint32_t x = 1;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return x;
}

static double word_level(const uint32_t *w, uint32_t n, double f)      /* raw amplitude at f cycles per word */
{
    double re = 0, im = 0, sum = 0;
    for (uint32_t k = 0; k < n; k++) {
        const double i = (int32_t)(w[k] << 22) >> 22, q = (int32_t)(w[k] << 12) >> 22;
        const double g = .5 - .5 * cos(2 * M_PI * (k + .5) / n), c = cos(2 * M_PI * f * k), s = -sin(2 * M_PI * f * k);
        re += g * (i * c - q * s);
        im += g * (i * s + q * c);
        sum += g;
    }
    return sqrt(re * re + im * im) / sum;
}

/* A tone anywhere in the pass band comes out at its level, its images far below it. */
static void tones(bool narrow, double images, uint32_t hold2)
{
    enum { N = 256, LOG = 2, MOST = 15 };
    const uint32_t UP = ESPIQ_TX_UP * (hold2 << LOG >> 1);
    static int16_t in[2 * (N + 16)];
    static int8_t in8[2 * (N + 16)];
    static int32_t mid[ESPIQ_TX_UP * (N + 16) + 1];
    static uint32_t words[ESPIQ_TX_UP * (MOST << LOG >> 1) * (N + 16)];
    for (int t = -8; t <= 8; t++) {
        const double f = t * 0.05;                       /* +-0.4 of the input rate */
        for (int k = 0; k < 2 * (N + 16); k++) {
            const double v = k & 1 ? sin(2 * M_PI * f * (k / 2)) : cos(2 * M_PI * f * (k / 2));
            in[k] = (int16_t)lrint(16384 * v);
            in8[k] = (int8_t)lrint(127 * v);
        }
        espiq_tx_interp_t c;
        espiq_tx_interp_init(&c, espiq_tx_gain(150, 0), 200);
        for (int at = 0, k = 7; at < N + 16; at += k, k = N + 16 - at < 16 ? N + 16 - at
            : 16) {   /* state carries over */
            if (narrow) espiq_tx_interp8(&c, in8 + 2 * at, (uint32_t)k, mid + ESPIQ_TX_UP * at);
            else espiq_tx_interp(&c, in + 2 * at, (uint32_t)k, mid + ESPIQ_TX_UP * at);
        }
        espiq_tx_ramps(mid, ESPIQ_TX_UP * (N + 16) - 1, LOG, hold2, words);
        const uint32_t *w = words + 15 * UP;             /* settled */
        const double level = word_level(w, N * UP, f / UP);
        CHECK(level > 150 * 0.95 && level < 150 * 1.02);
        for (int m = -40; m <= 40; m++)                  /* the steps: 16 per input sample */
            if (m) CHECK(20 * log10(word_level(w, N * UP, (m + f) / UP) / level) < (m % 16 ? images : -31));
    }
}
static void test_tx_tones(void) { tones(false, -37, 12); tones(false, -37, 15); }
static void test_tx_tones8(void) { tones(true, -36, 12); tones(true, -36, 15); }

static int32_t largest(const int32_t *points, uint32_t n, int32_t most)
{
    for (uint32_t k = 0; k < n; k++) {
        const int32_t i = (int16_t)points[k], q = (points[k] - i) / 65536;
        if (abs(i) > most) most = abs(i);
        if (abs(q) > most) most = abs(q);
    }
    return most;
}

static void test_tx_limits(void)
{
    static const int16_t ci16[] = {32767, -32768, 16384, -16384, 0, 0, 100, -100};
    static const int8_t ci8[] = {127, -128, 64, -64};
    uint32_t w[4];
    espiq_tx_raw(ci16, ESPIQ_FMT_CI16, 4, espiq_tx_gain(150, 0), 200, w);
    CHECK_EQ(w[0], 200u | (0x3ffu & (uint32_t)-200) << 10);
    CHECK_EQ(w[1], 150u | (0x3ffu & (uint32_t)-150) << 10);
    CHECK_EQ(w[2], 0);
    CHECK_EQ(w[3], 1u | 0x3ffu << 10);
    espiq_tx_raw(ci8, ESPIQ_FMT_CI8, 2, espiq_tx_gain(150, 0), 200, w);
    CHECK_EQ(w[0], 149u | (0x3ffu & (uint32_t)-150) << 10);
    CHECK_EQ(w[1], 75u | (0x3ffu & (uint32_t)-75) << 10);
    CHECK(abs(espiq_tx_gain(150, -2000) * 10 - espiq_tx_gain(150, 0)) <= 5);
    /* the worst input of the filters at the largest gain neither overflows nor passes the limit */
    int16_t in[64];
    int32_t out[ESPIQ_TX_UP * 32];
    espiq_tx_interp_t c;
    espiq_tx_interp_init(&c, espiq_tx_gain(180, 0), 200);
    int32_t most = 0;
    for (int n = 0; n < 2000; n++) {
        for (int k = 0; k < 64; k++) in[k] = rnd() & 1 ? 32767 : -32768;
        espiq_tx_interp(&c, in, 16, out);
        espiq_tx_interp(&c, in + 32, 16, out + ESPIQ_TX_UP * 16);
        most = largest(out, ESPIQ_TX_UP * 32, most);
    }
    CHECK_EQ(most, 200 * 64);
    int8_t in8[32];
    espiq_tx_interp_init(&c, espiq_tx_gain(180, 0), 200);
    most = 0;
    for (int n = 0; n < 4000; n++) {
        for (int k = 0; k < 32; k++) in8[k] = rnd() & 1 ? 127 : -128;
        espiq_tx_interp8(&c, in8, 16, out);
        most = largest(out, ESPIQ_TX_UP * 16, most);
    }
    CHECK_EQ(most, 200 * 64);
}

/* Twice the rate: the tone stays, its image at the old rate is gone, and the end fits the beginning. */
static void test_tx_double(void)
{
    enum { N = 1000 };
    static uint32_t w[2 * N];
    for (int p = -400; p <= 400; p += 50) {                 /* periods in the loop: +-0.4 of the old rate */
        for (int k = 0; k < N; k++) {
            const int i = (int)lrint(150 * cos(2 * M_PI * p * k / N)), q = (int)lrint(150 * sin(2 * M_PI * p * k / N));
            w[k] = ((uint32_t)i & 0x3ff) | ((uint32_t)q & 0x3ff) << 10;
        }
        espiq_tx_double(w, N, 200);
        double worst = 0;
        for (int k = 0; k < 2 * N; k++) {
            const double i = (int32_t)(w[k] << 22) >> 22, q = (int32_t)(w[k] << 12) >> 22;
            worst = fmax(worst, hypot(i - 150 * cos(M_PI * p * k / N), q - 150 * sin(M_PI * p * k / N)));
        }
        CHECK(worst < 150 * 0.03);                          /* also at both ends of the buffer */
        const double level = word_level(w, 2 * N, .5 * p / N);
        CHECK(fabs(level - 150) < 3);
        CHECK(20 * log10(word_level(w, 2 * N, .5 * p / N + .5) / level) < -36);
    }
    for (int k = 0; k < 40; k++) w[k] = k & 1 ? 200u | 200u << 10 : ((uint32_t)-200 & 0x3ff)
        | ((uint32_t)-200 & 0x3ff) << 10;
    espiq_tx_double(w, 40, 200);
    for (int k = 0; k < 80; k++) CHECK(abs((int32_t)(w[k] << 22) >> 22) <= 200
        && abs((int32_t)(w[k] << 12) >> 22) <= 200);
}

int main(void)
{
    RUN(test_tx_tones);
    RUN(test_tx_tones8);
    RUN(test_tx_double);
    RUN(test_tx_limits);
    return test_summary();
}
