/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * A simulated ESPIQ device behind a UART bridge, on a pseudo terminal. It takes and sends bytes at the speed of the
 * line, understands only its own baud rate and has one RX and one TX stream (PROTOCOL.md). It shares no code with the
 * firmware but espiq_proto. RX samples count up; TX samples are expected to do the same (fake_pattern()).
 */
#ifndef ESPIQ_FAKE_DEVICE_H
#define ESPIQ_FAKE_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t baud;           /* 0: USB, any rate, no limit */
    uint32_t fastest;        /* LINK_BAUD up to this one; 0: not supported */
    uint32_t deaf_at, flaky_at;     /* rates at which the line passes nothing, or loses every fifth RSP */
    uint32_t short_at;       /* a rate at which only frames of up to 256 bytes arrive */
    int boot_ms;             /* > 0: the first byte finds the chip in reset; it prints ROM text and boots this long */
    bool mute;               /* no ESPIQ device: reads and never answers */
    int lose_rsp;            /* every n-th RSP is lost on the line; 0: none */
    uint16_t max_payload;    /* 0: 1024 */
    bool tear;               /* at STOP the last DATA frame of an RX stream loses its second half */
    int lose_cmd;            /* while transmitting every n-th CMD but PING is lost; 0: none */
    uint64_t lose_end;       /* the first DATA frame that ends at this index is lost; 0: none */
} fake_config_t;

typedef struct {
    uint64_t bytes;          /* received at the right rate */
    uint64_t foreign_bytes;  /* received at a wrong one */
    uint32_t bad_frames;     /* discarded: too long, damaged */
    uint32_t longest;        /* payload of a DATA frame */
    uint64_t played, wrong;  /* TX samples received, and those with another value than expected */
    uint64_t underrun, lost, late;   /* late: samples that came behind their time, or beyond the credit */
    uint32_t overrun;        /* bytes the host did not collect in time */
} fake_stats_t;

typedef struct fake fake_t;

fake_t *fake_start(const fake_config_t *cfg);
const char *fake_path(const fake_t *f);
fake_stats_t fake_stats(fake_t *f);
uint32_t fake_baud(fake_t *f);      /* now */
void fake_reset(fake_t *f);         /* the chip restarts, its port stays */
void fake_skip(fake_t *f, uint32_t n);      /* leaves out n samples of the RX stream */
uint64_t fake_frequency(fake_t *f, int sid);
int32_t fake_gain(fake_t *f, int sid);
void fake_stop(fake_t *f);

/* Sample number index in format (enum espiq_format); with CI10 the two samples from an even index on. */
void fake_pattern(uint64_t index, uint8_t format, uint8_t *out);

#endif
