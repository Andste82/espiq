/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The UART transport without its registers: buffers, queues and the rules for them. Host-tested.
 *
 * Two contexts of one core share it. The port's interrupt moves all bytes, in every state of the program: it writes
 * received samples straight into BLOC blocks and sends frames from the buffers the core wrote them into. The control
 * task does everything else and masks the interrupt around each step that touches a pool or a list, so for BLOC both
 * are one context (PLAN.md 6.3). Received frames wait for the task in a queue (samples, as lists of blocks) and in a
 * mailbox (commands, copied).
 *
 * The rate is agreed with the host (PROTOCOL.md 2.4): the line starts at ESPIQ_UL_BAUD, changes on LINK_BAUD, and goes
 * back if nothing valid arrives at the new rate.
 *
 * The port is chips/esp32/uart_driver.c or uhci_driver.c. */
#ifndef ESPIQ_UART_LINK_H
#define ESPIQ_UART_LINK_H

#include "bloc/bloc.h"
#include "espiq/core.h"

#define ESPIQ_UL_BAUD   921600u    /* before any LINK_BAUD: every usual bridge can do it */
/* Memory of one block of the pool: 512 bytes of samples, the room in front of them and a CRC. */
#define ESPIQ_UL_BLOCK  BLOC_BLOCK_STRIDE((sizeof(void *) > 4 ? 24u : 16u) + 512u + 4u)

typedef struct {
    uint32_t queue_max;        /* most bytes waiting for the line */
    uint32_t no_buffer;        /* DATA or a report found no buffer */
    uint32_t frames_lost;      /* received frames the task was too slow for */
    uint32_t cut_failed;       /* a buffer was still in use when the pool had to be cut: an error in the program */
} espiq_ul_stats_t;
extern espiq_ul_stats_t espiq_ul_stats;

/* ---------- from the port, defined by the chip's driver (or a test) ---------- */
void espiq_ul_port_send(void);     /* frames are waiting: let the interrupt fetch them. Called with it masked */
void espiq_ul_port_wake(void);     /* a frame is ready for the task. Called from the interrupt */
void espiq_ul_port_pause(void);    /* 100 us; the interrupt works meanwhile */
void espiq_ul_port_baud(uint32_t baud);     /* the last byte leaves at the old rate. Called with the interrupt masked */

/* ---------- in the port's interrupt ---------- */
/* Where the next received bytes belong and how many fit there, at least 1; then that n of them are there. */
size_t espiq_ul_room(uint8_t **dst);
void espiq_ul_got(size_t n);
/* The next bytes to send, NULL if there are none; then that n of them are on their way. */
const uint8_t *espiq_ul_next(uint32_t *n);
void espiq_ul_sent(uint32_t n);

/* ---------- in the control task ---------- */
/* mem: the pool for samples, 8-byte aligned, of ESPIQ_UL_BLOCK units. spill: a second one for when it is empty, or
 * NULL. Sets the port to ESPIQ_UL_BAUD. */
bool espiq_ul_init(espiq_core_t *core, void *mem, size_t size, void *spill, size_t spill_size);
/* Sends what waits and gives all memory back. The port may stop then, and init() starts it again. */
void espiq_ul_end(void);
extern const espiq_out_t espiq_ul_frames;
void espiq_ul_hooks(espiq_hooks_t *h);      /* all but service, receive and tx_receive */
bool espiq_ul_dispatch(void);               /* hands what has arrived to the core; false: nothing was there */
void espiq_ul_silence(void);                /* the line has been silent for 10 ms (PROTOCOL.md 3.3 step 4) */
void espiq_ul_rest(void);                   /* outside a stream: changes the rate, restores the ordinary cut of the pool */
/* The port has moved to another host while no stream ran: everything on its way is dropped, the line starts anew.
 * between() is called with the interrupt masked when nothing is in use any more. */
void espiq_ul_restart(void (*between)(void));

#endif
