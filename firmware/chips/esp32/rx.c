/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 receive engine, the side of the control task on core 0. Snapshots: capture.c. Continuous streams: the loop in
 * rx_loop.c owns core 1; here it is started, stopped and supplied with blocks.
 */
#include "rx.h"

#include "e32.h"
#include "filters.h"

/* The loop ends within the turn it works on, 0.5 ms. */
#define STOP_LIMIT_US 2000u

e32_rx_cfg_t e32_rx_cfg;
int16_t e32_rx_first[2][E32_COEF_LEN] __attribute__((aligned(4)));
int16_t e32_rx_last[2][E32_COEF_LEN] __attribute__((aligned(4)));
espiq_spsc_t e32_rx_empty, e32_rx_full;
espiq_block_t *e32_rx_open;
volatile uint32_t e32_rx_holds, e32_rx_overruns;
volatile bool e32_rx_failed;
espiq_rx_stats_t e32_rx_stats;
static void *empty_slots[E32_RX_EMPTY], *full_slots[E32_RX_FULL];

void e32_rx_coefs(int16_t set[2][E32_COEF_LEN], const int16_t *half, uint32_t taps)
{
    for (uint32_t odd = 0; odd < 2; odd++) {
        int16_t *h = set[odd];
        for (uint32_t k = 0; k < E32_COEF_LEN; k++) h[k] = 0;
        for (uint32_t k = 0; k < taps; k++) h[1u + odd + k] = half[k < taps / 2u ? k : taps - 1u - k];
    }
}

static espiq_err_t rx_start(const espiq_profile_t *p, const espiq_rx_frames_cfg_t *cfg)
{
    const e32_rx_filter_t *f = filters, *const end = filters + sizeof filters / sizeof filters[0];
    while (f < end && (uint64_t)f->rate_num * p->rate_den != (uint64_t)p->rate_num * f->rate_den) f++;
    if (f == end || !cfg->frame_samples) return ESPIQ_ERR_NOT_SUPPORTED;
    if (e32_core1_busy()) return ESPIQ_ERR_STATE;
    e32_set_filter(E32_FILTER_STREAM);
    const uint32_t first_d = f->first.taps ? f->first.d : 1u;
    if (f->first.taps) e32_rx_coefs(e32_rx_first, f->first.half, f->first.taps);
    e32_rx_coefs(e32_rx_last, f->last.half, f->last.taps);
    e32_rx_cfg = (e32_rx_cfg_t){.first_taps = f->first.taps, .first_d = first_d, .taps = f->last.taps, .d = f->last.d,
                                .turn = E32_TURN_CIC / first_d, .dc_log2 = f->dc_log2,
                                .frame_samples = cfg->frame_samples, .ci8 = cfg->format == ESPIQ_FMT_CI8};
    espiq_spsc_init(&e32_rx_empty, empty_slots, E32_RX_EMPTY);
    espiq_spsc_init(&e32_rx_full, full_slots, E32_RX_FULL);
    e32_rx_holds = e32_rx_overruns = 0;
    e32_rx_failed = false;
    e32_rx_stats = (espiq_rx_stats_t){0};
    e32_core1_run(e32_rx_loop);
    return ESPIQ_OK;
}

static bool rx_give(espiq_block_t *b) { return espiq_spsc_put(&e32_rx_empty, b); }

static espiq_block_t *rx_take(void) { return espiq_spsc_take(&e32_rx_full); }

static uint16_t rx_hold(bool on)
{
    (void)on;                                  /* the parity says it */
    const uint32_t number = e32_rx_holds + 1u;
    atomic_thread_fence(memory_order_seq_cst);     /* off: after the last access to the radio */
    e32_rx_holds = number;
    atomic_thread_fence(memory_order_seq_cst);     /* on: before the first one */
    return (uint16_t)number;
}

static espiq_err_t rx_status(uint32_t *overruns)
{
    *overruns = e32_rx_overruns;
    return e32_rx_failed ? ESPIQ_ERR_HW : ESPIQ_OK;
}

static void rx_stop(void) { e32_core1_join(STOP_LIMIT_US); }

static espiq_block_t *rx_reclaim(void)
{
    espiq_block_t *b = e32_rx_open;
    e32_rx_open = NULL;
    if (!b) b = espiq_spsc_take(&e32_rx_full);
    return b ? b : espiq_spsc_take(&e32_rx_empty);
}

static const espiq_rx_frames_t frames = {
    .start = rx_start,
    .give = rx_give,
    .take = rx_take,
    .hold = rx_hold,
    .status = rx_status,
    .stop = rx_stop,
    .reclaim = rx_reclaim,
};

const espiq_rx_engine_t e32_rx_engine = {
    .mirrored = true,          /* Q lies in bits 9:0 of the dump word (§4); for snapshots */
    .snapshot = e32_snapshot,
    .stats = &e32_rx_stats,
    .frames = &frames,
};
