/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the S3 chip layer.
 *
 * Core 1 does everything with a deadline: the exchange of the banks and the filters, in both directions, with its own
 * vector unit and its interrupts masked. Core 0 does the rest: control loop, USB, UART, radio settings (PLAN.md 6.2).
 */
#ifndef ESPIQ_S3_H
#define ESPIQ_S3_H

#include "espiq/hal.h"

/* radio.c */
espiq_err_t s3_init(void);
espiq_err_t s3_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
espiq_err_t s3_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
/* Analog filter of the receiver, §7.2: 0 widest ... 63 narrowest. Stays after a retune. */
#define S3_FILTER_STREAM 60u
void s3_set_filter(uint8_t code);
/* The PLL to hz with the transmitter's path on, silent, at the lowest level. */
espiq_err_t s3_transmitter_on(uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
#define S3_TX_STEPS 18u
#define S3_TX_MOST_CDB 4900            /* the highest step over the lowest one (§10.4) */
/* Sets the lowest step that reaches the level, returns what is left for the samples. Also while it transmits. */
int32_t s3_transmitter_level(int32_t cdb);
void s3_receiver_on(void);             /* the transmitter off */

/* core1.c */
bool s3_core1_init(void);
void s3_core1_run(void (*job)(void));  /* core 1 must be free */
bool s3_core1_busy(void);
extern volatile bool s3_core1_stop;    /* the job has to end */
/* Ends the job. If it does not end within the limit, the chip is reset: it may still write into the buffers. */
void s3_core1_join(uint32_t limit_us);

extern const espiq_rx_engine_t s3_rx_engine;
extern const espiq_tx_engine_t s3_tx_engine;
const espiq_caps_t *s3_caps(uint32_t baud);

/* Buffers of core 1, for one direction at a time */
#define S3_WORK_BYTES 20480u
extern _Alignas(16) uint8_t s3_work[S3_WORK_BYTES];

#endif
