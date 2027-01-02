/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Vector kernels of the ESP32-S3, in RAM. What they compute: kernels.h. */
    .section .iram1.s3_kernels, "ax"

    .align 16
/* A word shifted left by 6 has Q times 64 in its low half. In the high half the flags lie above I: times 4096 >> 6
 * takes I to its place, and the flags fall off. */
    .global s3_unpack
    .type s3_unpack, @function
s3_unpack:
    entry a1, 32
    ssai 6
    ee.vld.128.ip q7, a6, 0
    ee.vld.128.ip q0, a2, 16
    loopnez a5, 1f
    ee.vld.128.ip q1, a2, 16
    ee.vsl.32 q0, q0
    ee.vsl.32 q1, q1
    ee.vunzip.16 q0, q1
    ee.vst.128.ip q0, a4, 16
    ee.vmul.s16.ld.incp q0, a2, q2, q1, q7
    ee.vst.128.ip q2, a3, 16
1:  retw.n
    .size s3_unpack, . - s3_unpack

    .align 16
/* Windows begin at whole vectors, so the 32 coefficients stay in q4 to q7. */
    .global s3_dec8
    .type s3_dec8, @function
s3_dec8:
    entry a1, 32
    ee.vld.128.ip q4, a5, 16
    ee.vld.128.ip q5, a5, 16
    ee.vld.128.ip q6, a5, 16
    ee.vld.128.ip q7, a5, 16
    loopnez a4, 1f
    ee.vld.128.ip q0, a2, 16
    ee.zero.accx
    ee.vld.128.ip q1, a2, 16
    ee.vmulas.s16.accx.ld.ip q2, a2, 16, q0, q4
    ee.vmulas.s16.accx.ld.ip q3, a2, -32, q1, q5
    ee.vmulas.s16.accx q2, q6
    ee.vmulas.s16.accx q3, q7
    ee.srs.accx a7, a6, 0
    s16i a7, a3, 0
    addi.n a3, a3, 2
1:  retw.n
    .size s3_dec8, . - s3_dec8

    .align 16
/* A window begins anywhere: ee.ld.128.usar keeps the offset of the address, ee.src joins two vectors with it. */
    .global s3_dec_packed
    .type s3_dec_packed, @function
s3_dec_packed:
    entry a1, 32
    extui a10, a7, 16, 8
    extui a7, a7, 0, 16
3:  mov.n a8, a2
    mov.n a9, a5
    ee.zero.accx
    ee.ld.128.usar.ip q0, a8, 16
    ee.vld.128.ip q1, a8, 16
    ee.vld.128.ip q4, a9, 16
    ee.src.q.qup q2, q0, q1
    loopnez a6, 2f
    ee.vld.128.ip q1, a8, 16
    ee.vmulas.s16.accx.ld.ip q4, a9, 16, q2, q4
    ee.src.q.qup q2, q0, q1
2:  ee.srs.accx a11, a10, 0
    clamps a11, a11, 15
    s16i a11, a3, 0
    addi.n a3, a3, 2
    add.n a2, a2, a7
    addi.n a4, a4, -1
    bnez a4, 3b
    retw.n
    .size s3_dec_packed, . - s3_dec_packed

    .align 16
/* The window is joined once and stays in q2, q3. */
    .global s3_phases
    .type s3_phases, @function
s3_phases:
    entry a1, 32
    ee.ld.128.usar.ip q0, a2, 16
    ee.vld.128.ip q1, a2, 16
    ee.vld.128.ip q3, a2, 16
    ee.src.q.qup q2, q0, q1
    ee.src.q q3, q0, q3
    ee.vld.128.ip q4, a3, 16
    loopnez a4, 1f
    ee.zero.accx
    ee.vld.128.ip q5, a3, 16
    ee.vmulas.s16.accx.ld.ip q4, a3, 16, q2, q4
    ee.vmulas.s16.accx q3, q5
    ee.srs.accx a7, a6, 0
    clamps a7, a7, 15
    s16i a7, a5, 0
    addi.n a5, a5, 4
1:  retw.n
    .size s3_phases, . - s3_phases

    .align 16
/* q3: four words of I and Q with 16 bits; q5: what they move on by; q7, q6: see s3_ramp_table() */
    .global s3_ramp
    .type s3_ramp, @function
s3_ramp:
    entry a1, 32
    ssai 12
    ee.vld.128.ip q7, a6, 16
    ee.vld.128.ip q6, a6, 16
    ee.vldbc.32.ip q0, a3, 4
3:  ee.vldbc.32.ip q1, a3, 4
    ee.vld.128.ip q5, a6, 16
    ee.vsubs.s16 q2, q1, q0
    ee.vld.128.ip q4, a6, -16
    ee.vmul.s16 q3, q2, q5
    ee.vmul.s16 q5, q2, q4
    ee.vadds.s16 q3, q3, q0
    ee.orq q0, q1, q1
    loopnez a5, 2f
    ee.vmul.u16 q2, q3, q7
    ee.vsr.32 q4, q3
    ee.andq q4, q4, q6
    ee.orq q4, q4, q2
    ee.vadds.s16 q3, q3, q5
    ee.vst.128.ip q4, a2, 16
2:  addi.n a4, a4, -1
    bnez a4, 3b
    retw.n
    .size s3_ramp, . - s3_ramp

    .align 16
    .global s3_shift
    .type s3_shift, @function
s3_shift:
    entry a1, 32
    loopnez a4, 1f
    ee.vld.128.ip q0, a3, 16
    ee.vst.128.ip q0, a2, 16
1:  retw.n
    .size s3_shift, . - s3_shift
