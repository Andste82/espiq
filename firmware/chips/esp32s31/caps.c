/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 capabilities (PROTOCOL.md 5.2, 5.3). Every number comes from docs/HARDWARE-ACCESS-ESP32S31.md, section
 * given.
 */
#include "s31.h"
#include "espiq/lines.h"

#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* §6.3. The default avoids the crystal's harmonic at 2440 MHz. */
static const espiq_band_t bands[] = {
    {.min_hz = 2180000000ull, .max_hz = 2910000000ull, .default_hz = 2450000000ull, .step_hz = 1000},
};

/* §3.7, §6.5: without a digital filter. ci16 is more than USB carries. */
#define RX_STREAM(id_, rate, usable)                                                                                   \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI8, .native_hz = rate}
/* §3.9: 20 MSa/s -> CIC2 by 2 r1 -> CIC2 by 2^r2 -> one or two halfbands */
#define RX_FILTERED(id_, num, den, usable, r1_, r2_, halfbands_)                                                       \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = BOTH, .native_hz = 20000000,      \
     .r1 = r1_, .r2_log2 = r2_, .halfbands = halfbands_}
/* §3.6, §6.5: raw bursts without a digital filter */
#define RX_SNAPSHOT(id_, rate, usable)                                                                                 \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI16 | CI8,                        \
     .max_samples = 27300, .native_hz = rate}
static const espiq_profile_t rx_profiles[] = {
    RX_STREAM(20000, 20000000, 13000000),
    RX_STREAM(16000, 16000000, 10000000),
    RX_FILTERED(333, 1000000, 3, 200000, 15, 0, 1),
    RX_FILTERED(250, 250000, 1, 150000, 20, 0, 1),
    RX_FILTERED(167, 500000, 3, 133300, 15, 0, 2),
    RX_FILTERED(125, 125000, 1, 100000, 20, 0, 2),
    RX_FILTERED(83, 250000, 3, 66700, 15, 1, 2),
    RX_FILTERED(63, 62500, 1, 50000, 20, 1, 2),
    RX_FILTERED(42, 125000, 3, 33300, 15, 2, 2),
    RX_FILTERED(21, 62500, 3, 16700, 15, 3, 2),
    RX_SNAPSHOT(16, 16000000, 10000000),
    RX_SNAPSHOT(20, 20000000, 13000000),
    RX_SNAPSHOT(40, 40000000, 30000000),
    RX_SNAPSHOT(80, 80000000, 40000000),
};

/* ci16 = raw x 32 (10-bit full scale +-512 -> +-16384); ci8 = ci16 >> 7 */
static const espiq_level_cap_t levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- TX (§5): the same rates as RX ---------- */

#define TX_STREAM(id_, rate, usable) RX_STREAM(id_, rate, usable)
#define TX_LOOP(id_, rate, usable)                                                                                     \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI16 | CI8,                        \
     .max_samples = 16384, .native_hz = rate}
static const espiq_profile_t tx_profiles[] = {
    TX_STREAM(20000, 20000000, 13000000),
    TX_STREAM(16000, 16000000, 10000000),
    TX_LOOP(16, 16000000, 10000000),
    TX_LOOP(20, 20000000, 13000000),
    TX_LOOP(40, 40000000, 30000000),
    TX_LOOP(80, 80000000, 40000000),
};

static const espiq_stream_caps_t streams[] = {{
    .bands = bands, .n_bands = COUNT(bands),
    .profiles = rx_profiles, .n_profiles = COUNT(rx_profiles),
    /* §6.5: absolute level unknown. AGC: samples are not normalised to the gain */
    .gain = {.min_cdb = 0, .max_cdb = 7100, .step_cdb = 100, .default_cdb = 5500, .agc = true},
    .levels = levels, .n_levels = COUNT(levels),
}, {
    .bands = bands, .n_bands = COUNT(bands),
    .profiles = tx_profiles, .n_profiles = COUNT(tx_profiles),
    /* §5.7: 0 is the end of the linear range at the lowest setting of the output stage */
    .gain = {.min_cdb = -4000, .max_cdb = S31_TX_MOST_CDB, .step_cdb = 1, .default_cdb = 0},
    /* The slots of the USB driver, without those the USB port and the loop on core 0 have in use. */
    .tx_ring = 2883584, .tx_reserve = 131072,
    .levels = levels, .n_levels = COUNT(levels),
}};

static const espiq_caps_t caps_usb = {streams, COUNT(streams)};

const espiq_caps_t *s31_caps(uint32_t baud) { return baud ? NULL : &caps_usb; }
