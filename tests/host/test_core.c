/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq_core against the fake chip: dispatcher, GET_INFO, GET_CAPS paging, GET/SET rules, repeated commands. */
#include <string.h>

#include "espiq/core.h"
#include "espiq/items.h"
#include "fake_chip.h"
#include "test.h"

/* ---------- output capture: every committed frame is encoded like the transport would ---------- */
static uint8_t obuf[ESPIQ_HDR_LEN + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN];
static struct { uint8_t kind; uint32_t aux; uint16_t len; uint8_t p[ESPIQ_MIN_PAYLOAD]; } last;
static int n_out;

static uint8_t *o_begin(void *ctx, size_t *cap) { (void)ctx; *cap = ESPIQ_MIN_PAYLOAD; return obuf + ESPIQ_HDR_LEN; }
static void o_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len)
{
    (void)ctx;
    espiq_frame_finish(obuf, kind, sid, aux, len, true);
    last.kind = kind; last.aux = aux; last.len = len;
    memcpy(last.p, obuf + ESPIQ_HDR_LEN, len);
    n_out++;
}

static espiq_core_t core;
static int reboots;
static void hook_reboot(uint8_t mode) { (void)mode; reboots++; }

static void setup(void)
{
    memset(&fake_calls, 0, sizeof fake_calls);
    espiq_device_info_t info = {.chip_id = 23, .chip_rev = 100, .fw_version = "0.0.1", .build_id = "test",
                                .serial = "00:11", .ref_clock_hz = 48000000, .max_payload = 4096,
                                .transport = ESPIQ_TP_USB_CDC, .boot_id = 0x1234567u};
    espiq_out_t out = {o_begin, o_commit, NULL};
    espiq_hooks_t hooks = {hook_reboot};
    CHECK_EQ(espiq_core_init(&core, &fake_chip, &info, &out, &hooks), ESPIQ_OK);
    n_out = 0;
}

/* Sends a CMD through a real receiver, as the transport does. Returns the RSP status. */
static uint8_t rxbuf[8 + 4096 + 12];
static uint16_t cmd(uint16_t seq, uint16_t op, const void *args, size_t n)
{
    uint8_t pl[1024], fr[1100];
    espiq_put_u16(pl, op);
    if (n) memcpy(pl + 2, args, n);
    size_t m = espiq_frame_encode(fr, sizeof fr, ESPIQ_KIND_CMD, 0, seq, pl, (uint16_t)(n + 2), true);
    espiq_rx_t rx;
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 4096);
    int before = n_out;
    espiq_rx_feed(&rx, fr, m, espiq_core_on_frame, &core);
    CHECK_EQ(n_out, before + 1);
    CHECK_EQ(last.kind, ESPIQ_KIND_RSP);
    CHECK_EQ(last.aux, seq);
    CHECK_EQ(espiq_get_u16(last.p), op);
    return espiq_get_u16(last.p + 2);
}

/* Finds item (key, scope) in the last RSP's results (after skip bytes); returns its value or NULL. */
static const uint8_t *find(uint16_t key, uint8_t scope, size_t skip, uint8_t *len)
{
    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, last.p + 4 + skip, last.len - 4 - skip);
    while (espiq_ir_next(&r, &it))
        if (it.key == key && it.scope == scope) { if (len) *len = it.len; return it.value; }
    return NULL;
}

/* SET with one or more items, built by the caller in an item writer. */
static uint16_t set(uint16_t seq, uint8_t flags, const espiq_iw_t *w)
{
    uint8_t a[600];
    a[0] = flags;
    memcpy(a + 1, w->buf, w->len);
    return cmd(seq, ESPIQ_OP_SET, a, w->len + 1);
}

/* ---------- tests ---------- */

static void test_init_defaults(void)
{
    setup();
    CHECK_EQ(fake_calls.tune, 1);
    CHECK_EQ(fake_calls.last_tune_hz, 2440000000ull);
    CHECK_EQ(fake_calls.gain, 1);
    CHECK_EQ(core.set[0].gain_cdb, 7600);
    CHECK_EQ(core.set[0].frame_samples, 128);
    CHECK_EQ(core.set[0].dc_corr, 1);
    espiq_core_send_boot(&core);
    CHECK_EQ(last.kind, ESPIQ_KIND_EVT);
    CHECK_EQ(espiq_get_u16(last.p), ESPIQ_EVT_BOOT);
}

static void test_ping_and_unknown(void)
{
    setup();
    const uint8_t tok[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK_EQ(cmd(1, ESPIQ_OP_PING, tok, 8), ESPIQ_ST_OK);
    CHECK_EQ(last.len, 4 + 8);
    CHECK(memcmp(last.p + 4, tok, 8) == 0);
    uint8_t big[65] = {0};
    CHECK_EQ(cmd(2, ESPIQ_OP_PING, big, 65), ESPIQ_ST_BAD_FRAME);
    CHECK_EQ(cmd(3, 0x7777, NULL, 0), ESPIQ_ST_UNKNOWN_OPCODE);
    CHECK_EQ(cmd(4, ESPIQ_OP_CALIBRATE, "\0\0", 2), ESPIQ_ST_NOT_SUPPORTED);
}

static void test_get_info(void)
{
    setup();
    uint8_t a[2];
    espiq_put_u16(a, 512);
    CHECK_EQ(cmd(1, ESPIQ_OP_GET_INFO, a, 2), ESPIQ_ST_BAD_FRAME);   /* below MIN_PAYLOAD */
    espiq_put_u16(a, 2048);
    CHECK_EQ(cmd(2, ESPIQ_OP_GET_INFO, a, 2), ESPIQ_ST_OK);
    CHECK_EQ(core.link_max_payload, 2048);
    uint8_t len;
    const uint8_t *v = find(ESPIQ_INFO_PROTO, 0xFF, 0, &len);
    CHECK(v && len == 2 && v[0] == 1 && v[1] == 0);
    v = find(ESPIQ_INFO_BOOT_ID, 0xFF, 0, &len);
    CHECK(v && espiq_get_u32(v) == 0x1234567u);
    v = find(ESPIQ_INFO_FW, 0xFF, 0, &len);
    CHECK(v && len == 5 && memcmp(v, "0.0.1", 5) == 0);
}

/* Pages concatenate to the full list, each fits 1024 bytes, next_page chains to 0, and nothing is lost. */
static void test_get_caps_paging(void)
{
    setup();
    unsigned profiles = 0, bands = 0, pages = 0, throughput = 0;
    uint16_t page = 0;
    for (;;) {
        uint8_t a[2];
        espiq_put_u16(a, page);
        CHECK_EQ(cmd(10 + page, ESPIQ_OP_GET_CAPS, a, 2), ESPIQ_ST_OK);
        CHECK(last.len <= ESPIQ_MIN_PAYLOAD);
        pages++;
        uint16_t next = espiq_get_u16(last.p + 4);
        espiq_ir_t r;
        espiq_item_t it;
        espiq_ir_init(&r, last.p + 6, last.len - 6);
        while (espiq_ir_next(&r, &it)) {
            if (it.key == ESPIQ_CAP_PROFILE) {
                profiles++;
                CHECK(it.len >= ESPIQ_PROFILE_FIXED_LEN);
            }
            if (it.key == ESPIQ_CAP_FREQ_RANGE) bands++;
            if (it.key == ESPIQ_CAP_THROUGHPUT) { throughput++; CHECK_EQ(espiq_get_u32(it.value), 800000); }
        }
        CHECK(!r.bad);
        if (!next) break;
        CHECK_EQ(next, page + 1);
        page = next;
        if (pages > 10) break;
    }
    CHECK(pages >= 2);
    CHECK_EQ(profiles, fake_n_profiles);
    CHECK_EQ(bands, 2);
    CHECK_EQ(throughput, 1);
    uint8_t a[2];
    espiq_put_u16(a, (uint16_t)(page + 1));
    CHECK_EQ(cmd(99, ESPIQ_OP_GET_CAPS, a, 2), ESPIQ_ST_OUT_OF_RANGE);
}

static void test_get(void)
{
    setup();
    uint8_t a[9];
    espiq_put_u16(a, ESPIQ_KEY_FREQ); a[2] = 0;
    espiq_put_u16(a + 3, ESPIQ_KEY_TEMP); a[5] = 0xFF;
    espiq_put_u16(a + 6, ESPIQ_KEY_GAIN); a[8] = 0;
    CHECK_EQ(cmd(1, ESPIQ_OP_GET, a, 9), ESPIQ_ST_OK);
    const uint8_t *v = find(ESPIQ_KEY_FREQ, 0, 0, NULL);
    CHECK(v && espiq_get_u64(v) == 2440000000ull);
    v = find(ESPIQ_KEY_TEMP, 0xFF, 0, NULL);
    CHECK(v && espiq_get_u16(v) == 3150);
    espiq_put_u16(a, ESPIQ_KEY_DIG_GAIN); a[2] = 0;    /* a TX key on an RX stream */
    CHECK_EQ(cmd(2, ESPIQ_OP_GET, a, 3), ESPIQ_ST_UNKNOWN_KEY);
    v = find(ESPIQ_KEY_ERR_DETAIL, 0, 0, NULL);
    CHECK(v && espiq_get_u16(v) == ESPIQ_KEY_DIG_GAIN);
    a[2] = 5;                                            /* no stream 5 */
    espiq_put_u16(a, ESPIQ_KEY_FREQ);
    CHECK_EQ(cmd(3, ESPIQ_OP_GET, a, 3), ESPIQ_ST_UNKNOWN_KEY);
}

static void test_set_atomic(void)
{
    setup();
    uint8_t b[256];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 2450000400ull); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_GAIN, 0); espiq_iw_i32(&w, 9000); espiq_iw_end(&w);   /* above max */
    int tunes = fake_calls.tune;
    CHECK_EQ(set(1, 0, &w), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(fake_calls.tune, tunes);                  /* nothing applied */
    CHECK_EQ(core.set[0].freq_hz, 2440000000ull);
    const uint8_t *v = find(ESPIQ_KEY_ERR_DETAIL, 0, 0, NULL);
    CHECK(v && espiq_get_u16(v) == ESPIQ_KEY_GAIN && espiq_get_u16(v + 2) == ESPIQ_REASON_ABOVE_MAX);

    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 2450000400ull); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_GAIN, 0); espiq_iw_i32(&w, 4040); espiq_iw_end(&w);
    CHECK_EQ(set(2, 0, &w), ESPIQ_ST_OK);
    CHECK_EQ(core.set[0].freq_hz, 2450000000ull);     /* rounded to the 1 kHz step */
    CHECK_EQ(core.set[0].gain_cdb, 4000);              /* rounded to the 1 dB step */
    v = find(ESPIQ_KEY_FREQ, 0, 0, NULL);
    CHECK(v && espiq_get_u64(v) == 2450000000ull);     /* the reply carries effective values... */
    CHECK(find(ESPIQ_KEY_SINFO_PERIOD, 0, 0, NULL));   /* ...of every setting of the scope */

    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_TEMP, 0xFF); espiq_iw_i16(&w, 0); espiq_iw_end(&w);
    CHECK_EQ(set(3, 0, &w), ESPIQ_ST_OUT_OF_RANGE);
    v = find(ESPIQ_KEY_ERR_DETAIL, 0xFF, 0, NULL);
    CHECK(v && espiq_get_u16(v + 2) == ESPIQ_REASON_READ_ONLY);

    fake_calls.fail_tune = 1;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 2460000000ull); espiq_iw_end(&w);
    CHECK_EQ(set(4, 0, &w), ESPIQ_ST_HW_FAIL);
    CHECK_EQ(core.set[0].freq_hz, 2450000000ull);
}

static void test_set_band_profile(void)
{
    setup();
    uint8_t b[256];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 5500000000ull); espiq_iw_end(&w);
    CHECK_EQ(set(1, 0, &w), ESPIQ_ST_OK);
    CHECK_EQ(core.set[0].band, 1);
    CHECK_EQ(core.set[0].gain_cdb, 6000);              /* 7600 clamped to band 1's maximum */
    CHECK_EQ(fake_calls.last_gain, 6000);

    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, 0); espiq_iw_u16(&w, 1); espiq_iw_end(&w);   /* band 0 only */
    CHECK_EQ(set(2, 0, &w), ESPIQ_ST_OUT_OF_RANGE);
    const uint8_t *v = find(ESPIQ_KEY_ERR_DETAIL, 0, 0, NULL);
    CHECK(v && espiq_get_u16(v) == ESPIQ_KEY_PROFILE && espiq_get_u16(v + 2) == ESPIQ_REASON_COMBINATION);

    /* PROFILE is applied first even when it comes last in the list; it resets FORMAT and FRAME_SAMPLES */
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 2440000000ull); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_FRAME_SAMPLES, 0); espiq_iw_u16(&w, 300); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, 0); espiq_iw_u16(&w, 1); espiq_iw_end(&w);
    CHECK_EQ(set(3, 0, &w), ESPIQ_ST_OK);
    CHECK_EQ(core.set[0].profile, 1);
    CHECK_EQ(core.set[0].format, ESPIQ_FMT_CI8);
    CHECK_EQ(core.set[0].frame_samples, 300);

    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, 0); espiq_iw_u8(&w, ESPIQ_FMT_CI16); espiq_iw_end(&w);   /* profile 1: ci8 only */
    CHECK_EQ(set(4, 0, &w), ESPIQ_ST_OUT_OF_RANGE);
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FRAME_SAMPLES, 0); espiq_iw_u16(&w, 301); espiq_iw_end(&w);     /* multiple of 2 */
    CHECK_EQ(set(5, 0, &w), ESPIQ_ST_OUT_OF_RANGE);
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FRAME_SAMPLES, 0); espiq_iw_u16(&w, 1000); espiq_iw_end(&w);    /* 2000 B > 1024 link */
    CHECK_EQ(set(6, 0, &w), ESPIQ_ST_OUT_OF_RANGE);
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_LO_OFFSET, 0); espiq_iw_i32(&w, 100000); espiq_iw_end(&w);     /* no PF_SHIFT */
    CHECK_EQ(set(7, 0, &w), ESPIQ_ST_OUT_OF_RANGE);
}

/* 4.2: a repeat (same seq, opcode, pcrc) of a non-idempotent command is answered from memory, not executed;
 * the same seq with other content is executed; GET_INFO clears the memory. */
static void test_repeats(void)
{
    setup();
    uint8_t b[64];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 2450000000ull); espiq_iw_end(&w);
    int t0 = fake_calls.tune;
    CHECK_EQ(set(5, 0, &w), ESPIQ_ST_OK);
    CHECK_EQ(set(5, 0, &w), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.tune, t0 + 1);
    CHECK_EQ(core.repeats, 1);
    CHECK(find(ESPIQ_KEY_FREQ, 0, 0, NULL) != NULL);  /* the stored reply is complete */

    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 2460000000ull); espiq_iw_end(&w);
    CHECK_EQ(set(5, 0, &w), ESPIQ_ST_OK);              /* same seq, other payload: a new command */
    CHECK_EQ(fake_calls.tune, t0 + 2);
    uint8_t a[2];
    espiq_put_u16(a, 1024);
    CHECK_EQ(cmd(6, ESPIQ_OP_GET_INFO, a, 2), ESPIQ_ST_OK);
    CHECK_EQ(set(5, 0, &w), ESPIQ_ST_OK);              /* after GET_INFO: executed again */
    CHECK_EQ(fake_calls.tune, t0 + 3);
    CHECK_EQ(cmd(7, ESPIQ_OP_STREAM_STOP, "\0", 1), ESPIQ_ST_STATE);   /* idle stream */
    CHECK_EQ(cmd(8, ESPIQ_OP_STREAM_START, "\0", 1), ESPIQ_ST_NOT_SUPPORTED);
}

static void test_reboot(void)
{
    setup();
    reboots = 0;
    CHECK_EQ(cmd(1, ESPIQ_OP_REBOOT, "\1", 1), ESPIQ_ST_NOT_SUPPORTED);   /* bootloader mode: not yet */
    CHECK_EQ(cmd(2, ESPIQ_OP_REBOOT, "\0", 1), ESPIQ_ST_OK);
    CHECK_EQ(reboots, 1);
}

int main(void)
{
    RUN(test_init_defaults);
    RUN(test_ping_and_unknown);
    RUN(test_get_info);
    RUN(test_get_caps_paging);
    RUN(test_get);
    RUN(test_set_atomic);
    RUN(test_set_band_profile);
    RUN(test_repeats);
    RUN(test_reboot);
    return test_summary();
}
