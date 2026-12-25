/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The continuous receiver of the ESP32 between its two sides: rx.c in the control task on core 0, rx_loop.c on core 1.
 * They share the two rings, a few volatile words and, only while no stream runs, everything else.
 */
#ifndef ESPIQ_E32_RX_H
#define ESPIQ_E32_RX_H

#include "espiq/hal.h"
#include "espiq/spsc.h"

#define E32_CIC_R        16u           /* raw words per output of the CIC */
#define E32_TURN_WORDS   8064u         /* raw words per exchange of the banks (§3.3) */
#define E32_TURN_CIC     (E32_TURN_WORDS / E32_CIC_R)
#define E32_WORD_CYCLES  15u           /* 240 MHz / 16 MSa/s, from one PLL: exact */
#define E32_TAPS_MAX     240u          /* of each filter */
#define E32_LAST_MAX     126u          /* samples per turn into the last of two filters */

/* A FIR with a decimation: its first half, in flash. taps is a multiple of 4. All of them add up
 * to 2^16. */
typedef struct {
    const int16_t *half;
    uint16_t taps, d;
} e32_rx_fir_t;

/* The rate is reached in one or two steps. The first filter only has to keep the band free of what folds into it at its
 * own output rate, so it is short; the last one makes the steep edge at a low rate, where a tap costs little. */
typedef struct {
    uint32_t rate_num, rate_den;
    e32_rx_fir_t first;                /* taps 0: there is none. d divides E32_TURN_CIC */
    e32_rx_fir_t last;
    uint8_t dc_log2;                   /* the DC removal follows the mean of 2^dc_log2 samples */
} e32_rx_filter_t;

/* Settings of a stream; written before core 1 starts. */
typedef struct {
    uint32_t first_taps, first_d;      /* 0, 1: no first filter */
    uint32_t taps, d;                  /* the last one */
    uint32_t turn;                     /* samples into the last one per turn */
    uint32_t dc_log2;
    uint32_t frame_samples;
    bool ci8;
} e32_rx_cfg_t;
extern e32_rx_cfg_t e32_rx_cfg;

/* The coefficients for MAC16, which loads aligned pairs of samples: [0] for windows that begin at an even sample, [1]
 * for odd ones, where the window begins one sample earlier and the coefficients move by one. Entry 0 is not used, see
 * e32_fir(); behind the last one zeros are loaded, but not used. */
#define E32_COEF_LEN     (E32_TAPS_MAX + 8u)
extern int16_t e32_rx_first[2][E32_COEF_LEN], e32_rx_last[2][E32_COEF_LEN];
/* Fills both sets from half of a filter. */
void e32_rx_coefs(int16_t set[2][E32_COEF_LEN], const int16_t *half, uint32_t taps);

/* Empty blocks for core 1 and full ones for core 0. If core 0 pauses, all empty ones and the open one become full. */
#define E32_RX_EMPTY     32u
#define E32_RX_FULL      64u
extern espiq_spsc_t e32_rx_empty, e32_rx_full;
extern espiq_block_t *e32_rx_open;     /* the block being filled; core 0: only after the loop has ended */

extern volatile uint32_t e32_rx_holds; /* number of hold(), odd: the receiver is being tuned. Core 0 writes */
extern volatile uint32_t e32_rx_overruns;    /* core 1 writes */
extern volatile bool e32_rx_failed;    /* core 1: the capture engine stands still, the loop has ended */
extern espiq_rx_stats_t e32_rx_stats;  /* core 1; read after the stream */

void e32_rx_loop(void);                /* for e32_core1_run() */

#endif
