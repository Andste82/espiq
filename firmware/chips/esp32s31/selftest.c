/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Compares the vector kernels with their models and measures them. Only with -DESPIQ_SELFTEST=ON; runs once after
 * boot, the results are sent as LOG frames.
 */
#include <stdio.h>
#include <string.h>

#include "espiq/hal.h"
#include "espiq/platform.h"
#include "halfband.h"

#define OUT 64u

static _Alignas(16) int16_t in[4 * OUT], side[2 * (12 + OUT)], centre[2 * (12 + OUT)], got[2 * OUT];
static _Alignas(16) int8_t bytes[2 * OUT];

/* in: the input with its history in front; result number k of 2 * OUT values */
static int32_t model_up(const int16_t *h, uint32_t side_taps, uint32_t k)
{
    const int16_t *x = in + 2 * (k / 4) + (k & 1) + 2 * (side_taps - 1);
    if (!(k & 2)) return *x;
    int64_t sum = 0;
    for (int32_t t = 0; t < (int32_t)side_taps; t++) sum += (int64_t)h[t] * (x[-2 * t] + x[2 * t + 2]);
    return (int32_t)(sum >> 13);
}

static int32_t clamp(int64_t v, int32_t most) { return v > most ? most : v < -most - 1 ? -most - 1 : (int32_t)v; }

static int32_t model(const int16_t *h, uint32_t side_taps, uint32_t at, uint32_t shift)
{
    int64_t sum = (int64_t)centre[at + 2 * side_taps] * 8192;
    for (uint32_t k = 0; k < side_taps; k++)
        sum += (int64_t)h[k] * (side[at + 2 * (side_taps - 1 - k)] + side[at + 2 * (side_taps + k)]);
    return clamp(sum >> shift, 32767);
}

bool espiq_chip_selftest(uint32_t number, char *line, size_t cap)
{
    static const int16_t sharp[] = {5161, -1580, 796, -431, 223, -118}, wide[] = {4755, -694};
    static const char *const names[] = {"split", "sharp", "wide", "ci8", "up sharp", "up wide", "gain",
                                        "up sharp loud", "up wide loud"};
    if (number >= 9) return false;
    uint32_t seed = 1, wrong = 0, best = ~0u, first = ~0u;
    int32_t is = 0, want = 0;
    for (uint32_t round = 0; round < 200; round++) {
        for (uint32_t k = 0; k < 4 * (12 + OUT); k++) {
            seed = seed * 1664525u + 1013904223u;
            int16_t v = round % 4 == 3 ? (seed >> 31 ? 32767 : -32768) : (int16_t)(seed >> 16);
            if (number == 4 || number == 5 || number >= 7 || !(round & 1)) v /= 2;        /* see halfband.h */
            if (k < 4 * OUT) in[k] = v;
            if (number) *(k & 1 ? &side[k / 2] : &centre[k / 2]) = v;
        }
        static const int16_t gain = 19200;
        const uint32_t shift = 14 + (round & 1), state = espiq_irq_mask(), t = espiq_cycles();
        if (number == 0) s31_hb_split(in, side, centre, OUT / 4);
        if (number == 1) s31_hb_sharp(side, centre, got, OUT / 4, shift);
        if (number == 2) s31_hb_wide(side, centre, got, OUT / 4, shift);
        if (number == 3) s31_ci8(in, bytes, OUT / 8);
        if (number == 4) s31_up_sharp(in, got, OUT / 8);
        if (number == 5) s31_up_wide(in, got, OUT / 8);
        if (number == 6) s31_gain(in, got, OUT / 4, &gain, 16);
        if (number == 7) s31_up_sharp_loud(in, got, OUT / 8);
        if (number == 8) s31_up_wide_loud(in, got, OUT / 8);
        const uint32_t took = espiq_cycles() - t;
        espiq_irq_restore(state);
        if (took < best) best = took;
        for (uint32_t k = 0; k < 2 * OUT; k++) {
            int32_t a = got[k], b;
            if (number == 0) {
                a = side[k] * 65536 + centre[k];
                b = in[2 * (k & ~1u) + 2 + (k & 1)] * 65536 + in[2 * (k & ~1u) + (k & 1)];
            } else if (number == 3) {
                a = bytes[k];
                b = clamp((clamp(2 * in[k], 32767) + 128) >> 8, 127);
            } else if (number == 6) {
                b = in[k] * gain >> 16;
            } else if (number >= 7) {
                b = clamp(4 * (number == 7 ? model_up(sharp, 6, k) : model_up(wide, 2, k)), 32767);
            } else if (number >= 4) {
                b = number == 4 ? model_up(sharp, 6, k) : model_up(wide, 2, k);
            } else {
                b = number == 1 ? model(sharp, 6, k, shift) : model(wide, 2, k, shift);
            }
            if (a == b) continue;
            if (!wrong++) { first = k; is = a; want = b; }
        }
    }
    snprintf(line, cap, "%s: %lu wrong, first %ld is %ld not %ld, %lu cycles for %u", names[number],
             (unsigned long)wrong, (long)(int32_t)first, (long)is, (long)want, (unsigned long)best, (unsigned)OUT);
    return true;
}
