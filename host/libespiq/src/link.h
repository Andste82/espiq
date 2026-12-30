/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * What libespiq needs from the connection to a device: serial port (serial.c) or USB bulk (usb.c). Internal header.
 */
#ifndef LIBESPIQ_LINK_H
#define LIBESPIQ_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espiq/espiq.h"

typedef struct link link_t;

typedef struct {
    /* Takes up to n bytes and returns how many, 0 if there was no room for timeout_ms, or ESPIQ_E_IO. USB takes all of
     * them or none, as one transfer: hand over whole frames. */
    long (*write)(link_t *l, const uint8_t *p, size_t n, int timeout_ms);
    /* The next received bytes, valid until the next call, and how many; 0 after timeout_ms; ESPIQ_E_IO: the port is
     * gone. */
    long (*read)(link_t *l, const uint8_t **data, int timeout_ms);
    /* Samples come from the device now, or no more. NULL: no difference. */
    void (*receiving)(link_t *l, bool on);
    /* Requests to read that are still open. They slow down the other direction. NULL: no difference. */
    unsigned (*open_requests)(const link_t *l);
    void (*drop_output)(link_t *l);      /* what the device has not taken yet */
    void (*close)(link_t *l);
} link_ops_t;

struct link {
    const link_ops_t *ops;               /* NULL: not open */
    int fd;                              /* serial port */
    uint8_t chunk[4096];
    struct usb_link *usb;                /* USB bulk */
};

/* USB bulk (PROTOCOL.md 2.1, 2.2). A port is called usb:<serial>. Without libusb there are none. */
#define USB_PORT_PREFIX "usb:"
#ifdef ESPIQ_HAVE_LIBUSB
int usb_list(char (*paths)[ESPIQ_PORT_LEN], int max);
int usb_link_open(link_t *l, const char *name);     /* 0 or a negative ESPIQ_E_* code */
#else
static inline int usb_list(char (*paths)[ESPIQ_PORT_LEN], int max) { (void)paths; (void)max; return 0; }
static inline int usb_link_open(link_t *l, const char *name) { (void)l; (void)name; return ESPIQ_E_IO; }
#endif

#endif
