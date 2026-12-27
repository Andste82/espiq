/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "espiq/frame.h"

#include <string.h>

uint8_t espiq_crc8(const uint8_t *p, size_t n)
{
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++) c = (uint8_t)((c & 0x80u) ? ((unsigned)c << 1) ^ 0x07u : (unsigned)c << 1);
    }
    return c;
}

/* Reflected CRC-32, polynomial 0xEDB88320, four bits per step: a 64-byte table instead of 1 KiB. CRC-32 is optional
 * on fast transports (PROTOCOL.md 3.3); where it is on (UART), the byte rate is low. */
static const uint32_t crc32_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t espiq_crc32(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = data;
    crc = ~crc;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        crc = (crc >> 4) ^ crc32_nibble[crc & 0x0Fu];
        crc = (crc >> 4) ^ crc32_nibble[crc & 0x0Fu];
    }
    return ~crc;
}

void espiq_hdr_write(uint8_t h[ESPIQ_HDR_LEN], uint8_t kind, uint8_t sid, bool pcrc, uint16_t len, uint32_t aux)
{
    h[0] = ESPIQ_SYNC;
    h[1] = (uint8_t)((kind << 4) | ((sid & 7u) << 1) | (pcrc ? 1u : 0u));
    h[2] = (uint8_t)len;
    h[3] = (uint8_t)(len >> 8);
    h[4] = (uint8_t)aux;
    h[5] = (uint8_t)(aux >> 8);
    h[6] = (uint8_t)(aux >> 16);
    h[7] = espiq_crc8(h, 7);
}

size_t espiq_frame_finish(uint8_t *frame, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    espiq_hdr_write(frame, kind, sid, pcrc, len, aux);
    size_t n = ESPIQ_HDR_LEN + len;
    if (pcrc) {
        uint32_t c = espiq_crc32(0, frame + ESPIQ_HDR_LEN, len);
        frame[n] = (uint8_t)c;
        frame[n + 1] = (uint8_t)(c >> 8);
        frame[n + 2] = (uint8_t)(c >> 16);
        frame[n + 3] = (uint8_t)(c >> 24);
        n += ESPIQ_PCRC_LEN;
    }
    return n;
}

size_t espiq_frame_encode(uint8_t *out, size_t cap, uint8_t kind, uint8_t sid, uint32_t aux,
                          const void *payload, uint16_t len, bool pcrc)
{
    size_t need = ESPIQ_HDR_LEN + (size_t)len + (pcrc ? ESPIQ_PCRC_LEN : 0u);
    if (cap < need) return 0;
    if (len) memmove(out + ESPIQ_HDR_LEN, payload, len);
    return espiq_frame_finish(out, kind, sid, aux, len, pcrc);
}

/* ---------- receiver ---------- */

void espiq_rx_init(espiq_rx_t *rx, uint8_t *buf, size_t cap, uint16_t max_payload)
{
    memset(rx, 0, sizeof *rx);
    rx->buf = buf;
    rx->cap = cap;
    rx->max_payload = max_payload < ESPIQ_MIN_PAYLOAD ? ESPIQ_MIN_PAYLOAD : max_payload;
    /* A longer frame would never fit, and the receiver would wait for it for ever. */
    const size_t around = 2u * ESPIQ_HDR_LEN + ESPIQ_PCRC_LEN;
    if (cap < around + rx->max_payload) rx->max_payload = cap > around ? (uint16_t)(cap - around) : 0u;
    rx->resync = true;
}

/* 3.3 step 2. */
static bool hdr_parse(const espiq_rx_t *rx, const uint8_t *h, espiq_frame_t *f)
{
    if (h[0] != ESPIQ_SYNC || espiq_crc8(h, 7) != h[7]) return false;
    f->kind = h[1] >> 4;
    f->sid = (h[1] >> 1) & 7u;
    f->pcrc = (h[1] & 1u) != 0;
    f->len = (uint16_t)(h[2] | (h[3] << 8));
    f->aux = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16);
    if (f->kind < ESPIQ_KIND_CMD || f->kind > ESPIQ_KIND_TXSTAT) return false;
    if (espiq_kind_needs_pcrc(f->kind) && !f->pcrc) return false;
    if (f->sid >= ESPIQ_STREAMS) return false;
    if (f->kind != ESPIQ_KIND_DATA && f->sid != (f->kind == ESPIQ_KIND_TXSTAT ? ESPIQ_SID_TX : 0u)) return false;
    if (f->len > rx->max_payload) return false;
    if (f->kind != ESPIQ_KIND_DATA && f->len > ESPIQ_MIN_PAYLOAD) return false;
    if (f->kind == ESPIQ_KIND_DATA && rx->len_check && !rx->len_check(rx->len_ctx, f->kind, f->sid, f->len))
        return false;
    return true;
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void process(espiq_rx_t *rx, espiq_frame_fn on_frame, void *ctx)
{
    uint8_t *b = rx->buf;
    size_t pos = 0, used = rx->used;
    for (;;) {
        while (pos < used && b[pos] != ESPIQ_SYNC) { pos++; rx->discarded_bytes++; rx->resync = true; }  /* step 1 */
        if (used - pos < ESPIQ_HDR_LEN) break;
        espiq_frame_t f;
        if (!hdr_parse(rx, b + pos, &f)) { pos++; rx->discarded_bytes++; rx->resync = true; continue; }
        size_t flen = ESPIQ_HDR_LEN + (size_t)f.len + (f.pcrc ? ESPIQ_PCRC_LEN : 0u);
        if (used - pos < flen) break;                                                            /* step 3 */
        f.pcrc_value = 0;
        if (f.pcrc) {
            f.pcrc_value = get_u32le(b + pos + ESPIQ_HDR_LEN + f.len);
            if (espiq_crc32(0, b + pos + ESPIQ_HDR_LEN, f.len) != f.pcrc_value) {
                rx->crc_errors++;
                rx->data_crc_errors += f.kind == ESPIQ_KIND_DATA;
                pos++; rx->discarded_bytes++; rx->resync = true; continue;
            }
        } else if (rx->resync) {                                                                 /* step 4 */
            if (used - pos < flen + ESPIQ_HDR_LEN) {
                if (!rx->idle) break;          /* wait for the look-ahead, or for a pause */
            } else {
                espiq_frame_t next;
                if (!hdr_parse(rx, b + pos + flen, &next)) { pos++; rx->discarded_bytes++; continue; }
            }
        }
        f.payload = b + pos + ESPIQ_HDR_LEN;                                                     /* step 5 */
        on_frame(ctx, &f);
        rx->frames++;
        rx->resync = false;
        pos += flen;
    }
    rx->idle = false;
    if (pos) {
        memmove(b, b + pos, used - pos);
        rx->used = used - pos;
    }
}

size_t espiq_rx_feed(espiq_rx_t *rx, const uint8_t *data, size_t n, espiq_frame_fn on_frame, void *ctx)
{
    size_t done = 0;
    while (done < n) {
        size_t room = rx->cap - rx->used;
        if (!room) break;
        size_t c = n - done < room ? n - done : room;
        memcpy(rx->buf + rx->used, data + done, c);
        rx->used += c;
        done += c;
        process(rx, on_frame, ctx);
    }
    return done;
}

size_t espiq_rx_room(espiq_rx_t *rx, uint8_t **dst)
{
    *dst = rx->buf + rx->used;
    if (rx->used < ESPIQ_HDR_LEN) return ESPIQ_HDR_LEN - rx->used;
    /* process() leaves a valid header at the start of the buffer */
    const uint8_t *h = rx->buf;
    const size_t frame = ESPIQ_HDR_LEN + (size_t)(h[2] | (h[3] << 8)) + ((h[1] & 1u) ? ESPIQ_PCRC_LEN : 0u);
    return rx->used < frame ? frame - rx->used : frame + ESPIQ_HDR_LEN - rx->used;
}

void espiq_rx_got(espiq_rx_t *rx, size_t n, espiq_frame_fn on_frame, void *ctx)
{
    rx->used += n;
    process(rx, on_frame, ctx);
}

bool espiq_rx_take_data(espiq_rx_t *rx, espiq_frame_t *f)
{
    if (rx->resync || rx->used != ESPIQ_HDR_LEN || !hdr_parse(rx, rx->buf, f)) return false;
    if (f->kind != ESPIQ_KIND_DATA) return false;
    f->pcrc_value = 0;
    f->payload = NULL;
    rx->used = 0;
    return true;
}

void espiq_rx_cut(espiq_rx_t *rx, espiq_frame_fn on_frame, void *ctx)
{
    for (;;) {
        rx->idle = true;
        process(rx, on_frame, ctx);
        if (rx->used < ESPIQ_HDR_LEN) return;
        rx->used--;
        memmove(rx->buf, rx->buf + 1, rx->used);
        rx->discarded_bytes++;
        rx->resync = true;
    }
}

void espiq_rx_idle(espiq_rx_t *rx, espiq_frame_fn on_frame, void *ctx)
{
    rx->idle = true;
    process(rx, on_frame, ctx);
}
