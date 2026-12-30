/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The link to the host (PROTOCOL.md 2.1). A build has exactly one transport; the chip's chip_pre.cmake selects the
 * driver, and the driver defines espiq_transport. The program sees nothing else of it.
 *
 * Output frames are BLOC buffers: headroom for the header, the payload, tailroom for the CRC (PLAN.md 6.3). The core
 * writes the payload in place through espiq_out_t; the transport completes and sends it.
 *
 * Context: all functions are called from the control task.
 */
#ifndef ESPIQ_TRANSPORT_H
#define ESPIQ_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espiq/core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t baud;                    /* 0 for USB */
    uint16_t max_payload;             /* the largest DATA frame it takes */
    uint16_t rx_payload;              /* of an RX DATA frame; 0: ESPIQ_RX_BYTES */
    bool log_events;                  /* the device has no other port for text: statistics go out as LOG frames */
    espiq_err_t (*prepare)(void);     /* what has to happen before the chip's radio init; NULL: nothing */
    espiq_err_t (*start)(espiq_core_t *core);   /* after espiq_core_init(), before the first frame */
    const espiq_out_t *out;
    void (*hooks)(espiq_hooks_t *h);  /* fills in all hooks but reboot and now_ms */
    void (*wait)(uint32_t ms);        /* waits at most ms for bytes and hands received frames to the core */
    void (*report)(char *line, size_t cap);     /* one line of statistics, for example about the last stream */
} espiq_transport_t;

extern const espiq_transport_t espiq_transport;

#ifdef __cplusplus
}
#endif

#endif
