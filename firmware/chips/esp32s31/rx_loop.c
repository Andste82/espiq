/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The receiver's loop on core 0: gap-free capture by exchanging the two groups of the RF-SRAM
 * (docs/HARDWARE-ACCESS-ESP32S31.md §3.7). It packs or filters every half of the ring straight into a block of the
 * transport.
 *
 * A half lasts 131 072 cycles at 20 MSa/s, packing it 95 000 to 108 000. Interrupts are masked, apart from a moment
 * behind each half: FreeRTOS counts its time on this core.
 */
#include "chip_regs.h"
#include "espiq/platform.h"
#include "preload.h"
#include "rx.h"

#define OVERLAP       128u     /* words before the end of a half from which on the engine writes both groups */
#define SAFETY        32u      /* words: a half has to be packed so long before the overlap */
#define WINDOW_CYCLES 8000u    /* interrupts only if so much time is left: they take up to 2000 */
#define GATE_CYCLES   64u      /* until the CPU can read a group it got back */

static inline __attribute__((always_inline)) void set_gate(uint32_t owner)
{
    __asm__ volatile("fence rw,rw" ::: "memory");
    reg_write(S31_GATE_REG, owner);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

static inline __attribute__((always_inline)) uint32_t position(void)
{
    return reg_read(S31_DUMP_MODE_REG) & (2u * S31_HALF - 1u);
}

/* Raw words, I in bits 19:10 and Q in 9:0, to ci8: the upper eight bits of each. Rounding would need a saturation, and
 * there is no time for it; the difference is a DC offset of 0.4 steps. */
static void ESPIQ_HOT __attribute__((optimize("O3"))) pack_ci8(uint32_t *restrict to, const uint32_t *restrict from)
{
    for (uint32_t k = 0; k < S31_HALF; k += 4, from += 4, to += 2) {
        const uint32_t a = from[0], b = from[1], c = from[2], d = from[3];
        to[0] = (a >> 12 & 0xffu) | (a << 6 & 0xff00u) | (b << 4 & 0xff0000u) | b << 22 >> 24 << 24;
        to[1] = (c >> 12 & 0xffu) | (c << 6 & 0xff00u) | (d << 4 & 0xff0000u) | d << 22 >> 24 << 24;
    }
}

/* The same to ci10: all bits of 8 samples in 5 words, I first. */
static void ESPIQ_HOT __attribute__((optimize("O3"))) pack_ci10(uint32_t *restrict to, const uint32_t *restrict from,
                                                                uint32_t n)
{
#define SWAP(w) ((w) >> 10 & 0x3ffu) | ((w) & 0x3ffu) << 10
    for (; n; n -= 8, from += 8, to += 5) {
        const uint32_t a = SWAP(from[0]), b = SWAP(from[1]), c = SWAP(from[2]), d = SWAP(from[3]);
        const uint32_t e = SWAP(from[4]), f = SWAP(from[5]), g = SWAP(from[6]), h = SWAP(from[7]);
        to[0] = a | b << 20;
        to[1] = b >> 12 | c << 8 | d << 28;
        to[2] = d >> 4 | e << 16;
        to[3] = e >> 16 | f << 4 | g << 24;
        to[4] = g >> 8 | h << 12;
    }
#undef SWAP
}

/* Raw samples to I and Q with 16 bits, times 64; the samples 0, 2, ... to even and the others to odd. */
static void ESPIQ_HOT __attribute__((optimize("O3"))) pack_ci16(uint32_t *restrict odd, uint32_t *restrict even,
                                                                const uint32_t *restrict from)
{
    for (uint32_t k = 0; k < S31_HALF; k += 4, from += 4, odd += 2, even += 2) {
        const uint32_t a = from[0], b = from[1], c = from[2], d = from[3];
        even[0] = (a >> 4 & 0xffc0u) | a << 22;
        odd[0] = (b >> 4 & 0xffc0u) | b << 22;
        even[1] = (c >> 4 & 0xffc0u) | c << 22;
        odd[1] = (d >> 4 & 0xffc0u) | d << 22;
    }
}

/* ---------- with a filter: samples gather in one block over several halves ---------- */

static struct {
    espiq_block_t *block;              /* the open one */
    uint32_t index;                    /* of the next sample */
} out;

static void ESPIQ_HOT close_block(void)
{
    if (out.block) espiq_spsc_put(&s31_rx_full, out.block);
    out.block = NULL;
}

static void ESPIQ_HOT store(uint32_t n, uint32_t number)
{
    for (uint32_t k = 0; k < n;) {
        if (!out.block && (out.block = espiq_spsc_take(&s31_rx_empty))) {
            out.block->index = out.index;
            out.block->first = (uint16_t)number;
            out.block->n = 0;
        }
        espiq_block_t *const b = out.block;
        uint32_t part = n - k;
        if (b) {
            if (part > s31_rx_cfg.frame - b->n) part = s31_rx_cfg.frame - b->n;
            espiq_rx_convert(&s31_rx_chain, k, part, (uint8_t *)(b + 1) + b->n * s31_rx_cfg.bytes);
            b->n = (uint16_t)(b->n + part);
            if (b->n == s31_rx_cfg.frame) close_block();
        }                              /* without a block they are lost, the index runs on */
        k += part;
        out.index += part;
    }
}

static void ESPIQ_HOT filter(const uint32_t *from, uint32_t n, uint32_t number)
{
    for (uint32_t k; n; n -= k, from += k) {
        k = n < ESPIQ_RX_BLOCK ? n : ESPIQ_RX_BLOCK;
        store(espiq_rx_push(&s31_rx_chain, from, k, false), number);
    }
}

/* Raw samples are missing. Zeros keep the phase of the decimation, so a later sample lies where it would without the
 * gap. */
static void skip(uint32_t missing, uint32_t number)
{
    static const uint32_t zeros[256];
    close_block();
    for (uint32_t rest = missing % s31_rx_cfg.decimation, k; rest; rest -= k) {
        k = rest < 256u ? rest : 256u;
        filter(zeros, k, number);
    }
    close_block();
    out.index += missing / s31_rx_cfg.decimation;
}

/* ---------- the loop ---------- */

/* One capture: *index is that of its first sample, *at the time of it; both move on with every half. Ends when the
 * control task wants something, or if a half was not packed in time. Interrupts masked, the gate closed at the end. */
static void ESPIQ_HOT rotate(uint32_t number, uint32_t *index, uint32_t *at, bool first)
{
    const s31_rx_cfg_t cfg = s31_rx_cfg;
    const uint32_t half_cycles = S31_HALF * cfg.cycles;
    const uint32_t in_time = half_cycles - (OVERLAP + SAFETY) * cfg.cycles;
    uint32_t state = espiq_irq_mask();
    reg_write(S31_DUMP_MODE_REG, cfg.mode);
    reg_write(S31_DUMP_CTRL_REG, cfg.ctrl | S31_DUMP_RESET);
    reg_write(S31_DUMP_CTRL_REG, cfg.ctrl);
    set_gate(S31_GATE_A);
    reg_write(S31_DUMP_CTRL_REG, cfg.ctrl | S31_DUMP_RUN);
    const uint32_t begin = espiq_cycles();
    if (!first) {                                          /* the index is time */
        uint32_t missing = (begin - *at) / cfg.cycles;
        if (cfg.ten) missing = (missing + 1u) & ~1u;       /* ci10 only has pairs */
        *index += missing;
        if (cfg.decimation > 1u) skip(missing, number);
    }
    *at = begin;
    for (bool second = false;; second = !second) {
        const uint32_t near = (second ? 2u : 1u) * S31_HALF - OVERLAP;
        uint32_t p;
        while (p = position(), p < near && (p >= S31_HALF) == second) {
            if (s31_rx_end || s31_rx_holds != number) goto out;
            if (espiq_cycles() - *at > 2u * half_cycles) { s31_rx_failed = true; goto out; }
        }
        set_gate(S31_GATE_BOTH);
        while ((position() >= S31_HALF) == second)
            if (espiq_cycles() - *at > 2u * half_cycles) { s31_rx_failed = true; goto out; }
        set_gate(second ? S31_GATE_A : S31_GATE_B);
        *at += half_cycles;
        for (const uint32_t t = espiq_cycles(); espiq_cycles() - t < GATE_CYCLES;) { }

        const uint32_t *const from = (const uint32_t *)(second ? S31_HALF_B : S31_HALF_A);
        espiq_block_t *b = NULL, *b2 = NULL;
        const uint32_t head = atomic_load_explicit(&s31_rx_ring.head, memory_order_relaxed);
        const bool room = cfg.ring &&
                          head - atomic_load_explicit(&s31_rx_ring.tail, memory_order_acquire) < S31_RX_HALVES;
        if (room) pack_ci16(s31_rx_part(head % S31_RX_HALVES, 0), s31_rx_part(head % S31_RX_HALVES, 1), from);
        else if (cfg.ring) s31_rx_stats.overruns = ++s31_rx_overruns;     /* core 1 is late, the index runs on */
        else if (cfg.decimation > 1u) filter(from, S31_HALF, number);
        else if (cfg.ten) {
            for (uint32_t k = 0; k < S31_HALF; k += S31_HALF / 2u) {
                espiq_block_t *const e = espiq_spsc_take(&s31_rx_empty);
                if (!e) continue;
                s31_claim(e + 1, S31_HALF / 4u * 5u);
                pack_ci10((uint32_t *)(void *)(e + 1), from + k, S31_HALF / 2u);
                if (k) b2 = e;
                else b = e;
            }
        } else if ((b = espiq_spsc_take(&s31_rx_empty))) {
            s31_claim(b + 1, 2u * S31_HALF);
            pack_ci8((uint32_t *)(void *)(b + 1), from);
        }
        const uint32_t busy = espiq_cycles() - *at;
        const bool late = busy > in_time;
        if (late && out.block) out.block->n = 0;
        if (b) {
            b->index = *index;
            b->first = (uint16_t)number;
            b->n = late ? 0 : cfg.ten ? S31_HALF / 2u : S31_HALF;
            espiq_spsc_put(&s31_rx_full, b);
        }
        if (b2) {
            b2->index = *index + S31_HALF / 2u;
            b2->first = (uint16_t)number;
            b2->n = late ? 0 : S31_HALF / 2u;
            espiq_spsc_put(&s31_rx_full, b2);
        }
        if (room && !late) {
            s31_rx_ring.half[head % S31_RX_HALVES].index = *index;
            s31_rx_ring.half[head % S31_RX_HALVES].number = (uint16_t)number;
            atomic_store_explicit(&s31_rx_ring.head, head + 1u, memory_order_release);
        }
        *index += S31_HALF;
        s31_rx_stats.harvests++;
        s31_rx_stats.cycles_busy += busy;
        s31_rx_stats.cycles_total += half_cycles;
        if (busy > s31_rx_stats.cycles_max) s31_rx_stats.cycles_max = busy;
        if (late) {
            s31_rx_stats.overruns = ++s31_rx_overruns;
            break;
        }
        if (busy + WINDOW_CYCLES < in_time) {
            espiq_irq_restore(state);
            __asm__ volatile("nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop");
            state = espiq_irq_mask();
        }
    }
out:
    reg_write(S31_DUMP_CTRL_REG, cfg.ctrl);
    set_gate(0);
    espiq_irq_restore(state);
}

void ESPIQ_HOT s31_rx_loop(void)
{
    uint32_t index = 0, at = 0;
    bool first = true;
    out.block = NULL;
    out.index = 0;
    while (!s31_rx_end && !s31_rx_failed) {
        const uint32_t number = s31_rx_holds;
        if (number & 1u) {
            s31_rx_paused = number;
            continue;
        }
        if (number != 0 && number == s31_rx_paused + 1u) {             /* just tuned */
            const uint32_t t = espiq_cycles();
            while (espiq_cycles() - t < S31_SETTLE_US * (ESPIQ_CYCLES_PER_MS / 1000u) && !s31_rx_end) { }
            s31_rx_paused = number;
        }
        rotate(number, &index, &at, first);
        close_block();
        first = false;
    }
}
