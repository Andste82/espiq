/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Serial ports of libespiq: names, USB ids, baud rates and the lines of the auto-reset circuit. Internal header.
 */
#ifndef LIBESPIQ_SERIAL_H
#define LIBESPIQ_SERIAL_H

#include <stdbool.h>
#include <stdint.h>
#include <termios.h>

#define SERIAL_RATES 4

typedef struct {
    char path[256];                 /* without :baud */
    uint16_t vid, pid;              /* 0: not a USB port, or not known */
    bool usb;                       /* the chip's own USB: baud rates mean nothing */
    bool fixed;                     /* the caller named the rate: wanted[0] */
    uint32_t rates[SERIAL_RATES];   /* at which the device may be found, in this order */
    int nrates;
    uint32_t wanted[SERIAL_RATES];  /* to change to, the best first (PROTOCOL.md 2.4) */
    int nwanted;
    struct termios before;          /* settings found by serial_open() */
} serial_port_t;

/* The rates to look for a device at, the most likely one first. */
void serial_search_rates(serial_port_t *p);

/* name: path[:baud]. Does not open the port. Returns 0 or ESPIQ_E_BAUD. */
int serial_describe(serial_port_t *p, const char *name);

/* Opens and locks the port, raw 8N1. Returns the descriptor or a negative ESPIQ_E_* code. */
int serial_open(serial_port_t *p);

/* Sets the rate. ESPIQ_E_BAUD: the port or its bridge cannot do it. */
int serial_set_rate(int fd, uint32_t rate);

/* For a port with an ESPIQ device on it: the bridge passes on what it received without collecting it first. */
void serial_low_latency(const serial_port_t *p, int fd);

/* Closes a port that has no ESPIQ device, with the settings it had before. */
void serial_give_back(const serial_port_t *p, int fd);

#endif
