/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 capabilities over USB-Serial/JTAG (PROTOCOL.md 5.2, 5.3). Every number comes from
 * docs/HARDWARE-ACCESS-ESP32C5.md, section given; alias rejection and load of the profiles: §8.8, §8.9, §10.9.
 */
#include "c5.h"

#define CI16 (1u << ESPIQ_FMT_CI16)
#define CI8  (1u << ESPIQ_FMT_CI8)
#define COUNT(a) (sizeof (a) / sizeof (a)[0])

static const espiq_band_t rx_bands[] = {
    /* §6.1: tested at 2437/2440 and 5240/5500 MHz; the full lock range is open */
    {.min_hz = 2400000000ull, .max_hz = 2500000000ull, .default_hz = 2440000000ull, .step_hz = 1000},
    {.min_hz = 5150000000ull, .max_hz = 5895000000ull, .default_hz = 5500000000ull, .step_hz = 1000},
};

/* §8.5, §8.8, §8.9: 20 MSa/s -> pairs + CIC2 by r1 -> CIC2 by 2^r2 -> one or two halfbands */
#define RX_STREAM(id_, num, den, fmts, usable, r1_, r2_, halfbands_)                                                   \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 20000000,      \
     .r1 = r1_, .r2_log2 = r2_, .halfbands = halfbands_}
/* §3.3: raw bursts without a digital filter; ±8 MHz lies within 1.3 dB of the analog filter (§7.2). At 20 MSa/s
 * signals from ±12 MHz fold into that band, attenuated only by the filter's 10-12 dB. At 80 MSa/s the first fold
 * comes from ±72 MHz: <= -37 dB at 2.4 GHz; at 5 GHz only <= -19 dB could be shown. */
#define RX_SNAPSHOT(id_, rate)                                                                                         \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = 16000000, .formats = CI16 | CI8,                      \
     .max_samples = 16380, .native_hz = rate}
static const espiq_profile_t rx_profiles[] = {
    RX_STREAM(0, 78125, 1, CI16 | CI8, 62500, 16, 1, 2),
    RX_STREAM(1, 156250, 1, CI8, 96000, 16, 1, 1),
    RX_STREAM(4, 156250, 1, CI16, 96000, 16, 1, 1),
    RX_STREAM(5, 312500, 1, CI8, 187500, 16, 0, 1),
    RX_STREAM(6, 1250000, 3, CI8, 250000, 12, 0, 1),      /* close to what USB carries */
    RX_SNAPSHOT(2, 20000000),
    RX_SNAPSHOT(3, 80000000),
};

/* §7.4: ci16 = raw × 32 (10-bit full scale ±512 -> ±16384); ci8 = ci16 >> 7 */
static const espiq_level_cap_t rx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- TX (§10): the same rates and formats as RX ---------- */

/* §10.10: only channels free for Wi-Fi equipment indoors; 5 GHz verified at 5240 MHz */
static const espiq_band_t tx_bands[] = {
    {.min_hz = 2402000000ull, .max_hz = 2480000000ull, .default_hz = 2440000000ull, .step_hz = 1000},
    {.min_hz = 5170000000ull, .max_hz = 5250000000ull, .default_hz = 5240000000ull, .step_hz = 1000},
};

/* usable: +-0.4 of the rate */
#define TX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 40000000}
/* The counterparts of the RX snapshots. usable: the analog filter, as in RX. */
#define TX_LOOP(id_, rate, native, most)                                                                               \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = 16000000, .formats = CI16 | CI8,                      \
     .max_samples = most, .native_hz = native}
static const espiq_profile_t tx_profiles[] = {
    TX_STREAM(0, 78125, 1, CI16 | CI8, 62500),
    TX_STREAM(1, 156250, 1, CI8, 125000),
    TX_STREAM(4, 156250, 1, CI16, 125000),
    TX_STREAM(5, 312500, 1, CI8, 250000),
    TX_STREAM(6, 1250000, 3, CI8, 333333),
    TX_LOOP(2, 20000000, 40000000, 7680),
    TX_LOOP(3, 80000000, 80000000, 15360),
};

/* §10.5: ESPIQ_TX_FULL_SCALE becomes the amplitude 150 of 511, the end of the linear range */
static const espiq_level_cap_t tx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

static const espiq_stream_caps_t streams[] = {{
    .bands = rx_bands, .n_bands = COUNT(rx_bands),
    .profiles = rx_profiles, .n_profiles = COUNT(rx_profiles),
    /* §7.1: index ≈ 1 dB/step, 0..81 calibrated; absolute level unknown. AGC: samples are not normalised to the gain */
    .gain = {.min_cdb = 0, .max_cdb = 8100, .step_cdb = 100, .default_cdb = 7600, .agc = true},
    .levels = rx_levels, .n_levels = COUNT(rx_levels),
}, {
    .bands = tx_bands, .n_bands = COUNT(tx_bands),
    .profiles = tx_profiles, .n_profiles = COUNT(tx_profiles),
    .gain = {.min_cdb = -4000, .max_cdb = 0, .step_cdb = 1, .default_cdb = 0},
    .tx_ring = 65536, .tx_reserve = 2048,
    .levels = tx_levels, .n_levels = COUNT(tx_levels),
}};

static const espiq_caps_t caps_usb = {streams, COUNT(streams)};

const espiq_caps_t *c5_caps(uint32_t baud) { return baud ? NULL : &caps_usb; }
