/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The BitScrambler as a helper of the first filter: it adds raw words in pairs (espiq/dsp.h) while the CPU works
 * on others. Usable with interrupts masked. C5 §8.3. */
#ifndef ESPIQ_C5_PACK_H
#define ESPIQ_C5_PACK_H

#include <stdbool.h>
#include <stdint.h>

/* Allocates the DMA channels. false: go on without, everything else works. */
bool c5_pack_init(void);
/* Starts n raw words, an even number, from position pos of the ring. dst needs room for n / 2 + 1 words and gets n / 2
 * pairs from dst[1] on. Both stay in use until c5_pack_ready() == n or c5_pack_stop(). */
void c5_pack_start(const uint32_t *ring, uint32_t ring_words, uint32_t pos, uint32_t n, uint32_t *dst);
/* Raw words finished so far; an even number. */
uint32_t c5_pack_ready(void);
void c5_pack_stop(void);

#endif
