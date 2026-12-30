/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The two links of a chip with a USB-Serial/JTAG and a UART (two_links.c). One of them is in use. */
#ifndef ESPIQ_LINKS_H
#define ESPIQ_LINKS_H

#include "espiq/transport.h"

#define ESPIQ_USJ_PAYLOAD 2048u      /* the largest one on USB Full-Speed (PROTOCOL.md 3.4) */

typedef struct {
    espiq_transport_t transport;     /* start() is called each time the link comes into use */
    void (*stop)(void);              /* sends what waits, gives all memory back; from then on overhear() works */
    size_t (*overhear)(uint8_t *buf, size_t cap);      /* bytes that arrived while the link is not in use */
} espiq_link_t;

extern const espiq_link_t espiq_usj_link, espiq_uart_link;
extern const espiq_out_t espiq_usj_out;

espiq_err_t espiq_uart_open(void);   /* once: the port listens */

/* The memory for frames, used by whichever link is in use. fast is internal RAM. */
typedef struct {
    uint8_t *fast, *spill;
    size_t fast_bytes, spill_bytes;
} espiq_link_memory_t;
espiq_link_memory_t espiq_usj_memory(void);

#endif
