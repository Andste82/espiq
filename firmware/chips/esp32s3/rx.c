/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The receiver's side of the control task on core 0: snapshots (§3.2), and streams, which the loop in rx_loop.c makes
 * on core 1; here it is started, stopped and supplied with blocks. */
#include "rx.h"

#include "chip_regs.h"
#include "engine_hw.h"
#include "filters_rx.h"
#include "s3.h"
#ifdef ESP_PLATFORM
#include "esp_rom_sys.h"
#else
void esp_rom_delay_us(uint32_t us);
#endif

#define STOP_LIMIT_US  3000u           /* the loop ends within the turn it works on, 0.5 ms */
#define BURST_LIMIT_US 3000u           /* the longest burst takes 1024 us */
#define SNAPSHOT_MAX   16380u

_Alignas(16) uint8_t s3_work[S3_WORK_BYTES];
_Static_assert(sizeof(s3_rx_work_t) <= S3_WORK_BYTES, "S3_WORK_BYTES");
s3_rx_cfg_t s3_rx_cfg;
espiq_spsc_t s3_rx_empty, s3_rx_full;
espiq_block_t *s3_rx_open;
volatile uint32_t s3_rx_holds, s3_rx_overruns;
volatile bool s3_rx_failed;
espiq_rx_stats_t s3_rx_stats;
static void *empty_slots[S3_RX_EMPTY], *full_slots[S3_RX_FULL];

/* ---------- snapshots ---------- */

/* Rate bits and the filter that fits the rate: §7.2. */
static uint32_t select_rate(uint32_t rate)
{
    s3_set_filter(rate >= 80000000u ? 0u : rate >= 40000000u ? 16u : S3_FILTER_STREAM);
    return rate >= 80000000u ? 0u : rate >= 40000000u ? S3_DUMP_40M : S3_DUMP_16M;
}

static espiq_err_t snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    if (n < 1 || n > SNAPSHOT_MAX) return ESPIQ_ERR_RANGE;
    if (s3_core1_busy()) return ESPIQ_ERR_STATE;
    const uint32_t ctrl = select_rate(p->native_hz) | n | S3_DUMP_RUN;
    s3_hw_stop();
    s3_hw_owner(S3_OWNER_0);
    reg_write(S3_DUMP_CTRL_REG, ctrl);
    reg_write(S3_DUMP_CTRL_REG, ctrl | S3_DUMP_TRIGGER);
    reg_write(S3_DUMP_CTRL_REG, ctrl);
    uint32_t left = BURST_LIMIT_US / 10u;
    while (!(reg_read(S3_DUMP_CTRL_REG) & S3_DUMP_DONE) && --left) esp_rom_delay_us(10);
    s3_hw_stop();
    *words = s3_hw_bank(0);
    return left ? ESPIQ_OK : ESPIQ_ERR_HW;
}

/* ---------- streams ---------- */

static espiq_err_t rx_start(const espiq_profile_t *p, const espiq_rx_frames_cfg_t *cfg)
{
    const s3_rx_fir_t *f = rx_filters, *const end = rx_filters + sizeof rx_filters / sizeof rx_filters[0];
    const uint32_t rate = 16000000u / S3_RX_FIRST_D;
    while (f < end && (uint64_t)p->rate_num * f->d != (uint64_t)rate * p->rate_den) f++;
    if (f == end || !cfg->frame_samples) return ESPIQ_ERR_NOT_SUPPORTED;
    if (s3_core1_busy()) return ESPIQ_ERR_STATE;
    s3_set_filter(S3_FILTER_STREAM);
    s3_rx_work_t *const w = (s3_rx_work_t *)(void *)s3_work;
    for (uint32_t k = 0; k < S3_RX_FIRST_TAPS; k++) w->first[k] = rx_first[k];
    for (uint32_t k = 0; k < f->taps; k++) w->last[k] = f->half[k < f->taps / 2u ? k : f->taps - 1u - k];
    for (uint32_t k = 0; k < 8u; k++) w->unity[k] = 4096;
    s3_rx_cfg = (s3_rx_cfg_t){.taps = f->taps, .d = f->d, .shift = f->log2, .frame_samples = cfg->frame_samples,
                              .ci8 = cfg->format == ESPIQ_FMT_CI8};
    espiq_spsc_init(&s3_rx_empty, empty_slots, S3_RX_EMPTY);
    espiq_spsc_init(&s3_rx_full, full_slots, S3_RX_FULL);
    s3_rx_holds = s3_rx_overruns = 0;
    s3_rx_failed = false;
    s3_rx_stats = (espiq_rx_stats_t){0};
    s3_core1_run(s3_rx_loop);
    return ESPIQ_OK;
}

static bool rx_give(espiq_block_t *b) { return espiq_spsc_put(&s3_rx_empty, b); }

static espiq_block_t *rx_take(void) { return espiq_spsc_take(&s3_rx_full); }

static uint16_t rx_hold(bool on)
{
    (void)on;                                  /* the parity says it */
    const uint32_t number = s3_rx_holds + 1u;
    atomic_thread_fence(memory_order_seq_cst);     /* off: after the last access to the radio */
    s3_rx_holds = number;
    atomic_thread_fence(memory_order_seq_cst);     /* on: before the first one */
    return (uint16_t)number;
}

static espiq_err_t rx_status(uint32_t *overruns)
{
    *overruns = s3_rx_overruns;
    return s3_rx_failed ? ESPIQ_ERR_HW : ESPIQ_OK;
}

static void rx_stop(void) { s3_core1_join(STOP_LIMIT_US); }

static espiq_block_t *rx_reclaim(void)
{
    espiq_block_t *b = s3_rx_open;
    s3_rx_open = NULL;
    if (!b) b = espiq_spsc_take(&s3_rx_full);
    return b ? b : espiq_spsc_take(&s3_rx_empty);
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

const espiq_rx_engine_t s3_rx_engine = {
    .mirrored = true,          /* Q lies in bits 9:0 of the dump word (§4); for snapshots */
    .snapshot = snapshot,
    .stats = &s3_rx_stats,
    .frames = &frames,
};
