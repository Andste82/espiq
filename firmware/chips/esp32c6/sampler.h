/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The sampler (C6 §8.2): the copy unit REGDMA reads the running sums of the IQ estimator in an endless chain, without
 * the CPU. Nothing sets its pace, so every group of readings begins with the time.
 *
 * Every C6_SEGMENT groups the estimator starts again from 0, because it counts 32768 inputs at most.
 */
#ifndef ESPIQ_C6_SAMPLER_H
#define ESPIQ_C6_SAMPLER_H

#include "chip_regs.h"
#include "espiq/hal.h"

#define C6_READINGS      7u           /* per group */
#define C6_GROUPS        1024u        /* in the ring: 5 ms */
#define C6_SEGMENT       64u          /* groups between two restarts; 50 176 of 65 536 cycles, the rest for delays */
#define C6_GROUP_CYCLES  784u         /* undisturbed; the CPU's own register accesses slow the chain down */
#define C6_READING_CYCLES 96u         /* from one reading of a group to the next, undisturbed */
#define C6_TIME_NONE     0xffffffffu  /* this group is not written yet */

typedef struct { int32_t i, q; } c6_sum_t;
typedef struct {
    volatile uint32_t time;           /* CPU cycles modulo 2^16, a constant time before the first reading */
    uint32_t unused;
    c6_sum_t sum[C6_READINGS];
} c6_group_t;

#define C6_RING ((c6_group_t *)C6_BLOCK1_START)
#define C6_RING_END (C6_RING + C6_GROUPS)

void c6_sampler_init(void);           /* builds the chain; the estimator and the timer run */
/* Starts with group 0 of an empty ring, a new segment. Returns the time of group 0 as espiq_cycles(). */
uint32_t c6_sampler_start(void);
void c6_sampler_stop(void);           /* the PHY may use the estimator */
void c6_sampler_deinit(void);

#endif
