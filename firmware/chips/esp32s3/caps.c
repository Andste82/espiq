/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S3 capabilities (PROTOCOL.md 5.2, 5.3), one record for USB and one per class of UART. Every number comes from
 * docs/HARDWARE-ACCESS-ESP32S3.md, section given.
 */
#include "espiq/lines.h"
#include "s3.h"

#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* §6.1. The default avoids the crystal's harmonic at 2440 MHz. */
static const espiq_band_t bands[] = {
    {.min_hz = 1840000000ull, .max_hz = 2780000000ull, .default_hz = 2450000000ull, .step_hz = 1000},
};

/* §8.1: both filters are flat to 0.4 of the output rate. */
#define RX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 16000000}
/* §3.2, §5, §7.2: raw bursts without a digital filter */
#define RX_SNAPSHOT(id_, rate, usable)                                                                                 \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable,                                               \
     .formats = BOTH, .max_samples = 16380, .native_hz = rate}
#define RX_21(fmts)  RX_STREAM(21, 62500, 3, fmts, 16700)
#define RX_42(fmts)  RX_STREAM(42, 125000, 3, fmts, 33300)
#define RX_63(fmts)  RX_STREAM(63, 62500, 1, fmts, 50000)
#define RX_83(fmts)  RX_STREAM(83, 250000, 3, fmts, 66700)
#define RX_125(fmts) RX_STREAM(125, 125000, 1, fmts, 100000)
#define RX_167(fmts) RX_STREAM(167, 500000, 3, fmts, 133300)
#define RX_250(fmts) RX_STREAM(250, 250000, 1, fmts, 200000)
#define RX_333(fmts) RX_STREAM(333, 1000000, 3, fmts, 266700)
#define RX_400(fmts) RX_STREAM(400, 400000, 1, fmts, 320000)
#define RX_SNAPSHOTS RX_SNAPSHOT(16, 16000000, 10000000), \
                     RX_SNAPSHOT(40, 40000000, 26000000), \
                     RX_SNAPSHOT(80, 80000000, 40000000)

/* ci16 = raw x 32 (10-bit full scale +-512 -> +-16384); ci8 = ci16 >> 7 */
static const espiq_level_cap_t levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};

/* ---------- TX (§10): the same rates and formats as RX ---------- */

#define TX_STREAM(id_, num, den, fmts, usable)                                                                         \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 40000000}
#define TX_LOOP(id_, rate)                                                                                             \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = 16000000,                                             \
     .formats = BOTH, .max_samples = 16383, .native_hz = rate}
#define TX_21(fmts)  TX_STREAM(21, 62500, 3, fmts, 16700)
#define TX_42(fmts)  TX_STREAM(42, 125000, 3, fmts, 33300)
#define TX_63(fmts)  TX_STREAM(63, 62500, 1, fmts, 50000)
#define TX_83(fmts)  TX_STREAM(83, 250000, 3, fmts, 66700)
#define TX_125(fmts) TX_STREAM(125, 125000, 1, fmts, 100000)
#define TX_167(fmts) TX_STREAM(167, 500000, 3, fmts, 133300)
#define TX_250(fmts) TX_STREAM(250, 250000, 1, fmts, 200000)
#define TX_333(fmts) TX_STREAM(333, 1000000, 3, fmts, 266700)
#define TX_LOOPS     TX_LOOP(40, 40000000), \
                     TX_LOOP(80, 80000000)

/* ---------- the records ---------- */

/* RX gain, §7.1: absolute level unknown. No AGC: it changes the gain in the middle of a signal. TX gain, §10.4: 0 is
 * the lowest step of the output stage. */
#define STREAMS(rx_list, tx_list, ring) {{                                                                             \
    .bands = bands, .n_bands = COUNT(bands),                                                                           \
    .profiles = rx_list, .n_profiles = COUNT(rx_list),                                                                 \
    .gain = {.min_cdb = 0, .max_cdb = 8200, .step_cdb = 100, .default_cdb = 6000},                                     \
    .levels = levels, .n_levels = COUNT(levels),                                                                       \
}, {                                                                                                                   \
    .bands = bands, .n_bands = COUNT(bands),                                                                           \
    .profiles = tx_list, .n_profiles = COUNT(tx_list),                                                                 \
    .gain = {.min_cdb = -4000, .max_cdb = S3_TX_MOST_CDB, .step_cdb = 1, .default_cdb = 0},                            \
    .tx_ring = ring, .tx_reserve = 1024,                                                                               \
    .levels = levels, .n_levels = COUNT(levels),                                                                       \
}}

/* ring: a UART has less memory for samples, its DMA needs some. */
#define RECORD(name, rx_streams, tx_streams, ring)                                                                     \
    static const espiq_profile_t rx_##name[] = {rx_streams, RX_SNAPSHOTS}, tx_##name[] = {tx_streams, TX_LOOPS};       \
    static const espiq_stream_caps_t streams_##name[] = STREAMS(rx_##name, tx_##name, ring);                           \
    static const espiq_caps_t caps_##name = {streams_##name, 2};

/* The first one is the default. The last ones are what USB carries, more to the host than from it (§9.1). */
#define TO_167(S) S##_83(BOTH), S##_21(BOTH), S##_42(BOTH), S##_63(BOTH), S##_125(BOTH), S##_167(BOTH)
#define AT_USB_RX TO_167(RX), RX_250(CI8), RX_333(CI8), RX_400(CI8)
#define AT_USB_TX TO_167(TX), TX_250(CI8), TX_333(CI8)

RECORD(usb, AT_USB_RX, AT_USB_TX, 24064)
RECORD(921k, AT_921K(RX), AT_921K(TX), 16384)
RECORD(2m, AT_2M(RX), AT_2M(TX), 16384)
RECORD(3m, AT_3M(RX), AT_3M(TX), 16384)
RECORD(4m, AT_4M(RX), AT_4M(TX), 16384)

/* No UART above 5 Mbaud: 80 MHz / 16 */
const espiq_caps_t *s3_caps(uint32_t baud)
{
    static const espiq_caps_t *const records[] = {&caps_921k, &caps_2m, &caps_3m, &caps_4m};
    const int line = espiq_line_of(baud);
    return !baud ? &caps_usb : line < 0 || baud > 5000000 ? NULL : records[line];
}
