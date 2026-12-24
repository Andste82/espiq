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

/* 3.1 frame layout */
#define ESPIQ_SYNC        0xA5u
#define ESPIQ_HDR_LEN     8u
#define ESPIQ_PCRC_LEN    4u
#define ESPIQ_MIN_PAYLOAD 1024u  /* 3.4: every side accepts this; control payloads never exceed it */
#define ESPIQ_MAX_SID     7u

/* 3.2 kinds */
enum espiq_kind {
    ESPIQ_KIND_CMD = 0x1,
    ESPIQ_KIND_RSP = 0x2,
    ESPIQ_KIND_EVT = 0x3,
    ESPIQ_KIND_DATA = 0x4,
    ESPIQ_KIND_SINFO = 0x5,
    ESPIQ_KIND_TXSTAT = 0x6,
};

/* 4.3 opcodes */
enum espiq_opcode {
    ESPIQ_OP_PING = 0x0001,
    ESPIQ_OP_GET_INFO = 0x0002,
    ESPIQ_OP_GET_CAPS = 0x0003,
    ESPIQ_OP_GET = 0x0010,
    ESPIQ_OP_SET = 0x0011,
    ESPIQ_OP_STREAM_START = 0x0020,
    ESPIQ_OP_STREAM_STOP = 0x0021,
    ESPIQ_OP_CALIBRATE = 0x0030,
    ESPIQ_OP_REBOOT = 0x0040,
    ESPIQ_OP_LINK_BAUD = 0x0041,
    ESPIQ_OP_REG_READ = 0x00F0,
    ESPIQ_OP_REG_WRITE = 0x00F1,
};
#define ESPIQ_SET_ALLOW_RESTART 0x01u
#define ESPIQ_PING_MAX          64u

/* 4.4 status codes */
enum espiq_status {
    ESPIQ_ST_OK = 0,
    ESPIQ_ST_UNKNOWN_OPCODE = 1,
    ESPIQ_ST_BAD_FRAME = 2,
    ESPIQ_ST_UNKNOWN_KEY = 3,
    ESPIQ_ST_OUT_OF_RANGE = 4,
    ESPIQ_ST_NOT_SUPPORTED = 5,
    ESPIQ_ST_RESTART_NEEDED = 6,
    ESPIQ_ST_BUSY_RADIO = 7,
    ESPIQ_ST_STATE = 8,
    ESPIQ_ST_HW_FAIL = 9,
    ESPIQ_ST_NO_RESOURCE = 10,
    ESPIQ_ST_BUSY_SESSION = 11,
};

/* 5.1 item scopes; 5.3 ERR_DETAIL */
#define ESPIQ_SCOPE_DEVICE 0xFFu
#define ESPIQ_KEY_ERR_DETAIL 0x00FFu
enum espiq_err_reason {
    ESPIQ_REASON_UNSPECIFIED = 0,
    ESPIQ_REASON_BELOW_MIN = 1,
    ESPIQ_REASON_ABOVE_MAX = 2,
    ESPIQ_REASON_NOT_ON_STEP = 3,
    ESPIQ_REASON_COMBINATION = 4,
    ESPIQ_REASON_READ_ONLY = 5,
};

/* 6.2 device information keys */
enum espiq_info_key {
    ESPIQ_INFO_PROTO = 0x0001,
    ESPIQ_INFO_CHIP = 0x0002,
    ESPIQ_INFO_FW = 0x0003,
    ESPIQ_INFO_BUILD = 0x0004,
    ESPIQ_INFO_SERIAL = 0x0005,
    ESPIQ_INFO_REF_CLOCK = 0x0006,
    ESPIQ_INFO_MAX_PAYLOAD = 0x0007,
    ESPIQ_INFO_TRANSPORT = 0x0008,
    ESPIQ_INFO_FLAGS = 0x0009,
    ESPIQ_INFO_BOOT_ID = 0x000A,
};
#define ESPIQ_DF_REG_ACCESS 0x1u
#define ESPIQ_DF_FREQ_CORR  0x2u
#define ESPIQ_DF_DEV_TIME   0x4u

/* 6.3 capability keys */
enum espiq_cap_key {
    ESPIQ_CAP_STREAM = 0x0040,
    ESPIQ_CAP_FREQ_RANGE = 0x0041,
    ESPIQ_CAP_PROFILE = 0x0042,
    ESPIQ_CAP_GAIN = 0x0043,
    ESPIQ_CAP_BW_RANGE = 0x0044,
    ESPIQ_CAP_BW_VALUE = 0x0045,
    ESPIQ_CAP_LIVE_KEYS = 0x0046,
    ESPIQ_CAP_AGC = 0x0047,
    ESPIQ_CAP_TUNE_TIME = 0x0048,
    ESPIQ_CAP_ANTENNA = 0x0049,
    ESPIQ_CAP_TX_BUFFER = 0x004A,
    ESPIQ_CAP_LEVEL = 0x004B,
    ESPIQ_CAP_CORR = 0x004C,
    ESPIQ_CAP_DUPLEX = 0x0060,
    ESPIQ_CAP_SENSORS = 0x0061,
    ESPIQ_CAP_THROUGHPUT = 0x0062,
};
#define ESPIQ_BAND_ALL 0xFFu
enum espiq_gain_kind { ESPIQ_GAIN_CALIBRATED = 0, ESPIQ_GAIN_APPROX = 1, ESPIQ_GAIN_RELATIVE = 2 };

/* 6.4 profile flags */
#define ESPIQ_PF_CONTINUOUS   0x0001u
#define ESPIQ_PF_SNAPSHOT     0x0002u
#define ESPIQ_PF_LOOP         0x0004u
#define ESPIQ_PF_SHIFT        0x0008u
#define ESPIQ_PF_EXPERIMENTAL 0x0010u
#define ESPIQ_PROFILE_FIXED_LEN 44u   /* bytes before the name */

/* 5.5 setting keys */
enum espiq_set_key {
    ESPIQ_KEY_FREQ = 0x0100,
    ESPIQ_KEY_FREQ_CORR = 0x0101,
    ESPIQ_KEY_PROFILE = 0x0102,
    ESPIQ_KEY_FORMAT = 0x0103,
    ESPIQ_KEY_BANDWIDTH = 0x0104,
    ESPIQ_KEY_GAIN_MODE = 0x0105,
    ESPIQ_KEY_GAIN = 0x0106,
    ESPIQ_KEY_DIG_GAIN = 0x0107,
    ESPIQ_KEY_LO_OFFSET = 0x0108,
    ESPIQ_KEY_DC_CORR = 0x0109,
    ESPIQ_KEY_IQ_CORR = 0x010A,
    ESPIQ_KEY_ANTENNA = 0x010B,
    ESPIQ_KEY_FRAME_SAMPLES = 0x0110,
    ESPIQ_KEY_DATA_CRC = 0x0111,
    ESPIQ_KEY_SINFO_PERIOD = 0x0112,
    ESPIQ_KEY_TEMP = 0x0120,
};

/* 7.2, 10.1 start items */
#define ESPIQ_KEY_START_COUNT 0x0200u
#define ESPIQ_KEY_TX_PREBUF   0x0202u
#define ESPIQ_KEY_TX_REPEAT   0x0204u

/* 7.5 sample formats */
enum espiq_format { ESPIQ_FMT_CI16 = 0, ESPIQ_FMT_CI8 = 1 };

/* 8 events */
enum espiq_event {
    ESPIQ_EVT_BOOT = 0x0001,
    ESPIQ_EVT_STREAM_STATE = 0x0002,
    ESPIQ_EVT_LOG = 0x0003,
    ESPIQ_EVT_FAULT = 0x0004,
};

/* 9.2 stream states */
enum espiq_state {
    ESPIQ_STATE_IDLE = 0,
    ESPIQ_STATE_PREBUF = 1,
    ESPIQ_STATE_RUNNING = 2,
    ESPIQ_STATE_ENDED = 3,
    ESPIQ_STATE_ABORTED = 4,
};

/* 2.1 transport ids */
enum espiq_transport_id {
    ESPIQ_TP_USB_CDC = 0,
    ESPIQ_TP_USB_FS = 1,
    ESPIQ_TP_USB_HS = 2,
    ESPIQ_TP_UART = 3,
    ESPIQ_TP_UDP = 4,
};

#endif
