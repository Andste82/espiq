/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Items (PROTOCOL.md 5.1): key u16, scope u8, len u8, value. A writer that builds item lists in a caller buffer and a
 * reader that walks them. Little-endian helpers for fixed value layouts. No allocation.
 */
#ifndef ESPIQ_ITEMS_H
#define ESPIQ_ITEMS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESPIQ_ITEM_HDR  4u
#define ESPIQ_ITEM_MAX  255u   /* value bytes */

/* ---------- little endian ---------- */
static inline void espiq_put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void espiq_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void espiq_put_u64(uint8_t *p, uint64_t v) { espiq_put_u32(p, (uint32_t)v); espiq_put_u32(p + 4, (uint32_t)(v >> 32)); }
static inline uint16_t espiq_get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t espiq_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t espiq_get_u64(const uint8_t *p) { return espiq_get_u32(p) | ((uint64_t)espiq_get_u32(p + 4) << 32); }

/* ---------- writer ----------
 * Usage: espiq_iw_begin(); then put fields; espiq_iw_end(). A field that does not fit sets overflow, and the item
 * is dropped at end; an item list never contains a truncated item. */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;      /* bytes of complete items */
    size_t cur;      /* write position inside the open item */
    bool open;
    bool overflow;   /* some item did not fit */
} espiq_iw_t;

static inline void espiq_iw_init(espiq_iw_t *w, uint8_t *buf, size_t cap)
{
    w->buf = buf; w->cap = cap; w->len = 0; w->cur = 0; w->open = false; w->overflow = false;
}

/* Remaining room for value bytes if an item were opened now. */
static inline size_t espiq_iw_room(const espiq_iw_t *w)
{
    return w->cap > w->len + ESPIQ_ITEM_HDR ? w->cap - w->len - ESPIQ_ITEM_HDR : 0;
}

void espiq_iw_begin(espiq_iw_t *w, uint16_t key, uint8_t scope);
void espiq_iw_bytes(espiq_iw_t *w, const void *p, size_t n);
void espiq_iw_u8(espiq_iw_t *w, uint8_t v);
void espiq_iw_u16(espiq_iw_t *w, uint16_t v);
void espiq_iw_u32(espiq_iw_t *w, uint32_t v);
void espiq_iw_u64(espiq_iw_t *w, uint64_t v);
static inline void espiq_iw_i16(espiq_iw_t *w, int16_t v) { espiq_iw_u16(w, (uint16_t)v); }
static inline void espiq_iw_i32(espiq_iw_t *w, int32_t v) { espiq_iw_u32(w, (uint32_t)v); }
static inline void espiq_iw_str(espiq_iw_t *w, const char *s) { espiq_iw_bytes(w, s, s ? strlen(s) : 0); }
/* Closes the item. Returns false if it did not fit (it is then not part of the list). */
bool espiq_iw_end(espiq_iw_t *w);

/* ---------- reader ---------- */
typedef struct {
    uint16_t key;
    uint8_t scope;
    uint8_t len;
    const uint8_t *value;
} espiq_item_t;

typedef struct {
    const uint8_t *p;
    size_t n;
    size_t pos;
    bool bad;   /* the list ended inside an item */
} espiq_ir_t;

static inline void espiq_ir_init(espiq_ir_t *r, const uint8_t *p, size_t n) { r->p = p; r->n = n; r->pos = 0; r->bad = false; }
/* Next item; false at the end or on a truncated item (then bad is set). */
bool espiq_ir_next(espiq_ir_t *r, espiq_item_t *it);

#ifdef __cplusplus
}
#endif

#endif
