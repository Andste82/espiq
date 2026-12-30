/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 capabilities (PROTOCOL.md 5.2, 5.3), one record per class of line: its rate limits the profiles.
 * An id means the same rate on every line and every chip: kSa/s of a stream, MSa/s of a snapshot or loop. Facts:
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
    RX_SNAPSHOT(80, 80000000, 32000000), RX_SNAPSHOT(40, 40000000, 20000000), RX_SNAPSHOT(16, 16000000, 10000000)

#define RX_21(fmts)  RX_STREAM(21, 62500, 3, fmts, 18100)
#define RX_42(fmts)  RX_STREAM(42, 125000, 3, fmts, 37900)
#define RX_63(fmts)  RX_STREAM(63, 62500, 1, fmts, 58700)
#define RX_83(fmts)  RX_STREAM(83, 250000, 3, fmts, 77500)
#define RX_125(fmts) RX_STREAM(125, 125000, 1, fmts, 116200)
#define RX_167(fmts) RX_STREAM(167, 500000, 3, fmts, 150000)
#define RX_250(fmts) RX_STREAM(250, 250000, 1, fmts, 220000)
#define RX_333(fmts) RX_STREAM(333, 1000000, 3, fmts, 293300)

/* ci8 has 18 dB of digital gain: the converter's full scale lies above what 8 bits hold. With 128 the noise of the
 * receiver would vanish below one step. */
static const espiq_level_cap_t rx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 1024}};

/* ---------- TX (§10): the same rates and formats as the RX streams ---------- */

/* §10.1 */
static const espiq_band_t tx_bands[] = {
    {.min_hz = 2402000000ull, .max_hz = 2480000000ull, .default_hz = 2442000000ull, .step_hz = 1000},
};

/* The converter always gets 8 MSa/s. usable: 0.95 of the rate, 0.92 from 250 kSa/s on, flat within 0.12 dB, so at least
 * as wide as the RX profile of the same id. */
#define TX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 8000000}
/* Core 1 writes a buffer again and again; nothing filters the held samples: the image of a signal at the edge of
 * +-0.1 of the rate is 19 dB below it. The RX snapshots have no counterpart: core 1 writes 10 MSa/s at most, and the
 * playback engine does not reach the antenna (§10.5). */
#define TX_LOOP(id_, rate)                                                                                             \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = (rate) / 5, .formats = CI16 | CI8,                    \
     .max_samples = 8192, .native_hz = rate}
#define TX_LOOPS TX_LOOP(4, 4000000), TX_LOOP(1, 1000000)

#define TX_21(fmts)  TX_STREAM(21, 62500, 3, fmts, 19700)
#define TX_42(fmts)  TX_STREAM(42, 125000, 3, fmts, 39500)
#define TX_63(fmts)  TX_STREAM(63, 62500, 1, fmts, 59300)
#define TX_83(fmts)  TX_STREAM(83, 250000, 3, fmts, 79100)
#define TX_125(fmts) TX_STREAM(125, 125000, 1, fmts, 118700)
#define TX_167(fmts) TX_STREAM(167, 500000, 3, fmts, 158300)
#define TX_250(fmts) TX_STREAM(250, 250000, 1, fmts, 230000)
#define TX_333(fmts) TX_STREAM(333, 1000000, 3, fmts, 306700)

/* The full scale becomes raw_full of tx.c, the end of the linear range (§10.4) */
static const espiq_level_cap_t tx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- the streams of each class of line, S: RX or TX ---------- */

/* A stream takes 2.07 bytes of the line per sample in ci8 and 4.15 in ci16. Every class fills at most 87 % of its line,
 * so that it catches up after a pause of the host; only the slowest class goes up to 94 %. The first one is the
 * default. */
#define BOTH (CI16 | CI8)
#define AT_921K(S) S##_42(CI8), S##_21(BOTH)
#define AT_2M(S)   S##_42(BOTH), S##_21(BOTH), S##_63(CI8), S##_83(CI8)
#define AT_3M(S)   S##_42(BOTH), S##_21(BOTH), S##_63(BOTH), S##_83(CI8), S##_125(CI8)
#define AT_4M(S)   S##_42(BOTH), S##_21(BOTH), S##_63(BOTH), S##_83(BOTH), S##_125(CI8), S##_167(CI8)
#define TO_125(S)  S##_42(BOTH), S##_21(BOTH), S##_63(BOTH), S##_83(BOTH), S##_125(BOTH)
#define AT_6M(S)   TO_125(S), S##_167(CI8), S##_250(CI8)
#define AT_8M(S)   TO_125(S), S##_167(BOTH), S##_250(CI8), S##_333(CI8)
#define AT_12M(S)  TO_125(S), S##_167(BOTH), S##_250(BOTH), S##_333(CI8)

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

#define RECORD(name, at)                                                                                               \
    static const espiq_profile_t rx_##name[] = {at(RX), RX_SNAPSHOTS}, tx_##name[] = {at(TX), TX_LOOPS};               \
    static const espiq_stream_caps_t streams_##name[] = STREAMS(rx_##name, tx_##name);                                 \
    static const espiq_caps_t caps_##name = {streams_##name, 2};

RECORD(921k, AT_921K)
RECORD(2m, AT_2M)
RECORD(3m, AT_3M)
RECORD(4m, AT_4M)
RECORD(6m, AT_6M)
RECORD(8m, AT_8M)
RECORD(12m, AT_12M)

/* The slowest rate of a class is the nominal one or, for bridges that only come close to it, up to 1 % less. */
const espiq_caps_t *e32_caps(uint32_t baud)
{
    if (baud < 921600 || baud > 12000000) return NULL;
    return baud < 1980000 ? &caps_921k : baud < 2970000 ? &caps_2m : baud < 3960000 ? &caps_3m
           : baud < 5940000 ? &caps_4m : baud < 7920000 ? &caps_6m : baud < 11880000 ? &caps_8m : &caps_12m;
}
