/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq_dsp: bit-exact against plain 64-bit convolution models, independent of how the input is cut into blocks; then
 * the frequency response, orientation and format conversion of the profiles' chains. */
#include <math.h>
#include <string.h>

#include "espiq/dsp.h"
#include "test.h"

#define N_WORDS 60000u
#define MAX_OUT (N_WORDS / 24 + 8)
#define PI 3.14159265358979323846

static uint32_t words[N_WORDS];
static int32_t got[2 * MAX_OUT];
static int64_t model[2][N_WORDS], tmp[N_WORDS];   /* [0] I, [1] Q */
static espiq_rx_chain_t chain;

static uint32_t rng = 0x12345678;
static uint32_t rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
}

static uint32_t pack(int i, int q) { return ((uint32_t)i & 0x3ffu) | ((uint32_t)q & 0x3ffu) << 10; }
static int field(uint32_t w, int shift)
{
    int v = (int)(w >> shift & 0x3ffu);
    return v >= 512 ? v - 1024 : v;
}

/* ---------- models: y[m] = sum h[k] * x[D * m + first - k], x = 0 before the start ---------- */

/* In place. Rounds to nearest when shift > 0. Returns the output count. */
static uint32_t fir_model(int64_t *x, uint32_t n, const int64_t *h, uint32_t taps, uint32_t d, uint32_t first,
                          int shift)
{
    uint32_t m = 0;
    for (uint32_t t = first; t < n; t += d, m++) {
        int64_t acc = 0;
        for (uint32_t k = 0; k < taps && k <= t; k++) acc += h[k] * x[t - k];
        tmp[m] = shift ? (acc + ((int64_t)1 << (shift - 1))) >> shift : acc;
    }
    memcpy(x, tmp, m * sizeof *x);
    return m;
}

/* A CIC2 is the FIR filter with the triangular response 1, 2, ... R, ... 2, 1. */
static uint32_t cic2_model(int64_t *x, uint32_t n, uint32_t r, int shift)
{
    int64_t h[2 * 256];
    for (uint32_t k = 0; k < 2 * r - 1; k++) h[k] = k < r ? k + 1 : 2 * r - 1 - k;
    return fir_model(x, n, h, 2 * r - 1, r, r - 1, shift);
}

/* Full tap lists, written out from HARDWARE-ACCESS-ESP32C5.md 8.5 */
static const int64_t wide_taps[7] = {-694, 0, 4755, 8192, 4755, 0, -694};
static const int64_t sharp_taps[23] = {-118, 0, 223, 0, -431, 0, 796, 0, -1580, 0, 5161, 8192,
                                       5161, 0, -1580, 0, 796, 0, -431, 0, 223, 0, -118};

/* Neighbours added; the first decimator. */
static uint32_t pair_model(int64_t *x, uint32_t n)
{
    static const int64_t ones[2] = {1, 1};
    return fir_model(x, n, ones, 2, 2, 1, 0);
}

static uint32_t chain_model(const espiq_rx_chain_cfg_t *cfg)
{
    uint32_t n = 0;
    for (int c = 0; c < 2; c++) {
        int64_t *x = model[c];
        for (uint32_t k = 0; k < N_WORDS; k++) x[k] = field(words[k], c ? 10 : 0);
        /* both CIC2 stages as one filter, scaled from raw * 2 R^2 to raw * 32 */
        n = pair_model(x, N_WORDS);
        const uint32_t r = (uint32_t)cfg->r1 << cfg->r2_log2;
        n = cic2_model(x, n, r, 0);
        for (uint32_t k = 0; k < n; k++) x[k] = (x[k] * lrint(1048576. / (r * r)) + 32768) >> 16;
        if (cfg->halfbands == 2) n = fir_model(x, n, wide_taps, 7, 2, 0, 14);
        if (cfg->halfbands >= 1) n = fir_model(x, n, sharp_taps, 23, 2, 0, 14);
    }
    return n;
}

/* ---------- helpers ---------- */

/* As the BitScrambler of the C5 does it (chips/esp32c5/pack.bsasm). */
static void to_pairs(uint32_t *w, uint32_t n)
{
    for (uint32_t k = 0; k < n / 2; k++)
        w[k] = ((uint32_t)(field(w[2 * k], 0) + field(w[2 * k + 1], 0)) & 0x7ffu) |
               ((uint32_t)(field(w[2 * k], 10) + field(w[2 * k + 1], 10)) & 0x7ffu) << 16;
}

/* Runs all words through the chain; step = 0: random block sizes 0..ESPIQ_RX_BLOCK. mode: 0 raw, 1 pairs, 2 mixed */
static uint32_t run_chain(const espiq_rx_chain_cfg_t *cfg, uint32_t step, int mode)
{
    CHECK(espiq_rx_chain_init(&chain, cfg));
    uint32_t n = 0;
    for (uint32_t pos = 0; pos < N_WORDS;) {
        uint32_t c = step ? step : rnd() % (ESPIQ_RX_BLOCK + 1);
        if (c > N_WORDS - pos) c = N_WORDS - pos;
        /* an exact-size copy, so the sanitizer build sees reads beyond the block */
        uint32_t *copy = malloc(c * sizeof *copy + 1);
        memcpy(copy, words + pos, c * sizeof *copy);
        const bool pairs = !(pos & 1) && !(c & 1) && (mode == 1 || (mode == 2 && (rnd() & 1)));
        if (pairs) to_pairs(copy, c);
        uint32_t m = espiq_rx_push(&chain, copy, c, pairs);
        free(copy);
        if (n + m > MAX_OUT) { CHECK(!"too many outputs"); return 0; }
        memcpy(got + 2 * n, chain.out, 2 * m * sizeof *got);
        n += m;
        pos += c;
    }
    return n;
}

static void compare(uint32_t n, uint32_t expected)
{
    CHECK_EQ(n, expected);
    uint32_t bad = 0;
    for (uint32_t k = 0; k < n && k < expected; k++)
        bad += got[2 * k] != model[0][k] || got[2 * k + 1] != model[1][k];
    CHECK_EQ(bad, 0);
}

static void fill_random(void) { for (uint32_t k = 0; k < N_WORDS; k++) words[k] = rnd(); }

/* Full-scale patterns that drive every accumulator to its extremes, with all ignored bits set. */
static void fill_extreme(int kind)
{
    for (uint32_t k = 0; k < N_WORDS; k++) {
        int hi = kind == 0 ? 1 : kind == 1 ? 0 : kind == 2 ? (k / 256) & 1 : (int)(rnd() & 1);
        words[k] = pack(hi ? 511 : -512, kind == 3 ? (rnd() & 1 ? 511 : -512) : hi ? -512 : 511) | 0xfff00000u;
    }
}

/* ---------- tests ---------- */

static void test_cic2(void)
{
    static const uint8_t rs[] = {12, 15, 20};
    for (int run = 0; run < 15; run++) {
        const int kind = run / 3 - 1;
        const uint32_t r = rs[run % 3];
        if (kind < 0) fill_random(); else fill_extreme(kind);
        uint32_t expected = 0;
        for (int c = 0; c < 2; c++) {
            for (uint32_t k = 0; k < N_WORDS; k++) model[c][k] = field(words[k], c ? 10 : 0);
            expected = cic2_model(model[c], pair_model(model[c], N_WORDS), r, 0);
        }
        espiq_cic2_t s;
        espiq_cic2_init(&s, r);
        uint32_t n = 0;
        for (uint32_t pos = 0, c; pos < N_WORDS; pos += c) {
            c = rnd() % 150;
            if (c > N_WORDS - pos) c = N_WORDS - pos;
            n += espiq_cic2_run(&s, words + pos, c, got + 2 * n);
        }
        compare(n, expected);
    }
}

static void test_chain_bit_exact(void)
{
    static const uint32_t steps[] = {0, ESPIQ_RX_BLOCK, 1, 31, 33};
    for (int kind = -1; kind < 4; kind++) {
        if (kind < 0) fill_random(); else fill_extreme(kind);
        for (uint8_t v = 0; v < 12; v++)
            for (uint8_t hb = 0; hb <= 2; hb++) {
                espiq_rx_chain_cfg_t cfg = {.r1 = v < 4 ? 12 : v < 8 ? 15 : 20, .r2_log2 = v % 4, .halfbands = hb};
                uint32_t expected = chain_model(&cfg);
                for (uint32_t k = 0; k < sizeof steps / sizeof steps[0]; k++)
                    for (int mode = 0; mode < 3; mode++) compare(run_chain(&cfg, steps[k], mode), expected);
            }
    }
}

static void test_config(void)
{
    CHECK(!espiq_rx_chain_init(&chain, &(espiq_rx_chain_cfg_t){.r1 = 20, .r2_log2 = 4}));
    CHECK(!espiq_rx_chain_init(&chain, &(espiq_rx_chain_cfg_t){.r1 = 20, .halfbands = 3}));
    CHECK(!espiq_rx_chain_init(&chain, &(espiq_rx_chain_cfg_t){.r1 = 20, .format = 2}));
    CHECK(!espiq_rx_chain_init(&chain, &(espiq_rx_chain_cfg_t){.r1 = 8}));
    CHECK(!espiq_rx_chain_init(&chain, &(espiq_rx_chain_cfg_t){.r1 = 16}));
    CHECK_EQ(espiq_rx_decimation(&(espiq_rx_chain_cfg_t){.r1 = 12, .halfbands = 1}), 48);
    CHECK_EQ(espiq_rx_decimation(&(espiq_rx_chain_cfg_t){.r1 = 20, .r2_log2 = 1, .halfbands = 2}), 320);
    CHECK_EQ(espiq_rx_decimation(&(espiq_rx_chain_cfg_t){.r1 = 15, .r2_log2 = 1, .halfbands = 1}), 120);
}

static void test_convert(void)
{
    static const int32_t in[] = {63, 64, -64, -65, 16384, -16384, 16255, 16256, 40000, -40000};
    static const int8_t i8[] = {0, 1, 0, -1, 127, -128, 127, 127, 127, -128};
    static const int8_t q8_mirrored[] = {0, 0, 1, 1, -128, 127, -127, -127, -128, 127};
    static const int16_t i16[] = {63, 64, -64, -65, 16384, -16384, 16255, 16256, 32767, -32768};
    enum { N = sizeof in / sizeof in[0] };
    for (int mirrored = 0; mirrored < 2; mirrored++) {
        int8_t o8[2 * N + 1];
        int16_t o16[2 * N + 1];
        espiq_rx_chain_cfg_t cfg = {.r1 = 15, .mirrored = mirrored, .format = ESPIQ_FMT_CI8};
        CHECK(espiq_rx_chain_init(&chain, &cfg));
        for (int k = 0; k < N; k++) chain.out[2 * k] = chain.out[2 * k + 1] = in[k];
        o8[2 * N] = 77;
        espiq_rx_convert(&chain, 0, 3, o8);          /* split as at a frame boundary */
        espiq_rx_convert(&chain, 3, N - 3, o8 + 6);
        CHECK_EQ(o8[2 * N], 77);
        chain.cfg.format = ESPIQ_FMT_CI16;
        o16[2 * N] = 77;
        espiq_rx_convert(&chain, 0, N, o16);
        CHECK_EQ(o16[2 * N], 77);
        for (int k = 0; k < N; k++) {
            CHECK_EQ(o8[2 * k], i8[k]);
            CHECK_EQ(o8[2 * k + 1], mirrored ? q8_mirrored[k] : i8[k]);
            CHECK_EQ(o16[2 * k], i16[k]);
            int neg = -in[k];
            CHECK_EQ(o16[2 * k + 1], mirrored ? (neg > 32767 ? 32767 : neg < -32768 ? -32768 : neg) : i16[k]);
        }
    }
}

static void test_raw_convert(void)
{
    static const int raw[] = {0, 1, 2, -2, -3, 509, 510, 511, -512, -511};
    static const int i8[] = {0, 0, 1, 0, -1, 127, 127, 127, -128, -128};
    static const int neg8[] = {0, 0, 0, 1, 1, -127, -127, -128, 127, 127};
    enum { N = sizeof raw / sizeof raw[0] };
    for (int k = 0; k < N; k++) words[k] = pack(raw[k], raw[k]) | 0xabc00000u;
    int8_t o8[2 * N];
    int16_t o16[2 * N];
    for (int mirrored = 0; mirrored < 2; mirrored++) {
        espiq_raw_convert(words, N, mirrored, ESPIQ_FMT_CI8, o8);
        espiq_raw_convert(words, N, mirrored, ESPIQ_FMT_CI16, o16);
        for (int k = 0; k < N; k++) {
            CHECK_EQ(o8[2 * k], i8[k]);
            CHECK_EQ(o8[2 * k + 1], mirrored ? neg8[k] : i8[k]);
            CHECK_EQ(o16[2 * k], raw[k] * 32);
            CHECK_EQ(o16[2 * k + 1], (mirrored ? -raw[k] : raw[k]) * 32);
        }
    }
}

/* Level in dB re full scale at the output frequency f_out for an RF carrier at LO + f_rf, 20 MSa/s input, ci16. The
 * raw words are mirrored as on the C5. */
static double tone_level(const espiq_rx_chain_cfg_t *cfg, double f_rf, double f_out)
{
    const double fs = 20e6, rate = fs / espiq_rx_decimation(cfg), amp = 500;
    for (uint32_t k = 0; k < N_WORDS; k++) {
        double ph = fmod(-f_rf / fs * k, 1.0) * 2 * PI;
        double dither = ((rnd() & 0xffff) / 65536.0 - 0.5), dither2 = ((rnd() & 0xffff) / 65536.0 - 0.5);
        words[k] = pack((int)lrint(amp * cos(ph) + dither), (int)lrint(amp * sin(ph) + dither2));
    }
    uint32_t n = run_chain(cfg, ESPIQ_RX_BLOCK, 2), skip = 24;
    double re = 0, im = 0, wsum = 0;
    for (uint32_t k = skip; k < n; k++) {
        int16_t s[2];
        chain.out[0] = got[2 * k];
        chain.out[1] = got[2 * k + 1];
        espiq_rx_convert(&chain, 0, 1, s);
        double w = 0.5 - 0.5 * cos(2 * PI * (k - skip + 0.5) / (n - skip)), ph = -2 * PI * f_out / rate * k;
        re += w * (s[0] * cos(ph) - s[1] * sin(ph));
        im += w * (s[0] * sin(ph) + s[1] * cos(ph));
        wsum += w;
    }
    return 20 * log10(hypot(re, im) / wsum / (amp * 32) + 1e-9);
}

static double fold(double f, double rate) { return f - rate * floor(f / rate + 0.5); }

static void test_response(void)
{
    static const struct {
        espiq_rx_chain_cfg_t cfg;
        double pass, stop, ripple_db, reject_db;   /* Hz; droop in the pass band; rejection from stop outward */
    } p[] = {
        /* the profiles of the C5: 21, 63, 83, 125, 167, 208, 250, 333 and 417 kSa/s */
        {{.r1 = 15, .r2_log2 = 3, .halfbands = 2, .mirrored = true}, 8.33e3, 12.5e3, 0.6, 38.0},
        {{.r1 = 20, .r2_log2 = 1, .halfbands = 2, .mirrored = true}, 25e3, 37.5e3, 0.6, 38.0},
        {{.r1 = 15, .r2_log2 = 1, .halfbands = 2, .mirrored = true}, 33.3e3, 50e3, 0.6, 38.0},
        {{.r1 = 20, .halfbands = 2, .mirrored = true}, 50e3, 75e3, 0.6, 38.0},
        {{.r1 = 15, .halfbands = 2, .mirrored = true}, 66.6e3, 100e3, 0.6, 38.0},
        {{.r1 = 12, .r2_log2 = 1, .halfbands = 1, .mirrored = true}, 64e3, 144.4e3, 1.2, 30.0},
        {{.r1 = 20, .halfbands = 1, .mirrored = true}, 75e3, 175e3, 1.2, 29.5},
        {{.r1 = 15, .halfbands = 1, .mirrored = true}, 100e3, 233.3e3, 1.2, 29.5},
        {{.r1 = 12, .halfbands = 1, .mirrored = true}, 125e3, 291.6e3, 1.2, 29.5},
    };
    for (uint32_t i = 0; i < sizeof p / sizeof p[0]; i++) {
        const double rate = 20e6 / espiq_rx_decimation(&p[i].cfg), base = rate * (1 << p[i].cfg.halfbands);
        double worst_pass = 0, worst_stop = -200, worst_f = 0;
        for (int k = -8; k <= 8; k++) {
            double f = p[i].pass * k / 8, l = tone_level(&p[i].cfg, f, f);
            if (fabs(l) > fabs(worst_pass)) worst_pass = l;
        }
        CHECK(fabs(worst_pass) <= p[i].ripple_db);
        /* RF above the LO must come out at positive frequency */
        CHECK(tone_level(&p[i].cfg, 20e3, -20e3) < -45);
        /* A coarse sweep, then the edges of the bands around multiples of the CIC2s' output rate, where they reject
         * least. */
        for (int k = 0; k < 180; k++) {
            double f = k < 172 ? p[i].stop + 7.3e3 * k : base * ((k - 172) / 2 + 1) + (k & 1 ? 1 : -1) * p[i].pass;
            double out = fold(f, rate);
            if (fabs(out) > p[i].pass + 1) continue;   /* folds outside usable_bw */
            double l = tone_level(&p[i].cfg, f, out);
            if (l > worst_stop) { worst_stop = l; worst_f = f; }
        }
        CHECK(worst_stop <= -p[i].reject_db);
        printf("  chain %u: %.3f kSa/s, pass band %.2f dB, worst fold %.1f dB at %.1f kHz\n", i, rate / 1e3, worst_pass,
               worst_stop, worst_f / 1e3);
    }
}

int main(void)
{
    RUN(test_cic2);
    RUN(test_chain_bit_exact);
    RUN(test_config);
    RUN(test_convert);
    RUN(test_raw_convert);
    RUN(test_response);
    return test_summary();
}
