/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Halfbands with the vector unit of core 1 (halfband.h). All pointers are aligned to 16 bytes. Four outputs at a time:
 * a tap is one vector of inputs times one coefficient, so no input is ever rearranged behind the split. The vector
 * instructions take only s0, s1 and a0 to a5. esp.srcmb cuts a result that is too large, it does not saturate; the
 * additions do.
 */
    .option arch, +xespv
    .section .iram1.halfband, "ax"

/* void s31_hb_split(const int16_t *in, int16_t *side, int16_t *centre, uint32_t fours) */
    .global s31_hb_split
    .align 4
s31_hb_split:
1:  esp.vld.128.ip q0, a0, 16
    esp.vld.128.ip q1, a0, 16
    addi a3, a3, -1
    esp.vunzip.32 q0, q1
    esp.vst.128.ip q1, a1, 16
    esp.vst.128.ip q0, a2, 16
    bnez a3, 1b
    ret

/* void s31_hb_sharp(const int16_t *side, const int16_t *centre, int16_t *out, uint32_t fours, uint32_t shift)
 * Side taps j = 0..11 at side[n + j], the centre at centre[n + 6]. j mod 4 decides how far a vector is shifted. */
    .global s31_hb_sharp
    .align 4
s31_hb_sharp:
    addi sp, sp, -16
    sw s0, 0(sp)
    sw s1, 4(sp)
    la a5, sharp
    esp.vld.128.ip q4, a5, 0
    li a5, 4
    li s0, 8
    li s1, 12
    mv a6, a3
    addi a1, a1, 16
1:  esp.vld.128.ip q0, a0, 16
    esp.vld.128.ip q1, a0, 16
    esp.vld.128.ip q2, a0, 16
    esp.vld.128.ip q3, a0, -32
    esp.zero.qacc
    esp.vsmulas.s16.qacc q0, q4, 5
    esp.vsmulas.s16.qacc q1, q4, 1
    esp.vsmulas.s16.qacc q2, q4, 2
    esp.movx.w.sar.bytes a5
    esp.src.q q5, q0, q1
    esp.src.q q6, q1, q2
    esp.src.q q7, q2, q3
    esp.vsmulas.s16.qacc q5, q4, 4
    esp.vsmulas.s16.qacc q6, q4, 0
    esp.vsmulas.s16.qacc q7, q4, 3
    esp.movx.w.sar.bytes s0
    esp.src.q q5, q0, q1
    esp.src.q q6, q1, q2
    esp.src.q q7, q2, q3
    esp.vsmulas.s16.qacc q5, q4, 3
    esp.vsmulas.s16.qacc q6, q4, 0
    esp.vsmulas.s16.qacc q7, q4, 4
    esp.vld.128.ip q6, a1, 16
    esp.vld.128.ip q7, a1, 0
    esp.src.q q5, q6, q7
    esp.vsmulas.s16.qacc q5, q4, 6
    esp.movx.w.sar.bytes s1
    esp.src.q q5, q0, q1
    esp.src.q q6, q1, q2
    esp.src.q q7, q2, q3
    esp.vsmulas.s16.qacc q5, q4, 2
    esp.vsmulas.s16.qacc q6, q4, 1
    esp.vsmulas.s16.qacc q7, q4, 5
    addi a6, a6, -1
    esp.srcmb.s16.qacc q5, a4, 0
    esp.vst.128.ip q5, a2, 16
    bnez a6, 1b
    lw s0, 0(sp)
    lw s1, 4(sp)
    addi sp, sp, 16
    ret

/* void s31_hb_wide(...): the same with four side taps, the centre at centre[n + 2] */
    .global s31_hb_wide
    .align 4
s31_hb_wide:
    addi sp, sp, -16
    sw s0, 0(sp)
    sw s1, 4(sp)
    la a5, wide
    esp.vld.128.ip q4, a5, 0
    li a5, 4
    li s0, 8
    li s1, 12
    mv a6, a3
    esp.zero.q q7
    esp.vld.128.ip q0, a0, 16
    esp.vld.128.ip q2, a1, 16
1:  esp.vld.128.ip q1, a0, 16
    esp.vld.128.ip q3, a1, 16
    esp.zero.qacc
    esp.vsmulas.s16.qacc q0, q4, 1
    esp.movx.w.sar.bytes a5
    esp.src.q q5, q0, q1
    esp.vsmulas.s16.qacc q5, q4, 0
    esp.movx.w.sar.bytes s0
    esp.src.q q5, q0, q1
    esp.src.q q6, q2, q3
    esp.vsmulas.s16.qacc q5, q4, 0
    esp.vsmulas.s16.qacc q6, q4, 6
    esp.movx.w.sar.bytes s1
    esp.src.q q5, q0, q1
    esp.vsmulas.s16.qacc q5, q4, 1
    esp.vadd.s16 q0, q1, q7
    esp.vadd.s16 q2, q3, q7
    addi a6, a6, -1
    esp.srcmb.s16.qacc q5, a4, 0
    esp.vst.128.ip q5, a2, 16
    bnez a6, 1b
    lw s0, 0(sp)
    lw s1, 4(sp)
    addi sp, sp, 16
    ret

/* void s31_ci8(const int16_t *in, int8_t *out, uint32_t eights): the upper byte of twice each value, rounded */
    .global s31_ci8
    .align 4
s31_ci8:
    la a5, half
    esp.vld.128.ip q7, a5, 0
1:  esp.vld.128.ip q0, a0, 16
    esp.vld.128.ip q1, a0, 16
    addi a2, a2, -1
    esp.vadd.s16 q0, q0, q0
    esp.vadd.s16 q1, q1, q1
    esp.vadd.s16 q0, q0, q7
    esp.vadd.s16 q1, q1, q7
    esp.vunzip.8 q0, q1
    esp.vst.128.ip q1, a1, 16
    bnez a2, 1b
    ret

/* void s31_up_sharp(const int16_t *in, int16_t *out, uint32_t fours)
 * Side taps j = 0..11 at in[n + j]; in front of each result in[n + 5], unchanged. loud: both times 4, saturated. */
    .macro up_sharp symbol, loud
    .global \symbol
    .align 4
\symbol:
    addi sp, sp, -16
    sw s0, 0(sp)
    sw s1, 4(sp)
    la a5, sharp
    esp.vld.128.ip q4, a5, 0
    li a4, 13
    li a5, 4
    li s0, 8
    li s1, 12
1:  esp.vld.128.ip q0, a0, 16
    esp.vld.128.ip q1, a0, 16
    esp.vld.128.ip q2, a0, 16
    esp.vld.128.ip q3, a0, -32
    esp.zero.qacc
    esp.vsmulas.s16.qacc q0, q4, 5
    esp.vsmulas.s16.qacc q1, q4, 1
    esp.vsmulas.s16.qacc q2, q4, 2
    esp.movx.w.sar.bytes s0
    esp.src.q q5, q0, q1
    esp.src.q q6, q1, q2
    esp.src.q q7, q2, q3
    esp.vsmulas.s16.qacc q5, q4, 3
    esp.vsmulas.s16.qacc q6, q4, 0
    esp.vsmulas.s16.qacc q7, q4, 4
    esp.movx.w.sar.bytes s1
    esp.src.q q5, q0, q1
    esp.src.q q6, q1, q2
    esp.src.q q7, q2, q3
    esp.vsmulas.s16.qacc q5, q4, 2
    esp.vsmulas.s16.qacc q6, q4, 1
    esp.vsmulas.s16.qacc q7, q4, 5
    esp.movx.w.sar.bytes a5
    esp.src.q q5, q0, q1
    esp.src.q q6, q1, q2
    esp.src.q q7, q2, q3
    esp.vsmulas.s16.qacc q5, q4, 4
    esp.vsmulas.s16.qacc q6, q4, 0
    esp.vsmulas.s16.qacc q7, q4, 3
    addi a2, a2, -1
    esp.srcmb.s16.qacc q5, a4, 0
    esp.vzip.32 q6, q5
    .if \loud
    esp.vadd.s16 q6, q6, q6
    esp.vadd.s16 q5, q5, q5
    esp.vadd.s16 q6, q6, q6
    esp.vadd.s16 q5, q5, q5
    .endif
    esp.vst.128.ip q6, a1, 16
    esp.vst.128.ip q5, a1, 16
    bnez a2, 1b
    lw s0, 0(sp)
    lw s1, 4(sp)
    addi sp, sp, 16
    ret
    .endm
    up_sharp s31_up_sharp, 0
    up_sharp s31_up_sharp_loud, 1

/* void s31_up_wide(...): the same with four side taps, behind in[n + 1] */
    .macro up_wide symbol, loud
    .global \symbol
    .align 4
\symbol:
    addi sp, sp, -16
    sw s0, 0(sp)
    sw s1, 4(sp)
    la a5, wide
    esp.vld.128.ip q4, a5, 0
    esp.zero.q q7
    li a4, 13
    li a5, 4
    li s0, 8
    li s1, 12
    esp.vld.128.ip q0, a0, 16
1:  esp.vld.128.ip q1, a0, 16
    esp.zero.qacc
    esp.vsmulas.s16.qacc q0, q4, 1
    esp.movx.w.sar.bytes s0
    esp.src.q q5, q0, q1
    esp.vsmulas.s16.qacc q5, q4, 0
    esp.movx.w.sar.bytes s1
    esp.src.q q5, q0, q1
    esp.vsmulas.s16.qacc q5, q4, 1
    esp.movx.w.sar.bytes a5
    esp.src.q q6, q0, q1
    esp.vsmulas.s16.qacc q6, q4, 0
    esp.vadd.s16 q0, q1, q7
    addi a2, a2, -1
    esp.srcmb.s16.qacc q5, a4, 0
    esp.vzip.32 q6, q5
    .if \loud
    esp.vadd.s16 q6, q6, q6
    esp.vadd.s16 q5, q5, q5
    esp.vadd.s16 q6, q6, q6
    esp.vadd.s16 q5, q5, q5
    .endif
    esp.vst.128.ip q6, a1, 16
    esp.vst.128.ip q5, a1, 16
    bnez a2, 1b
    lw s0, 0(sp)
    lw s1, 4(sp)
    addi sp, sp, 16
    ret
    .endm
    up_wide s31_up_wide, 0
    up_wide s31_up_wide_loud, 1

/* void s31_gain(const int16_t *in, int16_t *out, uint32_t fours, const int16_t *gain, uint32_t shift) */
    .global s31_gain
    .align 4
s31_gain:
    esp.vldbc.16.ip q1, a3, 0
1:  esp.vld.128.ip q0, a0, 16
    esp.zero.qacc
    esp.vsmulas.s16.qacc q0, q1, 0
    addi a2, a2, -1
    esp.srcmb.s16.qacc q2, a4, 0
    esp.vst.128.ip q2, a1, 16
    bnez a2, 1b
    ret

/* void s31_widen(const int8_t *in, int16_t *out, uint32_t eights): each value times 256 */
    .global s31_widen
    .align 4
s31_widen:
1:  esp.zero.q q0
    esp.vld.128.ip q1, a0, 16
    addi a2, a2, -1
    esp.vzip.8 q0, q1
    esp.vst.128.ip q0, a1, 16
    esp.vst.128.ip q1, a1, 16
    bnez a2, 1b
    ret

/* Coefficients of espiq_dsp (rx_chain.c) in Q14, by distance from the centre; number 6 is the centre. */
    .section .dram1.halfband, "aw"
    .align 4
sharp: .half 5161, -1580, 796, -431, 223, -118, 8192, 0
wide:  .half 4755, -694, 0, 0, 0, 0, 8192, 0
half:  .half 128, 128, 128, 128, 128, 128, 128, 128
