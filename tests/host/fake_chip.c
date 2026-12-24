/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * A fake chip for espiq_core tests: two bands, three profiles (the third only in band 0, the profile list long enough
 * to span several GET_CAPS pages), a gain range per band, a temperature sensor. Records every hardware call. */
#include "fake_chip.h"

#include <string.h>

fake_calls_t fake_calls;

static const espiq_band_t bands[] = {
    {.min_hz = 2400000000ull, .max_hz = 2500000000ull, .default_hz = 2440000000ull, .step_hz = 1000, .verified = 1},
    {.min_hz = 5150000000ull, .max_hz = 5900000000ull, .default_hz = 5500000000ull, .step_hz = 1000, .verified = 0},
};

#define LONG_NAME "a profile with a long name so that the capability list needs more than one page of 1024 bytes"
static const espiq_profile_t profiles[] = {
    {.id = 0, .rate_num = 78125, .rate_den = 1, .usable_bw_hz = 62500, .alias_cdb = 3850, .flags = ESPIQ_PF_CONTINUOUS,
     .formats = 3, .default_format = ESPIQ_FMT_CI16, .frame_default = 128, .frame_multiple = 1, .length_multiple = 1,
     .native_num = 20000000, .native_den = 1, .load_permille = 904, .r1 = 16, .r2_log2 = 1, .halfbands = 2,
     .bands = 3, .name = "78k ci16"},
    {.id = 1, .rate_num = 156250, .rate_den = 1, .usable_bw_hz = 96000, .alias_cdb = 3000, .flags = ESPIQ_PF_CONTINUOUS,
     .formats = 2, .default_format = ESPIQ_FMT_CI8, .frame_default = 256, .frame_multiple = 2, .length_multiple = 1,
     .native_num = 20000000, .native_den = 1, .load_permille = 920, .r1 = 16, .r2_log2 = 1, .halfbands = 1,
     .bands = 1, .name = "156k ci8 band 0 only"},
    {.id = 7, .rate_num = 20000000, .rate_den = 1, .usable_bw_hz = 16000000, .alias_cdb = 3850, .flags = ESPIQ_PF_SNAPSHOT,
     .formats = 1, .default_format = 0, .frame_default = 256, .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1,
     .native_num = 20000000, .native_den = 1, .bands = 3, .name = LONG_NAME " (1)"},
    {.id = 8, .rate_num = 20000000, .rate_den = 1, .flags = ESPIQ_PF_SNAPSHOT, .formats = 1, .frame_default = 256,
     .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .bands = 3, .name = LONG_NAME " (2)"},
    {.id = 9, .rate_num = 20000000, .rate_den = 1, .flags = ESPIQ_PF_SNAPSHOT, .formats = 1, .frame_default = 256,
     .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .bands = 3, .name = LONG_NAME " (3)"},
    {.id = 10, .rate_num = 20000000, .rate_den = 1, .flags = ESPIQ_PF_SNAPSHOT, .formats = 1, .frame_default = 256,
     .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .bands = 3, .name = LONG_NAME " (4)"},
    {.id = 11, .rate_num = 20000000, .rate_den = 1, .flags = ESPIQ_PF_SNAPSHOT, .formats = 1, .frame_default = 256,
     .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .bands = 3, .name = LONG_NAME " (5)"},
    {.id = 12, .rate_num = 20000000, .rate_den = 1, .flags = ESPIQ_PF_SNAPSHOT, .formats = 1, .frame_default = 256,
     .frame_multiple = 1, .max_samples = 16380, .length_multiple = 1, .bands = 3, .name = LONG_NAME " (6)"},
};
const unsigned fake_n_profiles = sizeof profiles / sizeof profiles[0];

static const espiq_gain_cap_t gains[] = {
    {.band = ESPIQ_BAND_ALL, .min_cdb = 0, .max_cdb = 8100, .step_cdb = 100, .default_cdb = 7600, .kind = ESPIQ_GAIN_RELATIVE},
    {.band = 1, .min_cdb = 0, .max_cdb = 6000, .step_cdb = 100, .default_cdb = 5000, .kind = ESPIQ_GAIN_RELATIVE},
};
static const uint16_t live[] = {ESPIQ_KEY_FREQ, ESPIQ_KEY_GAIN};
static const espiq_level_cap_t levels[] = {{ESPIQ_BAND_ALL, ESPIQ_FMT_CI16, 16384}, {ESPIQ_BAND_ALL, ESPIQ_FMT_CI8, 128}};
static const espiq_stream_caps_t streams[] = {{
    .dir = 0, .name = "rx",
    .bands = bands, .n_bands = 2,
    .profiles = profiles, .n_profiles = sizeof profiles / sizeof profiles[0],
    .gains = gains, .n_gains = 2,
    .live_keys = live, .n_live_keys = 2,
    .agc_flags = 1, .tune_us = 1300, .band_change_us = 1300,
    .levels = levels, .n_levels = 2,
    .dc_modes = 0x3, .iq_modes = 0x3,
}};
static const uint16_t sensors[] = {ESPIQ_KEY_TEMP};
static const espiq_caps_t caps = {
    .streams = streams, .n_streams = 1, .sensors = sensors, .n_sensors = 1,
    .throughput_up = 800000, .throughput_down = 500000,
};

static const espiq_caps_t *f_caps(uint8_t t, uint32_t baud) { (void)t; (void)baud; return &caps; }

static espiq_err_t f_tune(uint8_t sid, uint64_t hz, int32_t corr, uint64_t *actual)
{
    (void)sid;
    fake_calls.last_corr = corr;
    fake_calls.tune++;
    fake_calls.last_tune_hz = hz;
    if (fake_calls.fail_tune) return ESPIQ_ERR_HW;
    *actual = hz;
    return ESPIQ_OK;
}

static espiq_err_t f_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual)
{
    (void)sid; (void)automatic;
    fake_calls.gain++;
    fake_calls.last_gain = cdb;
    *actual = cdb;
    return ESPIQ_OK;
}

/* Word k: I = k mod 1024 - 512, Q = 3, junk in the ignored bits. */
static espiq_err_t f_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    static uint32_t w[16380];
    (void)p;
    fake_calls.snapshots++;
    fake_calls.last_count = n;
    if (fake_calls.fail_snapshot) return ESPIQ_ERR_HW;
    for (uint32_t k = 0; k < n; k++) w[k] = ((k + 512u) & 0x3ffu) | 3u << 10 | 0xabc00000u;
    *words = w;
    return ESPIQ_OK;
}

/* Four blocks per harvest, constant I = 100, Q = -7; a retune costs 26000 words. */
static espiq_err_t f_stream(const espiq_profile_t *p, const espiq_rx_sink_t *sink)
{
    static uint32_t w[2048];
    (void)p;
    fake_calls.streams++;
    if (fake_calls.fail_stream) return ESPIQ_ERR_HW;
    for (int k = 0; k < 2048; k++) w[k] = 100u | (0x3ffu & (uint32_t)-7) << 10;
    for (int h = 1; h < 10000; h++) {
        if (h == fake_calls.gap_at) sink->gap(sink->ctx, fake_calls.gap_words, true);
        for (int k = 0; k < 4; k++) {
            fake_calls.stream_blocks++;
            if (!sink->block(sink->ctx, w, 2048, false)) return ESPIQ_OK;
        }
        sink->service(sink->ctx);
        espiq_ctl_t ctl = sink->control(sink->ctx);
        if (ctl == ESPIQ_CTL_STOP) return ESPIQ_OK;
        if (ctl == ESPIQ_CTL_DISCARD) sink->gap(sink->ctx, 26000, false);
    }
    return ESPIQ_ERR_HW;       /* nobody stopped it: the test is wrong */
}
static const espiq_rx_engine_t rx_engine = {.mirrored = true, .snapshot = f_snapshot, .stream_run = f_stream};

static espiq_err_t f_temp(int16_t *t) { *t = 3150; return ESPIQ_OK; }

const espiq_chip_t fake_chip = {
    .name = "fake",
    .caps = f_caps,
    .tune = f_tune,
    .set_gain = f_gain,
    .rx = &rx_engine,
    .temperature = f_temp,
};
