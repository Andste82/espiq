/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESPIQ protocol constants. Every number here is defined in docs/PROTOCOL.md; the section is given per group.
 * This header has no dependencies, so firmware and host include the same definitions.
 */
#ifndef ESPIQ_PROTO_H
#define ESPIQ_PROTO_H

#include <stdint.h>

#define ESPIQ_PROTO_MAJOR 1
#define ESPIQ_PROTO_MINOR 0

/* 1: the stream id is the direction */
#define ESPIQ_SID_RX  0u
#define ESPIQ_SID_TX  1u
#define ESPIQ_STREAMS 2u

/* 3.1 frame layout */
#define ESPIQ_SYNC        0xA5u
#define ESPIQ_HDR_LEN     8u
#define ESPIQ_PCRC_LEN    4u
#define ESPIQ_MIN_PAYLOAD 1024u   /* every side accepts this; only DATA may be longer (3.4) */
#define ESPIQ_RX_BYTES    1024u   /* 6.2: payload of an RX DATA frame */
#define ESPIQ_BULK_BYTES  16384u  /* the same over USB bulk */
#define ESPIQ_USB_SUBCLASS 0x45u  /* 2.2: of the vendor-specific interface */
#define ESPIQ_USB_PROTOCOL 0x01u

/* 3.2 kinds */
enum espiq_kind {
    ESPIQ_KIND_CMD = 0x1,
    ESPIQ_KIND_RSP = 0x2,
    ESPIQ_KIND_LOG = 0x3,
    ESPIQ_KIND_DATA = 0x4,
    ESPIQ_KIND_SINFO = 0x5,
    ESPIQ_KIND_TXSTAT = 0x6,
};

/* 4.2 commands */
enum espiq_opcode {
    ESPIQ_OP_PING = 1,
    ESPIQ_OP_GET_INFO = 2,
    ESPIQ_OP_SET = 3,
    ESPIQ_OP_START = 4,
    ESPIQ_OP_STOP = 5,
    ESPIQ_OP_LINK_BAUD = 6,
    ESPIQ_OP_REBOOT = 7,
};
#define ESPIQ_PING_MAX  1020u
#define ESPIQ_START_LEN 21u

/* 4.3 status codes */
enum espiq_status {
    ESPIQ_ST_OK = 0,
    ESPIQ_ST_UNKNOWN = 1,
    ESPIQ_ST_BAD_FRAME = 2,
    ESPIQ_ST_OUT_OF_RANGE = 3,
    ESPIQ_ST_STATE = 4,
    ESPIQ_ST_HW_FAIL = 5,
};

/* 5.1 item scope of the device; streams use their sid */
#define ESPIQ_SCOPE_DEVICE 0xFFu

/* 5.2 information */
enum espiq_info_key {
    ESPIQ_INFO_PROTO = 0x0001,
    ESPIQ_INFO_CHIP = 0x0002,
    ESPIQ_INFO_FW = 0x0003,
    ESPIQ_INFO_SERIAL = 0x0004,
    ESPIQ_INFO_MAX_PAYLOAD = 0x0005,
    ESPIQ_CAP_FREQ_RANGE = 0x0010,
    ESPIQ_CAP_PROFILE = 0x0011,
    ESPIQ_CAP_GAIN = 0x0012,
    ESPIQ_CAP_LEVEL = 0x0013,
};
#define ESPIQ_PROFILE_LEN   19u
#define ESPIQ_LOOP_MULTIPLE 4u    /* 5.3: the length of a loop */

/* 5.4 settings */
enum espiq_set_key {
    ESPIQ_KEY_FREQ = 0x0020,
    ESPIQ_KEY_FREQ_CORR = 0x0021,
    ESPIQ_KEY_PROFILE = 0x0022,
    ESPIQ_KEY_FORMAT = 0x0023,
    ESPIQ_KEY_GAIN_MODE = 0x0024,
    ESPIQ_KEY_GAIN = 0x0025,
};

/* 5.5 sample formats */
enum espiq_format { ESPIQ_FMT_CI16 = 0, ESPIQ_FMT_CI8 = 1, ESPIQ_FMT_CI10 = 2 };
/* The least that is whole: one sample, with CI10 two. */
static inline uint32_t espiq_format_unit(uint8_t format)
{
    return format == ESPIQ_FMT_CI8 ? 2u : format == ESPIQ_FMT_CI10 ? 5u : 4u;
}
static inline uint32_t espiq_format_step(uint8_t format) { return format == ESPIQ_FMT_CI10 ? 2u : 1u; }
static inline uint32_t espiq_format_bytes(uint8_t format, uint32_t samples)
{
    return samples / espiq_format_step(format) * espiq_format_unit(format);
}
static inline uint32_t espiq_format_samples(uint8_t format, uint32_t bytes)
{
    return bytes / espiq_format_unit(format) * espiq_format_step(format);
}

/* 6.1 stream states */
enum espiq_state {
    ESPIQ_STATE_IDLE = 0,
    ESPIQ_STATE_PREBUF = 1,
    ESPIQ_STATE_RUNNING = 2,
    ESPIQ_STATE_ENDED = 3,
    ESPIQ_STATE_FAULT = 4,
    ESPIQ_STATE_SILENT = 5,
};

/* 6.3, 7.2 reports */
#define ESPIQ_SINFO_LEN  28u
#define ESPIQ_TXSTAT_LEN 40u

#endif
