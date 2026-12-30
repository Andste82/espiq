/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * libespiq: host access to ESPIQ devices (PLAN.md 8). Transports (USB bulk, USB CDC, UART), discovery,
 * commands with retries (PROTOCOL.md 4.2), device information, capabilities, settings, RX and TX streams.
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
    ESPIQ_E_VERSION = -5,   /* the firmware speaks another version of the protocol */
    ESPIQ_E_SPACE = -6,     /* a caller buffer was too small */
    ESPIQ_E_BUSY = -7,      /* the port is in use by another ESPIQ program */
    ESPIQ_E_BAUD = -8,      /* the named baud rate is impossible: the port, the line or the device cannot do it */
    ESPIQ_E_ARG = -9,       /* an odd number of samples in CI10 */
};

/* Opens a port and identifies an ESPIQ device on it with PING (PROTOCOL.md 2.3). A
 * stream that an earlier program left running is stopped.
 * port: usb:<serial> of a device on USB bulk, or path or path:baud of a serial port. A UART device is expected at
 * 921600 baud. Then both ends change to the highest rate the bridge and the line can do, or to the named one
 * (PROTOCOL.md 2.4; it resets the settings of the device). On the chip's own USB (VID 303a) the rate has no meaning.
 * Opening a UART port can reset the board; its boot is waited for (2.5 s).
 * port NULL: search the ports of espiq_list_ports() in order; one that stays silent costs less than a second. */
int espiq_open(espiq_dev_t **dev, const char *port);
/* Calls no function of the program any more. Also stops the stream and takes a UART back to 921600 baud, where the
 * next program looks for the device. A program that ends without this call leaves the device at its rate until a
 * reset. */
void espiq_close(espiq_dev_t *dev);

/* Ports that may have an ESPIQ device, without opening them: USB bulk, then Espressif's own serial port (303a),
 * then the bridges CP210x (10c4:ea60), WCH (1a86) and FTDI (0403:6001, 6014). Returns the number written to paths. */
#define ESPIQ_PORT_LEN 64
int espiq_list_ports(char (*paths)[ESPIQ_PORT_LEN], int max);
/* The open port, as espiq_open() takes it: with the baud rate if it is a UART. */
const char *espiq_port(const espiq_dev_t *dev);
/* Baud rate of a UART, 0 on USB. */
uint32_t espiq_baud(const espiq_dev_t *dev);

/* One command with retries. rsp receives the result bytes (after opcode and status); *status the device status. */
int espiq_command(espiq_dev_t *dev, uint16_t opcode, const void *args, size_t n, uint8_t *rsp, size_t cap,
                  size_t *rsp_len, uint16_t *status);

/* GET_INFO: the device and what it can do, as items (PROTOCOL.md 5.2); at most 1020 bytes. Checks the version of the
 * protocol. */
int espiq_get_info(espiq_dev_t *dev, uint8_t *items, size_t cap, size_t *len);

/* Text the device reports, for display. Optional. */
typedef void (*espiq_log_fn)(void *ctx, uint8_t level, const char *text);
void espiq_set_log_handler(espiq_dev_t *dev, espiq_log_fn fn, void *ctx);

/* SET with setting items (PROTOCOL.md 5.4), or none. items receives all effective settings. */
int espiq_set(espiq_dev_t *dev, const uint8_t *set_items, size_t n, uint8_t *items, size_t cap, size_t *len,
              uint16_t *status);

/* Stops the stream that runs, if any. Its last samples and its final report still have to be received. */
int espiq_stop(espiq_dev_t *dev, uint16_t *status);

/* ---------- RX streams (one at a time) ---------- */

/* What the last SINFO said, plus the host's own accounting. */
typedef struct {
    uint8_t state;           /* enum espiq_state */
    uint8_t format;          /* enum espiq_format, read at the start as the rate */
    uint32_t rate_num, rate_den;
    uint64_t freq_hz;
    int32_t gain_cdb;
    uint64_t next;           /* expected index of the next sample */
    uint64_t received, gaps; /* samples received; samples missing between received frames */
    uint32_t bad_frames;     /* index below the expected one, or a length that is no whole sample */
} espiq_rx_status_t;

/* Samples in device format, in order; index counts from the stream start. A gap shows as a jump of index. */
typedef void (*espiq_samples_fn)(void *ctx, uint64_t index, const void *samples, uint32_t n);

/* Receives count samples (0 = until stopped). They arrive through fn during this and every later library call. */
int espiq_rx_start(espiq_dev_t *dev, uint64_t count, espiq_samples_fn fn, void *ctx, uint16_t *status);

/* Receives for up to timeout_ms, or until the stream has ended. */
int espiq_rx_poll(espiq_dev_t *dev, int timeout_ms);
/* True from espiq_rx_start() until the device reported the end of the stream. */
bool espiq_rx_active(const espiq_dev_t *dev);
const espiq_rx_status_t *espiq_rx_status(const espiq_dev_t *dev);

/* n samples in CI10 (PROTOCOL.md 5.5), an even number, to 16 bits times 32: with the scale of the device's CI16. */
void espiq_ci10_unpack(const void *in, uint32_t n, int16_t *iq);
/* The reverse, rounded. */
void espiq_ci10_pack(const int16_t *iq, uint32_t n, void *out);

/* ---------- TX streams (one at a time, never together with RX) ---------- */

/* What the last TXSTAT said (PROTOCOL.md 7.2), plus the host's position. */
typedef struct {
    uint8_t state;           /* enum espiq_state */
    uint8_t format;          /* enum espiq_format, read at the start */
    uint64_t play, credit;
    uint64_t underrun, lost;
    uint64_t sent;           /* index of the next sample to send */
} espiq_tx_status_t;

typedef struct {
    uint64_t count;          /* length of a loop; continuous: 0 = until stopped */
    uint32_t prebuf;         /* samples before the output begins, 0 = as many as fit */
    uint32_t repeat;         /* of a loop, 0 = until stopped */
    uint32_t fill;           /* most samples on their way to the antenna, for a short delay; 0 = as many as fit */
} espiq_tx_start_t;

/* Switches the transmitter on and waits for the first report. A second TX or RX stream must not run. */
int espiq_tx_start(espiq_dev_t *dev, const espiq_tx_start_t *start, uint16_t *status);

/* Sends the next n samples in device format as the device has room for them, for up to timeout_ms. Returns the number
 * sent, which is less when the time is up or the stream has ended, or a negative ESPIQ_E_* code. After an
 * underrun sent jumps ahead: the samples go on after a gap of silence. Calls with 16 KiB or more use USB best;
 * the fastest profiles need that. In CI10 n is even. */
long espiq_tx_write(espiq_dev_t *dev, const void *samples, uint32_t n, int timeout_ms);
/* Samples in the longest frame. Writes of a multiple of it leave no short frames, which a fast stream cannot afford. */
uint32_t espiq_tx_frame_samples(const espiq_dev_t *dev, uint8_t format);

/* Receives reports for up to timeout_ms, or until the stream has ended. This also keeps the stream alive: the device
 * switches off when it hears nothing for 500 ms. */
int espiq_tx_poll(espiq_dev_t *dev, int timeout_ms);
bool espiq_tx_active(const espiq_dev_t *dev);
const espiq_tx_status_t *espiq_tx_status(const espiq_dev_t *dev);

const char *espiq_status_name(uint16_t status);

#ifdef __cplusplus
}
#endif

#endif
