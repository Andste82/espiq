/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter between its two sides: tx.c in the control task on core 0, tx_loop.c on core 1.
 *
 *   blocks of the transport -> level -> ring of samples | FIR, 6 to 80 points per sample -> straight lines -> bank
 *   -> playback, 40 MSa/s */
#ifndef ESPIQ_S3_TX_H
#define ESPIQ_S3_TX_H

#include <stdatomic.h>

#include "espiq/hal.h"

#define S3_TX_TAPS       16u           /* per point */
#define S3_TX_UP_MAX     80u
#define S3_TX_N_MAX      66u
#define S3_TX_RING       1024u         /* samples, 3 ms or more; a power of two */
#define S3_TX_SCALE      64            /* points and samples of the ring are raw times this */
/* Around every border of the ring both banks hold the same words. */
#define S3_TX_BEFORE     24u
#define S3_TX_BEHIND     40u
#define S3_TX_OVERLAP    (S3_TX_BEFORE + S3_TX_BEHIND)

typedef struct {
    const int16_t *points;             /* S3_TX_TAPS coefficients for each of up points, the oldest sample first */
    uint16_t up, line;                 /* points per sample, words per point */
    uint16_t n;                        /* samples per turn */
} s3_tx_filter_t;

typedef struct {
    _Alignas(16) int16_t points[S3_TX_UP_MAX * S3_TX_TAPS];
    _Alignas(16) int16_t line[32];                                   /* s3_ramp_table() */
    _Alignas(16) int16_t in[2][S3_TX_TAPS + S3_TX_N_MAX + 14u];      /* history, then the turn */
    _Alignas(16) int16_t curve[2u * (S3_TX_UP_MAX + 1u)];            /* I, Q of each point */
    int16_t ring[2][S3_TX_RING];
    uint32_t shared[S3_TX_OVERLAP];    /* the words around the last border */
} s3_tx_work_t;

/* Written before core 1 starts. */
extern uint32_t s3_tx_up, s3_tx_line, s3_tx_n;
/* A loop that ends by itself: words in the buffer, and words until the end. */
extern uint32_t s3_tx_words;
extern uint64_t s3_tx_length;
extern bool s3_tx_fast;                /* 80 MSa/s */
/* The bank a loop plays from. While core 1 counts the repeats, only it changes the bank, on request; it takes the
 * request back afterwards. */
extern _Atomic uint32_t s3_tx_bank;
extern _Atomic bool s3_tx_swap;

/* Free running. Core 0 fills, core 1 takes; every turn of it is a beat. */
extern _Atomic uint32_t s3_tx_filled, s3_tx_taken, s3_tx_beat;
extern espiq_tx_stats_t s3_tx_stats;   /* core 1 */

void s3_tx_loop(void);                 /* both for s3_core1_run() */
void s3_tx_repeat(void);
/* Goes round a few zero words of this bank: without playback the word played last stays on the air as a carrier
 * (§10.2). */
void s3_tx_silence(uint32_t bank);

#endif
