/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter's loop on core 0: gap-free output by exchanging the two groups of the RF-SRAM
 * (docs/HARDWARE-ACCESS-ESP32S31.md §5.5).
 *
 * The engine goes round a ring of two halves, the first one in group A, the second one in group B. Each group also
 * holds the first samples of the other's half, so the change may happen anywhere in that overlap. The engine does not
 * tell its position; the cycle counter does, both clocks come from one crystal.
 */
#include <string.h>

#include "espiq/platform.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tx.h"

#define OVERLAP       64u      /* samples */
#define WINDOW_CYCLES 8000u    /* interrupts only if so much time is left: they take up to 2000 */

s31_tx_run_t s31_tx;
espiq_tx_stats_t s31_tx_stats;
static uint32_t at;                    /* samples of the buffer at tail that are used up */
static bool playing;
static uint32_t shared[OVERLAP];       /* the first words of the next half */

void ESPIQ_HOT s31_tx_mute(void)
{
    reg_write(S31_PLAY_REG, 0);
    s31_tx_gate(0);
    reg_set(S31_TX_STATE_REG, S31_TX_STATE_MASK, S31_TX_MUTE);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

void ESPIQ_HOT s31_tx_play(uint32_t gate, uint32_t words)
{
    s31_tx_gate(gate);
    reg_set(S31_TX_STATE_REG, S31_TX_STATE_MASK, S31_TX_PLAY);
    reg_write(S31_PLAY_REG, words | S31_PLAY_LOOP | S31_PLAY_RUN);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

static void ESPIQ_HOT __attribute__((optimize("O3"))) convert(const s31_tx_table_t *t, const uint8_t *restrict from,
                                                              uint32_t n, uint32_t *restrict to)
{
    for (; n >= 4; n -= 4, from += 8, to += 4) {
        const uint32_t a = t->i[from[0]] | t->q[from[1]], b = t->i[from[2]] | t->q[from[3]];
        const uint32_t c = t->i[from[4]] | t->q[from[5]], d = t->i[from[6]] | t->q[from[7]];
        to[0] = a; to[1] = b; to[2] = c; to[3] = d;
    }
    for (; n; n--, from += 2) *to++ = t->i[from[0]] | t->q[from[1]];
}

static void ESPIQ_HOT __attribute__((optimize("O3"))) convert_filtered(const uint32_t *restrict from, uint32_t n,
                                                                       uint32_t *restrict to)
{
    for (; n >= 4; n -= 4, from += 4, to += 4) {
        const uint32_t a = from[0], b = from[1], c = from[2], d = from[3];
        to[0] = (a >> 6 & 0x3ffu) | (a >> 12 & 0xffc00u);
        to[1] = (b >> 6 & 0x3ffu) | (b >> 12 & 0xffc00u);
        to[2] = (c >> 6 & 0x3ffu) | (c >> 12 & 0xffc00u);
        to[3] = (d >> 6 & 0x3ffu) | (d >> 12 & 0xffc00u);
    }
}

/* The next n words, a multiple of 4. What the control task has not delivered is silence. */
static void ESPIQ_HOT make(uint32_t n, uint32_t *to)
{
    const s31_tx_table_t *t = atomic_load_explicit(&s31_tx.table, memory_order_acquire);
    atomic_store_explicit(&s31_tx.table_used, t, memory_order_relaxed);
    while (n) {
        const uint32_t tail = atomic_load_explicit(&s31_tx.tail, memory_order_relaxed);
        if (tail == atomic_load_explicit(&s31_tx.head, memory_order_acquire)) {
            if (!playing && !s31_tx.end) continue;         /* the first two halves need more than the buffers hold */
            memset(to, 0, n * sizeof *to);
            s31_tx_stats.late++;
            return;
        }
        const uint32_t k = n < S31_HALF - at ? n : S31_HALF - at;
        if (s31_tx.filtered)
            convert_filtered((const uint32_t *)(const void *)s31_tx.buffer[tail % (S31_TX_BUFFERS / 2u) * 2u] + at,
                             k, to);
        else
            convert(t, s31_tx.buffer[tail % S31_TX_BUFFERS] + 2u * at, k, to);
        to += k;
        n -= k;
        at += k;
        if (at < S31_HALF) continue;
        at = 0;
        atomic_store_explicit(&s31_tx.tail, tail + 1u, memory_order_release);
    }
}

/* The next half of the ring into its group, with the overlap behind it. */
static void ESPIQ_HOT write_half(bool second)
{
    uint32_t *half = (uint32_t *)(second ? S31_HALF_B : S31_HALF_A);
    uint32_t *next = (uint32_t *)(second ? S31_GROUP_B : S31_GROUP_A + 4u * S31_HALF);
    memcpy(half, shared, sizeof shared);
    make(S31_HALF - OVERLAP, half + OVERLAP);
    make(OVERLAP, shared);
    memcpy(next, shared, sizeof shared);
}

void ESPIQ_HOT s31_tx_stream_loop(void)
{
    const uint32_t cycles = s31_tx.cycles, half_cycles = S31_HALF * cycles;
    s31_tx_stats = (espiq_tx_stats_t){.margin_min = INT32_MAX};
    at = 0;
    playing = false;
    uint32_t state = espiq_irq_mask();
    make(OVERLAP, shared);
    write_half(false);
    write_half(true);
    /* The two halves emptied the buffers; the filter needs almost a half to fill one again. */
    while (atomic_load_explicit(&s31_tx.head, memory_order_acquire) - s31_tx.tail < S31_TX_BUFFERS / 2u &&
           !s31_tx.end) { }
    playing = true;
    if (s31_tx.end) goto out;
    s31_tx_play(S31_GATE_A, 2u * S31_HALF);
    uint32_t due = espiq_cycles() + (S31_HALF + OVERLAP / 2u) * cycles;
    for (bool second = false; !s31_tx.end; second = !second, due += half_cycles) {
        while ((int32_t)(espiq_cycles() - due) < 0)
            if (s31_tx.end) goto out;
        s31_tx_gate(second ? S31_GATE_A : S31_GATE_B);
        const uint32_t begin = espiq_cycles();
        while (espiq_cycles() - begin < S31_GATE_CYCLES) { }
        write_half(second);
        const uint32_t now = espiq_cycles();
        const int32_t left = (int32_t)(due + half_cycles - now);
        s31_tx_stats.segments++;
        s31_tx_stats.cycles_busy += now - begin;
        s31_tx_stats.cycles_total += half_cycles;
        if (left < 0) s31_tx_stats.late++;
        if (left / (int32_t)cycles < s31_tx_stats.margin_min) s31_tx_stats.margin_min = left / (int32_t)cycles;
        if (left > (int32_t)WINDOW_CYCLES) {
            espiq_irq_restore(state);
            __asm__ volatile("nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop");
            state = espiq_irq_mask();
        }
    }
out:
    s31_tx_mute();
    espiq_irq_restore(state);
}

/* The engine cannot count its rounds: this waits for the end and stops it on time. */
void ESPIQ_HOT s31_tx_repeat_loop(void)
{
    uint64_t left = s31_tx.length * s31_tx.cycles;
    uint32_t state = espiq_irq_mask();
    s31_tx_play(S31_GATE_A, s31_tx.words);
    uint32_t last = espiq_cycles();
    while (!s31_tx.end) {
        const uint32_t now = espiq_cycles(), passed = now - last;
        last = now;
        if (passed >= left) break;
        left -= passed;
        if (left < 3u * ESPIQ_CYCLES_PER_MS) continue;
        espiq_irq_restore(state);
        vTaskDelay(1);
        state = espiq_irq_mask();
    }
    s31_tx_mute();
    espiq_irq_restore(state);
}
