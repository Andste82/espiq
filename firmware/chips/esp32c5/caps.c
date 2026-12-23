/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 capabilities over USB-Serial/JTAG (PROTOCOL.md 6.3, 6.4). Every number comes from
 * docs/HARDWARE-ACCESS-C5.md, section given. The continuous profiles were measured with the lab probe (§8.6, §8.8)
 * and confirmed on this firmware (§8.9).
 */
#include "c5.h"

static const espiq_band_t rx_bands[] = {
    /* §6.1: tested at 2437/2440 and 5240/5500 MHz; the full lock range is open, hence verified = 0 */
    {.min_hz = 2400000000ull, .max_hz = 2500000000ull, .default_hz = 2440000000ull, .step_hz = 1000, .verified = 0},
    {.min_hz = 5150000000ull, .max_hz = 5895000000ull, .default_hz = 5500000000ull, .step_hz = 1000, .verified = 0},
};

static const espiq_profile_t rx_profiles[] = {
    /* §8.8: 20 MSa/s -> pairs + CIC2 16 -> CIC2 2 -> hbw7 -> hbf23; alias rejection 38.5 dB (analog filter at
     * ±20 MHz) */
    {.id = 0, .rate_num = 78125, .rate_den = 1, .usable_bw_hz = 62500, .alias_cdb = 3850, .flags = ESPIQ_PF_CONTINUOUS,
     .formats = (1u << ESPIQ_FMT_CI16) | (1u << ESPIQ_FMT_CI8), .default_format = ESPIQ_FMT_CI16,
     .frame_default = 256, .frame_multiple = 1, .length_multiple = 1, .native_num = 20000000, .native_den = 1,
     .load_permille = 680, .r1 = 16, .r2_log2 = 1, .halfbands = 2, .bands = 0x3, .name = "78.125 kSa/s, CIC2 + halfbands"},
    /* §8.5, §8.8, §8.9: pairs + CIC2 16 -> CIC2 2 -> hbf23; 30 dB measured in both bands */
    {.id = 1, .rate_num = 156250, .rate_den = 1, .usable_bw_hz = 96000, .alias_cdb = 3000, .flags = ESPIQ_PF_CONTINUOUS,
     .formats = 1u << ESPIQ_FMT_CI8, .default_format = ESPIQ_FMT_CI8,
     .frame_default = 512, .frame_multiple = 1, .length_multiple = 1, .native_num = 20000000, .native_den = 1,
     .load_permille = 685, .r1 = 16, .r2_log2 = 1, .halfbands = 1, .bands = 0x3, .name = "156.25 kSa/s, CIC2 + halfband"},
    /* §8.9: the same chain as profile 1 with 16 bits */
    {.id = 4, .rate_num = 156250, .rate_den = 1, .usable_bw_hz = 96000, .alias_cdb = 3000,
     .flags = ESPIQ_PF_CONTINUOUS | ESPIQ_PF_EXPERIMENTAL,
     .formats = 1u << ESPIQ_FMT_CI16, .default_format = ESPIQ_FMT_CI16,
     .frame_default = 256, .frame_multiple = 1, .length_multiple = 1, .native_num = 20000000, .native_den = 1,
     .load_permille = 705, .r1 = 16, .r2_log2 = 1, .halfbands = 1, .bands = 0x3, .name = "156.25 kSa/s 16 bit, CIC2 + halfband"},
    /* §8.9: pairs + CIC2 16 -> hbf23. 8 bits: with weak input the noise is below one step, and lines under it vanish */
    {.id = 5, .rate_num = 312500, .rate_den = 1, .usable_bw_hz = 187500, .alias_cdb = 3000,
     .flags = ESPIQ_PF_CONTINUOUS | ESPIQ_PF_EXPERIMENTAL,
     .formats = 1u << ESPIQ_FMT_CI8, .default_format = ESPIQ_FMT_CI8,
     .frame_default = 512, .frame_multiple = 1, .length_multiple = 1, .native_num = 20000000, .native_den = 1,
     .load_permille = 765, .r1 = 16, .halfbands = 1, .bands = 0x3, .name = "312.5 kSa/s, CIC2 + halfband"},
    /* §8.9: as profile 5 with a first decimation by 24. Close to what USB carries */
    {.id = 6, .rate_num = 1250000, .rate_den = 3, .usable_bw_hz = 250000, .alias_cdb = 3000,
     .flags = ESPIQ_PF_CONTINUOUS | ESPIQ_PF_EXPERIMENTAL,
     .formats = 1u << ESPIQ_FMT_CI8, .default_format = ESPIQ_FMT_CI8,
     .frame_default = 512, .frame_multiple = 1, .length_multiple = 1, .native_num = 20000000, .native_den = 1,
     .load_permille = 920, .r1 = 12, .halfbands = 1, .bands = 0x3, .name = "416.667 kSa/s, CIC2 + halfband"},
    /* §3.3: raw bursts without a digital filter; ±8 MHz lies within 1.3 dB of the analog filter (§7.2). At 20 MSa/s
     * signals from ±12 MHz fold into that band, attenuated only by the filter's 10-12 dB. At 80 MSa/s the first fold
     * comes from ±72 MHz: ≤ -37 dB at 2.4 GHz, but at 5 GHz only ≤ -19 dB could be shown, so that value stands. */
    {.id = 2, .rate_num = 20000000, .rate_den = 1, .usable_bw_hz = 16000000, .alias_cdb = 1000,
     .flags = ESPIQ_PF_SNAPSHOT, .formats = (1u << ESPIQ_FMT_CI16) | (1u << ESPIQ_FMT_CI8),
     .default_format = ESPIQ_FMT_CI16,
     .frame_default = 256, .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .native_num = 20000000,
     .native_den = 1, .bands = 0x3, .name = "20 MSa/s snapshot"},
    {.id = 3, .rate_num = 80000000, .rate_den = 1, .usable_bw_hz = 16000000, .alias_cdb = 1900,
     .flags = ESPIQ_PF_SNAPSHOT, .formats = (1u << ESPIQ_FMT_CI16) | (1u << ESPIQ_FMT_CI8),
     .default_format = ESPIQ_FMT_CI16,
     .frame_default = 256, .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .native_num = 80000000,
     .native_den = 1, .bands = 0x3, .name = "80 MSa/s snapshot"},
};

/* §7.1: index ≈ 1 dB/step, 0..81 calibrated; absolute level unknown, so relative cdB */
static const espiq_gain_cap_t rx_gains[] = {
    {.band = ESPIQ_BAND_ALL, .min_cdb = 0, .max_cdb = 8100, .step_cdb = 100, .default_cdb = 7600,
     .kind = ESPIQ_GAIN_RELATIVE},
};

static const uint16_t rx_live[] = {ESPIQ_KEY_FREQ, ESPIQ_KEY_GAIN};

/* §7.4: ci16 = raw × 32 (10-bit full scale ±512 -> ±16384); ci8 = ci16 >> 7 */
static const espiq_level_cap_t rx_levels[] = {
    {.band = ESPIQ_BAND_ALL, .format = ESPIQ_FMT_CI16, .full_scale = 16384},
    {.band = ESPIQ_BAND_ALL, .format = ESPIQ_FMT_CI8, .full_scale = 128},
};

static const espiq_stream_caps_t streams[] = {{
    .dir = 0, .name = "rx",
    .bands = rx_bands, .n_bands = 2,
    .profiles = rx_profiles, .n_profiles = sizeof rx_profiles / sizeof rx_profiles[0],
    .gains = rx_gains, .n_gains = 1,
    .live_keys = rx_live, .n_live_keys = 2,
    .agc_flags = 0x1,                         /* AGC exists; samples are not normalised to the gain (§7.1) */
    .tune_us = 3500, .band_change_us = 3500,  /* §8.9: longest gap during a stream */
    .levels = rx_levels, .n_levels = 2,
    .dc_modes = 1u << 1, .iq_modes = 1u << 1, /* chip calibration only */
}};

static const espiq_caps_t caps_usj = {
    .streams = streams, .n_streams = 1,
    .full_duplex = 0,
    .throughput_up = 840000, .throughput_down = 500000,   /* up §8.9, down §9.2 */
};

const espiq_caps_t *c5_caps(uint8_t transport)
{
    return transport == ESPIQ_TP_USB_CDC ? &caps_usj : NULL;
}
