/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The assembly kernels against their C models, bit by bit, with random and with the largest input, and their cycles.
 * Only with -DESPIQ_SELFTEST=ON; runs once after boot, the results are sent as LOG frames. */
#include <stdio.h>

#include "espiq/platform.h"
#include "kernels.h"
#include "s3.h"

#define ROUNDS 200u

static struct {
    _Alignas(16) int16_t x[1024], h[2048], y[2][2][600], unity[8];
    _Alignas(16) uint32_t w[2][1600];
} t;
static uint32_t rnd_state = 1;

static uint32_t rnd(void)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return rnd_state >> 8 ^ rnd_state << 20;
}

static int16_t sample(uint32_t round, int32_t most)
{
    return (int16_t)(round % 4u ? (int32_t)(rnd() % (2u * most + 1u)) - most : rnd() & 1u ? most : -most);
}

static uint32_t cycles(uint32_t *least, uint32_t t0)
{
    const uint32_t dt = espiq_cycles() - t0;
    if (dt < *least) *least = dt;
    return dt;
}

static void result(const char *name, uint32_t wrong, uint32_t least, uint32_t per, const char *unit, char *line,
                   size_t cap)
{
    snprintf(line, cap, "%s: %lu wrong, %lu cycles per 100 %s", name, (unsigned long)wrong,
             (unsigned long)(least * 100u / per), unit);
}

static void test_unpack(char *line, size_t cap)
{
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t k = 0; k < 8u; k++) t.unity[k] = 4096;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        for (uint32_t k = 0; k < 256u; k++) t.w[0][k] = rnd();
        const uint32_t t0 = espiq_cycles();
        s3_unpack(t.w[0], t.y[0][0], t.y[0][1], 32, t.unity);
        cycles(&least, t0);
        s3_unpack_model(t.w[0], t.y[1][0], t.y[1][1], 32);
        for (uint32_t k = 0; k < 256u; k++) wrong += t.y[0][0][k] != t.y[1][0][k] || t.y[0][1][k] != t.y[1][1][k];
    }
    result("unpack", wrong, least, 256, "words", line, cap);
}

static void test_dec8(char *line, size_t cap)
{
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        for (uint32_t k = 0; k < 288u; k++) t.x[k] = sample(round, 32704);
        for (uint32_t k = 0; k < 32u; k++) t.h[k] = sample(round, 2000);
        const uint32_t t0 = espiq_cycles();
        s3_dec8(t.x, t.y[0][0], 32, t.h, 16);
        cycles(&least, t0);
        s3_dec_model(t.x, t.y[1][0], 32, t.h, 32, 8, 16);
        for (uint32_t k = 0; k < 32u; k++) wrong += t.y[0][0][k] != t.y[1][0][k];
    }
    result("dec8", wrong, least, 32, "outputs", line, cap);
}

static void test_dec(char *line, size_t cap)
{
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        const uint32_t taps = round & 1u ? 480 : 80 + 8u * (rnd() % 50u), d = 4u + rnd() % 30u, from = rnd() % 16u;
        const uint32_t shift = 15u + rnd() % 6u;
        for (uint32_t k = 0; k < 1024u; k++) t.x[k] = sample(round, 32767);
        for (uint32_t k = 0; k < taps; k++) t.h[k] = sample(round, 20000);
        const uint32_t t0 = espiq_cycles();
        s3_dec(t.x + from, t.y[0][0], 8, t.h, taps, d, shift);
        if (taps == 480u) cycles(&least, t0);
        s3_dec_model(t.x + from, t.y[1][0], 8, t.h, taps, d, shift);
        for (uint32_t k = 0; k < 8u; k++) wrong += t.y[0][0][k] != t.y[1][0][k];
    }
    result("dec", wrong, least, 8u * 480u, "taps", line, cap);
}

static void test_phases(char *line, size_t cap)
{
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        const uint32_t from = rnd() % 9u;
        for (uint32_t k = 0; k < 48u; k++) t.x[k] = sample(round, 32704);
        for (uint32_t k = 0; k < 24u * 16u; k++) t.h[k] = sample(round, 8000);
        const uint32_t t0 = espiq_cycles();
        s3_phases(t.x + from, t.h, 24, t.y[0][0], 15);
        cycles(&least, t0);
        s3_phases_model(t.x + from, t.h, 24, t.y[1][0], 15);
        for (uint32_t k = 0; k < 24u; k++) wrong += t.y[0][0][2u * k] != t.y[1][0][2u * k];
    }
    result("phases", wrong, least, 24, "points", line, cap);
}

static void test_ramp(char *line, size_t cap)
{
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        const uint32_t quads = round & 1u ? 5u : 1u + rnd() % 16u;
        s3_ramp_table(t.h, quads);
        for (uint32_t k = 0; k < 50u; k++) t.x[k] = sample(round, 32767);
        const uint32_t t0 = espiq_cycles();
        s3_ramp(t.w[0], t.x, 24, quads, t.h);
        if (quads == 5u) cycles(&least, t0);
        s3_ramp_model(t.w[1], t.x, 24, quads, t.h);
        for (uint32_t k = 0; k < 96u * quads; k++) wrong += t.w[0][k] != t.w[1][k];
    }
    result("ramp", wrong, least, 480, "words", line, cap);
}

static void test_shift(char *line, size_t cap)
{
    uint32_t wrong = 0, least = ~0u;
    for (uint32_t round = 0; round < ROUNDS; round++) {
        for (uint32_t k = 0; k < 1024u; k++) t.h[k] = t.h[1024u + k] = sample(round, 32767);
        const uint32_t by = 8u + 8u * (rnd() % 40u), t0 = espiq_cycles();
        s3_shift(t.h, t.h + by, 64);
        cycles(&least, t0);
        s3_shift_model(t.h + 1024, t.h + 1024 + by, 64);
        for (uint32_t k = 0; k < 1024u; k++) wrong += t.h[k] != t.h[1024u + k];
    }
    result("shift", wrong, least, 512, "samples", line, cap);
}

bool espiq_chip_selftest(uint32_t number, char *line, size_t cap)
{
    static void (*const tests[])(char *, size_t) = {test_unpack, test_dec8, test_dec, test_phases, test_ramp,
                                                    test_shift};
    if (number >= sizeof tests / sizeof tests[0]) return false;
    tests[number](line, cap);
    return true;
}
