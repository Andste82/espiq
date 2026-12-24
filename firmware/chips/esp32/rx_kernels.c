/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * See rx_kernels.h. The file lies in RAM completely (linker.lf). */
#include "rx_kernels.h"

#include "e32.h"

#ifdef __XTENSA__
/* Two words in 12 cycles and a share of the bank's 1.25 per load. sw, tw: sum and sum of sums of the whole words; si,
 * ti: of their I fields alone. tw and ti begin with what is known of the output. Every word is loaded early enough that
 * no instruction waits for it. */
#define FIRST                                                                                                          \
    "l32i %[a], %[p], 0\n l32i %[b], %[p], 4\n xor %[a], %[a], %[flip]\n extui %[si], %[a], 10, 10\n"                  \
    "xor %[b], %[b], %[flip]\n add %[sw], %[a], %[b]\n l32i %[a], %[p], 8\n extui %[t], %[b], 10, 10\n"                \
    "add %[si], %[si], %[t]\n add %[tw], %[kw], %[sw]\n add %[ti], %[ki], %[si]\n"
#define PAIR(second, next)                                                                                             \
    "l32i %[b], %[p], " second "\n xor %[a], %[a], %[flip]\n add %[sw], %[sw], %[a]\n extui %[t], %[a], 10, 10\n"      \
    next "xor %[b], %[b], %[flip]\n add %[si], %[si], %[t]\n extui %[t], %[b], 10, 10\n add %[sw], %[sw], %[b]\n"      \
    "add %[si], %[si], %[t]\n add %[tw], %[tw], %[sw]\n add %[ti], %[ti], %[si]\n"
#define NEXT(offset) "l32i %[a], %[p], " offset "\n"

/* I and Q of a word are filtered together: the whole word is I * 2^10 + Q + (status bits) * 2^20. With the I field
 * filtered on its own as well, whole - I * 2^10 leaves Q in the lowest 17 bits, and everything above them, which is
 * the gain index and the status flags, is cut off: they may change at any time. */
void E32_CORE1 e32_cic16(e32_cic_t *s, const uint32_t *p, uint32_t blocks, int16_t *oi, int16_t *oq)
{
    const uint32_t flip = 0x80200u;          /* two's complement to offset binary, both fields */
    const uint32_t *const end = p + 16u * blocks;
    /* the part of the next output that is known: of the whole word, and of I */
    uint32_t keep_w = (s->i << 10) + s->q, keep_i = s->i;
    do {
        uint32_t a, b, t, sw, tw, si, ti;
        __asm__ volatile(
            FIRST PAIR("12", NEXT("16")) PAIR("20", NEXT("24")) PAIR("28", NEXT("32")) PAIR("36", NEXT("40"))
            PAIR("44", NEXT("48")) PAIR("52", NEXT("56")) PAIR("60", "")
            : [a] "=&a"(a), [b] "=&a"(b), [t] "=&a"(t), [sw] "=&a"(sw), [tw] "=&a"(tw), [si] "=&a"(si), [ti] "=&a"(ti)
            : [p] "a"(p), [flip] "a"(flip), [kw] "a"(keep_w), [ki] "a"(keep_i) : "memory");
        /* t = known part + sum of (8 - k) x(k), s = sum of x(k), x(k) a sum of two words: t - s has the falling weights
         * 7 ... 0, 9 s - t the rising ones 1 ... 8 */
        const uint32_t yi = ti - si, yq = tw - sw - (yi << 10);
        keep_i += si * 9u - ti;
        keep_w += sw * 9u - tw;
        *oi++ = (int16_t)((yi >> 2) - 16384u);
        *oq++ = (int16_t)(((yq >> 2) & 0x7fffu) - 16384u);
        p += 16;
    } while (p != end);
    s->i = keep_i;
    s->q = (keep_w - (keep_i << 10)) & 0x3ffffu;
}
#else
void e32_cic16(e32_cic_t *s, const uint32_t *p, uint32_t blocks, int16_t *oi, int16_t *oq)
{
    e32_cic16_model(s, p, blocks, oi, oq);
}
#endif
