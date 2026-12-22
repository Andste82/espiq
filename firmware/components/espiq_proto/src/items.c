/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "espiq/items.h"

void espiq_iw_begin(espiq_iw_t *w, uint16_t key, uint8_t scope)
{
    w->open = true;
    w->cur = w->len + ESPIQ_ITEM_HDR;
    if (w->cur > w->cap) { w->overflow = true; return; }
    espiq_put_u16(w->buf + w->len, key);
    w->buf[w->len + 2] = scope;
}

void espiq_iw_bytes(espiq_iw_t *w, const void *p, size_t n)
{
    if (!w->open) return;
    size_t vlen = w->cur + n - (w->len + ESPIQ_ITEM_HDR);
    if (w->cur + n > w->cap || vlen > ESPIQ_ITEM_MAX) { w->cur = w->cap + 1; return; }   /* marks this item as lost */
    if (n) memcpy(w->buf + w->cur, p, n);
    w->cur += n;
}

void espiq_iw_u8(espiq_iw_t *w, uint8_t v) { espiq_iw_bytes(w, &v, 1); }
void espiq_iw_u16(espiq_iw_t *w, uint16_t v) { uint8_t b[2]; espiq_put_u16(b, v); espiq_iw_bytes(w, b, 2); }
void espiq_iw_u32(espiq_iw_t *w, uint32_t v) { uint8_t b[4]; espiq_put_u32(b, v); espiq_iw_bytes(w, b, 4); }
void espiq_iw_u64(espiq_iw_t *w, uint64_t v) { uint8_t b[8]; espiq_put_u64(b, v); espiq_iw_bytes(w, b, 8); }

bool espiq_iw_end(espiq_iw_t *w)
{
    if (!w->open) return false;
    w->open = false;
    if (w->cur > w->cap) { w->overflow = true; return false; }
    w->buf[w->len + 3] = (uint8_t)(w->cur - w->len - ESPIQ_ITEM_HDR);
    w->len = w->cur;
    return true;
}

bool espiq_ir_next(espiq_ir_t *r, espiq_item_t *it)
{
    if (r->pos == r->n) return false;
    if (r->n - r->pos < ESPIQ_ITEM_HDR) { r->bad = true; return false; }
    const uint8_t *h = r->p + r->pos;
    it->key = espiq_get_u16(h);
    it->scope = h[2];
    it->len = h[3];
    if (r->n - r->pos - ESPIQ_ITEM_HDR < it->len) { r->bad = true; return false; }
    it->value = h + ESPIQ_ITEM_HDR;
    r->pos += ESPIQ_ITEM_HDR + it->len;
    return true;
}
