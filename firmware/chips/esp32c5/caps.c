/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 capabilities (PROTOCOL.md 5.2, 5.3), one record for USB and one per class of UART. Every number comes from
 * docs/HARDWARE-ACCESS-ESP32C5.md, section given; alias rejection and load of the profiles: §8.8, §8.9, §10.9.
 */
#include "c5.h"
#include "espiq/lines.h"

#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* §6.1, §10.6, RX and TX: within the range the PLL reaches */
static const espiq_band_t bands[] = {
    {.min_hz = 2120000000ull, .max_hz = 2680000000ull, .default_hz = 2440000000ull, .step_hz = 1000},
    {.min_hz = 4760000000ull, .max_hz = 6280000000ull, .default_hz = 5240000000ull, .step_hz = 1000},
};

/* §8.5, §8.8, §8.9: 20 MSa/s -> pairs + CIC2 by r1 -> CIC2 by 2^r2 -> one or two halfbands */
#define RX_STREAM(id_, num, den, fmts, usable, r1_, r2_, halfbands_)                                                   \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 20000000,      \
     .r1 = r1_, .r2_log2 = r2_, .halfbands = halfbands_}
/* §3.3: raw bursts without a digital filter, so the analog one (§7.2) decides what is usable */
#define RX_SNAPSHOT(id_, rate, usable)                                                                                 \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI16 | CI8,                        \
     .max_samples = 16380, .native_hz = rate}
#define RX_83(fmts)  RX_STREAM(83, 250000, 3, fmts, 66700, 15, 1, 2)
#define RX_21(fmts)  RX_STREAM(21, 62500, 3, fmts, 16700, 15, 3, 2)
#define RX_42(fmts)  RX_STREAM(42, 125000, 3, fmts, 33300, 15, 2, 2)
#define RX_63(fmts)  RX_STREAM(63, 62500, 1, fmts, 50000, 20, 1, 2)
#define RX_125(fmts) RX_STREAM(125, 125000, 1, fmts, 100000, 20, 0, 2)
#define RX_167(fmts) RX_STREAM(167, 500000, 3, fmts, 133300, 15, 0, 2)
#define RX_208(fmts) RX_STREAM(208, 625000, 3, fmts, 128000, 12, 1, 1)
#define RX_250(fmts) RX_STREAM(250, 250000, 1, fmts, 150000, 20, 0, 1)
#define RX_333(fmts) RX_STREAM(333, 1000000, 3, fmts, 200000, 15, 0, 1)
#define RX_417(fmts) RX_STREAM(417, 1250000, 3, fmts, 250000, 12, 0, 1)
#define RX_SNAPSHOTS RX_SNAPSHOT(20, 20000000, 16000000), \
                     RX_SNAPSHOT(40, 40000000, 24000000), \
                     RX_SNAPSHOT(80, 80000000, 40000000)

/* §7.4: ci16 = raw × 32 (10-bit full scale ±512 -> ±16384); ci8 = ci16 >> 7 */
static const espiq_level_cap_t rx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- TX (§10): the same rates and formats as RX ---------- */

/* usable: +-0.4 of the rate */
#define TX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 40000000}
/* The counterparts of the RX snapshots */
#define TX_LOOP(id_, rate, native, most)                                                                               \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = 16000000, .formats = CI16 | CI8,                      \
     .max_samples = most, .native_hz = native}
#define TX_83(fmts)  TX_STREAM(83, 250000, 3, fmts, 66700)
#define TX_21(fmts)  TX_STREAM(21, 62500, 3, fmts, 16700)
#define TX_42(fmts)  TX_STREAM(42, 125000, 3, fmts, 33300)
#define TX_63(fmts)  TX_STREAM(63, 62500, 1, fmts, 50000)
#define TX_125(fmts) TX_STREAM(125, 125000, 1, fmts, 100000)
#define TX_167(fmts) TX_STREAM(167, 500000, 3, fmts, 133300)
#define TX_208(fmts) TX_STREAM(208, 625000, 3, fmts, 166700)
#define TX_250(fmts) TX_STREAM(250, 250000, 1, fmts, 200000)
#define TX_333(fmts) TX_STREAM(333, 1000000, 3, fmts, 266700)
#define TX_417(fmts) TX_STREAM(417, 1250000, 3, fmts, 333300)
#define TX_LOOPS     TX_LOOP(20, 20000000, 40000000, 7680), \
                     TX_LOOP(40, 40000000, 40000000, 15360), \
                     TX_LOOP(80, 80000000, 80000000, 15360)

/* §10.5: ESPIQ_TX_FULL_SCALE becomes the amplitude 150 of 511, the end of the linear range */
static const espiq_level_cap_t tx_levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- the records ---------- */

/* RX gain, §7.1: index ≈ 1 dB/step, 0..81 calibrated; absolute level unknown. AGC: samples are not normalised to the
 * gain. TX gain, §10.5: 0 is the lowest setting of the output stage. */
#define STREAMS(rx_list, tx_list, ring) {{                                                                             \
    .bands = bands, .n_bands = COUNT(bands),                                                                           \
    .profiles = rx_list, .n_profiles = COUNT(rx_list),                                                                 \
    .gain = {.min_cdb = 0, .max_cdb = 8100, .step_cdb = 100, .default_cdb = 7600, .agc = true},                        \
    .levels = rx_levels, .n_levels = COUNT(rx_levels),                                                                 \
}, {                                                                                                                   \
    .bands = bands, .n_bands = COUNT(bands),                                                                           \
    .profiles = tx_list, .n_profiles = COUNT(tx_list),                                                                 \
    .gain = {.min_cdb = -4000, .max_cdb = C5_TX_MOST_CDB, .step_cdb = 1, .default_cdb = 0},                            \
    .tx_ring = ring, .tx_reserve = 2048,                                                                               \
    .levels = tx_levels, .n_levels = COUNT(tx_levels),                                                                 \
}}

/* ring: a UART has less memory for samples, its DMA needs some. */
#define RECORD(name, rx_streams, tx_streams, ring)                                                                     \
    static const espiq_profile_t rx_##name[] = {rx_streams, RX_SNAPSHOTS}, tx_##name[] = {tx_streams, TX_LOOPS};       \
    static const espiq_stream_caps_t streams_##name[] = STREAMS(rx_##name, tx_##name, ring);                           \
    static const espiq_caps_t caps_##name = {streams_##name, 2};

/* The first one is the default. The last ones are close to what USB carries. */
#define AT_USB_RX      RX_83(BOTH), RX_21(BOTH), RX_42(BOTH), RX_63(BOTH), RX_125(BOTH), RX_167(BOTH), \
                       RX_208(CI16), RX_250(CI8), RX_333(CI8), RX_417(CI8)
#define AT_USB_TX      TX_83(BOTH), TX_21(BOTH), TX_42(BOTH), TX_63(BOTH), TX_125(BOTH), TX_167(BOTH), \
                       TX_208(CI16), TX_250(CI8), TX_333(CI8), TX_417(CI8)

RECORD(usb, AT_USB_RX, AT_USB_TX, 65536)
RECORD(921k, AT_921K(RX), AT_921K(TX), 61440)
RECORD(2m, AT_2M(RX), AT_2M(TX), 61440)
RECORD(3m, AT_3M(RX), AT_3M(TX), 61440)
RECORD(4m, AT_4M(RX), AT_4M(TX), 61440)
RECORD(6m, AT_6M(RX), AT_6M(TX), 61440)
RECORD(8m, AT_8M(RX), AT_8M(TX), 61440)

const espiq_caps_t *c5_caps(uint32_t baud)
{
    static const espiq_caps_t *const records[ESPIQ_LINES] = {&caps_921k, &caps_2m, &caps_3m, &caps_4m, &caps_6m,
                                                             &caps_8m, &caps_8m};
    const int line = espiq_line_of(baud);
    return !baud ? &caps_usb : line < 0 ? NULL : records[line];
}
