/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * A fake receiver for espiq_core tests: two bands, two continuous profiles and a snapshot. Records every hardware
 * call. */
#include "fake_chip.h"

#include <string.h>

fake_calls_t fake_calls;

static const espiq_band_t bands[] = {
    {.min_hz = 2400000000ull, .max_hz = 2500000000ull, .default_hz = 2440000000ull, .step_hz = 1000},
    {.min_hz = 5150000000ull, .max_hz = 5900000000ull, .default_hz = 5500000000ull, .step_hz = 1000},
};
static const espiq_profile_t profiles[] = {
    {.id = 0, .rate_num = 78125, .rate_den = 1, .usable_bw_hz = 62500, .formats = 3, .native_hz = 20000000,
     .r1 = 16, .r2_log2 = 1, .halfbands = 2},
    {.id = 1, .rate_num = 156250, .rate_den = 1, .usable_bw_hz = 96000, .formats = 2, .native_hz = 20000000,
     .r1 = 16, .r2_log2 = 1, .halfbands = 1},
    {.id = 7, .rate_num = 20000000, .rate_den = 1, .usable_bw_hz = 16000000, .formats = 1, .max_samples = 16380,
     .native_hz = 20000000},
};
static const espiq_level_cap_t levels[] = {{ESPIQ_FMT_CI16, 16384}, {ESPIQ_FMT_CI8, 128}};
static const espiq_stream_caps_t streams[] = {{
    .bands = bands, .n_bands = 2,
    .profiles = profiles, .n_profiles = 3,
    .gain = {.min_cdb = 0, .max_cdb = 8100, .step_cdb = 100, .default_cdb = 7600, .agc = true},
    .levels = levels, .n_levels = 2,
}};
static const espiq_caps_t caps = {.streams = streams, .n_streams = 1};

static const espiq_caps_t *f_caps(uint32_t baud) { (void)baud; return &caps; }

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
    (void)sid;
    fake_calls.gain++;
    fake_calls.last_gain = cdb;
    fake_calls.automatic = automatic;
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


const espiq_chip_t fake_chip = {
    .name = "fake",
    .caps = f_caps,
    .tune = f_tune,
    .set_gain = f_gain,
    .rx = &rx_engine,
};
