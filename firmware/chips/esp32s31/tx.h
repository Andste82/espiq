/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The transmitter of the ESP32-S31 between its two sides: tx.c in the control task on core 1, tx_loop.c on core 0
 * (PLAN.md 10.1). The control task copies the samples from PSRAM into a few buffers in internal RAM: through the cache,
 * which the USB driver empties again and again, the loop would not get them in time (§5.5).
 */
#ifndef ESPIQ_S31_TX_H
#define ESPIQ_S31_TX_H

#include <stdatomic.h>

#include "chip_regs.h"
#include "espiq/hal.h"

#define S31_TX_BUFFERS 4u             /* of one half each: 1.6 ms at 20 MSa/s */

/* A sample to a word of the engine, for one gain: word = i[I] | q[Q]. */
typedef struct { uint32_t i[256], q[256]; } s31_tx_table_t;

typedef struct {
    uint32_t cycles;                   /* CPU cycles per sample: exact, both clocks come from one crystal */
    volatile bool end;                 /* the loop shall end */
    /* stream */
    _Alignas(4) uint8_t buffer[S31_TX_BUFFERS][2u * S31_HALF];         /* ci8 */
    _Atomic uint32_t head, tail;       /* buffers: the control task fills, the loop empties */
    const s31_tx_table_t *_Atomic table;         /* the control task: the one to use */
    const s31_tx_table_t *_Atomic table_used;    /* the loop: the one in use */
    /* repeated loop */
    uint32_t words;
    uint64_t length;                   /* samples until the end */
} s31_tx_run_t;
extern s31_tx_run_t s31_tx;
extern espiq_tx_stats_t s31_tx_stats;  /* the loop; read after the stream */

#define S31_GATE_CYCLES 64u            /* until the CPU can use a group it got back */
static inline __attribute__((always_inline)) void s31_tx_gate(uint32_t owner)
{
    __asm__ volatile("fence rw,rw" ::: "memory");
    reg_write(S31_GATE_REG, owner);
    __asm__ volatile("fence rw,rw" ::: "memory");
}

void s31_tx_mute(void);                /* the engine and the transmitter silent, the gate closed */
void s31_tx_play(uint32_t gate, uint32_t words);
void s31_tx_stream_loop(void);         /* one stream, on core 0 */
void s31_tx_repeat_loop(void);         /* one loop with a number of repeats, on core 0 */

#endif
