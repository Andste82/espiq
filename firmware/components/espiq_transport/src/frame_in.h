/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Input for transmit streams without a copy: the link reads the payload of a DATA frame straight into BLOC buffers,
 * which the core keeps until their samples have been played. Everything else, and everything after a disturbance, goes
 * through the ordinary receiver (espiq/frame.h). No hardware access: host-tested. One context, same as frame_out.h.
 */
#ifndef ESPIQ_FRAME_IN_H
#define ESPIQ_FRAME_IN_H

#include "espiq/core.h"
#include "espiq/frame.h"

/* Payload bytes per block. A frame of any length takes as many blocks as it needs, so the memory is used well for every
 * frame size from this one up. espiq_fo_carve() has to be called with it. */
#define ESPIQ_FI_BLOCK 512u

/* Where a complete DATA frame goes: espiq_core_on_blocks(), or a queue in front of it if the bytes arrive in an
 * interrupt. */
typedef void (*espiq_fi_blocks_fn)(espiq_core_t *core, const espiq_frame_t *f, espiq_block_t *list);

typedef struct {
    espiq_rx_t *rx;
    espiq_core_t *core;
    espiq_frame_fn on_frame;          /* all other frames; its ctx is the core */
    espiq_fi_blocks_fn on_blocks;
    /* the DATA frame being received, if active */
    bool active, dropped;             /* dropped: no memory, the payload is read and forgotten */
    espiq_frame_t f;
    uint32_t bytes;                   /* per sample */
    uint32_t left;                    /* payload bytes still to come */
    uint32_t crc, crc_have;
    uint8_t crc_bytes[ESPIQ_PCRC_LEN];
    espiq_block_t *list, *last;
    espiq_block_t *spare;             /* empty, for the short way; first = its size in bytes */
    uint32_t fill;                    /* bytes in the last block */
    uint8_t waste[64];
} espiq_fi_t;

void espiq_fi_init(espiq_fi_t *in, espiq_rx_t *rx, espiq_core_t *core, espiq_frame_fn on_frame,
                   espiq_fi_blocks_fn on_blocks);

/* Where the next bytes of the link belong, and how many fit there (at least 1). */
size_t espiq_fi_room(espiq_fi_t *in, uint8_t **dst);
void espiq_fi_got(espiq_fi_t *in, size_t n);

/* The short way for bytes in the middle of a frame, also from an interrupt while no other function of this file runs:
 * room in the current block (or in the spare one, which then becomes the current), 0 if the ordinary way is needed
 * (headers, new blocks, the last byte of a frame, checksums). */
uint32_t espiq_fi_payload(espiq_fi_t *in, uint8_t **dst);
void espiq_fi_took(espiq_fi_t *in, uint32_t n);
/* Prepares the spare block. Not from the interrupt. */
void espiq_fi_prepare(espiq_fi_t *in);

/* Abandons a frame that is half received, before its memory is cut anew. */
void espiq_fi_reset(espiq_fi_t *in);

/* A block for the core (espiq_hooks_t). */
espiq_block_t *espiq_fi_alloc(uint32_t *cap);
void espiq_fi_release(espiq_block_t *b);

#endif
