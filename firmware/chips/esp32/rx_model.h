/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * What the kernels of rx_kernels.h compute, in plain C: the reference for the self test on the chip, and the kernels
 * themselves in the host tests.
 */
#ifndef ESPIQ_E32_RX_MODEL_H
#define ESPIQ_E32_RX_MODEL_H

#include <stdint.h>

typedef struct { uint32_t i, q; } e32_cic_t;       /* the part of the next output that is already known */

/* 16 words to one: the sums of two neighbours, then a CIC2 with R = 8. The 32 words of an output have the weights 1, 1,
 * 2, 2 ... 8, 8, 7, 7 ... 0, 0, together 128. It is computed in offset binary; the two lowest bits of the 17 are cut
 * off: raw * 32. */
static inline void e32_cic16_model(e32_cic_t *s, const uint32_t *p, uint32_t blocks, int16_t *oi, int16_t *oq)
{
    for (; blocks; blocks--, p += 16) {
        uint32_t i = s->i, q = s->q;
        s->i = s->q = 0;
        for (uint32_t k = 0; k < 16; k++) {
            const uint32_t xi = (p[k] >> 10 & 1023u) ^ 512u, xq = (p[k] & 1023u) ^ 512u;
            i += (7u - k / 2u) * xi;
            q += (7u - k / 2u) * xq;
            s->i += (k / 2u + 1u) * xi;
            s->q += (k / 2u + 1u) * xq;
        }
        *oi++ = (int16_t)((int32_t)(i >> 2) - 16384);
        *oq++ = (int16_t)((int32_t)(q >> 2) - 16384);
    }
}

/* Sum of x[k] * h[k + 1] over 4 * quads taps, exact, then shifted down. */
static inline int32_t e32_fir_model(const int16_t *x, const int16_t *h, uint32_t quads, uint32_t shift)
{
    int64_t sum = 0;
    for (uint32_t k = 0; k < 4u * quads; k++) sum += (int32_t)x[k] * h[k + 1u];
    return (int32_t)(sum >> shift);
}

#endif
