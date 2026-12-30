/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The assembly kernels against their C models, bit by bit, with random and with the largest input, and their cycles.
 * Only with -DESPIQ_SELFTEST=ON; runs once after boot, the results are sent as LOG frames.
 */
#include <stdio.h>

#include "chip_regs.h"
#include "e32.h"
#include "espiq/platform.h"
#include "rx.h"
#include "rx_kernels.h"
#include "tx.h"
#include "tx_kernels.h"

#define ROUNDS 200u
#define BLOCKS 32u
#define TAPS   E32_TAPS_MAX

static uint32_t rnd_state = 1;

static uint32_t rnd(void)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return rnd_state >> 8 ^ rnd_state << 20;
}

/* A round's words: random, or at the limits of the converter. */
static uint32_t word(uint32_t round)
{
    const uint32_t r = rnd();
    if (round % 4u == 0) return (r & 0xfff00000u) | 0x7fdffu;      /* I and Q +511 */
    if (round % 4u == 1) return (r & 0xfff00000u) | 0x80200u;      /* I and Q -512 */
    return r;
}

static void test_cic(char *line, size_t cap)
{
    static int16_t i[2][BLOCKS], q[2][BLOCKS];
    uint32_t *const w = (uint32_t *)E32_BANKS_START;               /* where the words lie in a stream */
    uint32_t wrong = 0, least = ~0u;
    e32_cic_t a = {0, 0}, b = {0, 0};
    for (uint32_t round = 0; round < ROUNDS; round++) {
        for (uint32_t k = 0; k < 16u * BLOCKS; k++) w[k] = word(round);
        const uint32_t t = espiq_cycles();
        e32_cic16(&a, w, BLOCKS, i[0], q[0]);
        const uint32_t dt = espiq_cycles() - t;
        if (dt < least) least = dt;
        e32_cic16_model(&b, w, BLOCKS, i[1], q[1]);
        for (uint32_t k = 0; k < BLOCKS; k++) wrong += i[0][k] != i[1][k] || q[0][k] != q[1][k];
        wrong += a.i != b.i || a.q != b.q;
    }
    snprintf(line, cap, "cic16: %lu wrong of %lu, %lu cycles per 1000 words", (unsigned long)wrong,
             (unsigned long)(ROUNDS * BLOCKS), (unsigned long)(least * 1000u / (16u * BLOCKS)));
}

static void test_fir(char *line, size_t cap)
{
    static int16_t x[TAPS + 8u] __attribute__((aligned(4))), h[TAPS + 8u] __attribute__((aligned(4)));
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        /* the sum of the magnitudes stays below 2^17, as with the real filters */
        const uint32_t quads = round % 5u ? 1u + rnd() % (TAPS / 4u) : TAPS / 4u;
        uint32_t top = (1u << 17) / (4u * quads);
        if (top > 32767u) top = 32767u;
        for (uint32_t k = 0; k < TAPS + 8u; k++) {
            x[k] = (int16_t)(round % 3u ? rnd() : k & 1u ? 32767 : -32768);
            const int32_t limit = k & 1u ? -(int32_t)top : (int32_t)top;
            h[k] = (int16_t)(round % 3u ? (int32_t)(rnd() % (2u * top)) - (int32_t)top : limit);
        }
        const uint32_t t = espiq_cycles();
        const int32_t y = e32_fir(x, h, quads, 12);
        const uint32_t dt = espiq_cycles() - t;
        if (quads == TAPS / 4u && dt < least) least = dt;
        wrong += y != e32_fir_model(x, h, quads, 12);
    }
    snprintf(line, cap, "fir: %lu wrong of %lu, %lu cycles for %u taps", (unsigned long)wrong, (unsigned long)ROUNDS,
             (unsigned long)least, (unsigned)TAPS);
}

/* While core 1 plays: both cores fetch from the same memory. */
static void test_points(char *line, size_t cap)
{
    static int16_t x[2][E32_TX_TAPS] __attribute__((aligned(4)));
    static int16_t h[E32_TX_UP_MAX / 2u + 1u][E32_TX_ROW] __attribute__((aligned(4)));
    uint32_t a[E32_TX_UP_MAX / 2u], b[E32_TX_UP_MAX / 2u], wrong = 0, least = ~0u;
    atomic_store(&e32_tx_filled, 0u);
    atomic_store(&e32_tx_played, 0u);
    e32_tx_ring = (uint32_t *)E32_BANKS_START;
    e32_tx_cycles = E32_TX_CYCLES;
    e32_tx_steps = 8;
    e32_core1_run(e32_tx_loop);                            /* the transmit chain is off */
    for (uint32_t round = 0; round < ROUNDS; round++) {
        const int32_t top = 65535 / (int32_t)E32_TX_TAPS;  /* the largest sum of magnitudes */
        for (uint32_t k = 0; k < E32_TX_TAPS; k++) {
            x[0][k] = (int16_t)(round % 3u ? rnd() : k & 1u ? 32767 : -32768);
            x[1][k] = (int16_t)(round % 3u ? rnd() : -32768);
        }
        for (uint32_t p = 0; p <= E32_TX_UP_MAX / 2u; p++) {
            for (uint32_t k = 0; k < E32_TX_ROW; k++) {
                const int32_t limit = p & 1u ? k & 1u ? -top : top : -top;
                h[p][k] = (int16_t)(round % 3u ? (int32_t)(rnd() % (2u * (uint32_t)top)) - top : limit);
            }
        }
        const uint32_t n = 1u + rnd() % (E32_TX_UP_MAX / 2u);
        const int32_t gain = round % 5u ? (int32_t)(rnd() % 6401u) : 6400;
        const uint32_t t = espiq_cycles();
        e32_tx_points(x[0], x[1], h[0], n, gain, 10240, a);
        const uint32_t dt = (espiq_cycles() - t) * 100u / n;
        if (n == 8 && dt < least) least = dt;
        e32_tx_points_model(x[0], x[1], h[0], n, gain, 10240, b);
        for (uint32_t k = 0; k < n; k++) wrong += a[k] != b[k];
    }
    e32_core1_join(1000);
    snprintf(line, cap, "tx points: %lu wrong in %lu rounds, %lu cycles per 100 points", (unsigned long)wrong,
             (unsigned long)ROUNDS, (unsigned long)least);
}

static void test_pair(char *line, size_t cap)
{
    static int16_t x[2][E32_TX_TAPS_1 + 2u] __attribute__((aligned(4)));
    static int16_t h[2u * E32_TX_ROW_1(E32_TX_TAPS_1) + 2u] __attribute__((aligned(4)));
    int16_t a[2][6] = {{0}}, b[2][6] = {{0}};
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        const uint32_t taps = round & 1u ? E32_TX_TAPS_1 : 40u, row = E32_TX_ROW_1(taps);      /* both lengths */
        const int32_t top = 65535 / (int32_t)E32_TX_TAPS_1;            /* the largest sum of magnitudes */
        for (uint32_t k = 0; k < E32_TX_TAPS_1; k++) {
            x[0][k] = (int16_t)(round % 3u ? rnd() : k & 1u ? 32767 : -32768);
            x[1][k] = (int16_t)(round % 3u ? rnd() : -32768);
        }
        for (uint32_t k = 0; k < row; k++) {
            h[k] = (int16_t)(round % 3u ? (int32_t)(rnd() % (2u * (uint32_t)top)) - top : -top);
            h[row + k] = (int16_t)(round % 3u ? (int32_t)(rnd() % (2u * (uint32_t)top)) - top : k & 1u ? -top : top);
        }
        const uint32_t t = espiq_cycles();
        e32_tx_pair(x[0], x[1], h, a[0], a[1], 3, taps);
        const uint32_t dt = espiq_cycles() - t;
        if (dt < least) least = dt;
        e32_tx_pair_model(x[0], x[1], h, b[0], b[1], 3, taps);
        for (uint32_t k = 0; k < 6; k++) wrong += a[0][k] != b[0][k] || a[1][k] != b[1][k];
    }
    snprintf(line, cap, "tx pair: %lu wrong in %lu rounds, %lu cycles", (unsigned long)wrong, (unsigned long)ROUNDS,
             (unsigned long)least);
}

/* Core 1 writes its steps slowly into a word of the memory, core 0 reads every one of them. */
static void test_lines(char *line, size_t cap)
{
    static volatile uint32_t word;
    volatile uint32_t *const converter = e32_tx_out;
    uint32_t *const ring = (uint32_t *)E32_BANKS_START;
    uint32_t wrong = 0, seen = 0;
    e32_tx_out = &word;
    e32_tx_ring = ring;
    e32_tx_cycles = 2400;
    for (uint32_t steps = E32_TX_STEPS_MIN; steps < 25; steps += 3) {
        const uint32_t points = 50;
        for (uint32_t k = 0; k < points; k++) {
            const int32_t top = k % 4u ? 1 + (int32_t)(rnd() % 10240u) : 10240;
            const int32_t i = (int32_t)(rnd() % (2u * (uint32_t)top + 1u)) - top, q = k & 1u ? top : -top;
            ring[k] = ((uint32_t)i & 0xffffu) | (uint32_t)q << 16;
        }
        atomic_store(&e32_tx_played, 0u);
        atomic_store(&e32_tx_filled, points);
        e32_tx_steps = steps;
        word = ~0u;
        e32_core1_run(e32_tx_loop);
        const uint32_t state = espiq_irq_mask();               /* one of its steps is short for an interrupt */
        while (word == ~0u) {}
        uint32_t next = espiq_cycles() + e32_tx_cycles / 2u;
        e32_tx_line_t l = {E32_TX_HALF, E32_TX_HALF, 0, 0};
        for (uint32_t k = 0; k < points + 3u; k++) {
            for (uint32_t s = 0; s < steps; s++, seen++, next += e32_tx_cycles) {
                while ((int32_t)(espiq_cycles() - next) < 0) {}
                wrong += word != e32_tx_step_model(&l);
            }
            e32_tx_line_model(&l, k < points ? ring[k] : 0, e32_tx_part(steps));
        }
        espiq_irq_restore(state);
        e32_core1_join(1000);
    }
    e32_tx_out = converter;
    snprintf(line, cap, "tx lines: %lu wrong of %lu steps", (unsigned long)wrong, (unsigned long)seen);
}

bool espiq_chip_selftest(uint32_t number, char *line, size_t cap)
{
    if (number == 0) test_cic(line, cap);
    else if (number == 1) test_fir(line, cap);
    else if (number == 2) test_points(line, cap);
    else if (number == 3) test_lines(line, cap);
    else if (number == 4) test_pair(line, cap);
    return number < 5;
}
