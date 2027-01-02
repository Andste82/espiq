/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The continuous receiver between its two sides: rx.c in the control task on core 0, rx_loop.c on core 1. They share
 * the two rings, a few volatile words and, only while no stream runs, everything else. */
#ifndef ESPIQ_S3_RX_H
#define ESPIQ_S3_RX_H

#include "espiq/hal.h"
#include "espiq/spsc.h"

#define S3_RX_TURN       8192u         /* raw words per exchange of the banks: 0.512 ms */
#define S3_RX_FIRST_TAPS 32u
#define S3_RX_FIRST_D    8u
#define S3_RX_MID        (S3_RX_TURN / S3_RX_FIRST_D)      /* samples into the last filter per turn */
#define S3_RX_TAPS_MAX   1920u         /* of the last filter */
#define S3_RX_D_MIN      4u

/* The last filter: the first half of its coefficients, in flash. They add up to 2^log2.
 * taps is a multiple of 8. */
typedef struct {
    const int16_t *half;
    uint16_t taps, d;
    uint8_t log2;
} s3_rx_fir_t;

/* Settings of a stream; written before core 1 starts. */
typedef struct {
    uint32_t taps, d, shift;
    uint32_t frame_samples;
    bool ci8;
} s3_rx_cfg_t;
extern s3_rx_cfg_t s3_rx_cfg;

/* The buffers of core 1, in s3_work. Kernels read whole vectors, up to 16 samples behind the last window. */
typedef struct {
    _Alignas(16) int16_t last[S3_RX_TAPS_MAX];
    _Alignas(16) int16_t first[S3_RX_FIRST_TAPS];
    _Alignas(16) int16_t unity[8];                           /* for s3_unpack() */
    _Alignas(16) int16_t mid[2][S3_RX_TAPS_MAX + S3_RX_MID + 16u];       /* history, then the turn */
    _Alignas(16) int16_t out[2][S3_RX_MID / S3_RX_D_MIN + 8u];
    _Alignas(16) int16_t raw[2][288];
} s3_rx_work_t;

/* Empty blocks for core 1 and full ones for core 0. If core 0 pauses, all empty ones and the open one become full. */
#define S3_RX_EMPTY      32u
#define S3_RX_FULL       64u
extern espiq_spsc_t s3_rx_empty, s3_rx_full;
extern espiq_block_t *s3_rx_open;      /* the block being filled; core 0: only after the loop has ended */

extern volatile uint32_t s3_rx_holds;  /* number of hold(), odd: the receiver is being tuned. Core 0 writes */
extern volatile uint32_t s3_rx_overruns;     /* core 1 writes */
extern volatile bool s3_rx_failed;     /* core 1: the capture engine stands still, the loop has ended */
extern espiq_rx_stats_t s3_rx_stats;   /* core 1; read after the stream */

void s3_rx_loop(void);                 /* for s3_core1_run() */

#endif
