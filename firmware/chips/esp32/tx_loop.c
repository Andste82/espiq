/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter's sample clock on core 1, interrupts masked: every word goes into the converter's register at its
 * cycle, and the converter holds it until the next one (docs/HARDWARE-ACCESS-ESP32.md §10.2). The time comes from the
 * cycle counter, so a late write moves none of the later ones. Everything here lies in RAM (E32_CORE1, linker.lf).
 *
 * Budget of a stream: 30 cycles per step; a write to the register alone takes 12.
 */
#include <stddef.h>

#include "e32.h"
#include "tx.h"
#include "tx_hw.h"
#include "tx_kernels.h"

#define LEAD_CYCLES 1000u              /* until the first write */
_Static_assert(E32_TX_RING == 1u << 12, "e32_tx_loop() cuts the index out with extui");

uint32_t *e32_tx_ring;
_Atomic uint32_t e32_tx_filled, e32_tx_played;
volatile uint32_t e32_tx_beat, e32_tx_dry, e32_tx_late;
uint32_t e32_tx_cycles, e32_tx_steps;
const uint32_t *volatile e32_tx_words;
uint32_t e32_tx_words_n, e32_tx_repeats;
volatile bool e32_tx_over;
#ifdef ESP_PLATFORM
volatile uint32_t *e32_tx_out = (volatile uint32_t *)E32_TX_SAMPLE_REG;
#endif

static inline __attribute__((always_inline)) void convert_at(uint32_t next, uint32_t word)
{
    while ((int32_t)(e32_hw_cycles() - next) < 0) {}
    e32_hw_convert(word);
}

/* Straight lines between the points of the ring (tx_kernels.h); an empty ring plays as silence. The bus takes 12 cycles
 * for a write, and a barrier waits for its end: the work for the next point is spread over the first steps of this one,
 * so that no write waits for it. */
#ifdef __XTENSA__
/* A step in 10 cycles and the wait: write w at its time, keep the largest delay, compute the next w. */
#define STEP                                                                                                           \
    "1: rsr.ccount %[t]\n sub %[t], %[t], %[next]\n bltz %[t], 1b\n s32i %[w], %[out], 0\n"                            \
    "max %[most], %[most], %[t]\n"                                                                                     \
    "add %[i], %[i], %[di]\n add %[q], %[q], %[dq]\n add %[next], %[next], %[cycles]\n"                                \
    "extui %[w], %[q], 22, 10\n src %[w], %[w], %[i]\n"
#define LOAD(to, field) "l32i " to ", %[c], %[" field "]\n"
#define FIELD(name) [name] "i"(offsetof(context_t, name))

typedef struct {
    const uint32_t *ring;
    int32_t part;
    uint32_t limit, rest;
    _Atomic uint32_t *in, *done;        /* e32_tx_filled, e32_tx_played */
    volatile uint32_t *dry, *late;
    volatile bool *stop;
} context_t;

void E32_CORE1 e32_tx_loop(void)
{
    const uint32_t cycles = e32_tx_cycles;
    const context_t c = {.ring = e32_tx_ring, .part = e32_tx_part(e32_tx_steps), .limit = cycles / 2u,
                         .rest = e32_tx_steps - E32_TX_STEPS_MIN, .in = &e32_tx_filled, .done = &e32_tx_played,
                         .dry = &e32_tx_dry, .late = &e32_tx_late, .stop = &e32_core1_stop};
    uint32_t next = e32_hw_cycles() + LEAD_CYCLES, w, t, point, played = 0;
    uint32_t filled = atomic_load_explicit(&e32_tx_filled, memory_order_acquire);
    int32_t i = E32_TX_HALF, q = E32_TX_HALF, di, dq, most;
    __asm__ volatile(
        "movi %[w], 0\n movi %[di], 0\n movi %[dq], 0\n movi %[most], 0\n ssai 22\n"
        "j 11f\n"
        "10:\n"                                /* the jump back stands where the most time is left */
        STEP
        LOAD("%[t]", "done")
        "s32i %[played], %[t], 0\n"
        LOAD("%[t]", "stop")
        "l8ui %[t], %[t], 0\n"
        "bnez %[t], 30f\n"
        STEP
        LOAD("%[t]", "limit")
        "blt %[t], %[most], 21f\n"
        "14:\n"
        "movi %[most], 0\n"
        LOAD("%[t]", "rest")
        "loopnez %[t], 13f\n"
        STEP
        "13:\n"
        STEP
        "slli %[di], %[point], 16\n"
        "movi %[t], %[half]\n"
        "extui %[dq], %[point], 16, 16\n"
        "slli %[dq], %[dq], 16\n"
        "add %[di], %[di], %[t]\n"
        "add %[dq], %[dq], %[t]\n"
        LOAD("%[t]", "part")
        "sub %[di], %[di], %[i]\n"
        "sub %[dq], %[dq], %[q]\n"
        "mulsh %[di], %[di], %[t]\n"
        "mulsh %[dq], %[dq], %[t]\n"
        "11:\n"
        STEP
        "movi %[point], 0\n"
        "beq %[played], %[filled], 20f\n"
        "extui %[t], %[played], 0, 12\n"
        LOAD("%[point]", "ring")
        "addx4 %[t], %[t], %[point]\n"
        "l32i %[point], %[t], 0\n"
        "addi %[played], %[played], 1\n"
        "12:\n"
        STEP
        /* The point was read before core 0 sees its place free, and the next one is read after the counter. */
        LOAD("%[t]", "in")
        "l32i %[filled], %[t], 0\n"
        "memw\n"
        "j 10b\n"
        "20:\n"                                /* nothing there */
        LOAD("%[t]", "dry")
        "l32i %[point], %[t], 0\n"
        "addi %[point], %[point], 1\n"
        "s32i %[point], %[t], 0\n"
        "movi %[point], 0\n"
        "j 12b\n"
        "21:\n"                                /* a write came too late */
        LOAD("%[t]", "late")
        "l32i %[most], %[t], 0\n"
        "addi %[most], %[most], 1\n"
        "s32i %[most], %[t], 0\n"
        "j 14b\n"
        "30:\n"
        : [next] "+a"(next), [played] "+a"(played), [filled] "+a"(filled), [i] "+a"(i), [q] "+a"(q),
          [w] "=&a"(w), [t] "=&a"(t), [point] "=&a"(point), [di] "=&a"(di), [dq] "=&a"(dq), [most] "=&a"(most)
        : [c] "a"(&c), [cycles] "a"(cycles), [out] "a"(e32_tx_out), [half] "i"(E32_TX_HALF), FIELD(ring), FIELD(part),
          FIELD(limit), FIELD(rest), FIELD(in), FIELD(done), FIELD(dry), FIELD(late), FIELD(stop) : "memory");
    e32_hw_convert(0);
}
#else
void e32_tx_loop(void)
{
    const uint32_t steps = e32_tx_steps, cycles = e32_tx_cycles;
    uint32_t played = 0, filled = atomic_load(&e32_tx_filled), next = e32_hw_cycles() + LEAD_CYCLES;
    e32_tx_line_t line = {E32_TX_HALF, E32_TX_HALF, 0, 0};
    while (!e32_core1_stop) {
        uint32_t point = 0;
        bool late = false;
        if (filled != played) point = e32_tx_ring[played++ & (E32_TX_RING - 1u)];
        else e32_tx_dry = e32_tx_dry + 1u;
        for (uint32_t k = 0; k < steps; k++) {
            late |= (int32_t)(e32_hw_cycles() - next) > (int32_t)(cycles / 2u);
            convert_at(next, e32_tx_step_model(&line));
            next += cycles;
            if (k == 1) filled = atomic_load(&e32_tx_filled);
            if (k == 2) atomic_store(&e32_tx_played, played);
        }
        if (late) e32_tx_late = e32_tx_late + 1u;
        e32_tx_line_model(&line, point, e32_tx_part(steps));
    }
    e32_hw_convert(0);
}
#endif

void E32_CORE1 e32_tx_burst(void)
{
    const uint32_t n = e32_tx_words_n, cycles = e32_tx_cycles;
    uint32_t left = e32_tx_repeats, next = e32_hw_cycles() + LEAD_CYCLES;
    do {
        for (uint32_t k = 0; k < n; k++) {
            if (e32_core1_stop) {
                e32_hw_convert(0);
                return;
            }
            convert_at(next, e32_tx_words[k]);
            next += cycles;
        }
        e32_tx_beat = e32_tx_beat + 1u;
    } while (!e32_tx_repeats || --left);
    convert_at(next, 0);
    e32_tx_over = true;
}
