/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Transports (PROTOCOL.md 2.1). Phase 0: USB-Serial/JTAG in driver mode (interrupts on, IDF ring buffers), used by
 * the control task while no stream runs. The polled mode for streams (PLAN.md 6.2, C5 §9.3) follows in phase 1.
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
    uint32_t pool_empty;
    uint32_t alloc_cycles_max; /* BLOC alloc + release, for PLAN.md phase 0 timing */
} espiq_usj_stats_t;

/* Installs the driver and the control frame pool. Call once at boot, after the chip's radio init. */
espiq_err_t espiq_usj_init(void);

/* Reads up to n bytes; waits at most timeout_ms. Returns the count (0 on timeout). */
size_t espiq_usj_read(uint8_t *buf, size_t n, uint32_t timeout_ms);

/* The frame output for espiq_core. */
const espiq_out_t *espiq_usj_out(void);

const espiq_usj_stats_t *espiq_usj_stats(void);

#ifdef __cplusplus
}
#endif

#endif
