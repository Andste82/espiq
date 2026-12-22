/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * libespiq: host access to ESPIQ devices (PLAN.md 8). Phase 0: serial transports (USB CDC, UART), discovery,
 * commands with retries (PROTOCOL.md 4.2), device information and capabilities. Streams follow in phase 2.
 * Uses the firmware's espiq_proto unchanged. One espiq_dev_t per device, used from one thread.
 */
#ifndef LIBESPIQ_H
#define LIBESPIQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espiq/proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct espiq_dev espiq_dev_t;

/* Return values of libespiq calls: 0 or a negative ESPIQ_E_* code. Device status codes are returned separately. */
enum {
    ESPIQ_E_OK = 0,
    ESPIQ_E_IO = -1,        /* the port could not be opened, read or written */
    ESPIQ_E_TIMEOUT = -2,   /* no matching RSP after all retries */
    ESPIQ_E_PROTO = -3,     /* a reply violated the protocol */
    ESPIQ_E_NOTFOUND = -4,  /* no ESPIQ device answered */
    ESPIQ_E_VERSION = -5,   /* another protocol major version */
    ESPIQ_E_SPACE = -6,     /* a caller buffer was too small */
};

/* Opens a serial port and identifies an ESPIQ device on it with PING (PROTOCOL.md 6.1 step 1). port NULL: try the
 * USB ports of known chip families (Espressif VID 0x303a) in order. */
int espiq_open(espiq_dev_t **dev, const char *port);
void espiq_close(espiq_dev_t *dev);
const char *espiq_port(const espiq_dev_t *dev);

/* One command with retries. rsp receives the result bytes (after opcode and status); *status the device status. */
int espiq_command(espiq_dev_t *dev, uint16_t opcode, const void *args, size_t n, uint8_t *rsp, size_t cap,
                  size_t *rsp_len, uint16_t *status);

/* GET_INFO with this host's payload limit; checks the protocol major. items/len: the raw information items. */
int espiq_get_info(espiq_dev_t *dev, uint8_t *items, size_t cap, size_t *len);

/* All GET_CAPS pages concatenated into one item list. */
int espiq_get_caps(espiq_dev_t *dev, uint8_t *items, size_t cap, size_t *len);

/* Event frames seen while waiting for replies (EVT payload), for display. Optional. */
typedef void (*espiq_event_fn)(void *ctx, const uint8_t *payload, size_t len);
void espiq_set_event_handler(espiq_dev_t *dev, espiq_event_fn fn, void *ctx);

const char *espiq_status_name(uint16_t status);

#ifdef __cplusplus
}
#endif

#endif
