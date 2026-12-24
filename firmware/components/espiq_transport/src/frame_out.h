/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Output frames from the core to the link without a copy. A frame is one BLOC buffer from the first payload byte the
 * core writes until the link has taken the last one; the queue only links buffers. No hardware access: host-tested.
 * One context (PLAN.md 6.3).
 */
#ifndef ESPIQ_FRAME_OUT_H
#define ESPIQ_FRAME_OUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bloc/bloc.h"

#define ESPIQ_FO_MAX_PAYLOAD 16384u      /* a buffer has to stay below BLOC's 64 KiB */

/* Memory for DATA frames: fast is used first, spill (slower, may be NULL) while fast has no free buffer. Both 8-byte
 * aligned. */
bool espiq_fo_init(void *fast, size_t fast_size, void *spill, size_t spill_size, uint32_t payload);

/* Drops all frames and cuts the memory into buffers for DATA payloads of exactly this size. So it is used fully for
 * every FRAME_SAMPLES. false: does not fit. */
bool espiq_fo_carve(uint32_t payload);

/* An empty buffer with room for the header in front of its data, or NULL. The payload has *cap bytes; a CRC fits
 * behind it. The caller either queues or releases it. */
bloc_handle_t espiq_fo_alloc(uint8_t kind, size_t *cap);

/* Bytes in front of the payload. Blocks of samples keep their head (espiq_block_t) there. */
#define ESPIQ_FO_HEADROOM (sizeof(void *) > 4 ? 24u : 16u)

/* Adds header and CRC around a payload of len bytes; the buffer then holds exactly the bytes to send. false: too
 * long. */
bool espiq_fo_complete(bloc_handle_t b, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc);

/* Queues a complete frame. RSP overtake the others at a frame boundary. DATA, SINFO and EVT stay in order, because the
 * indices in them refer to each other (PROTOCOL.md 3.5). */
void espiq_fo_put(uint8_t kind, bloc_handle_t b);

/* The next frame to send, or NULL. The caller releases it when it is sent. */
bloc_handle_t espiq_fo_next(void);

uint32_t espiq_fo_waiting(void);    /* bytes queued */
void espiq_fo_flush(void);          /* drops what is queued */

#endif
