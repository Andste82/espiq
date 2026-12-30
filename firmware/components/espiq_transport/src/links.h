/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Two links of one chip (two_links.c). One of them is in use. */
#ifndef ESPIQ_LINKS_H
#define ESPIQ_LINKS_H

#include "espiq/transport.h"

#define ESPIQ_USJ_PAYLOAD 2048u      /* the largest one on USB Full-Speed (PROTOCOL.md 3.4) */

typedef struct {
    espiq_transport_t transport;     /* start() is called each time the link comes into use */
    espiq_err_t (*open)(void);       /* once, for the second link: from then on overhear() works */
    void (*stop)(void);              /* sends what waits, gives all memory back; overhear() works again */
    size_t (*overhear)(uint8_t *buf, size_t cap);      /* bytes that arrived while the link is not in use */
} espiq_link_t;

/* The pair, the link after a reset first. Defined together with espiq_transport by ESPIQ_TWO_LINKS() in the driver of
 * the second link; the last three values are those of the first one's transport. */
extern const espiq_link_t *const espiq_links[2];
#define ESPIQ_TWO_LINKS(first, second, payload, to_host, output)                                                       \
    const espiq_link_t *const espiq_links[2] = {&(first), &(second)};                                                  \
    const espiq_transport_t espiq_transport = {                                                                        \
        .max_payload = payload, .rx_payload = to_host, .out = &(output), .start = espiq_two_start,                     \
        .hooks = espiq_two_hooks, .wait = espiq_two_wait, .report = espiq_two_report}
espiq_err_t espiq_two_start(espiq_core_t *c);
void espiq_two_hooks(espiq_hooks_t *h);
void espiq_two_wait(uint32_t ms);
void espiq_two_report(char *line, size_t cap);

/* usj_driver.c */
extern const espiq_link_t espiq_usj_link;
extern const espiq_out_t espiq_usj_out;

/* The memory for frames, used by whichever link is in use. fast is internal RAM. */
typedef struct {
    uint8_t *fast, *spill;
    size_t fast_bytes, spill_bytes;
} espiq_link_memory_t;
espiq_link_memory_t espiq_usj_memory(void);

#endif
