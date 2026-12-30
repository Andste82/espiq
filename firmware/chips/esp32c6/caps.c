/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C6 capabilities over USB-Serial/JTAG (PROTOCOL.md 5.2, 5.3). Every number comes from
 * docs/HARDWARE-ACCESS-ESP32C6.md, section given.
 */
#include "c6.h"

#define CI16 (1u << ESPIQ_FMT_CI16)
#define CI8  (1u << ESPIQ_FMT_CI8)
#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* §6.1. The default avoids the crystal's harmonic at 2440 MHz. */
static const espiq_band_t bands[] = {
    {.min_hz = 1840000000ull, .max_hz = 2880000000ull, .default_hz = 2450000000ull, .step_hz = 1000},
};

/* §8.3: running sums -> CIC2 to twice or four times the rate -> one or two halfbands. native_hz: mean rate of the
 * sums */
#define RX_STREAM(id_, num, den, fmts, usable, halfbands_)                                                             \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 1428571,       \
     .halfbands = halfbands_}
/* §3.2, §5, §7.2: raw bursts without a digital filter */
#define RX_SNAPSHOT(id_, rate, usable)                                                                                 \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI16 | CI8,                        \
     .max_samples = 16380, .native_hz = rate}
static const espiq_profile_t rx_profiles[] = {
    RX_STREAM(0, 78125, 1, CI16 | CI8, 62500, 2),
    RX_STREAM(1, 156250, 1, CI16 | CI8, 93750, 1),
    RX_STREAM(8, 625000, 3, CI16 | CI8, 125000, 1),
    RX_STREAM(4, 312500, 1, CI8, 187500, 1),               /* ci16: more than USB carries */
    RX_STREAM(5, 400000, 1, CI8, 240000, 1),
    RX_SNAPSHOT(2, 16000000, 8000000),
    RX_SNAPSHOT(7, 40000000, 30000000),
    RX_SNAPSHOT(3, 80000000, 40000000),
};

/* ci16 = raw x 32 (10-bit full scale +-512 -> +-16384); ci8 = ci16 >> 7 */
static const espiq_level_cap_t levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- TX (§10): the same rates and formats as RX ---------- */

#define TX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 40000000}
#define TX_LOOP(id_, rate)                                                                                             \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = 16000000, .formats = CI16 | CI8,                      \
     .max_samples = 16383, .native_hz = rate}
static const espiq_profile_t tx_profiles[] = {
    TX_STREAM(0, 78125, 1, CI16 | CI8, 62500),
    TX_STREAM(1, 156250, 1, CI16 | CI8, 125000),
    TX_STREAM(8, 625000, 3, CI16 | CI8, 166667),
    TX_STREAM(4, 312500, 1, CI8, 250000),
    TX_STREAM(5, 400000, 1, CI8, 320000),
    TX_STREAM(6, 1250000, 3, CI8, 333333),
    TX_LOOP(2, 40000000),
    TX_LOOP(3, 80000000),
};

static const espiq_stream_caps_t streams[] = {{
    .bands = bands, .n_bands = COUNT(bands),
    .profiles = rx_profiles, .n_profiles = COUNT(rx_profiles),
    /* §7.1: absolute level unknown. AGC: samples are not normalised to the gain */
    .gain = {.min_cdb = 0, .max_cdb = 7900, .step_cdb = 100, .default_cdb = 7000, .agc = true},
    .levels = levels, .n_levels = COUNT(levels),
}, {
    .bands = bands, .n_bands = COUNT(bands),
    .profiles = tx_profiles, .n_profiles = COUNT(tx_profiles),
    /* §10.2: 0 is the lowest setting of the output stage */
    .gain = {.min_cdb = -4000, .max_cdb = C6_TX_MOST_CDB, .step_cdb = 1, .default_cdb = 0},
    .tx_ring = 24064, .tx_reserve = 1024,
    .levels = levels, .n_levels = COUNT(levels),
}};

static const espiq_caps_t caps_usb = {streams, COUNT(streams)};

const espiq_caps_t *c6_caps(uint32_t baud) { return baud ? NULL : &caps_usb; }
