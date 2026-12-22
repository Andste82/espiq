/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq_core against the fake chip: dispatcher, GET_INFO, GET_CAPS paging, GET/SET rules, repeated commands. */
#include <string.h>

#include "espiq/core.h"
#include "espiq/items.h"
#include "fake_chip.h"
#include "test.h"

/* ---------- output capture: every committed frame is encoded like the transport would ---------- */
static uint8_t obuf[ESPIQ_HDR_LEN + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN];
typedef struct { uint8_t kind, sid; bool pcrc; uint32_t aux; uint16_t len; uint8_t p[ESPIQ_MIN_PAYLOAD]; } out_t;
static out_t last, log_[16];   /* the last RSP or EVT; the last 16 frames */
static int n_out, data_refused, refuse_data;

static uint8_t *o_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx; (void)kind;
    *cap = ESPIQ_MIN_PAYLOAD;
    return obuf + ESPIQ_HDR_LEN;
}
static bool o_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx;
    if (kind == ESPIQ_KIND_DATA && refuse_data) { data_refused++; return false; }
    espiq_frame_finish(obuf, kind, sid, aux, len, pcrc);
    out_t *o = &log_[n_out++ % 16];
    o->kind = kind; o->sid = sid; o->aux = aux; o->len = len; o->pcrc = pcrc;
    memcpy(o->p, obuf + ESPIQ_HDR_LEN, len);
    if (kind == ESPIQ_KIND_RSP || kind == ESPIQ_KIND_EVT) last = *o;
    return true;
}
/* Frame k counted from the newest (0). */
static const out_t *recent(int k) { return &log_[(n_out - 1 - k) % 16]; }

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
    refuse_data = data_refused = 0;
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
    CHECK(n_out > before);
    last = log_[before % 16];      /* the RSP comes first, reports of a stream follow it */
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

static uint16_t start(uint16_t seq, uint8_t sid, uint8_t scope, uint64_t count)
{
    uint8_t a[32] = {sid};
    espiq_iw_t w;
    espiq_iw_init(&w, a + 1, sizeof a - 1);
    espiq_iw_begin(&w, ESPIQ_KEY_START_COUNT, scope);
    espiq_iw_u64(&w, count);
    espiq_iw_end(&w);
    return cmd(seq, ESPIQ_OP_STREAM_START, a, w.len + 1);
}

static void use_profile(uint16_t seq, uint16_t id)
{
    uint8_t b[16];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, 0);
    espiq_iw_u16(&w, id);
    espiq_iw_end(&w);
    CHECK_EQ(set(seq, 0, &w), ESPIQ_ST_OK);
}

static void check_sinfo(const out_t *f, uint64_t index, uint32_t epoch, uint8_t state)
{
    CHECK_EQ(f->kind, ESPIQ_KIND_SINFO);
    CHECK(f->pcrc);
    CHECK_EQ(f->len, 80);
    CHECK_EQ(espiq_get_u64(f->p), index);
    CHECK_EQ(espiq_get_u32(f->p + 8), epoch);
    CHECK_EQ(f->p[12], state);
    CHECK_EQ(espiq_get_u32(f->p + 24), 20000000);
    CHECK_EQ(espiq_get_u32(f->p + 72), 0x1234567u);
}

static void check_state_evt(const out_t *f, uint8_t state, uint16_t reason)
{
    CHECK_EQ(f->kind, ESPIQ_KIND_EVT);
    CHECK_EQ(f->len, 6);
    CHECK_EQ(espiq_get_u16(f->p), ESPIQ_EVT_STREAM_STATE);
    CHECK_EQ(f->p[2], 0);
    CHECK_EQ(f->p[3], state);
    CHECK_EQ(espiq_get_u16(f->p + 4), reason);
}

static void test_snapshot(void)
{
    setup();
    use_profile(1, 7);
    CHECK_EQ(start(2, 0, 0, 600), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.last_count, 600);
    CHECK_EQ(last.len, 8);
    CHECK_EQ(espiq_get_u32(last.p + 4), 1);
    check_sinfo(recent(1), 0, 1, ESPIQ_STATE_RUNNING);          /* right after the RSP, before any DATA */
    check_state_evt(recent(0), ESPIQ_STATE_RUNNING, 0);
    CHECK_EQ(start(3, 0, 0, 600), ESPIQ_ST_STATE);

    /* 256 + 256 + 88 samples, consecutive, mirrored spectrum corrected */
    uint32_t pos = 0;
    static const uint32_t sizes[] = {256, 256, 88};
    for (int k = 0; k < 3; k++) {
        int before = n_out;
        uint32_t wait = espiq_core_poll(&core, 5);
        const out_t *f = &log_[before % 16];
        CHECK_EQ(f->kind, ESPIQ_KIND_DATA);
        CHECK(!f->pcrc);
        CHECK_EQ(f->aux, pos);
        CHECK_EQ(f->len, 4 * sizes[k]);
        int bad = 0;
        for (uint32_t i = 0; i < sizes[k]; i++) {
            int raw = (int)((pos + i + 512) & 1023);
            raw = raw >= 512 ? raw - 1024 : raw;
            int16_t want_i = (int16_t)(raw * 32);
            bad += (int16_t)espiq_get_u16(f->p + 4 * i) != want_i || (int16_t)espiq_get_u16(f->p + 4 * i + 2) != -96;
        }
        CHECK_EQ(bad, 0);
        pos += sizes[k];
        CHECK_EQ(wait == 0, k < 2);
    }
    check_sinfo(recent(1), 600, 1, ESPIQ_STATE_ENDED);
    check_state_evt(recent(0), ESPIQ_STATE_ENDED, 1);
    int before = n_out;
    CHECK(espiq_core_poll(&core, 6) > 0);
    CHECK_EQ(n_out, before);
    CHECK_EQ(cmd(4, ESPIQ_OP_STREAM_STOP, "\0", 1), ESPIQ_ST_STATE);   /* idle again */
    CHECK_EQ(start(5, 0, 0, 1), ESPIQ_ST_OK);
    CHECK_EQ(espiq_get_u32(last.p + 4), 2);                            /* new epoch */
}

static void test_snapshot_errors(void)
{
    setup();
    CHECK_EQ(start(1, 0, 0, 100), ESPIQ_ST_NOT_SUPPORTED);      /* profile 0 is continuous: not yet */
    use_profile(2, 7);
    CHECK_EQ(start(3, 1, 1, 100), ESPIQ_ST_OUT_OF_RANGE);       /* no such stream */
    CHECK_EQ(start(4, 0, 0xFF, 100), ESPIQ_ST_BAD_FRAME);       /* 7.2: scope must be the sid */
    CHECK_EQ(start(5, 0, 0, 0), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(start(6, 0, 0, 16381), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(cmd(7, ESPIQ_OP_STREAM_START, "\0", 1), ESPIQ_ST_OUT_OF_RANGE);   /* the count is required */
    CHECK_EQ(fake_calls.snapshots, 0);
    fake_calls.fail_snapshot = 1;
    CHECK_EQ(start(8, 0, 0, 100), ESPIQ_ST_HW_FAIL);
    CHECK_EQ(recent(0)->kind, ESPIQ_KIND_RSP);                  /* no state change, no report */
    CHECK_EQ(cmd(9, ESPIQ_OP_STREAM_STOP, "\0", 1), ESPIQ_ST_STATE);
}

static void test_snapshot_flow(void)
{
    setup();
    use_profile(1, 7);
    CHECK_EQ(espiq_core_poll(&core, 1000) > 0, 1);
    CHECK_EQ(start(2, 0, 0, 1000), ESPIQ_ST_OK);
    int snaps = fake_calls.snapshots;
    CHECK_EQ(start(2, 0, 0, 1000), ESPIQ_ST_OK);                /* a repeat gets the stored RSP, no second capture */
    CHECK_EQ(fake_calls.snapshots, snaps);
    CHECK_EQ(recent(0)->kind, ESPIQ_KIND_RSP);

    /* a full transport delays, it does not lose samples; reports continue */
    refuse_data = 1;
    int before = n_out;
    CHECK_EQ(espiq_core_poll(&core, 1050), 1);
    CHECK_EQ(n_out, before);
    CHECK_EQ(espiq_core_poll(&core, 1100), 1);
    CHECK_EQ(n_out, before + 1);
    check_sinfo(recent(0), 0, 1, ESPIQ_STATE_RUNNING);
    CHECK_EQ(data_refused, 2);
    refuse_data = 0;
    espiq_core_poll(&core, 1101);
    CHECK_EQ(recent(0)->kind, ESPIQ_KIND_DATA);
    CHECK_EQ(recent(0)->aux, 0);

    /* a live retune tunes the chip, but the reports keep the frequency of the captured samples */
    uint8_t b[32];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0);
    espiq_iw_u64(&w, 2450000000ull);
    espiq_iw_end(&w);
    CHECK_EQ(set(3, 0, &w), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.last_tune_hz, 2450000000ull);
    /* the running profile again, with another format in effect afterwards, needs a restart */
    core.set[0].format = ESPIQ_FMT_CI8;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, 0);
    espiq_iw_u16(&w, 7);
    espiq_iw_end(&w);
    CHECK_EQ(set(4, 0, &w), ESPIQ_ST_RESTART_NEEDED);
    core.set[0].format = ESPIQ_FMT_CI16;

    CHECK_EQ(cmd(5, ESPIQ_OP_STREAM_STOP, "\0", 1), ESPIQ_ST_OK);
    check_sinfo(recent(1), 256, 1, ESPIQ_STATE_IDLE);
    CHECK_EQ(espiq_get_u64(recent(1)->p + 32), 2440000000ull);
    check_state_evt(recent(0), ESPIQ_STATE_IDLE, 0);
    before = n_out;
    espiq_core_poll(&core, 1200);
    CHECK_EQ(n_out, before);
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
    RUN(test_snapshot);
    RUN(test_snapshot_errors);
    RUN(test_snapshot_flow);
    RUN(test_reboot);
    return test_summary();
}
