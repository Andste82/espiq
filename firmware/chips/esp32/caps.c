/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 capabilities (PROTOCOL.md 5.2, 5.3), one record per class of line: its rate limits the profiles.
 * An id means the same rate on every line; a faster line adds rates, and ci16 where ci8 alone fitted before. Facts:
 * docs/HARDWARE-ACCESS-ESP32.md, section given; alias rejection and load of every profile: §7.2, §8.2, §10.3.
 *
 * RX rate = 16 MHz / (R D) with R = 16; TX rate = 8 MHz / (points per sample * steps per point): equal as fractions for
 * every id.
 */
#include "e32.h"

#define CI16 (1u << ESPIQ_FMT_CI16)
#define CI8  (1u << ESPIQ_FMT_CI8)
#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* ---------- RX ---------- */

/* §6. The receiver has a spur at 2440 MHz. */
static const espiq_band_t rx_bands[] = {
    {.min_hz = 2402000000ull, .max_hz = 2484000000ull, .default_hz = 2441000000ull, .step_hz = 1000},
};

/* usable: gen_filters.py, flat within 0.04 dB */
#define RX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 16000000}
/* §3.1, §7.2: raw bursts behind the analog filter that suits the rate. usable: its pass band */
#define RX_SNAPSHOT(id_, rate, usable)                                                                                 \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI16, .max_samples = 16380,        \
     .native_hz = rate}
#define RX_SNAPSHOTS                                                                                                   \
    RX_SNAPSHOT(3, 80000000, 32000000), RX_SNAPSHOT(4, 40000000, 20000000), RX_SNAPSHOT(5, 16000000, 10000000)

#define RX_0(fmts)  RX_STREAM(0, 125000, 3, fmts, 37900)
#define RX_1(fmts)  RX_STREAM(1, 250000, 7, fmts, 31700)
#define RX_2(fmts)  RX_STREAM(2, 62500, 3, fmts, 18100)
#define RX_10(fmts) RX_STREAM(10, 62500, 1, fmts, 58700)
#define RX_11(fmts) RX_STREAM(11, 250000, 3, fmts, 77500)

static const espiq_profile_t rx_slow[] = {RX_0(CI8), RX_1(CI8), RX_2(CI16 | CI8), RX_SNAPSHOTS};
static const espiq_profile_t rx_mid[] = {
    RX_0(CI16 | CI8), RX_1(CI16 | CI8), RX_2(CI16 | CI8), RX_10(CI8), RX_11(CI8), RX_SNAPSHOTS,
};
/* 8 and 9 use 97 % of the line: a clock difference of 2 % between bridge and chip is not covered */
static const espiq_profile_t rx_fast[] = {
    RX_0(CI16 | CI8), RX_1(CI16 | CI8), RX_2(CI16 | CI8), RX_10(CI16 | CI8), RX_11(CI8),
    RX_STREAM(12, 125000, 1, CI8, 116200),
    RX_STREAM(8, 1000000, 7, CI8, 127100),
    RX_STREAM(9, 500000, 7, CI16, 67800),
    RX_SNAPSHOTS,
};
/* From 6 Mbaud; 250 kSa/s in ci16 needs more than 10 */
#define RX_FASTER(fmts)                                                                                                \
    RX_0(CI16 | CI8), RX_1(CI16 | CI8), RX_2(CI16 | CI8), RX_10(CI16 | CI8), RX_11(CI16 | CI8),                        \
    RX_STREAM(12, 125000, 1, CI16 | CI8, 116200),                                                                      \
    RX_STREAM(8, 1000000, 7, CI16 | CI8, 127100),                                                                      \
    RX_STREAM(13, 250000, 1, fmts, 220000),                                                                            \
    RX_SNAPSHOTS
static const espiq_profile_t rx_faster[] = {RX_FASTER(CI8)};
#define RX_14 RX_STREAM(14, 1000000, 3, CI8, 293300)
static const espiq_profile_t rx_at_8m[] = {RX_FASTER(CI8), RX_14}, rx_at_12m[] = {RX_FASTER(CI16 | CI8), RX_14};

/* ci8 has 18 dB of digital gain: the converter's full scale lies above what 8 bits hold. With 128 the noise of the
 * receiver would vanish below one step. */
static const espiq_level_cap_t rx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 1024}};

/* ---------- TX (§10): the same rates and formats as the RX streams ---------- */

/* §10.1 */
static const espiq_band_t tx_bands[] = {
    {.min_hz = 2402000000ull, .max_hz = 2480000000ull, .default_hz = 2442000000ull, .step_hz = 1000},
};

/* The converter always gets 8 MSa/s. usable: 0.95 of the rate, flat within 0.12 dB (measured), so at least as wide as
 * the RX profile of the same id. */
#define TX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 8000000}
/* Core 1 writes a buffer again and again; nothing filters the held samples: the image of a signal at the edge of
 * +-0.1 of the rate is 19 dB below it. The RX snapshots have no counterpart: core 1 writes 10 MSa/s at most, and the
 * playback engine does not reach the antenna (§10.5). */
#define TX_LOOP(id_, rate)                                                                                             \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = (rate) / 5, .formats = CI16 | CI8,                    \
     .max_samples = 8192, .native_hz = rate}
#define TX_LOOPS TX_LOOP(6, 4000000), TX_LOOP(7, 1000000)

#define TX_0(fmts)  TX_STREAM(0, 125000, 3, fmts, 39500)
#define TX_1(fmts)  TX_STREAM(1, 250000, 7, fmts, 33900)
#define TX_2(fmts)  TX_STREAM(2, 62500, 3, fmts, 19700)
#define TX_10(fmts) TX_STREAM(10, 62500, 1, fmts, 59300)
#define TX_11(fmts) TX_STREAM(11, 250000, 3, fmts, 79100)

static const espiq_profile_t tx_slow[] = {TX_0(CI8), TX_1(CI8), TX_2(CI16 | CI8), TX_LOOPS};
static const espiq_profile_t tx_mid[] = {
    TX_0(CI16 | CI8), TX_1(CI16 | CI8), TX_2(CI16 | CI8), TX_10(CI8), TX_11(CI8), TX_LOOPS,
};
static const espiq_profile_t tx_fast[] = {
    TX_0(CI16 | CI8), TX_1(CI16 | CI8), TX_2(CI16 | CI8), TX_10(CI16 | CI8), TX_11(CI8),
    TX_STREAM(12, 125000, 1, CI8, 118700),
    TX_STREAM(8, 1000000, 7, CI8, 135700),
    TX_STREAM(9, 500000, 7, CI16, 67800),
    TX_LOOPS,
};
#define TX_FASTER(fmts)                                                                                                \
    TX_0(CI16 | CI8), TX_1(CI16 | CI8), TX_2(CI16 | CI8), TX_10(CI16 | CI8), TX_11(CI16 | CI8),                        \
    TX_STREAM(12, 125000, 1, CI16 | CI8, 118700),                                                                      \
    TX_STREAM(8, 1000000, 7, CI16 | CI8, 135700),                                                                      \
    TX_STREAM(13, 250000, 1, fmts, 230000),                                                                            \
    TX_LOOPS
static const espiq_profile_t tx_faster[] = {TX_FASTER(CI8)};
#define TX_14 TX_STREAM(14, 1000000, 3, CI8, 306700)
static const espiq_profile_t tx_at_8m[] = {TX_FASTER(CI8), TX_14}, tx_at_12m[] = {TX_FASTER(CI16 | CI8), TX_14};

/* The full scale becomes raw_full of tx.c, the end of the linear range (§10.4) */
static const espiq_level_cap_t tx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- the records ---------- */

/* RX gain, §7.1: about 0.9 dB per step of the index; the absolute level is unknown. No AGC: the chip's jumps on a
 * steady signal. TX gain, §10.4: 0 is the lowest setting of the output stage. */
#define STREAMS(rx_profiles, tx_profiles) {{                                                                           \
    .bands = rx_bands, .n_bands = COUNT(rx_bands),                                                                     \
    .profiles = rx_profiles, .n_profiles = COUNT(rx_profiles),                                                         \
    .gain = {.min_cdb = 28 * 90, .max_cdb = 72 * 90, .step_cdb = 90, .default_cdb = 56 * 90},                          \
    .levels = rx_levels, .n_levels = COUNT(rx_levels),                                                                 \
}, {                                                                                                                   \
    .bands = tx_bands, .n_bands = COUNT(tx_bands),                                                                     \
    .profiles = tx_profiles, .n_profiles = COUNT(tx_profiles),                                                         \
    .gain = {.min_cdb = -4000, .max_cdb = E32_TX_MOST_CDB, .step_cdb = 1, .default_cdb = 0},                           \
    .tx_ring = 16384, .tx_reserve = 1024,                                                                              \
    .levels = tx_levels, .n_levels = COUNT(tx_levels),                                                                 \
}}

static const espiq_stream_caps_t streams_slow[] = STREAMS(rx_slow, tx_slow);
static const espiq_stream_caps_t streams_mid[] = STREAMS(rx_mid, tx_mid);
static const espiq_stream_caps_t streams_fast[] = STREAMS(rx_fast, tx_fast);
static const espiq_stream_caps_t streams_faster[] = STREAMS(rx_faster, tx_faster);
static const espiq_stream_caps_t streams_at_8m[] = STREAMS(rx_at_8m, tx_at_8m);
static const espiq_stream_caps_t streams_at_12m[] = STREAMS(rx_at_12m, tx_at_12m);
static const espiq_caps_t caps_slow = {streams_slow, 2}, caps_mid = {streams_mid, 2}, caps_fast = {streams_fast, 2};
static const espiq_caps_t caps_faster = {streams_faster, 2}, caps_at_8m = {streams_at_8m, 2};
static const espiq_caps_t caps_at_12m = {streams_at_12m, 2};

const espiq_caps_t *e32_caps(uint32_t baud)
{
    if (baud < 921600 || baud > 12000000) return NULL;
    return baud < 2000000 ? &caps_slow : baud < 3000000 ? &caps_mid : baud < 6000000 ? &caps_fast
           : baud < 7000000 ? &caps_faster : baud < 10500000 ? &caps_at_8m : &caps_at_12m;
}
