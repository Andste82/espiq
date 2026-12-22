/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 RX engine (docs/HARDWARE-ACCESS-C5.md): snapshot through the vendor's dump function (§3.3) and gap-free
 * capture with bank rotation (§3.6).
 */
#include "c5.h"
#include "chip_regs.h"
#include "espiq/platform.h"
#include "esp_rom_sys.h"
#include "phy_private.h"

#define SENTINEL 0xa5a0055au   /* bits [31:28] = 10 with this exact I/Q: not a plausible sample */

static inline uint32_t reg_read(uint32_t addr) { return *(volatile uint32_t *)addr; }
static inline void reg_write(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

/* §5.1: the rate code of a native rate, or -1. */
static int rate_code(uint32_t hz)
{
    static const uint8_t msps[] = {80, 40, 20, 10, 8, 4};
    for (int k = 0; k < (int)sizeof msps; k++)
        if (hz == msps[k] * 1000000u) return k;
    return -1;
}

static espiq_err_t c5_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    const int code = rate_code(p->native_num / p->native_den);
    if (code < 0 || n < 1 || n > C5_SNAPSHOT_MAX) return ESPIQ_ERR_ARG;
    volatile uint32_t *buf = (volatile uint32_t *)C5_BANK1_UPPER;

    /* The CPU owns the bank here; the engine takes it inside adctrig. The last word shows whether the capture ran to
     * its end: adctrig itself gives up silently after a timeout. The engine needs a count of at least 2. */
    reg_write(C5_SRAM_OWNER_REG, 0);
    const uint32_t count = n < 2 ? 2 : n;
    buf[count - 1] = SENTINEL;
    adctrig(count - 1, 0, 0, (uint32_t)code * 2, 0, 0, 0, 0, 0);
    reg_write(C5_SRAM_OWNER_REG, 0);
    __asm__ volatile("fence rw,rw" ::: "memory");
    if (buf[count - 1] == SENTINEL) return ESPIQ_ERR_HW;
    *words = (const uint32_t *)C5_BANK1_UPPER;
    return ESPIQ_OK;
}

/* ---------- continuous capture (§3.6) ----------
 *
 * The engine writes a ring of C5_RING_WORDS words into both banks at once. To read, one bank is taken from it; the
 * other goes on recording. After the read both record again, and the next harvest takes the other bank, because only
 * that one recorded without a break. The CPU must return before the ring is full: 750 µs at 20 MSa/s.
 */
#define HARVEST_WORDS 8192u    /* read as soon as this many are there; leaves 45 % of the ring for delays */
#define BLOCK_WORDS   2048u    /* 102 µs at 20 MSa/s between two calls of the transport */

static espiq_rx_stats_t rx_stats;

static inline void set_owner(uint32_t owner)
{
    reg_write(C5_SRAM_OWNER_REG, owner);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

static inline uint32_t write_index(void) { return reg_read(C5_DUMP_MODE_REG) & C5_DUMP_INDEX_MASK; }

static bool ring_running;

static void ring_start(void)
{
    const uint32_t ctrl = C5_DUMP_CTRL_RING | C5_RING_WORDS;
    set_owner(C5_OWNER_BOTH);
    reg_write(C5_DUMP_CTRL_REG, ctrl);
    reg_write(C5_DUMP_CTRL_REG, ctrl | C5_DUMP_CTRL_RUN);
    ring_running = true;
    esp_rom_delay_us(2);       /* the index shows the last capture until the first bursts are written */
}

static void ring_stop(void)
{
    ring_running = false;
    reg_write(C5_DUMP_CTRL_REG, 0);
    set_owner(0);
}

bool c5_ring_pause(void)
{
    const bool was = ring_running;
    if (was) ring_stop();
    return was;
}

void c5_ring_resume(void) { ring_start(); }

/* Words from ring position a to b. */
static inline uint32_t ring_distance(uint32_t a, uint32_t b) { return b >= a ? b - a : b + C5_RING_WORDS - a; }

static espiq_err_t ESPIQ_HOT ring_loop(const espiq_rx_sink_t *sink, uint32_t cycles_per_word)
{
    const uint32_t first = write_index();
    if (first < C5_DUMP_BURST || first >= C5_RING_WORDS) return ESPIQ_ERR_HW;   /* the engine does not run */
    /* ring position consumed so far, and when it was the newest complete one */
    uint32_t read = 0, bank = 0, t_read = espiq_cycles() - (first - C5_DUMP_BURST) * cycles_per_word;

    for (;;) {
        uint32_t end, n, now;
        for (;;) {
            const uint32_t index = write_index();
            now = espiq_cycles();
            end = ring_distance(C5_DUMP_BURST, index);      /* the newest burst may be incomplete */
            n = ring_distance(read, end);
            if (n >= HARVEST_WORDS || now - t_read >= C5_RING_WORDS * cycles_per_word) break;
            sink->service(sink->ctx);
        }
        /* The index alone cannot show whole passes of the ring; the clock can. */
        const uint32_t expected = (now - t_read) / cycles_per_word;
        const uint32_t passes = expected > n ? (expected - n + C5_RING_WORDS / 2) / C5_RING_WORDS : 0;
        set_owner(bank ? C5_OWNER_BANK1 : C5_OWNER_BANK2);
        if (passes) {
            rx_stats.overruns++;
            sink->gap(sink->ctx, passes * C5_RING_WORDS, true);
        }

        const uint32_t *ring = (const uint32_t *)(bank ? C5_BANK2_UPPER : C5_BANK1_UPPER);
        bool more = true;
        for (uint32_t left = n; left && more;) {
            uint32_t k = left < BLOCK_WORDS ? left : BLOCK_WORDS;
            if (k > C5_RING_WORDS - read) k = C5_RING_WORDS - read;
            more = sink->block(sink->ctx, ring + read, k);
            read += k;
            if (read == C5_RING_WORDS) read = 0;
            left -= k;
        }
        set_owner(C5_OWNER_BOTH);
        if (!more) return ESPIQ_OK;
        bank ^= 1;
        rx_stats.cycles_total += now - t_read;
        t_read = now;

        const espiq_ctl_t ctl = sink->control(sink->ctx);
        if (ctl == ESPIQ_CTL_STOP) return ESPIQ_OK;
        if (ctl == ESPIQ_CTL_DISCARD) {
            /* tune() stopped and restarted the ring, so only the clock knows how much is missing. */
            read = ring_distance(C5_DUMP_BURST, write_index());
            now = espiq_cycles();
            sink->gap(sink->ctx, (now - t_read) / cycles_per_word, false);
            t_read = now;
        } else {
            const uint32_t busy = espiq_cycles() - now;
            rx_stats.cycles_busy += busy;
            if (busy > rx_stats.cycles_max) rx_stats.cycles_max = busy;
            if (n > rx_stats.words_max) rx_stats.words_max = n;
        }
        rx_stats.harvests++;
    }
}

/* Clocks, lanes and rate (§3.4). adctrig prints through stdio, which aborts while interrupts are masked. */
static espiq_err_t c5_stream_prepare(const espiq_profile_t *p)
{
    const int code = rate_code(p->native_num / p->native_den);
    if (code < 0) return ESPIQ_ERR_ARG;
    adctrig(255, 0, 0, (uint32_t)code * 2, 0, 0, 0, 0, 0);
    return ESPIQ_OK;
}

static espiq_err_t c5_stream_run(const espiq_profile_t *p, const espiq_rx_sink_t *sink)
{
    const uint32_t rate = p->native_num / p->native_den, cpu_hz = esp_rom_get_cpu_ticks_per_us() * 1000000u;
    if (cpu_hz % rate) return ESPIQ_ERR_ARG;
    rx_stats = (espiq_rx_stats_t){0};
    ring_start();
    const espiq_err_t e = ring_loop(sink, cpu_hz / rate);
    ring_stop();
    return e;
}

const espiq_rx_engine_t c5_rx_engine = {
    .mirrored = true,          /* §4.2 */
    .snapshot = c5_snapshot,
    .stream_prepare = c5_stream_prepare,
    .stream_run = c5_stream_run,
    .stats = &rx_stats,
};
