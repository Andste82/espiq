/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The filters on the vector unit of the LX7 (kernels.S, docs/HARDWARE-ACCESS-ESP32S3.md §8.1, §10.3). A C model of
 * each, bit by bit the same, is what the host tests run; the self test compares both on the chip. Everything that is
 * loaded as a whole vector is aligned to 16 bytes: these loads ignore the lowest bits of the address.
 */
#ifndef ESPIQ_S3_KERNELS_H
#define ESPIQ_S3_KERNELS_H

#include <stdint.h>

/* blocks of 8 raw words to I and Q with 16 bits, times 64. factor: 8 times 4096. 1.0 cycle per word */
void s3_unpack(const uint32_t *words, int16_t *i, int16_t *q, uint32_t blocks, const int16_t *factor);
/* One rail through a FIR of 32 taps, every 8th output: y[k] = sum h[j] x[8 k + j] >> shift. x and h aligned. 11 cycles
 * per output. y must fit into 16 bits. */
void s3_dec8(const int16_t *x, int16_t *y, uint32_t n, const int16_t *h, uint32_t shift);
/* One rail through a FIR of taps (a multiple of 8) at any place: y[k] = sum h[j] x[d k + j] >> shift, limited to 16
 * bits. h aligned. Reads up to 16 samples behind the last window. 0.4 cycles per tap. */
#define s3_dec(x, y, n, h, taps, d, shift) s3_dec_packed(x, y, n, h, (taps) / 8u, 2u * (d) | (shift) << 16)
void s3_dec_packed(const int16_t *x, int16_t *y, uint32_t n, const int16_t *h, uint32_t taps8, uint32_t step_shift);
/* One window of 16 samples at any place through several filters of 16 taps: out[2 k] = sum h[16 k + j] x[j] >> shift,
 * limited to 16 bits. h aligned. 10 cycles per filter */
void s3_phases(const int16_t *x, const int16_t *h, uint32_t phases, int16_t *out, uint32_t shift);
/* n straight lines of 4 * quads raw words each, from point to point; n + 1 points of I and Q, raw times 64. Every line
 * starts exactly at its point, so rounding does not add up. line: s3_ramp_table(). 2.5 cycles per word */
void s3_ramp(uint32_t *words, const int16_t *points, uint32_t n, uint32_t quads, const int16_t *line);

/* 8 n samples downwards by 8 samples or more, both aligned; they may overlap. 2 cycles per 8 samples; the ROM's
 * memmove() goes byte by byte */
void s3_shift(int16_t *to, const int16_t *from, uint32_t n);

/* line: 32 values, aligned. quads as above, at most 16 */
static inline void s3_ramp_table(int16_t *line, uint32_t quads)
{
    for (uint32_t k = 0; k < 8u; k++) {
        line[k] = k & 1u ? 0 : 64;                               /* I times 64 >> 12: to bits 9:0 */
        line[8u + k] = (int16_t)(k & 1u ? 0x000f : 0xfc00);      /* Q >> 12 is at its place, bits 19:10 */
        line[16u + k] = (int16_t)((4096u * (k / 2u + 1u) + 2u * quads) / (4u * quads));      /* words 1 to 4 */
        line[24u + k] = (int16_t)((4096u + quads / 2u) / quads);                             /* 4 words on */
    }
}

/* ---------- models ---------- */

static inline int32_t s3_limit16(int64_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int32_t)v; }

static inline void s3_unpack_model(const uint32_t *w, int16_t *i, int16_t *q, uint32_t blocks)
{
    for (uint32_t k = 0; k < 8u * blocks; k++) {
        i[k] = (int16_t)(uint16_t)(w[k] >> 4 & 0xffc0u);
        q[k] = (int16_t)(uint16_t)(w[k] << 6 & 0xffc0u);
    }
}

static inline void s3_dec_model(const int16_t *x, int16_t *y, uint32_t n, const int16_t *h, uint32_t taps, uint32_t d,
                                uint32_t shift)
{
    for (uint32_t k = 0; k < n; k++, x += d) {
        int64_t sum = 0;
        for (uint32_t j = 0; j < taps; j++) sum += (int32_t)x[j] * h[j];
        y[k] = (int16_t)s3_limit16(sum >> shift);
    }
}

static inline void s3_phases_model(const int16_t *x, const int16_t *h, uint32_t phases, int16_t *out, uint32_t shift)
{
    for (uint32_t k = 0; k < phases; k++) s3_dec_model(x, &out[2u * k], 1, h + 16u * k, 16, 1, shift);
}

static inline void s3_ramp_model(uint32_t *words, const int16_t *points, uint32_t n, uint32_t quads,
                                 const int16_t *line)
{
    for (; n; n--, points += 2) {
        int32_t v[4][2];
        for (uint32_t r = 0; r < 2u; r++) {
            const int32_t way = s3_limit16((int32_t)points[2u + r] - points[r]);
            for (uint32_t k = 0; k < 4u; k++) v[k][r] = s3_limit16((way * line[16u + 2u * k] >> 12) + points[r]);
        }
        for (uint32_t k = 0; k < quads; k++, words += 4) {
            for (uint32_t w = 0; w < 4u; w++) {
                words[w] = ((uint32_t)v[w][0] >> 6 & 0x3ffu) | ((uint32_t)v[w][1] >> 6 & 0x3ffu) << 10;
                for (uint32_t r = 0; r < 2u; r++) {
                    const int32_t way = s3_limit16((int32_t)points[2u + r] - points[r]);
                    v[w][r] = s3_limit16(v[w][r] + (way * line[24] >> 12));
                }
            }
        }
    }
}

static inline void s3_shift_model(int16_t *to, const int16_t *from, uint32_t n)
{
    for (uint32_t k = 0; k < 8u * n; k++) to[k] = from[k];
}

#ifndef __XTENSA__
#define s3_unpack(w, i, q, blocks, factor) ((void)(factor), s3_unpack_model(w, i, q, blocks))
#define s3_dec8(x, y, n, h, shift) s3_dec_model(x, y, n, h, 32, 8, shift)
#undef s3_dec
#define s3_dec s3_dec_model
#define s3_phases s3_phases_model
#define s3_ramp s3_ramp_model
#define s3_shift s3_shift_model
#endif

#endif
