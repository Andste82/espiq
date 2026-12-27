/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Frames (PROTOCOL.md 3): CRCs, header encode/decode and the receiver with the resynchronisation rules of 3.3.
 * Pure C11, no allocation: the receiver works in a buffer the caller provides. Not thread-safe; one receiver per
 * byte stream, used from one context.
 */
#ifndef ESPIQ_FRAME_H
#define ESPIQ_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espiq/proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* CRC-8/SMBUS over the header (poly 0x07, init 0, no reflection, no final XOR). Check value of "123456789": 0xF4. */
uint8_t espiq_crc8(const uint8_t *p, size_t n);

/* CRC-32/ISO-HDLC (zlib). Incremental: start with crc = 0, feed pieces, the result is final after every call.
 * Check value of "123456789": 0xCBF43926. */
uint32_t espiq_crc32(uint32_t crc, const void *p, size_t n);

/* A frame as seen by a receiver. payload points into the receiver's buffer and is valid only during the callback. */
typedef struct {
    uint8_t kind;  /* enum espiq_kind */
    uint8_t sid;   /* 0..7 */
    bool pcrc;     /* P bit: a valid CRC-32 followed the payload */
    uint16_t len;  /* payload bytes */
    uint32_t aux;  /* 24 bits */
    uint32_t pcrc_value;  /* the CRC-32 if pcrc, else 0 (used to recognise repeated commands, 4.2) */
    const uint8_t *payload;
} espiq_frame_t;

/* Whether kind k must carry a pcrc (3.2): every kind except DATA. */
static inline bool espiq_kind_needs_pcrc(uint8_t k) { return k != ESPIQ_KIND_DATA; }

/* 7.3: the 64-bit index with the low 24 bits aux that is nearest to the expected one. */
static inline uint64_t espiq_index_near(uint64_t expected, uint32_t aux)
{
    return expected + (uint64_t)(int64_t)((int32_t)((aux - (uint32_t)expected) << 8) >> 8);
}

/* Write the 8-byte header. sid must be 0 for kinds without a stream; aux is truncated to 24 bits. */
void espiq_hdr_write(uint8_t hdr[ESPIQ_HDR_LEN], uint8_t kind, uint8_t sid, bool pcrc, uint16_t len, uint32_t aux);

/* Complete a frame whose payload is already at frame + 8: writes the header and, if pcrc, the CRC-32 behind the
 * payload. Returns the total frame length. This is the zero-copy path (the payload was written in place). */
size_t espiq_frame_finish(uint8_t *frame, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc);

/* Copying convenience for hosts and tests: header + payload + optional pcrc into out. Returns 0 if cap is short. */
size_t espiq_frame_encode(uint8_t *out, size_t cap, uint8_t kind, uint8_t sid, uint32_t aux,
                          const void *payload, uint16_t len, bool pcrc);

/* Optional length check for DATA frames (3.3 step 2): return true if len is plausible for stream sid. */
typedef bool (*espiq_len_check_fn)(void *ctx, uint8_t kind, uint8_t sid, uint16_t len);
typedef void (*espiq_frame_fn)(void *ctx, const espiq_frame_t *f);

typedef struct {
    uint8_t *buf;
    size_t cap;           /* ≥ espiq_rx_buf_size(max_payload) */
    size_t used;
    uint16_t max_payload; /* frames above this are bad headers */
    bool resync;          /* bytes were discarded since the last accepted frame */
    bool idle;            /* the caller saw the byte stream pause (accept a pending P = 0 frame, 3.3 step 4) */
    espiq_len_check_fn len_check;
    void *len_ctx;
    /* statistics, cumulative */
    uint32_t frames;
    uint32_t discarded_bytes;
    uint32_t crc_errors, data_crc_errors;   /* the second counts only DATA frames (TXSTAT.crc_err) */
} espiq_rx_t;

/* Buffer needed: one largest frame plus the 8-byte look-ahead of step 4. */
static inline size_t espiq_rx_buf_size(uint16_t max_payload)
{
    return ESPIQ_HDR_LEN + (size_t)max_payload + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN;
}

/* Starts in the resynchronising state: whatever came before the first frame (boot output) is untrusted. */
void espiq_rx_init(espiq_rx_t *rx, uint8_t *buf, size_t cap, uint16_t max_payload);

/* Feed received bytes; calls on_frame for each accepted frame. Returns the number of bytes consumed from data
 * (less than n only if the buffer is full, which cannot happen with a buffer of espiq_rx_buf_size()). */
size_t espiq_rx_feed(espiq_rx_t *rx, const uint8_t *data, size_t n, espiq_frame_fn on_frame, void *ctx);

/* The same without a copy for a reader that can take exact numbers of bytes: room() returns where to put the next bytes
 * and how many are wanted (at least 1, never more than belong to the current frame and, while resynchronising, the
 * header behind it), got() tells that n of them are there. */
size_t espiq_rx_room(espiq_rx_t *rx, uint8_t **dst);
void espiq_rx_got(espiq_rx_t *rx, size_t n, espiq_frame_fn on_frame, void *ctx);

/* If exactly the header of a DATA frame has arrived and nothing is doubtful, takes it out of the receiver and returns
 * true; the caller then reads the payload (and CRC) itself, to where it is needed. f->payload is NULL. */
bool espiq_rx_take_data(espiq_rx_t *rx, espiq_frame_t *f);

/* The byte stream paused (e.g. 10 ms without data): a complete P = 0 frame that waits for its look-ahead is
 * accepted. Call it from the receive loop's timeout path. */
void espiq_rx_idle(espiq_rx_t *rx, espiq_frame_fn on_frame, void *ctx);
/* Call after a long pause (3.3): the rest of a frame that has begun will not come. What arrived behind its start may
 * hold whole frames. */
void espiq_rx_cut(espiq_rx_t *rx, espiq_frame_fn on_frame, void *ctx);

#ifdef __cplusplus
}
#endif

#endif
