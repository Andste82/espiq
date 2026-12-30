/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 capabilities (PROTOCOL.md 5.2, 5.3). Every number comes from docs/HARDWARE-ACCESS-ESP32S31.md, section
 * given.
 */
#include "s31.h"
#include "usb_links.h"
#include "espiq/lines.h"

#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* §6.3. The default avoids the crystal's harmonic at 2440 MHz. */
static const espiq_band_t bands[] = {
    {.min_hz = 2180000000ull, .max_hz = 2910000000ull, .default_hz = 2450000000ull, .step_hz = 1000},
};

/* §3.7, §6.5: without a digital filter. ci16 is more than USB carries, at 20 MSa/s ci10 too. */
#define CI10 (1u << ESPIQ_FMT_CI10)
#define RX_STREAM(id_, rate, usable, formats_)                                                                         \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = formats_, .native_hz = rate}
/* The analog filter ends at 6.5 MHz (§6.5); 1 to 4 halfbands on core 1 */
#define RX_HALFBANDS(id_, rate, usable, native, n)                                                                     \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = BOTH, .native_hz = native,         \
     .halfbands = n}
/* 20 MSa/s -> CIC2 by 2 r1 -> CIC2 by 2^r2 -> one or two halfbands */
#define RX_FILTERED(id_, num, den, fmts, usable, r1_, r2_, halfbands_)                                                 \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = 20000000,      \
     .r1 = r1_, .r2_log2 = r2_, .halfbands = halfbands_}
/* §3.6, §6.5: raw bursts without a digital filter */
#define RX_SNAPSHOT(id_, rate, usable)                                                                                 \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI16 | CI8,                        \
     .max_samples = 27300, .native_hz = rate}
#define RX_333(fmts) RX_FILTERED(333, 1000000, 3, fmts, 200000, 15, 0, 1)
#define RX_250(fmts) RX_FILTERED(250, 250000, 1, fmts, 150000, 20, 0, 1)
#define RX_167(fmts) RX_FILTERED(167, 500000, 3, fmts, 133300, 15, 0, 2)
#define RX_125(fmts) RX_FILTERED(125, 125000, 1, fmts, 100000, 20, 0, 2)
#define RX_83(fmts)  RX_FILTERED(83, 250000, 3, fmts, 66700, 15, 1, 2)
#define RX_63(fmts)  RX_FILTERED(63, 62500, 1, fmts, 50000, 20, 1, 2)
#define RX_42(fmts)  RX_FILTERED(42, 125000, 3, fmts, 33300, 15, 2, 2)
#define RX_21(fmts)  RX_FILTERED(21, 62500, 3, fmts, 16700, 15, 3, 2)
#define RX_SNAPSHOTS RX_SNAPSHOT(16, 16000000, 10000000), \
                     RX_SNAPSHOT(20, 20000000, 13000000), \
                     RX_SNAPSHOT(40, 40000000, 30000000), \
                     RX_SNAPSHOT(80, 80000000, 40000000)

/* The raster of rates of all chips, as far as High-Speed (S: RX or TX) and the USB-Serial/JTAG carry it. The first
 * profile is the default. */
#define RASTER(S)  S##_333(BOTH), S##_250(BOTH), S##_167(BOTH), S##_125(BOTH), S##_83(BOTH), S##_63(BOTH), \
                   S##_42(BOTH), S##_21(BOTH)
#define AT_JTAG(S) S##_83(BOTH), S##_21(BOTH), S##_42(BOTH), S##_63(BOTH), S##_125(BOTH), S##_167(BOTH), S##_250(CI8), \
                   S##_333(CI8)
static const espiq_profile_t rx_profiles[] = {
    RX_STREAM(20000, 20000000, 13000000, CI8),
    RX_STREAM(16000, 16000000, 10000000, CI8 | CI10),
    RX_HALFBANDS(10000, 10000000, 8000000, 20000000, 1),
    RX_HALFBANDS(5000, 5000000, 4000000, 20000000, 2),
    RX_HALFBANDS(2500, 2500000, 2000000, 20000000, 3),
    RX_HALFBANDS(1250, 1250000, 1000000, 20000000, 4),
    RASTER(RX),
    RX_SNAPSHOTS,
}, rx_jtag[] = {AT_JTAG(RX), RX_SNAPSHOTS};

/* ci10 = raw; ci16 = raw x 32 (10-bit full scale +-512 -> +-16384); ci8 = ci16 >> 7 */
static const espiq_level_cap_t levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}, {ESPIQ_FMT_CI10, 512}};

/* ---------- TX (§5): the same rates as RX ---------- */

#define TX_STREAM(id_, rate, usable, formats_) RX_STREAM(id_, rate, usable, formats_)
/* tx_filter.c: 1 to 8 halfbands on core 1, and one times 3 where the rate asks for it */
#define TX_FILTERED(id_, num, den, fmts, usable, native, n)                                                            \
    {.id = id_, .rate_num = num, .rate_den = den, .usable_bw_hz = usable, .formats = fmts, .native_hz = native,        \
     .halfbands = n}
#define TX_LOOP(id_, rate, usable)                                                                                     \
    {.id = id_, .rate_num = rate, .rate_den = 1, .usable_bw_hz = usable, .formats = CI16 | CI8,                        \
     .max_samples = 16384, .native_hz = rate}
#define TX_333(fmts) TX_FILTERED(333, 1000000, 3, fmts, 266700, 16000000, 4)
#define TX_250(fmts) TX_FILTERED(250, 250000, 1, fmts, 200000, 16000000, 6)
#define TX_167(fmts) TX_FILTERED(167, 500000, 3, fmts, 133300, 16000000, 5)
#define TX_125(fmts) TX_FILTERED(125, 125000, 1, fmts, 100000, 16000000, 7)
#define TX_83(fmts)  TX_FILTERED(83, 250000, 3, fmts, 66700, 16000000, 6)
#define TX_63(fmts)  TX_FILTERED(63, 62500, 1, fmts, 50000, 16000000, 8)
#define TX_42(fmts)  TX_FILTERED(42, 125000, 3, fmts, 33300, 16000000, 7)
#define TX_21(fmts)  TX_FILTERED(21, 62500, 3, fmts, 16700, 16000000, 8)
#define TX_LOOPS TX_LOOP(16, 16000000, 10000000), \
                 TX_LOOP(20, 20000000, 13000000), \
                 TX_LOOP(40, 40000000, 30000000), \
                 TX_LOOP(80, 80000000, 40000000)
static const espiq_profile_t tx_profiles[] = {
    TX_STREAM(20000, 20000000, 13000000, CI8),
    TX_STREAM(16000, 16000000, 10000000, CI8 | CI10),
    TX_FILTERED(10000, 10000000, 1, BOTH, 8000000, 20000000, 1),
    TX_FILTERED(5000, 5000000, 1, BOTH, 4000000, 20000000, 2),
    TX_FILTERED(2500, 2500000, 1, BOTH, 2000000, 20000000, 3),
    TX_FILTERED(1250, 1250000, 1, BOTH, 1000000, 20000000, 4),
    RASTER(TX),
    TX_LOOPS,
}, tx_jtag[] = {AT_JTAG(TX), TX_LOOPS};

/* RX gain, §6.5: absolute level unknown. AGC: samples are not normalised to the gain. TX gain, §5.7: 0 is the end of
 * the linear range at the lowest setting of the output stage. */
#define STREAMS(rx_list, tx_list, ring, reserve) {{                                                                    \
    .bands = bands, .n_bands = COUNT(bands),                                                                           \
    .profiles = rx_list, .n_profiles = COUNT(rx_list),                                                                 \
    .gain = {.min_cdb = 0, .max_cdb = 7100, .step_cdb = 100, .default_cdb = 5500, .agc = true},                        \
    .levels = levels, .n_levels = COUNT(levels),                                                                       \
}, {                                                                                                                   \
    .bands = bands, .n_bands = COUNT(bands),                                                                           \
    .profiles = tx_list, .n_profiles = COUNT(tx_list),                                                                 \
    .gain = {.min_cdb = -4000, .max_cdb = S31_TX_MOST_CDB, .step_cdb = 1, .default_cdb = 0},                           \
    .tx_ring = ring, .tx_reserve = reserve,                                                                            \
    .levels = levels, .n_levels = COUNT(levels),                                                                       \
}}

/* The answer to GET_INFO has room for 1020 bytes; High-Speed takes 1014. Its ring: the slots of usb_driver.c, without
 * those the USB port and the loop on core 0 have in use, with ci16. */
static const espiq_stream_caps_t streams[] = STREAMS(rx_profiles, tx_profiles, 2097152, 131072);
static const espiq_stream_caps_t streams_jtag[] = STREAMS(rx_jtag, tx_jtag, 65536, 2048);
static const espiq_caps_t caps_usb = {streams, COUNT(streams)}, caps_jtag = {streams_jtag, COUNT(streams_jtag)};

const espiq_caps_t *s31_caps(uint32_t baud) { return baud ? NULL : s31_on_jtag ? &caps_jtag : &caps_usb; }
