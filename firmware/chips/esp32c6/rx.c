/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C6 receive engine (docs/HARDWARE-ACCESS-ESP32C6.md): snapshots with the dump engine (§3.2) and continuous
 * streams from the IQ estimator (§8).
 *
 * The stream: the sampler collects the estimator's running sums without the CPU, take() filters them in the control
 * task.
 */
#include "c6.h"
#include "chip_regs.h"
#include "esp_rom_sys.h"
#include "espiq/platform.h"
#include "filter.h"

#include <string.h>

#define SETTLE_US 3000u      /* §6.2: after a retune */

/* ---------- snapshots (§3.2) ---------- */

#define SNAPSHOT_LIMIT_CYCLES (3u * ESPIQ_CYCLES_PER_MS)      /* 16380 words at 16 MSa/s take 1 ms */

static void set_owner(uint32_t owner)
{
    __asm__ volatile("fence rw,rw" ::: "memory");
    reg_set(C6_SRAM_OWNER_REG, C6_OWNER_MASK, owner);
    (void)reg_read(C6_SRAM_OWNER_REG);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

/* The code of a native rate, or -1 (§5). */
static int divider_code(uint32_t hz)
{
    return hz == 80000000u ? 0 : hz == 40000000u ? 1 : hz == 16000000u ? 3 : -1;
}

static espiq_err_t c6_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    const int code = divider_code(p->native_hz);
    if (code < 0 || n < 1 || n > C6_SNAPSHOT_MAX) return ESPIQ_ERR_ARG;
    c6_filter(p->native_hz == 80000000u ? C6_FILTER_40MHZ : p->native_hz == 40000000u ? C6_FILTER_28MHZ
                                                                                       : C6_FILTER_12MHZ);
    esp_rom_delay_us(SETTLE_US);

    c6_modem_clocks();
    reg_write(C6_DUMP_CTRL_REG, 0);
    reg_set(C6_DUMP_LANES_REG, C6_DUMP_LANES_MASK, C6_DUMP_LANES_IQ);
    reg_set(C6_DUMP_MODE_REG, C6_DUMP_SOURCE_MASK, C6_DUMP_SOURCE_IQ);
    reg_set(C6_DUMP_GATE_REG, C6_DUMP_GATE, 0);
    set_owner(C6_OWNER_BLOCK2);
    const uint32_t ctrl = (n < 2u ? 2u : n) | (uint32_t)code << C6_DUMP_DIVIDER_S;
    reg_write(C6_DUMP_CTRL_REG, ctrl | C6_DUMP_CTRL_DONE);        /* clears an old "done" */
    reg_write(C6_DUMP_CTRL_REG, ctrl | C6_DUMP_CTRL_RUN);
    reg_write(C6_DUMP_CTRL_REG, ctrl | C6_DUMP_CTRL_RUN | C6_DUMP_CTRL_TRIGGER);
    reg_write(C6_DUMP_CTRL_REG, ctrl | C6_DUMP_CTRL_RUN);
    const uint32_t t0 = espiq_cycles();
    bool done;
    do done = reg_read(C6_DUMP_CTRL_REG) & C6_DUMP_CTRL_DONE;
    while (!done && espiq_cycles() - t0 < SNAPSHOT_LIMIT_CYCLES);
    reg_write(C6_DUMP_CTRL_REG, 0);
    set_owner(0);
    *words = (const uint32_t *)C6_BLOCK2_START;
    return done ? ESPIQ_OK : ESPIQ_ERR_HW;
}

/* ---------- continuous streams (§8) ---------- */

/* The index of a sample is its time since the start of the stream, so it does not depend on delays. */

#define SETTLE_CYCLES (SETTLE_US * (ESPIQ_CYCLES_PER_MS / 1000u))
#define EMPTY_BLOCKS  2u
#define WARM_SAMPLES  16u                      /* until the filters are full: not sent */
/* The CPU is this far behind the sampler: groups of the ring may be overwritten, or the sampler stands still. */
#define LATE_CYCLES   ((C6_GROUPS - 4u * C6_CHUNK_GROUPS) * C6_GROUP_CYCLES)

static espiq_rx_stats_t stats;
static struct {
    c6_filter_t filter;
    uint32_t group;                            /* the next one to filter */
    uint32_t time;                             /* its time, espiq_cycles() */
    uint32_t start;                            /* time of the sample with the index 0, moves along in steps */
    uint32_t start_index;
    uint32_t index;                            /* of the next sample */
    uint32_t warm;                             /* samples still to be left out */
    uint32_t halfbands, sample_cycles;
    espiq_block_t *empty[EMPTY_BLOCKS], *open, *ready;
    uint32_t empties, frame_samples, sample_bytes;
    uint8_t format;
    void (*idle)(void);
    uint32_t overruns, t_last;
    uint16_t holds;
} rx;

static void close_block(void)
{
    if (rx.open && rx.open->n) {
        rx.ready = rx.open;                    /* never two at a time: take() hands it out before it goes on */
        rx.open = NULL;
    }
}

/* Starts the sampler with empty filters. The first sample is the first one that is at least wait cycles away. */
static void resume(uint32_t wait)
{
    close_block();
    rx.group = 0;
    rx.time = c6_sampler_start();
    const uint32_t warm = WARM_SAMPLES * rx.sample_cycles;
    /* samples from the last known one to the first new one */
    const uint32_t n = (rx.time + warm + wait - rx.start + rx.sample_cycles - 1u) / rx.sample_cycles;
    rx.start += n * rx.sample_cycles;
    rx.index = rx.start_index += n;
    rx.warm = WARM_SAMPLES;
    c6_filter_reset(&rx.filter, rx.sample_cycles >> rx.halfbands, rx.halfbands, rx.start - warm - rx.time);
    rx.filter.idle = rx.idle;
}

static void ESPIQ_HOT store(uint32_t n)
{
    uint32_t k = rx.warm < n ? rx.warm : n;
    rx.warm -= k;
    const uint32_t first = k;
    while (k < n) {
        if (!rx.open && rx.empties) {
            rx.open = rx.empty[--rx.empties];
            rx.open->index = rx.index + k - first;
            rx.open->n = 0;
            rx.open->first = rx.holds;
        }
        espiq_block_t *b = rx.open;
        if (!b) break;                         /* no memory: these samples are lost, the index runs on */
        uint32_t part = rx.frame_samples - b->n;
        if (part > n - k) part = n - k;
        c6_filter_convert(rx.filter.out + 2 * k, part, rx.format, (uint8_t *)(b + 1) + b->n * rx.sample_bytes);
        b->n = (uint16_t)(b->n + part);
        k += part;
        if (b->n == rx.frame_samples) close_block();
    }
    const uint32_t passed = n - first;
    rx.index += passed;
    rx.start_index += passed;
    rx.start += passed * rx.sample_cycles;
}

/* The group behind the chunk has to be complete: it is when the next one has begun. */
static bool chunk_ready(void)
{
    return C6_RING[(rx.group + C6_CHUNK_GROUPS + 1u) % C6_GROUPS].time != C6_TIME_NONE;
}

static espiq_block_t *ESPIQ_HOT rx_take(void)
{
    if (!rx.ready && !(rx.holds & 1u)) {
        const uint32_t t0 = espiq_cycles(), late = t0 - rx.time;
        stats.cycles_total += t0 - rx.t_last;
        rx.t_last = t0;
        if (late > LATE_CYCLES) {
            rx.overruns++;
            stats.overruns++;
            c6_sampler_stop();
            resume(0);
        } else if (chunk_ready()) {
            uint32_t length;
            store(c6_filter_run(&rx.filter, rx.group, &length));
            if (!length) length = LATE_CYCLES + 1u;      /* starts again next time */
            for (uint32_t k = 0; k < C6_CHUNK_GROUPS; k++) C6_RING[(rx.group + k) % C6_GROUPS].time = C6_TIME_NONE;
            rx.group = (rx.group + C6_CHUNK_GROUPS) % C6_GROUPS;
            rx.time += length;
            const uint32_t busy = espiq_cycles() - t0;
            stats.harvests++;
            stats.cycles_busy += busy;
            if (busy > stats.cycles_max) stats.cycles_max = busy;
            if (late > stats.words_max) stats.words_max = late;
        }
    }
    espiq_block_t *b = rx.ready;
    rx.ready = NULL;
    return b;
}

static espiq_err_t rx_start(const espiq_profile_t *p, const espiq_rx_frames_cfg_t *cfg)
{
    memset(&rx, 0, sizeof rx);
    stats = (espiq_rx_stats_t){0};
    rx.halfbands = p->halfbands;
    rx.sample_cycles = (uint32_t)((uint64_t)ESPIQ_CYCLES_PER_MS * 1000u * p->rate_den / p->rate_num);
    rx.frame_samples = cfg->frame_samples;
    rx.format = cfg->format;
    rx.idle = cfg->idle;
    rx.sample_bytes = cfg->format == ESPIQ_FMT_CI8 ? 2u : 4u;
    c6_filter(C6_FILTER_12MHZ);
    c6_sampler_init();
    rx.start = espiq_cycles();
    resume(SETTLE_CYCLES);
    rx.index = rx.start_index = 0;
    rx.t_last = espiq_cycles();
    return ESPIQ_OK;
}

static bool rx_give(espiq_block_t *b)
{
    if (rx.empties == EMPTY_BLOCKS) return false;
    rx.empty[rx.empties++] = b;
    return true;
}

/* The PHY uses the estimator itself while it tunes. */
static uint16_t rx_hold(bool on)
{
    ++rx.holds;
    if (on) {
        close_block();
        c6_sampler_stop();
    } else {
        resume(SETTLE_CYCLES);
    }
    return rx.holds;
}

static espiq_err_t rx_status(uint32_t *overruns)
{
    *overruns = rx.overruns;
    return ESPIQ_OK;
}

static espiq_block_t *rx_reclaim(void)
{
    espiq_block_t *b = rx.ready ? rx.ready : rx.open;
    if (b == rx.ready) rx.ready = NULL;
    else rx.open = NULL;
    return b ? b : rx.empties ? rx.empty[--rx.empties] : NULL;
}

static const espiq_rx_frames_t frames = {
    .start = rx_start,
    .give = rx_give,
    .take = rx_take,
    .hold = rx_hold,
    .status = rx_status,
    .stop = c6_sampler_deinit,
    .reclaim = rx_reclaim,
};

const espiq_rx_engine_t c6_rx_engine = {
    .mirrored = true,          /* Q lies in bits 9:0 of the dump word (§4); for snapshots */
    .snapshot = c6_snapshot,
    .stats = &stats,
    .frames = &frames,
};
