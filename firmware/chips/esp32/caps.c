/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 capabilities (PROTOCOL.md 6.3, 6.4), one record per class of line: its rate limits the profiles.
 * An id means the same rate on every line; a faster line adds rates, and ci16 where ci8 alone fitted before. Facts:
 * docs/HARDWARE-ACCESS-ESP32.md, section given.
 *
 * RX rate = 16 MHz / (R D) with R = 16; TX rate = 8 MHz / (points per sample * steps per point): equal as fractions for
 * every id.
 */
#include "e32.h"

#define CI16 (1u << ESPIQ_FMT_CI16)
#define CI8  (1u << ESPIQ_FMT_CI8)
#define EXP  ESPIQ_PF_EXPERIMENTAL
#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* 1024 bytes per frame */
#define FRAME(def) ((def) == ESPIQ_FMT_CI8 ? 512 : 256)

/* ---------- RX ---------- */

/* §6. The receiver has a spur at 2440 MHz. */
static const espiq_band_t rx_bands[] = {
    {.min_hz = 2402000000ull, .max_hz = 2484000000ull, .default_hz = 2441000000ull, .step_hz = 1000, .verified = 1},
};

/* usable: gen_filters.py, flat within 0.04 dB. alias, measured: the weakest suppression of what folds into this band.
 * Looked at: the first images, multiples of 1 MHz (these decide at 125 and 142.9 kSa/s), and up to 16 MHz away, where
 * only the analog filter works. load: core 1, measured */
#define RX_STREAM(...) RX_STREAM_(__VA_ARGS__)       /* expands BOTH and the like first */
#define RX_STREAM_(id_, num, den, fmts, def, usable, alias, load, extra, text)                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .alias_cdb = alias, .load_permille = load,   \
     .flags = ESPIQ_PF_CONTINUOUS | (extra), .formats = fmts, .default_format = def, .frame_default = FRAME(def),      \
     .frame_multiple = 1, .length_multiple = 1, .native_num = 16000000, .native_den = 1, .bands = 1, .name = text}
/* §3.1, §7.2: raw bursts behind the analog filter that suits the rate. usable: its pass band; alias: its attenuation
 * where the first signals fold into that band */
#define RX_SNAPSHOT(id_, rate, usable, alias, text)                                                                    \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .alias_cdb = alias,                           \
     .flags = ESPIQ_PF_SNAPSHOT, .formats = CI16, .default_format = ESPIQ_FMT_CI16, .frame_default = 256,              \
     .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .native_num = rate, .native_den = 1,             \
     .bands = 1, .name = text}
#define RX_SNAPSHOTS                                                                                                   \
    RX_SNAPSHOT(3, 80000000, 32000000, 3400, "80 MSa/s snapshot"),                                                     \
    RX_SNAPSHOT(4, 40000000, 20000000, 2700, "40 MSa/s snapshot"),                                                     \
    RX_SNAPSHOT(5, 16000000, 10000000, 3200, "16 MSa/s snapshot")

#define BOTH CI16 | CI8, ESPIQ_FMT_CI16
#define ONLY8 CI8, ESPIQ_FMT_CI8
#define ONLY16 CI16, ESPIQ_FMT_CI16
#define RX_0(fmts)  RX_STREAM(0, 125000, 3, fmts, 37900, 5000, 637, 0, "41.667 kSa/s")
#define RX_1(fmts)  RX_STREAM(1, 250000, 7, fmts, 31700, 5000, 625, 0, "35.714 kSa/s")
#define RX_2(fmts)  RX_STREAM(2, 62500, 3, fmts, 18100, 5000, 602, 0, "20.833 kSa/s")
#define RX_10(fmts) RX_STREAM(10, 62500, 1, fmts, 58700, 5000, 696, 0, "62.5 kSa/s")
#define RX_11(fmts) RX_STREAM(11, 250000, 3, fmts, 77500, 5000, 730, 0, "83.333 kSa/s")

static const espiq_profile_t rx_slow[] = {RX_0(ONLY8), RX_1(ONLY8), RX_2(BOTH), RX_SNAPSHOTS};
static const espiq_profile_t rx_mid[] = {RX_0(BOTH), RX_1(BOTH), RX_2(BOTH), RX_10(ONLY8), RX_11(ONLY8), RX_SNAPSHOTS};
/* 8 and 9 use 97 % of the line: a clock difference of 2 % between bridge and chip is not covered */
static const espiq_profile_t rx_fast[] = {
    RX_0(BOTH), RX_1(BOTH), RX_2(BOTH), RX_10(BOTH), RX_11(ONLY8),
    RX_STREAM(12, 125000, 1, ONLY8, 116200, 4700, 812, 0, "125 kSa/s"),
    RX_STREAM(8, 1000000, 7, ONLY8, 127100, 4500, 830, EXP, "142.857 kSa/s"),
    RX_STREAM(9, 500000, 7, ONLY16, 67800, 5000, 725, EXP, "71.429 kSa/s 16 bit"),
    RX_SNAPSHOTS,
};

/* §7.1: about 0.9 dB per step of the index; the absolute level is unknown */
static const espiq_gain_cap_t rx_gains[] = {
    {.band = ESPIQ_BAND_ALL, .min_cdb = 28 * 90, .max_cdb = 72 * 90, .step_cdb = 90, .default_cdb = 56 * 90,
     .kind = ESPIQ_GAIN_RELATIVE},
};

static const uint16_t rx_live[] = {ESPIQ_KEY_FREQ, ESPIQ_KEY_GAIN, ESPIQ_KEY_DC_CORR};

/* ci8 has 18 dB of digital gain: the converter's full scale lies above what 8 bits hold. With 128 the noise of the
 * receiver would vanish below one step. */
static const espiq_level_cap_t rx_levels[] = {
    {.band = ESPIQ_BAND_ALL, .format = ESPIQ_FMT_CI16, .full_scale = 16384},
    {.band = ESPIQ_BAND_ALL, .format = ESPIQ_FMT_CI8, .full_scale = 1024},
};

/* ---------- TX (§10): the same rates and formats as the RX streams ---------- */

/* §10.1: any frequency between the centres of channels 1 and 13 */
static const espiq_band_t tx_bands[] = {
    {.min_hz = 2412000000ull, .max_hz = 2472000000ull, .default_hz = 2442000000ull, .step_hz = 1000, .verified = 1},
};

/* The converter always gets 8 MSa/s. usable: 0.95 of the rate, flat within 0.12 dB (measured), so at least as wide as
 * the RX profile of the same id. alias: the strongest image of a tone at 0.47 of the rate, measured. At 125 and 142.9
 * kSa/s it lies at 8 MHz; at the other rates the phase noise beside the line limits the measurement. load: the filters
 * on core 0, measured; core 1 is taken completely. */
#define TX_STREAM(...) TX_STREAM_(__VA_ARGS__)
#define TX_STREAM_(id_, num, den, fmts, def, usable, alias, load, extra, text)                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .alias_cdb = alias,                          \
     .flags = ESPIQ_PF_CONTINUOUS | (extra), .formats = fmts, .default_format = def, .frame_default = FRAME(def),      \
     .frame_multiple = 1, .length_multiple = 1, .native_num = 8000000, .native_den = 1, .load_permille = load,         \
     .bands = 1, .name = text}
/* Core 1 writes a buffer again and again; nothing filters the held samples: the image of a signal at the edge of
 * +-0.1 of the rate is 19 dB below it. The RX snapshots have no counterpart: core 1 writes 10 MSa/s at most, and the
 * playback engine does not reach the antenna (§10.5). */
#define TX_LOOP(id_, rate, text)                                                                                       \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = (rate) / 5, .alias_cdb = 1900,                        \
     .flags = ESPIQ_PF_LOOP, .formats = CI16 | CI8, .default_format = ESPIQ_FMT_CI16, .frame_default = 256,            \
     .frame_multiple = 1, .max_samples = 8192, .length_multiple = 4, .native_num = rate, .native_den = 1, .bands = 1,  \
     .name = text}
#define TX_LOOPS TX_LOOP(6, 4000000, "4 MSa/s loop"), TX_LOOP(7, 1000000, "1 MSa/s loop")

#define TX_0(fmts)  TX_STREAM(0, 125000, 3, fmts, 39500, 5000, 200, 0, "41.667 kSa/s")
#define TX_1(fmts)  TX_STREAM(1, 250000, 7, fmts, 33900, 5000, 165, 0, "35.714 kSa/s")
#define TX_2(fmts)  TX_STREAM(2, 62500, 3, fmts, 19700, 5000, 100, 0, "20.833 kSa/s")
#define TX_10(fmts) TX_STREAM(10, 62500, 1, fmts, 59300, 5000, 310, 0, "62.5 kSa/s")
#define TX_11(fmts) TX_STREAM(11, 250000, 3, fmts, 79100, 5000, 290, 0, "83.333 kSa/s")

static const espiq_profile_t tx_slow[] = {TX_0(ONLY8), TX_1(ONLY8), TX_2(BOTH), TX_LOOPS};
static const espiq_profile_t tx_mid[] = {TX_0(BOTH), TX_1(BOTH), TX_2(BOTH), TX_10(ONLY8), TX_11(ONLY8), TX_LOOPS};
static const espiq_profile_t tx_fast[] = {
    TX_0(BOTH), TX_1(BOTH), TX_2(BOTH), TX_10(BOTH), TX_11(ONLY8),
    TX_STREAM(12, 125000, 1, ONLY8, 118700, 4500, 455, 0, "125 kSa/s"),
    TX_STREAM(8, 1000000, 7, ONLY8, 135700, 4400, 530, EXP, "142.857 kSa/s"),
    TX_STREAM(9, 500000, 7, ONLY16, 67800, 5000, 360, EXP, "71.429 kSa/s 16 bit"),
    TX_LOOPS,
};

static const uint16_t tx_live[] = {ESPIQ_KEY_DIG_GAIN};

/* The full scale becomes raw_full of tx.c, the end of the linear range (§10.4) */
static const espiq_level_cap_t tx_levels[] = {
    {.band = ESPIQ_BAND_ALL, .format = ESPIQ_FMT_CI16, .full_scale = 16384},
    {.band = ESPIQ_BAND_ALL, .format = ESPIQ_FMT_CI8, .full_scale = 128},
};

/* ---------- the records ---------- */

#define STREAMS(rx_profiles, tx_profiles) {{                                                                           \
    .dir = 0, .name = "rx",                                                                                            \
    .bands = rx_bands, .n_bands = COUNT(rx_bands),                                                                     \
    .profiles = rx_profiles, .n_profiles = COUNT(rx_profiles),                                                         \
    .gains = rx_gains, .n_gains = COUNT(rx_gains),                                                                     \
    .live_keys = rx_live, .n_live_keys = COUNT(rx_live),                                                               \
    .agc_flags = 0,                           /* the chip's AGC jumps on a steady signal (§7.1) */                    \
    .tune_us = 5000, .band_change_us = 5000,                                                                           \
    .levels = rx_levels, .n_levels = COUNT(rx_levels),                                                                 \
    .dc_modes = 1u << 1 | 1u << 2, .iq_modes = 1u << 1,                                                                \
}, {                                                                                                                   \
    .dir = 1, .name = "tx",                                                                                            \
    .bands = tx_bands, .n_bands = COUNT(tx_bands),                                                                     \
    .profiles = tx_profiles, .n_profiles = COUNT(tx_profiles),                                                         \
    .live_keys = tx_live, .n_live_keys = COUNT(tx_live),                                                               \
    .tune_us = 1000, .band_change_us = 1000,                                                                           \
    .tx_ring = 16384, .tx_reserve = 1024,                                                                              \
    .levels = tx_levels, .n_levels = COUNT(tx_levels),                                                                 \
    .dc_modes = 1u << 1, .iq_modes = 1u << 1,                                                                          \
}}
#define RECORD(streams_, bytes_per_s)                                                                                  \
    {.streams = streams_, .n_streams = COUNT(streams_), .full_duplex = 0, .switch_us = 1000,                           \
     .throughput_up = bytes_per_s, .throughput_down = bytes_per_s, .device_flags = ESPIQ_DF_FREQ_CORR}

static const espiq_stream_caps_t streams_slow[] = STREAMS(rx_slow, tx_slow);
static const espiq_stream_caps_t streams_mid[] = STREAMS(rx_mid, tx_mid);
static const espiq_stream_caps_t streams_fast[] = STREAMS(rx_fast, tx_fast);
static const espiq_caps_t caps_slow = RECORD(streams_slow, 92160);      /* §9 */
static const espiq_caps_t caps_mid = RECORD(streams_mid, 200000);
static const espiq_caps_t caps_fast = RECORD(streams_fast, 300000);

const espiq_caps_t *e32_caps(uint8_t transport, uint32_t baud)
{
    if (transport != ESPIQ_TP_UART || baud < 921600 || baud > 3000000) return NULL;
    return baud < 2000000 ? &caps_slow : baud < 3000000 ? &caps_mid : &caps_fast;
}
