/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Transports (PROTOCOL.md 2.1). USB-Serial/JTAG has two modes: driver mode (interrupts on, IDF ring buffers) while no
 * continuous stream runs, and polled mode (interrupts masked, FIFOs accessed directly) inside one (PLAN.md 6.2,
 * C5 §9.3).
 *
 * Output frames are BLOC buffers: 8 bytes of headroom for the header, the payload, 4 bytes of tailroom for the CRC
 * (PLAN.md 6.3). The core writes the payload in place through espiq_out_t; the transport completes and sends it.
 */
#ifndef ESPIQ_TRANSPORT_H
#define ESPIQ_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#include "espiq/core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Largest payload sent and accepted (INFO_MAX_PAYLOAD) on USB Full-Speed (PROTOCOL.md 3.4). */
#define ESPIQ_USJ_MAX_PAYLOAD 2048u

typedef struct {
    uint32_t frames_out;
    uint32_t bytes_out;
    uint32_t write_timeouts;   /* nobody read for too long; the frame was given up */
    uint32_t pool_empty;       /* no buffer was free: DATA in a stream is dropped then */
    uint32_t queue_max;        /* polled mode: most bytes waiting */
    uint32_t alloc_cycles_max; /* BLOC alloc + release, for PLAN.md phase 0 timing */
} espiq_usj_stats_t;

/* Installs the driver and the control frame pool. Call once at boot, after the chip's radio init. */
espiq_err_t espiq_usj_init(void);

/* Reads up to n bytes; waits at most timeout_ms. Returns the count (0 on timeout). */
size_t espiq_usj_read(uint8_t *buf, size_t n, uint32_t timeout_ms);

/* Polled mode. enter() waits for the driver to finish sending and masks interrupts; leave() sends what is queued (at
 * most 0.5 s) and unmasks. In between: espiq_usj_read() never waits, output frames wait in the buffers they were written
 * into, cut for DATA payloads of data_payload bytes, and espiq_usj_service() moves up to one 64-byte packet to the FIFO
 * (≈ 25 cycles per byte). */
void espiq_usj_enter_polled(uint32_t data_payload);
void espiq_usj_leave_polled(void);
void espiq_usj_polled_interrupts(bool on);   /* a window with interrupts on; the driver may receive bytes in it */
void espiq_usj_service(void);

/* Polled mode for transmit streams: like above, but only this port's interrupts are off. tx_receive() reads one packet
 * from the FIFO, the samples of a DATA frame straight into the blocks the core keeps. rx is the program's frame
 * receiver, core its core. */
void espiq_usj_enter_tx(espiq_rx_t *rx, espiq_core_t *core);
void espiq_usj_leave_tx(void);
void espiq_usj_tx_relay(void);      /* from the output's interrupt: USB must not wait for a long one */
void espiq_usj_tx_receive(void);
espiq_block_t *espiq_usj_block_alloc(uint32_t *cap);
void espiq_usj_block_release(espiq_block_t *b);

/* The frame output for espiq_core. */
const espiq_out_t *espiq_usj_out(void);

const espiq_usj_stats_t *espiq_usj_stats(void);

#ifdef __cplusplus
}
#endif

#endif
