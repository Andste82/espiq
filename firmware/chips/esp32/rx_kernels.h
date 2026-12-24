/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The two hot loops of the receiver (docs/HARDWARE-ACCESS-ESP32.md §8.1). At 16 MSa/s core 1 has 15 cycles per raw
 * word: the CIC takes 7.5. Bit-exact with rx_model.h, which replaces them on the host.
 */
#ifndef ESPIQ_E32_RX_KERNELS_H
#define ESPIQ_E32_RX_KERNELS_H

#include "rx_model.h"

/* Filters blocks (>= 1) of 16 raw words into one I and one Q sample each. Any bits above the 20 of the sample are
 * ignored. */
void e32_cic16(e32_cic_t *s, const uint32_t *p, uint32_t blocks, int16_t *oi, int16_t *oq);

#ifdef __XTENSA__
/* One tap per cycle: each instruction multiplies, adds and loads the next pair. x has to be aligned to 4 bytes, h too;
 * h[0] is not used. This offset of one makes the instruction pairs cross over (.lh, .hl), so that every register is
 * loaded three cycles before its use; closer costs a stall. Reads up to 4 samples behind the last tap. shift: a
 * constant below 32. */
static inline __attribute__((always_inline)) int32_t e32_fir(const int16_t *x, const int16_t *h, uint32_t quads,
                                                             uint32_t shift)
{
    int32_t low, high;
    __asm__ volatile(
        "addi %[x], %[x], -4\n addi %[h], %[h], -4\n movi %[lo], 0\n mul.aa.ll %[lo], %[lo]\n"      /* ACC = 0 */
        "ldinc m0, %[x]\n ldinc m2, %[h]\n ldinc m1, %[x]\n ldinc m3, %[h]\n"
        "loopnez %[n], 1f\n"
        "mula.dd.lh.ldinc m2, %[h], m0, m2\n"
        "mula.dd.hl.ldinc m0, %[x], m0, m3\n"
        "mula.dd.lh.ldinc m3, %[h], m1, m3\n"
        "mula.dd.hl.ldinc m1, %[x], m1, m2\n"
        "1: rsr.acclo %[lo]\n rsr.acchi %[hi]\n"
        "ssai %[sh]\n src %[lo], %[hi], %[lo]\n"
        : [x] "+a"(x), [h] "+a"(h), [lo] "=&a"(low), [hi] "=&a"(high) : [n] "a"(quads), [sh] "i"(shift)
        : "memory");
    return low;
}
#else
static inline int32_t e32_fir(const int16_t *x, const int16_t *h, uint32_t quads, uint32_t shift)
{
    return e32_fir_model(x, h, quads, shift);
}
#endif

#endif
