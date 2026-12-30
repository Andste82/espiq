/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The continuous receiver of the ESP32-S31 between its two sides: rx.c in the control task on core 1, rx_loop.c on
 * core 0 (PLAN.md 10.1). They share the two rings and a few volatile words.
 */
#ifndef ESPIQ_S31_RX_H
#define ESPIQ_S31_RX_H

#include "espiq/dsp.h"
#include "espiq/hal.h"
#include "espiq/spsc.h"

#define S31_SETTLE_US 1000u            /* after a change of the filter, the gain or the frequency */

/* Settings of a stream; written before the loop starts. */
typedef struct {
    uint32_t ctrl;                     /* of the dump engine, with the ring of the rotation */
    uint32_t mode;                     /* S31_DUMP_MODE_REG */
    uint32_t cycles;                   /* CPU cycles per raw sample: exact, both clocks come from one crystal */
    uint32_t decimation;               /* raw samples per sample; 1: no filter, ci8 */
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

void s31_rx_loop(void);                /* one stream, on core 0 */

#endif
