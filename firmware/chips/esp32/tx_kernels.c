/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * See tx_kernels.h. The file lies in RAM completely (linker.lf). */
#include "tx_kernels.h"

#ifdef __XTENSA__
/* Four taps. x pairs alternate between m0 and m1, coefficient pairs between c and d; every instruction multiplies, adds
 * and loads the pair that is used three instructions later (px, ph: where from). The coefficients are moved by one, so
 * that the pairs cross over (.lh, .hl) and no two loads fall into one instruction. */
#define TAP0(c, ph) "mula.dd.lh.ldinc " c ", %[" ph "], m0, " c "\n"
#define TAP1(d, px) "mula.dd.hl.ldinc m0, %[" px "], m0, " d "\n"
#define TAP2(d, ph) "mula.dd.lh.ldinc " d ", %[" ph "], m1, " d "\n"
#define TAP3(c, px) "mula.dd.hl.ldinc m1, %[" px "], m1, " c "\n"
/* A rail: 8 taps and those of MIDDLE. The last three loads already belong to the next rail (nx, nh), whose coefficients
 * use c and d the other way round. */
#define RAIL(c, d, px, ph, nx, nh, MIDDLE)                                                                             \
    "mul.dd.lh m0, " c "\n ldinc " c ", %[" ph "]\n" TAP1(d, px) TAP2(d, ph) TAP3(c, px)                               \
    MIDDLE                                                                                                             \
    TAP0(c, ph) TAP1(d, nx) TAP2(d, nh) TAP3(c, nx)                                                                    \
    "ldinc " c ", %[" nh "]\n"

#define MORE(c, d, px, ph)                                                                                             \
    "loop %[more], 2f\n" TAP0(c, ph) TAP1(d, px) TAP2(d, ph) TAP3(c, px) "2:\n"
#define STORE(v, out)                                                                                                  \
    "srai %[" v "], %[" v "], 14\n clamps %[" v "], %[" v "], 15\n"                                                    \
    "s16i %[" v "], %[" out "], 0\n add %[t], %[" out "], %[second]\n s16i %[" v "], %[t], 0\n"                       \
    "addi %[" out "], %[" out "], 2\n"

void e32_tx_pair(const int16_t *xi, const int16_t *xq, const int16_t *h, int16_t *oi, int16_t *oq, uint32_t second,
                 uint32_t taps)
{
    const int16_t *hi = h - 2, *hq = h - 2;
    int32_t v, t;
    xi -= 2;
    xq -= 2;
#define ROW                                                                                                            \
    RAIL("m2", "m3", "xi", "hi", "xq", "hq", MORE("m2", "m3", "xi", "hi"))                                             \
    "rsr.acclo %[v]\n sub %[xi], %[xi], %[back]\n" STORE("v", "oi")                                                    \
    RAIL("m3", "m2", "xq", "hq", "xi", "hi", MORE("m3", "m2", "xq", "hq"))                                             \
    "rsr.acclo %[v]\n sub %[xq], %[xq], %[back]\n" STORE("v", "oq")
    __asm__ volatile(
        "ldinc m0, %[xi]\n ldinc m2, %[hi]\n ldinc m1, %[xi]\n ldinc m3, %[hi]\n"
        ROW ROW
        : [xi] "+a"(xi), [xq] "+a"(xq), [hi] "+a"(hi), [hq] "+a"(hq), [oi] "+a"(oi), [oq] "+a"(oq), [v] "=&a"(v),
          [t] "=&a"(t)
        : [more] "a"(taps / 4u - 2u), [back] "a"(2u * taps), [second] "a"(2u * second) : "memory", "acc");
#undef ROW
}

void e32_tx_points(const int16_t *xi, const int16_t *xq, const int16_t *h, uint32_t n, int32_t gain, int32_t top,
                   uint32_t *out)
{
    const int16_t *hi = h - 2, *hq = h - 2;    /* ldinc adds 4 bytes before it loads */
    int32_t i, q;
    xi -= 2;
    xq -= 2;
    __asm__ volatile(
        "ldinc m0, %[xi]\n ldinc m2, %[hi]\n ldinc m1, %[xi]\n ldinc m3, %[hi]\n"
        "loopnez %[n], 1f\n"
        RAIL("m2", "m3", "xi", "hi", "xq", "hq", "")
        "addi %[xi], %[xi], -16\n"
        "rsr.acclo %[i]\n"
        RAIL("m3", "m2", "xq", "hq", "xi", "hi", "")
        "addi %[xq], %[xq], -16\n"
        "mulsh %[i], %[i], %[gain]\n"
        "rsr.acclo %[q]\n"
        "min %[i], %[i], %[top]\n"
        "mulsh %[q], %[q], %[gain]\n"
        "max %[i], %[i], %[low]\n"
        "min %[q], %[q], %[top]\n"
        "extui %[i], %[i], 0, 16\n"
        "max %[q], %[q], %[low]\n"
        "slli %[q], %[q], 16\n"
        "or %[i], %[i], %[q]\n"
        "s32i %[i], %[out], 0\n"
        "addi %[out], %[out], 4\n"
        "1:\n"
        : [xi] "+a"(xi), [xq] "+a"(xq), [hi] "+a"(hi), [hq] "+a"(hq), [out] "+a"(out), [i] "=&a"(i), [q] "=&a"(q)
        : [n] "a"(n), [gain] "a"(gain * 16), [top] "a"(top), [low] "a"(-top) : "memory", "acc");
}
#else
void e32_tx_pair(const int16_t *xi, const int16_t *xq, const int16_t *h, int16_t *oi, int16_t *oq, uint32_t second,
                 uint32_t taps)
{
    e32_tx_pair_model(xi, xq, h, oi, oq, second, taps);
}

void e32_tx_points(const int16_t *xi, const int16_t *xq, const int16_t *h, uint32_t n, int32_t gain, int32_t top,
                   uint32_t *out)
{
    e32_tx_points_model(xi, xq, h, n, gain, top, out);
}
#endif
