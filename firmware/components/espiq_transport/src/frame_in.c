/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "frame_in.h"

#include <string.h>

#include "espiq/platform.h"
#include "frame_out.h"

_Static_assert(sizeof(espiq_block_t) <= ESPIQ_FO_HEADROOM, "the head must fit into the headroom");

espiq_block_t *espiq_fi_alloc(uint32_t *cap)
{
    size_t room;
    bloc_handle_t h = espiq_fo_alloc(ESPIQ_KIND_DATA, &room);
    if (!h) return NULL;
    espiq_block_t *b = (espiq_block_t *)(void *)bloc_data(h) - 1;
    b->next = NULL;
    b->owner = h;
    b->first = b->n = 0;
    *cap = (uint32_t)room & ~7u;
    return b;
}

void espiq_fi_release(espiq_block_t *b) { bloc_release(b->owner); }

void espiq_fi_init(espiq_fi_t *in, espiq_rx_t *rx, espiq_core_t *core, espiq_frame_fn on_frame,
                   espiq_fi_blocks_fn on_blocks)
{
    memset(in, 0, sizeof *in);
    in->rx = rx;
    in->core = core;
    in->on_frame = on_frame;
    in->on_blocks = on_blocks;
}

void espiq_fi_reset(espiq_fi_t *in)
{
    while (in->list) {
        espiq_block_t *b = in->list;
        in->list = b->next;
        espiq_fi_release(b);
    }
    in->last = NULL;
    if (in->spare) espiq_fi_release(in->spare);
    in->spare = NULL;
    if (in->active) in->rx->resync = true;     /* the rest of the frame will come as unknown bytes */
    in->active = false;
}

static void frame_begin(espiq_fi_t *in)
{
    in->active = true;
    in->dropped = false;
    in->left = in->f.len;
    in->crc = 0;
    in->crc_have = 0;
    in->list = in->last = NULL;
    in->fill = 0;
}

#define TAIL 64u

/* PROTOCOL.md 3.3 step 3. If bytes were lost on the line, the next frame begins inside this one: its first bytes are at
 * the end of what was read. */
static void search_tail(espiq_fi_t *in)
{
    uint8_t tail[TAIL + ESPIQ_PCRC_LEN];
    uint32_t n = 0;
    if (!in->dropped) {
        uint32_t skip = in->f.len > TAIL ? in->f.len - TAIL : 0;
        for (const espiq_block_t *b = in->list; b; b = b->next) {
            const uint32_t have = b->n * in->bytes;
            if (skip < have) {
                memcpy(tail + n, (const uint8_t *)(b + 1) + skip, have - skip);
                n += have - skip;
                skip = 0;
            } else {
                skip -= have;
            }
        }
    }
    memcpy(tail + n, in->crc_bytes, ESPIQ_PCRC_LEN);
    in->active = true;
    espiq_fi_reset(in);                        /* the next header is trusted only together with its successor */
    espiq_rx_feed(in->rx, tail, n + ESPIQ_PCRC_LEN, in->on_frame, in->core);
}

static void frame_end(espiq_fi_t *in)
{
    in->active = false;
    if (in->f.pcrc) {
        const uint8_t *p = in->crc_bytes;
        in->f.pcrc_value = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        if (in->f.pcrc_value != in->crc) {
            in->rx->crc_errors++;
            in->rx->data_crc_errors++;
            search_tail(in);
            return;
        }
    }
    in->rx->frames++;
    espiq_block_t *list = in->list;
    in->list = in->last = NULL;
    in->on_blocks(in->core, &in->f, list);
}

static inline void next_block(espiq_fi_t *in, espiq_block_t *b, uint32_t cap)
{
    b->first = (uint16_t)(cap < in->left ? cap : in->left);        /* its size, until the frame is complete */
    if (in->last) in->last->next = b;
    else in->list = b;
    in->last = b;
    in->fill = 0;
}

size_t espiq_fi_room(espiq_fi_t *in, uint8_t **dst)
{
    if (!in->active) {
        if (!espiq_core_tx_bytes(in->core, (uint8_t)((in->rx->buf[1] >> 1) & 7u)) ||
            !espiq_rx_take_data(in->rx, &in->f))
            return espiq_rx_room(in->rx, dst);
        in->bytes = espiq_core_tx_bytes(in->core, in->f.sid);
        frame_begin(in);
        if (!in->left && !in->f.pcrc) {        /* an empty frame */
            frame_end(in);
            return espiq_rx_room(in->rx, dst);
        }
    }
    if (!in->left) {
        *dst = in->crc_bytes + in->crc_have;
        return ESPIQ_PCRC_LEN - in->crc_have;
    }
    if (!in->dropped && (!in->last || in->fill == in->last->first)) {
        uint32_t cap;
        espiq_block_t *b = espiq_fi_alloc(&cap);
        if (!b) {
            in->dropped = true;                /* what came before the hole is still good */
        } else {
            next_block(in, b, cap);
        }
    }
    if (in->dropped) {
        *dst = in->waste;
        return in->left < sizeof in->waste ? in->left : sizeof in->waste;
    }
    *dst = (uint8_t *)(in->last + 1) + in->fill;
    return in->last->first - in->fill;
}

void espiq_fi_got(espiq_fi_t *in, size_t n)
{
    if (!in->active) {
        espiq_rx_got(in->rx, n, in->on_frame, in->core);
        return;
    }
    if (!in->left) {
        in->crc_have += (uint32_t)n;
    } else {
        const uint8_t *p = in->dropped ? in->waste : (const uint8_t *)(in->last + 1) + in->fill;
        if (in->f.pcrc) in->crc = espiq_crc32(in->crc, p, n);
        in->left -= (uint32_t)n;
        if (!in->dropped) {
            in->fill += (uint32_t)n;
            if (in->fill == in->last->first) in->last->n = (uint16_t)(in->fill / in->bytes);
        }
    }
    if (!in->left && (!in->f.pcrc || in->crc_have == ESPIQ_PCRC_LEN)) {
        for (espiq_block_t *b = in->list; b; b = b->next) b->first = 0;
        frame_end(in);
    }
}

void espiq_fi_prepare(espiq_fi_t *in)
{
    uint32_t cap;
    espiq_block_t *b = in->spare ? NULL : espiq_fi_alloc(&cap);
    if (!b) return;
    b->first = (uint16_t)cap;
    in->spare = b;
}

uint32_t ESPIQ_HOT espiq_fi_payload(espiq_fi_t *in, uint8_t **dst)
{
    if (!in->active || in->dropped || in->f.pcrc || !in->last || in->left < 2) return 0;
    if (in->fill == in->last->first) {
        espiq_block_t *b = in->spare;
        if (!b) return 0;
        in->spare = NULL;
        next_block(in, b, b->first);
    }
    const uint32_t room = in->last->first - in->fill;
    *dst = (uint8_t *)(in->last + 1) + in->fill;
    return room < in->left ? room : in->left - 1;
}

void ESPIQ_HOT espiq_fi_took(espiq_fi_t *in, uint32_t n)
{
    in->left -= n;
    in->fill += n;
    if (in->fill == in->last->first) in->last->n = (uint16_t)(in->fill / in->bytes);
}
