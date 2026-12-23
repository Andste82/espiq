/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The BitScrambler as a helper of the first filter: it turns raw words into packed ones (espiq/dsp.h) while the CPU
 * works on others. Usable with interrupts masked. C5 §8.3. */
#ifndef ESPIQ_C5_PACK_H
#define ESPIQ_C5_PACK_H

#include <stdbool.h>
#include <stdint.h>

/* Allocates the DMA channels. false: go on without, everything else works. */
bool c5_pack_init(void);
/* Starts n words from position pos of the ring to dst. Both stay in use until c5_pack_ready() == n or c5_pack_stop(). */
void c5_pack_start(const uint32_t *ring, uint32_t ring_words, uint32_t pos, uint32_t n, uint32_t *dst);
/* Words finished so far, counted from dst. */
uint32_t c5_pack_ready(void);
void c5_pack_stop(void);

#endif
