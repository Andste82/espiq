/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq_proto against tests/vectors: check values, items, payload layouts, the receiver, indices and the order of the
 * sequences. test_proto.c encodes frames.txt, test_tx.c plays the sequences to the core. */
#include <string.h>

#include "espiq/frame.h"
#include "espiq/items.h"
#include "test.h"

#define LINE 8192
static char line[LINE];

/* Calls each() for every line of a file, split at the spaces. */
static void lines(const char *file, int least, void (*each)(int n, char **w))
{
    char path[512], *w[64];
    snprintf(path, sizeof path, "%s/%s", VECTORS, file);
    FILE *f = fopen(path, "r");
    CHECK(f != NULL);
    if (!f) return;
    int count = 0;
    for (; fgets(line, sizeof line, f); count++) {
        CHECK(strchr(line, '\n') != NULL);
        int n = 0;
        for (char *t = strtok(line, " \n"); t && n < 64; t = strtok(NULL, " \n")) w[n++] = t;
        const int before = test_failures;
        each(n, w);
        if (test_failures != before) fprintf(stderr, "  in %s, %s\n", file, w[0]);
    }
    fclose(f);
    CHECK(count >= least);
}

static size_t unhex(const char *s, size_t chars, uint8_t *out)
{
    unsigned v;
    if (*s == '-') return 0;
    for (size_t i = 0; i < chars / 2; i++) { CHECK_EQ(sscanf(s + 2 * i, "%2x", &v), 1); out[i] = (uint8_t)v; }
    return chars / 2;
}

/* Adds "name:type=value" to an item. */
static void field(espiq_iw_t *w, const char *f)
{
    const char *type = strchr(f, ':') + 1, *value = strchr(type, '=') + 1;
    const uint64_t v = *value == '-' ? (uint64_t)strtoll(value, NULL, 0) : strtoull(value, NULL, 0);
    if (!strncmp(type, "str", 3)) espiq_iw_str(w, value);
    else if (!strncmp(type, "u24", 3)) { espiq_iw_u16(w, (uint16_t)v); espiq_iw_u8(w, (uint8_t)(v >> 16)); }
    else if (!strncmp(type + 1, "64", 2)) espiq_iw_u64(w, v);
    else if (!strncmp(type + 1, "32", 2)) espiq_iw_u32(w, (uint32_t)v);
    else if (!strncmp(type + 1, "16", 2)) espiq_iw_u16(w, (uint16_t)v);
    else if (!strncmp(type + 1, "8", 1)) espiq_iw_u8(w, (uint8_t)v);
    else CHECK(!"unknown type");
}

static unsigned long number(const char *f) { return strtoul(strchr(f, '=') + 1, NULL, 0); }

static void each_crc(int n, char **w)
{
    uint8_t b[LINE / 2];
    CHECK_EQ(n, 4);
    const size_t len = unhex(w[1], strlen(w[1]), b);
    CHECK_EQ(espiq_crc8(b, len), strtoul(w[2], NULL, 16));
    CHECK_EQ(espiq_crc32(0, b, len), strtoul(w[3], NULL, 16));
}
static void test_crc(void) { lines("crc.txt", 5, each_crc); }

static const struct { const char *name; uint16_t key; } keys[] = {
#define K(prefix, name) {#name, ESPIQ_##prefix##name}
    K(, INFO_PROTO), K(, INFO_CHIP), K(, INFO_FW), K(, INFO_BUILD), K(, INFO_SERIAL), K(, INFO_REF_CLOCK),
    K(, INFO_MAX_PAYLOAD), K(, INFO_TRANSPORT), K(, INFO_FLAGS), K(, INFO_BOOT_ID), K(KEY_, ERR_DETAIL),
    K(, CAP_STREAM), K(, CAP_FREQ_RANGE), K(, CAP_PROFILE), K(, CAP_GAIN), K(, CAP_BW_RANGE), K(, CAP_BW_VALUE),
    K(, CAP_LIVE_KEYS), K(, CAP_AGC), K(, CAP_TUNE_TIME), K(, CAP_ANTENNA), K(, CAP_TX_BUFFER), K(, CAP_LEVEL),
    K(, CAP_CORR), K(, CAP_DUPLEX), K(, CAP_SENSORS), K(, CAP_THROUGHPUT), K(KEY_, FREQ), K(KEY_, FREQ_CORR),
    K(KEY_, PROFILE), K(KEY_, FORMAT), K(KEY_, BANDWIDTH), K(KEY_, GAIN_MODE), K(KEY_, GAIN), K(KEY_, DIG_GAIN),
    K(KEY_, LO_OFFSET), K(KEY_, DC_CORR), K(KEY_, IQ_CORR), K(KEY_, ANTENNA), K(KEY_, FRAME_SAMPLES),
    K(KEY_, DATA_CRC), K(KEY_, SINFO_PERIOD), K(KEY_, TEMP), K(KEY_, START_COUNT), K(KEY_, TX_PREBUF),
    K(KEY_, TX_REPEAT),
};
#define N_KEYS (sizeof keys / sizeof keys[0])
static unsigned keys_seen;

static void each_item(int n, char **w)
{
    uint8_t want[300], got[300];
    CHECK(n >= 6);
    const size_t len = unhex(w[1], strlen(w[1]), want);
    size_t k = 0;
    while (k < N_KEYS && strcmp(keys[k].name, w[0])) k++;
    CHECK(k < N_KEYS);
    if (k == N_KEYS) return;
    keys_seen++;
    CHECK_EQ(keys[k].key, number(w[2]));

    espiq_iw_t iw;
    espiq_iw_init(&iw, got, sizeof got);
    espiq_iw_begin(&iw, keys[k].key, (uint8_t)number(w[3]));
    for (int i = 5; i < n; i++) field(&iw, w[i]);
    CHECK(espiq_iw_end(&iw));
    CHECK(iw.len == len && !memcmp(got, want, len));

    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, want, len);
    CHECK(espiq_ir_next(&r, &it));
    CHECK_EQ(it.key, keys[k].key);
    CHECK_EQ(it.scope, number(w[3]));
    CHECK_EQ(it.len, number(w[4]));
    CHECK(!espiq_ir_next(&r, &it) && !r.bad);
}
static void test_items(void)
{
    lines("items.txt", (int)N_KEYS, each_item);
    CHECK_EQ(keys_seen, N_KEYS);
}

/* The bytes of a frame of frames.txt. */
static size_t find_frame(const char *name, uint8_t *out)
{
    char n[64], hex[4200];
    size_t len = 0;
    FILE *f = fopen(VECTORS "/frames.txt", "r");
    while (f && fscanf(f, "%63s %4199s", n, hex) == 2)
        if (!strcmp(n, name)) len = unhex(hex, strlen(hex), out);
    if (f) fclose(f);
    return len;
}

static void each_payload(int n, char **w)
{
    uint8_t want[2100], got[300];
    const size_t len = find_frame(w[0], want);
    CHECK(len >= 12);
    if (len < 12) return;
    espiq_iw_t iw;
    espiq_iw_init(&iw, got, sizeof got);
    espiq_iw_begin(&iw, 0, 0);
    for (int i = 1; i < n; i++) field(&iw, w[i]);
    CHECK(espiq_iw_end(&iw));
    CHECK(iw.len - 4 == len - 12 && !memcmp(got + 4, want + 8, len - 12));
}
static void test_payloads(void) { lines("payloads.txt", 7, each_payload); }

/* The receiver has to accept exactly the frames of a list, one after the other. */
typedef struct { const char *left; int extra; } expect_t;
static void on_frame(void *ctx, const espiq_frame_t *f)
{
    expect_t *e = ctx;
    uint8_t want[2100], got[2100];
    const size_t chars = strcspn(e->left, ",");
    if (!chars || *e->left == '-') { e->extra++; return; }
    const size_t len = unhex(e->left, chars, want);
    const size_t m = espiq_frame_encode(got, sizeof got, f->kind, f->sid, f->aux, f->payload, f->len, f->pcrc);
    CHECK(m == len && !memcmp(got, want, len));
    e->left += chars + (e->left[chars] == ',');
}

static void each_stream(int n, char **w)
{
    static uint8_t in[LINE / 2], buf[8 + 4096 + 4 + 8];
    CHECK_EQ(n, 5);
    const size_t len = unhex(w[1], strlen(w[1]), in);
    for (size_t step = 1; step <= len; step = step < 9 ? step + 1 : step < len ? len : len + 1) {
        espiq_rx_t rx;
        expect_t e = {w[2], 0};
        espiq_rx_init(&rx, buf, sizeof buf, 4096);
        for (size_t at = 0; at < len; at += step)
            espiq_rx_feed(&rx, in + at, at + step > len ? len - at : step, on_frame, &e);
        espiq_rx_idle(&rx, on_frame, &e);
        CHECK(!*e.left || *e.left == '-');
        CHECK_EQ(e.extra, 0);
        CHECK_EQ(rx.used, 0);
        CHECK_EQ(rx.discarded_bytes, strtoul(w[3], NULL, 10));
        CHECK_EQ(rx.crc_errors, strtoul(w[4], NULL, 10));
    }
}
static void test_receiver(void) { lines("receiver.txt", 15, each_stream); }

static void each_index(int n, char **w)
{
    CHECK_EQ(n, 3);
    CHECK_EQ(espiq_index_near(strtoull(w[0], NULL, 10), (uint32_t)strtoul(w[1], NULL, 10)), strtoull(w[2], NULL, 10));
}
static void test_index(void) { lines("index.txt", 14, each_index); }

/* Every frame of a sequence is valid, the answers belong to the commands, and the reports count the samples. */
static struct { espiq_frame_t f; uint8_t p[2100]; int n; uint32_t seq; bool open; uint64_t next, gaps, credit; } s;
static void keep(void *ctx, const espiq_frame_t *f)
{
    (void)ctx;
    s.f = *f;
    memcpy(s.p, f->payload, f->len);
    s.n++;
}
static void each_step(int n, char **w)
{
    static uint8_t in[LINE / 2], buf[8 + 4096 + 4 + 8];
    CHECK_EQ(n, 3);
    const bool host = !strcmp(w[0], "host");
    CHECK(host || !strcmp(w[0], "device"));
    espiq_rx_t rx;
    espiq_rx_init(&rx, buf, sizeof buf, 4096);
    s.n = 0;
    espiq_rx_feed(&rx, in, unhex(w[2], strlen(w[2]), in), keep, NULL);
    espiq_rx_idle(&rx, keep, NULL);
    CHECK_EQ(s.n, 1);
    CHECK_EQ(rx.discarded_bytes, 0);
    const uint64_t index = espiq_index_near(s.next, s.f.aux);
    switch (s.f.kind) {
    case ESPIQ_KIND_CMD: CHECK(host && !s.open); s.seq = s.f.aux; s.open = true; break;
    case ESPIQ_KIND_RSP:
        CHECK(!host && s.open);
        CHECK_EQ(s.f.aux, s.seq);
        CHECK(s.f.len <= 1024);
        s.open = false;
        break;
    case ESPIQ_KIND_DATA:
        CHECK_EQ(host, s.f.sid == 1);
        CHECK(index >= s.next);
        s.gaps += index - s.next;
        s.next = index + s.f.len / 4;
        if (host) CHECK(s.next <= s.credit);
        break;
    case ESPIQ_KIND_SINFO:
        CHECK_EQ(s.f.len, 80);
        CHECK_EQ(espiq_get_u64(s.p), s.next);
        CHECK_EQ(espiq_get_u64(s.p + 48), s.gaps);
        break;
    case ESPIQ_KIND_TXSTAT:
        CHECK_EQ(s.f.len, 72);
        CHECK_EQ(espiq_get_u64(s.p + 16), s.next);
        s.credit = espiq_get_u64(s.p + 24);
        CHECK_EQ(s.credit, espiq_get_u64(s.p + 8) + 384);      /* ring - reserve */
        break;
    default: CHECK(!host); break;
    }
}
static void test_sequences(void)
{
    lines("sequence_rx.txt", 20, each_step);
    CHECK_EQ(s.next, 96);
    memset(&s, 0, sizeof s);
    lines("sequence_tx.txt", 20, each_step);
    CHECK_EQ(s.next, 512);
    CHECK_EQ(s.gaps, 0);
}

int main(void)
{
    RUN(test_crc);
    RUN(test_items);
    RUN(test_payloads);
    RUN(test_receiver);
    RUN(test_index);
    RUN(test_sequences);
    return test_summary();
}
