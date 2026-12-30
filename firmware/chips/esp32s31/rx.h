/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The continuous receiver of the ESP32-S31 between its two sides: rx.c in the control task on core 1, rx_loop.c on
 * core 0 (PLAN.md 10.1). They share the two rings and a few volatile words. Three ways of a sample:
 *   native rate          core 0 packs into blocks, with ci10 two for each half of the ring
 *   333 kSa/s and less   core 0 filters into blocks, with the chain of espiq_dsp
 *   between them         core 0 fills s31_rx_ring, core 1 filters into blocks (rx_filter.c)
 */
#ifndef ESPIQ_S31_RX_H
#define ESPIQ_S31_RX_H

#include "espiq/dsp.h"
#include "espiq/hal.h"
#include "espiq/spsc.h"
#include "halfband.h"
#include "tx.h"

#define S31_SETTLE_US 1000u            /* after a change of the filter, the gain or the frequency */

/* Settings of a stream; written before the loop starts. */
typedef struct {
    uint32_t ctrl;                     /* of the dump engine, with the ring of the rotation */
    uint32_t mode;                     /* S31_DUMP_MODE_REG */
    uint32_t cycles;                   /* CPU cycles per raw sample: exact, both clocks come from one crystal */
    bool ring;                         /* core 1 filters */
    bool ten;                          /* ci10 */
    uint32_t decimation;               /* of the filter on core 0; 1: none */
    uint32_t frame;                    /* samples per block with a filter */
    uint32_t bytes;                    /* per sample */
} s31_rx_cfg_t;
extern s31_rx_cfg_t s31_rx_cfg;

/* Empty blocks for the loop, 13 ms at 20 MSa/s, and full ones for the control task. */
#define S31_RX_EMPTY  32u
#define S31_RX_FULL   64u
extern espiq_rx_chain_t s31_rx_chain; /* the filter; the loop's while it runs */
extern espiq_spsc_t s31_rx_empty, s31_rx_full;

extern volatile bool s31_rx_end;       /* the loop shall end */
extern volatile uint32_t s31_rx_holds; /* number of hold(), odd: the receiver is being tuned. The control task writes */
extern volatile uint32_t s31_rx_paused;      /* the loop: last odd number for which the RF-SRAM belongs to the CPU */
extern volatile uint32_t s31_rx_overruns;    /* the loop */
extern volatile bool s31_rx_failed;    /* the loop: the engine stands still */
extern espiq_rx_stats_t s31_rx_stats;  /* the loop; read after the stream */

/* Raw samples for the filter on core 1, times 64, I and Q with 16 bits, the odd and the even ones apart. They lie in
 * the buffers of the transmitter, which never runs at the same time. In front of each part is room for the history of
 * the filter, which core 1 fills. */
#define S31_RX_HALVES 2u
#define S31_RX_PAST   S31_HB_SHARP_PAST
typedef struct {
    struct { uint32_t index; uint16_t number; } half[S31_RX_HALVES];     /* raw index, hold() */
    _Atomic uint32_t head, tail;       /* core 0 fills, core 1 empties */
} s31_rx_ring_t;
extern s31_rx_ring_t s31_rx_ring;
_Static_assert(sizeof s31_tx.buffer + S31_TX_MORE >= S31_RX_HALVES * (S31_HALF + 2u * S31_RX_PAST) * 4u, "the ring");
/* The first new sample of a part, part 0: the odd ones. */
static inline __attribute__((always_inline)) uint32_t *s31_rx_part(uint32_t half, uint32_t part)
{
    return (uint32_t *)(void *)s31_tx.buffer + (2u * half + part) * (S31_HALF / 2u + S31_RX_PAST) + S31_RX_PAST;
}

#define S31_RX_STAGES 4u
void s31_rx_filter_start(uint32_t halfbands, uint32_t frame_samples, uint8_t format);
espiq_block_t *s31_rx_filter_take(void);
espiq_block_t *s31_rx_filter_reclaim(void);

void s31_rx_loop(void);                /* one stream, on core 0 */

#endif
