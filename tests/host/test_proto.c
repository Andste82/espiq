/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq_proto: CRC check values, golden frames, receiver rules of PROTOCOL.md 3.3, items. */
#include <string.h>

#include "espiq/frame.h"
#include "espiq/items.h"
#include "test.h"

#ifndef VECTORS_FILE
#error "VECTORS_FILE must point to tests/vectors/frames.txt"
#endif

/* ---------- capture of received frames ---------- */
typedef struct {
    int n;
    espiq_frame_t f[16];
    uint8_t data[16][1024];
} cap_t;

static void on_frame(void *ctx, const espiq_frame_t *f)
{
    cap_t *c = ctx;
    if (c->n >= 16) return;
    c->f[c->n] = *f;
    memcpy(c->data[c->n], f->payload, f->len < 1024 ? f->len : 1024);
    c->f[c->n].payload = c->data[c->n];
    c->n++;
}

static uint8_t rxbuf[8 + 4096 + 4 + 8];

static size_t mk(uint8_t *out, uint8_t kind, uint8_t sid, uint32_t aux, const void *p, uint16_t n, bool pcrc)
{
    return espiq_frame_encode(out, 2048, kind, sid, aux, p, n, pcrc);
}

/* ---------- tests ---------- */

static void test_crc(void)
{
    const uint8_t s[] = "123456789";
    CHECK_EQ(espiq_crc8(s, 9), 0xF4);
    CHECK_EQ(espiq_crc32(0, s, 9), 0xCBF43926u);
    uint32_t c = espiq_crc32(0, s, 4);
    CHECK_EQ(espiq_crc32(c, s + 4, 5), 0xCBF43926u);   /* incremental */
    CHECK_EQ(espiq_crc32(0, s, 0), 0);
}

static int hexval(int ch) { return ch <= '9' ? ch - '0' : (ch | 0x20) - 'a' + 10; }

/* The C encoder reproduces every golden frame, and the receiver accepts each one with the right fields. */
static void test_vectors(void)
{
    FILE *fp = fopen(VECTORS_FILE, "r");
    CHECK(fp != NULL);
    if (!fp) return;
    char name[64], hex[4200];
    int count = 0;
    while (fscanf(fp, "%63s %4199s", name, hex) == 2) {
        uint8_t want[2100], got[2100];
        size_t n = strlen(hex) / 2;
        for (size_t i = 0; i < n; i++) want[i] = (uint8_t)(hexval(hex[2 * i]) * 16 + hexval(hex[2 * i + 1]));
        uint8_t kind = want[1] >> 4, sid = (want[1] >> 1) & 7;
        bool pcrc = want[1] & 1;
        uint16_t len = (uint16_t)(want[2] | (want[3] << 8));
        uint32_t aux = want[4] | (want[5] << 8) | ((uint32_t)want[6] << 16);
        size_t m = mk(got, kind, sid, aux, want + 8, len, pcrc);
        CHECK_EQ(m, n);
        if (m != n || memcmp(got, want, n)) fprintf(stderr, "vector %s differs\n", name);
        CHECK(m == n && memcmp(got, want, n) == 0);

        espiq_rx_t rx;
        cap_t c = {0};
        espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 4096);
        espiq_rx_feed(&rx, want, n, on_frame, &c);
        espiq_rx_idle(&rx, on_frame, &c);    /* a P = 0 frame right after start waits for its look-ahead */
        CHECK_EQ(c.n, 1);
        if (c.n == 1) {
            CHECK_EQ(c.f[0].kind, kind);
            CHECK_EQ(c.f[0].sid, sid);
            CHECK_EQ(c.f[0].len, len);
            CHECK_EQ(c.f[0].aux, aux);
            CHECK(memcmp(c.f[0].payload, want + 8, len) == 0);
        }
        count++;
    }
    fclose(fp);
    CHECK(count >= 8);
}

/* Boot output before the first frame is skipped; frames fed byte by byte arrive complete. */
static void test_garbage_and_bytewise(void)
{
    uint8_t s[600];
    size_t n = 0;
    const char *boot = "ESP-ROM:esp32c5\r\nrst:0x1 (POWERON)\xA5\xA5 boot:0x18\r\n";
    memcpy(s, boot, strlen(boot)); n += strlen(boot);
    uint8_t p1[] = {1, 0, 9, 9}, p2[] = {2, 0, 0, 0, 7};
    n += mk(s + n, ESPIQ_KIND_CMD, 0, 7, p1, sizeof p1, true);
    n += mk(s + n, ESPIQ_KIND_RSP, 0, 7, p2, sizeof p2, true);
    espiq_rx_t rx;
    cap_t c = {0};
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 1024);
    for (size_t i = 0; i < n; i++) espiq_rx_feed(&rx, s + i, 1, on_frame, &c);
    CHECK_EQ(c.n, 2);
    CHECK_EQ(c.f[0].kind, ESPIQ_KIND_CMD);
    CHECK_EQ(c.f[1].len, 5);
    CHECK_EQ(rx.discarded_bytes, strlen(boot));
}

/* 3.3 step 4: a false header inside garbage, claiming a P = 0 DATA frame, must not swallow the real frames. */
static void test_false_sync_lookahead(void)
{
    uint8_t s[400], payload[40];
    memset(payload, 0x11, sizeof payload);
    size_t n = 0;
    s[n++] = 0x00;                                       /* garbage, forces the resync state */
    espiq_hdr_write(s + n, ESPIQ_KIND_DATA, 0, false, 20, 0);   /* false header: its "end" is inside the next frame */
    n += 8;
    size_t real = n;
    n += mk(s + n, ESPIQ_KIND_RSP, 0, 1, payload, sizeof payload, true);
    n += mk(s + n, ESPIQ_KIND_DATA, 0, 0, payload, 16, false);
    n += mk(s + n, ESPIQ_KIND_RSP, 0, 2, payload, 4, true);
    espiq_rx_t rx;
    cap_t c = {0};
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 1024);
    espiq_rx_feed(&rx, s, n, on_frame, &c);
    CHECK_EQ(c.n, 3);
    CHECK_EQ(c.f[0].kind, ESPIQ_KIND_RSP);
    CHECK_EQ(c.f[1].kind, ESPIQ_KIND_DATA);
    CHECK_EQ(c.f[1].len, 16);
    CHECK_EQ(rx.discarded_bytes, real);
}

/* After a resync a P = 0 frame waits for the next header or a pause; in sync it is accepted at once. */
static void test_p0_pending(void)
{
    uint8_t s[200], d[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    espiq_rx_t rx;
    cap_t c = {0};
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 1024);
    size_t n = mk(s, ESPIQ_KIND_DATA, 0, 5, d, 8, false);
    espiq_rx_feed(&rx, s, n, on_frame, &c);
    CHECK_EQ(c.n, 0);                         /* waits: just started, so in resync */
    espiq_rx_idle(&rx, on_frame, &c);
    CHECK_EQ(c.n, 1);
    n = mk(s, ESPIQ_KIND_DATA, 0, 6, d, 8, false);
    espiq_rx_feed(&rx, s, n, on_frame, &c);
    CHECK_EQ(c.n, 2);                         /* in sync now: accepted without look-ahead */
    CHECK_EQ(c.f[1].aux, 6);
}

/* Bad pcrc, P missing on a CMD, oversize length, control frame above 1024 bytes, sid on a CMD: all rejected. */
static void test_rejections(void)
{
    uint8_t s[3000], pl[1100] = {0};
    espiq_rx_t rx;
    cap_t c = {0};
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 2048);
    size_t n = mk(s, ESPIQ_KIND_CMD, 0, 1, pl, 10, true);
    s[8] ^= 1;                                /* payload bit flip */
    espiq_rx_feed(&rx, s, n, on_frame, &c);
    CHECK_EQ(c.n, 0);
    CHECK_EQ(rx.crc_errors, 1);

    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 2048);
    n = mk(s, ESPIQ_KIND_CMD, 0, 1, pl, 10, false);   /* CMD must carry pcrc */
    n += mk(s + n, ESPIQ_KIND_CMD, 2, 1, pl, 10, true);   /* CMD with a sid */
    n += mk(s + n, ESPIQ_KIND_RSP, 0, 1, pl, 1100, true); /* control payload above 1024 */
    espiq_rx_feed(&rx, s, n, on_frame, &c);
    espiq_rx_idle(&rx, on_frame, &c);
    CHECK_EQ(c.n, 0);

    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 1024);
    n = mk(s, ESPIQ_KIND_DATA, 0, 1, pl, 1100, true);    /* DATA above the receiver's maximum */
    espiq_rx_feed(&rx, s, n, on_frame, &c);
    espiq_rx_idle(&rx, on_frame, &c);
    CHECK_EQ(c.n, 0);
}

/* A small receiver: a frame that is too long for it must not stop it. */
static void small_frame(void *ctx, const espiq_frame_t *f) { *(uint32_t *)ctx += f->len; }
static void test_small_buffer(void)
{
    uint8_t mem[ESPIQ_HDR_LEN + 64 + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN], out[512];
    static const uint8_t payload[400];
    espiq_rx_t rx;
    uint32_t got = 0;
    espiq_rx_init(&rx, mem, sizeof mem, 64);
    for (uint16_t len = 60; len < 400; len += 5) {
        size_t n = espiq_frame_encode(out, sizeof out, ESPIQ_KIND_CMD, 0, 1, payload, len, true);
        CHECK_EQ(espiq_rx_feed(&rx, out, n, small_frame, &got), n);
        CHECK_EQ(got, len <= 64 ? len : 0);
        got = 0;
        n = espiq_frame_encode(out, sizeof out, ESPIQ_KIND_CMD, 0, 2, payload, 10, true);
        CHECK_EQ(espiq_rx_feed(&rx, out, n, small_frame, &got), n);
        CHECK_EQ(got, 10);
        got = 0;
    }
}

/* A frame without its end, then whole ones: they come out after the pause. */
static void test_cut(void)
{
    uint8_t mem[ESPIQ_HDR_LEN + 1024 + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN], out[1100], payload[1024];
    for (uint32_t k = 0; k < sizeof payload; k++) payload[k] = (uint8_t)(k * 7);      /* with sync bytes */
    for (size_t have = 1; have < 1036; have += 9) {
        espiq_rx_t rx;
        uint32_t got = 0;
        espiq_rx_init(&rx, mem, sizeof mem, 1024);
        espiq_frame_encode(out, sizeof out, ESPIQ_KIND_DATA, 0, 0, payload, 1024, true);
        espiq_rx_feed(&rx, out, have, small_frame, &got);
        size_t n = espiq_frame_encode(out, sizeof out, ESPIQ_KIND_RSP, 0, 1, payload, 4, true);
        espiq_rx_feed(&rx, out, n, small_frame, &got);
        espiq_rx_cut(&rx, small_frame, &got);
        CHECK_EQ(got, 4);
        CHECK(rx.used < ESPIQ_HDR_LEN);
        espiq_rx_feed(&rx, out, n, small_frame, &got);
        espiq_rx_cut(&rx, small_frame, &got);
        CHECK_EQ(got, 8);
    }
}

static void test_items(void)
{
    uint8_t buf[64];
    espiq_iw_t w;
    espiq_iw_init(&w, buf, sizeof buf);
    espiq_iw_begin(&w, 0x0100, 3); espiq_iw_u64(&w, 2440000000ull); CHECK(espiq_iw_end(&w));
    espiq_iw_begin(&w, 0x0003, 0xFF); espiq_iw_str(&w, "v1"); CHECK(espiq_iw_end(&w));
    CHECK_EQ(w.len, 4 + 8 + 4 + 2);
    espiq_iw_begin(&w, 0x0004, 0xFF);
    uint8_t big[60] = {0};
    espiq_iw_bytes(&w, big, sizeof big);      /* does not fit: the item is dropped, the list stays intact */
    CHECK(!espiq_iw_end(&w));
    CHECK(w.overflow);
    CHECK_EQ(w.len, 18);

    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, buf, w.len);
    CHECK(espiq_ir_next(&r, &it));
    CHECK_EQ(it.key, 0x0100); CHECK_EQ(it.scope, 3); CHECK_EQ(it.len, 8);
    CHECK_EQ(espiq_get_u64(it.value), 2440000000ull);
    CHECK(espiq_ir_next(&r, &it));
    CHECK_EQ(it.len, 2);
    CHECK(memcmp(it.value, "v1", 2) == 0);
    CHECK(!espiq_ir_next(&r, &it));
    CHECK(!r.bad);
    espiq_ir_init(&r, buf, 7);                /* truncated */
    CHECK(!espiq_ir_next(&r, &it));
    CHECK(r.bad);

    uint8_t b2[300];
    espiq_iw_init(&w, b2, sizeof b2);
    espiq_iw_begin(&w, 1, 0);
    uint8_t v[256] = {0};
    espiq_iw_bytes(&w, v, 256);               /* above the 255-byte value limit */
    CHECK(!espiq_iw_end(&w));
}

int main(void)
{
    RUN(test_crc);
    RUN(test_vectors);
    RUN(test_garbage_and_bytewise);
    RUN(test_false_sync_lookahead);
    RUN(test_p0_pending);
    RUN(test_rejections);
    RUN(test_small_buffer);
    RUN(test_cut);
    RUN(test_items);
    return test_summary();
}
