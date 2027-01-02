/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter's loop on core 1, interrupts masked (§10.3): while the engine plays one turn from one bank, the next
 * one is computed into the other bank. Both hold the same words around the border, so the exchange may happen anywhere
 * there. The rest of a bank is silence: a turn that comes too late leaves no old samples on the air. The file lies in
 * RAM completely (linker.lf).
 */
#include <string.h>

#include "engine_hw.h"
#include "kernels.h"
#include "s3.h"
#include "tx.h"

#define EARLY_CYCLES  48u              /* the exchange begins 8 words before the border, and takes as long */
#define LATE_CYCLES   ((S3_TX_BEHIND - 8u) * S3_TX_WORD_CYCLES)      /* still within the overlap */

/* The samples of the next turn behind the history. What the control task has not delivered is silence. */
static void S3_LOOP load(s3_tx_work_t *w)
{
    const uint32_t taken = atomic_load_explicit(&s3_tx_taken, memory_order_relaxed);
    const uint32_t there = atomic_load_explicit(&s3_tx_filled, memory_order_acquire) - taken;
    const uint32_t n = s3_tx_n, good = there < n ? there : n;
    if (good < n) s3_tx_stats.late++;
    for (uint32_t r = 0; r < 2u; r++) {
        int16_t *const to = w->in[r] + S3_TX_TAPS;
        for (uint32_t k = 0; k < good; k++) to[k] = w->ring[r][(taken + k) & (S3_TX_RING - 1u)];
        for (uint32_t k = good; k < n; k++) to[k] = 0;
    }
    atomic_store_explicit(&s3_tx_taken, taken + good, memory_order_release);
}

/* One turn into its half of the ring: first what the last turn left for both banks, then lines up to the same place
 * behind the next border. */
static void S3_LOOP make_turn(s3_tx_work_t *w, uint32_t half)
{
    const uint32_t up = s3_tx_up, line = s3_tx_line, n = s3_tx_n, turn = n * up * line, ring = 2u * turn;
    uint32_t *const bank = s3_hw_bank(half), *const begin = bank + half * turn;
    load(w);
    for (uint32_t k = 0; k < S3_TX_BEFORE; k++) bank[(half * turn + ring - S3_TX_BEFORE + k) % ring] = w->shared[k];
    for (uint32_t k = S3_TX_BEFORE; k < S3_TX_OVERLAP; k++) begin[k - S3_TX_BEFORE] = w->shared[k];
    uint32_t *words = begin + S3_TX_BEHIND;
    for (uint32_t k = 0; k < n; k++, words += up * line) {
        for (uint32_t r = 0; r < 2u; r++) s3_phases(w->in[r] + 1u + k, w->points, up, w->curve + 2u + r, 15);
        s3_ramp(words, w->curve, up, line / 4u, w->line);
        w->curve[0] = w->curve[2u * up];
        w->curve[1] = w->curve[2u * up + 1u];
    }
    for (uint32_t r = 0; r < 2u; r++) for (uint32_t k = 0; k < S3_TX_TAPS; k++) w->in[r][k] = w->in[r][n + k];
    for (uint32_t k = 0; k < S3_TX_OVERLAP; k++) w->shared[k] = begin[turn - S3_TX_BEFORE + k];
    if (half) for (uint32_t k = 0; k < S3_TX_BEHIND; k++) bank[k] = bank[ring + k];
}

void S3_LOOP s3_tx_loop(void)
{
    s3_tx_work_t *const w = (s3_tx_work_t *)(void *)s3_work;
    const uint32_t turn = s3_tx_n * s3_tx_up * s3_tx_line, turn_cycles = turn * S3_TX_WORD_CYCLES;
    s3_hw_stop();
    for (uint32_t b = 0; b < 2u; b++) memset(s3_hw_bank(b), 0, S3_BANK_WORDS * sizeof(uint32_t));
    make_turn(w, 0);                   /* not masked: a core gets its vector unit by an exception */
    make_turn(w, 1);
    uint32_t state = s3_hw_mask();
    s3_hw_owner(S3_OWNER_0);
    s3_hw_play(2u * turn, false);
    uint32_t due = s3_hw_cycles() + turn_cycles - EARLY_CYCLES, last = s3_hw_cycles();
    for (uint32_t half = 1; !s3_core1_stop; half ^= 1u) {
        int32_t left = (int32_t)(due - s3_hw_cycles());
        if (left > (int32_t)S3_BREATH_CYCLES) s3_hw_breathe(&state);
        if (left / (int32_t)S3_TX_WORD_CYCLES < s3_tx_stats.margin_min)
            s3_tx_stats.margin_min = left / (int32_t)S3_TX_WORD_CYCLES;
        if (left < -(int32_t)LATE_CYCLES) s3_tx_stats.late++;      /* the rest of the turn is played */
        while ((int32_t)(s3_hw_cycles() - due) < 0) if (s3_core1_stop) goto end;
        s3_hw_owner(S3_OWNER_BOTH);
        const uint32_t t0 = s3_hw_cycles();
        while (s3_hw_cycles() - t0 < EARLY_CYCLES) { }
        s3_hw_owner(half ? S3_OWNER_1 : S3_OWNER_0);
        due += turn_cycles;
        while ((int32_t)(t0 - due) >= 0) due += 2u * turn_cycles;  /* later than a turn: the next end of this half */
        make_turn(w, half ^ 1u);
        s3_tx_stats.segments++;
        s3_tx_stats.cycles_busy += s3_hw_cycles() - t0;
        s3_tx_stats.cycles_total += t0 - last;
        last = t0;
        atomic_fetch_add_explicit(&s3_tx_beat, 1u, memory_order_relaxed);
    }
end:
    s3_hw_stop();
    s3_hw_unmask(state);
}

#define SILENT_WORDS  16u
#define CYCLES_PER_MS 240000u

static inline __attribute__((always_inline)) void play_from(uint32_t bank)
{
    s3_hw_owner(S3_OWNER_BOTH);
    s3_hw_owner(bank ? S3_OWNER_1 : S3_OWNER_0);
}

void S3_LOOP s3_tx_silence(uint32_t bank)
{
    s3_hw_stop();
    memset(s3_hw_bank(bank), 0, SILENT_WORDS * sizeof(uint32_t));
    s3_hw_owner(bank ? S3_OWNER_1 : S3_OWNER_0);
    s3_hw_play(SILENT_WORDS, false);
}

/* The engine cannot count: the cycle counter tells when the repeats are over. Then silence goes on, in the bank that
 * core 0 does not write to. */
void S3_LOOP s3_tx_repeat(void)
{
    uint64_t left = s3_tx_length * (s3_tx_fast ? S3_TX_WORD_CYCLES / 2u : S3_TX_WORD_CYCLES);
    uint32_t state = s3_hw_mask();
    s3_hw_play(s3_tx_words, s3_tx_fast);
    uint32_t last = s3_hw_cycles();
    while (!s3_core1_stop) {
        const uint32_t now = s3_hw_cycles(), passed = now - last;
        last = now;
        if (passed >= left) break;
        left -= passed;
        if (atomic_load_explicit(&s3_tx_swap, memory_order_acquire)) {
            const uint32_t bank = atomic_load_explicit(&s3_tx_bank, memory_order_relaxed) ^ 1u;
            play_from(bank);
            atomic_store_explicit(&s3_tx_bank, bank, memory_order_relaxed);
            atomic_store_explicit(&s3_tx_swap, false, memory_order_release);
        }
        if (left < 3u * CYCLES_PER_MS) continue;
        s3_hw_rest(&state);
        atomic_fetch_add_explicit(&s3_tx_beat, 1u, memory_order_relaxed);
    }
    s3_tx_silence(atomic_load_explicit(&s3_tx_bank, memory_order_relaxed));
    s3_hw_unmask(state);
}
