/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 receive engine, the side of the control task on core 1 (docs/HARDWARE-ACCESS-ESP32S31.md §3). Snapshots:
 * the dump engine writes into group B of the RF-SRAM. Continuous streams: the loop in rx_loop.c owns core 0; here it is
 * started, stopped and supplied with blocks.
 */
#include "s31.h"
#include "chip_regs.h"
#include "rx.h"
#include "esp_rom_sys.h"
#include "espiq/platform.h"

#define SKIP          256u      /* words until the engine has settled (§3.6) */
#define LIMIT_CYCLES  (10u * ESPIQ_CYCLES_PER_MS)      /* 27 300 words at 16 MSa/s take 1.7 ms */
#define WATCHDOG_MS   1000u

static uint32_t reset_ctrl;     /* bits of the control register that every write has to keep */

/* §3.8, steps 2 to 14 */
void s31_dump_init(void)
{
    reg_set(S31_FE_DUMP_MODE_REG, S31_FE_DUMP_MODE_MASK, 0);
    reg_set(S31_AGC_DUMP_REG, S31_AGC_DUMP_MASK, 1);
    reg_set(S31_FE_CTRL_REG, 0, S31_FE_CTRL_DUMP);
    reg_write(S31_CLOCK_REG, 0xffffffffu);
    reg_set(S31_PLAY_REG, S31_PLAY_RUN, 0);
    reg_set(S31_TCM_POWER_REG, 0, S31_TCM_CLOCK_ON);
    reg_set(S31_CLOCK_FORCE_REG, 0, S31_CLOCK_FORCE_DUMP);
    reg_set(S31_CLOCK1_REG, 0, S31_CLOCK1_FE);
    reg_set(S31_CLOCK_STATE_REG, S31_CLOCK_STATE_MASK, S31_CLOCK_STATE);
    reg_set(S31_MODEM_RESET_REG, 0, S31_RESET_DUMP);
    reg_set(S31_MODEM_RESET_REG, S31_RESET_DUMP, 0);
    reg_set(S31_LANES_REG, S31_LANES_MASK, S31_LANES_IQ);
    reset_ctrl = reg_read(S31_DUMP_CTRL_REG) & ~S31_DUMP_OURS;
}

/* §3.6: the dividers used here. */
bool s31_set_rate(uint32_t hz)
{
    static const struct { uint32_t hz, clock, code; } rates[] = {
        {80000000, S31_CLOCK_80M, 0}, {40000000, S31_CLOCK_80M, 1}, {20000000, S31_CLOCK_80M, 3}, {16000000, 0, 1}};
    for (unsigned k = 0; k < sizeof rates / sizeof rates[0]; k++) {
        if (rates[k].hz != hz) continue;
        reg_set(S31_CLOCK_REG, S31_CLOCK_80M, rates[k].clock | S31_CLOCK_KEEP);
        reg_set(S31_DUMP_MODE_REG, S31_DUMP_MODE_MASK, rates[k].code << S31_DUMP_DIVIDER_S | S31_DUMP_SOURCE_IQ);
        return true;
    }
    return false;
}

static void ESPIQ_HOT set_gate(uint32_t owner)
{
    __asm__ volatile("fence rw,rw" ::: "memory");
    reg_write(S31_GATE_REG, owner);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

/* While the radio has group B the ROM has no access to its data: no interrupts, no calls (§2.3). */
static bool ESPIQ_HOT capture(uint32_t words)
{
    const uint32_t ctrl = reset_ctrl | S31_DUMP_RING | S31_GROUP_B_WORDS;
    const uint32_t state = espiq_irq_mask(), t0 = espiq_cycles();
    set_gate(S31_GATE_B);
    reg_write(S31_DUMP_CTRL_REG, ctrl | S31_DUMP_RESET);
    reg_write(S31_DUMP_CTRL_REG, ctrl);
    reg_write(S31_DUMP_CTRL_REG, ctrl | S31_DUMP_RUN);
    reg_write(S31_DUMP_CTRL_REG, ctrl | S31_DUMP_RUN | S31_DUMP_TRIGGER);
    reg_write(S31_DUMP_CTRL_REG, ctrl | S31_DUMP_RUN);
    bool done;
    do done = (reg_read(S31_DUMP_MODE_REG) & S31_DUMP_POINTER) >= words;
    while (!done && espiq_cycles() - t0 < LIMIT_CYCLES);
    reg_write(S31_DUMP_CTRL_REG, ctrl);
    set_gate(0);
    espiq_irq_restore(state);
    return done;
}

static espiq_err_t s31_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    if (n < 1 || n > p->max_samples || !s31_set_rate(p->native_hz)) return ESPIQ_ERR_ARG;
    s31_filter_for(p->native_hz);
    esp_rom_delay_us(S31_SETTLE_US);
    /* A chip that hangs with an open gate cannot even start again, except after this reset (§2.3). */
    espiq_watchdog_start(WATCHDOG_MS, ESPIQ_RESET_RTC);
    const bool done = capture(n + SKIP);
    espiq_watchdog_stop();
    *words = (const uint32_t *)S31_GROUP_B + SKIP;
    return done ? ESPIQ_OK : ESPIQ_ERR_HW;
}

/* ---------- continuous streams (§3.7) ---------- */

#define FRAMES_PER_S  100u     /* at least: a full block would take up to 0.4 s with a filter */
#define LOOP_LIMIT_CYCLES (3u * ESPIQ_CYCLES_PER_MS)       /* the loop reacts within one half, 0.5 ms, plus settling */

s31_rx_cfg_t s31_rx_cfg;
espiq_rx_chain_t s31_rx_chain;
espiq_spsc_t s31_rx_empty, s31_rx_full;
volatile bool s31_rx_end, s31_rx_failed;
volatile uint32_t s31_rx_holds, s31_rx_paused, s31_rx_overruns;
espiq_rx_stats_t s31_rx_stats;
static void *empty_slots[S31_RX_EMPTY], *full_slots[S31_RX_FULL];

static espiq_err_t rx_start(const espiq_profile_t *p, const espiq_rx_frames_cfg_t *cfg)
{
    if (s31_core0_busy()) return ESPIQ_ERR_STATE;
    const espiq_rx_chain_cfg_t chain = {.r1 = p->r1, .r2_log2 = p->r2_log2, .halfbands = p->halfbands, .mirrored = true,
                                        .format = cfg->format};
    const uint32_t soon = p->rate_num / p->rate_den / FRAMES_PER_S;
    const bool ring = !p->r1 && p->halfbands;
    if (p->r1 && !espiq_rx_chain_init(&s31_rx_chain, &chain)) return ESPIQ_ERR_NOT_SUPPORTED;
    const bool ten = cfg->format == ESPIQ_FMT_CI10;
    if (!p->r1 && !ring && (ten ? cfg->frame_samples < S31_HALF / 2u
                                : cfg->format != ESPIQ_FMT_CI8 || cfg->frame_samples != S31_HALF))
        return ESPIQ_ERR_NOT_SUPPORTED;
    if (!s31_set_rate(p->native_hz)) return ESPIQ_ERR_NOT_SUPPORTED;
    s31_filter_for(p->native_hz);
    esp_rom_delay_us(S31_SETTLE_US);
    s31_rx_cfg = (s31_rx_cfg_t){.ctrl = reset_ctrl | S31_DUMP_RING | 2u * S31_HALF, .mode = reg_read(S31_DUMP_MODE_REG),
                                .cycles = ESPIQ_CYCLES_PER_MS * 1000u / p->native_hz,
                                .ring = ring, .ten = ten,
                                .decimation = p->r1 ? espiq_rx_decimation(&chain) : 1u,
                                .frame = soon < cfg->frame_samples ? soon : cfg->frame_samples,
                                .bytes = cfg->format == ESPIQ_FMT_CI8 ? 2u : 4u};
    if (ring) s31_rx_filter_start(p->halfbands, s31_rx_cfg.frame, cfg->format);
    espiq_spsc_init(&s31_rx_empty, empty_slots, S31_RX_EMPTY);
    espiq_spsc_init(&s31_rx_full, full_slots, S31_RX_FULL);
    s31_rx_holds = s31_rx_paused = s31_rx_overruns = 0;
    s31_rx_failed = s31_rx_end = false;
    s31_rx_stats = (espiq_rx_stats_t){0};
    espiq_watchdog_start(WATCHDOG_MS, ESPIQ_RESET_RTC);
    if (s31_core0_run(s31_rx_loop)) return ESPIQ_OK;
    espiq_watchdog_stop();
    return ESPIQ_ERR_NO_RESOURCE;
}

static bool rx_give(espiq_block_t *b) { return espiq_spsc_put(&s31_rx_empty, b); }
static espiq_block_t *rx_take(void)
{
    return s31_rx_cfg.ring ? s31_rx_filter_take() : espiq_spsc_take(&s31_rx_full);
}

static bool wait_loop(uint32_t number)
{
    const uint32_t t0 = espiq_cycles();
    while (s31_core0_busy() && s31_rx_paused != number)
        if (espiq_cycles() - t0 > LOOP_LIMIT_CYCLES) return false;
    return true;
}

/* The PHY library uses data of the ROM in group B: it may only run while the loop has closed the gate. */
static uint16_t rx_hold(bool on)
{
    const uint32_t number = s31_rx_holds + 1u;
    atomic_thread_fence(memory_order_seq_cst);     /* off: after the last access to the radio */
    s31_rx_holds = number;
    if (on && !wait_loop(number)) s31_rx_failed = true;
    atomic_thread_fence(memory_order_seq_cst);
    return (uint16_t)number;
}

static espiq_err_t rx_status(uint32_t *overruns)
{
    *overruns = s31_rx_overruns;
    espiq_watchdog_feed();
    return s31_rx_failed ? ESPIQ_ERR_HW : ESPIQ_OK;
}

/* If the loop does not end, the gate may be open: then only the watchdog helps (§2.3). */
static void rx_stop(void)
{
    s31_rx_end = true;
    while (s31_core0_busy()) { }
    espiq_watchdog_stop();
}

static espiq_block_t *rx_reclaim(void)
{
    espiq_block_t *b = s31_rx_filter_reclaim();
    if (!b) b = espiq_spsc_take(&s31_rx_full);
    return b ? b : espiq_spsc_take(&s31_rx_empty);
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

const espiq_rx_engine_t s31_rx_engine = {
    .mirrored = true,          /* Q lies in bits 9:0 (§4); for snapshots */
    .snapshot = s31_snapshot,
    .stats = &s31_rx_stats,
    .frames = &frames,
};
