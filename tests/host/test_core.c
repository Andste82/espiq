/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq_core against the fake chip: dispatcher, GET_INFO, GET_CAPS paging, GET/SET rules, repeated commands. */
#include <stdlib.h>
#include <string.h>

#include "espiq/core.h"
#include "espiq/items.h"
#include "fake_chip.h"
#include "sequence.h"
#include "test.h"

/* ---------- output capture: every committed frame is encoded like the transport would ---------- */
static uint8_t obufs[2][ESPIQ_HDR_LEN + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN];   /* control, DATA */
typedef struct { uint8_t kind, sid; bool pcrc; uint32_t aux; uint16_t len; uint8_t p[ESPIQ_MIN_PAYLOAD]; } out_t;
static out_t last, log_[16];   /* the last RSP or EVT; the last 16 frames */
static int n_out, data_refused, refuse_data;

/* Hooks of continuous streams; the test script runs in receive(), call number loop.calls. */
static struct { uint32_t payload; int depth, enters, services, calls, windows; void (*script)(int call); } loop;
static uint8_t *o_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx;
    *cap = ESPIQ_MIN_PAYLOAD;
    return obufs[kind == ESPIQ_KIND_DATA] + ESPIQ_HDR_LEN;
}
/* What a host sees of a continuous stream, checked frame by frame. */
static struct {
    bool on;
    uint64_t next, received, gaps, sinfo_index, sinfo_dropped, sinfo_missed, sinfo_retunes, sinfo_freq;
    uint32_t epoch, bad, short_frames, sinfos, max_step;
    uint16_t frame_bytes, evt_reason;
    uint8_t bytes, evt_state;
} track;

static void track_frame(uint8_t kind, uint32_t aux, uint16_t len, const uint8_t *p)
{
    if (kind == ESPIQ_KIND_DATA) {
        uint32_t d = (aux - (uint32_t)track.next) & 0xffffffu;
        if (d > 0x7fffff) track.bad++;
        track.gaps += d;
        track.next += d + len / track.bytes;
        track.received += len / track.bytes;
        track.short_frames += len != track.frame_bytes;
        /* the filtered constant: I = 100 * 32, Q = +7 * 32 after the orientation fix */
        if (track.bytes == 4 && track.received > 200 && !track.gaps)
            track.bad += abs((int16_t)espiq_get_u16(p) - 3200) > 40 || abs((int16_t)espiq_get_u16(p + 2) - 224) > 5;
    } else if (kind == ESPIQ_KIND_SINFO) {
        track.sinfos++;
        if (espiq_get_u32(p + 8) != track.epoch) { track.epoch = espiq_get_u32(p + 8); track.next = 0; }
        track.sinfo_index = espiq_get_u64(p);
        track.bad += track.sinfo_index < track.next;
        track.gaps += track.sinfo_index - track.next;
        track.next = track.sinfo_index;
        track.sinfo_freq = espiq_get_u64(p + 32);
        track.sinfo_dropped = espiq_get_u64(p + 48);
        track.sinfo_missed = espiq_get_u64(p + 56);
        track.sinfo_retunes = espiq_get_u64(p + 64);
    } else if (kind == ESPIQ_KIND_EVT) {
        track.evt_state = p[3];
        track.evt_reason = espiq_get_u16(p + 4);
    }
}

static bool o_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    if (kind == ESPIQ_KIND_DATA && loop.depth > 0) CHECK(len <= loop.payload);
    (void)ctx;
    if (kind == ESPIQ_KIND_DATA && refuse_data) { data_refused++; return false; }
    uint8_t *obuf = obufs[kind == ESPIQ_KIND_DATA];
    espiq_frame_finish(obuf, kind, sid, aux, len, pcrc);
    if (track.on) track_frame(kind, aux, len, obuf + ESPIQ_HDR_LEN);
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

static void h_enter(uint32_t data_payload) { loop.payload = data_payload; loop.depth++; loop.enters++; }
static void h_leave(void) { loop.depth--; }
static void h_interrupts(bool on) { loop.depth += on ? -1 : 1; loop.windows += on; }
static void h_service(void) { loop.services++; }
static void h_receive(void)
{
    CHECK_EQ(loop.depth, 1);
    if (loop.script) loop.script(loop.calls);
    loop.calls++;
}

static void setup(void)
{
    memset(&fake_calls, 0, sizeof fake_calls);
    espiq_device_info_t info = {.chip_id = 23, .chip_rev = 100, .fw_version = "0.0.1", .build_id = "test",
                                .serial = "00:11", .ref_clock_hz = 48000000, .max_payload = 4096,
                                .transport = ESPIQ_TP_USB_CDC, .boot_id = 0x1234567u};
    espiq_out_t out = {o_begin, o_commit, NULL};
    const espiq_hooks_t hooks = {
        .reboot = hook_reboot, .stream_enter = h_enter, .stream_leave = h_leave, .stream_interrupts = h_interrupts,
        .service = h_service, .receive = h_receive};
    memset(&loop, 0, sizeof loop);
    memset(&track, 0, sizeof track);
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
    core.hooks.stream_enter = NULL;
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

static void begin_stream(uint64_t count)
{
    track.on = true;
    track.bytes = 4;
    track.frame_bytes = 4 * 128;
    CHECK_EQ(start(1, 0, 0, count), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.streams, 0);           /* the engine starts after the reports, from poll() */
    check_state_evt(recent(0), ESPIQ_STATE_RUNNING, 0);
}

static void set_u64(uint16_t seq, uint8_t flags, uint16_t key, uint64_t v, uint8_t bytes, uint16_t want)
{
    uint8_t b[32];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, key, 0);
    if (bytes == 8) espiq_iw_u64(&w, v);
    else if (bytes == 4) espiq_iw_i32(&w, (int32_t)v);
    else espiq_iw_u16(&w, (uint16_t)v);
    espiq_iw_end(&w);
    CHECK_EQ(set(seq, flags, &w), want);
}

static void test_continuous_count(void)
{
    setup();
    begin_stream(1000);
    CHECK_EQ(espiq_core_poll(&core, 0), 0);
    CHECK_EQ(loop.enters, 1);
    CHECK_EQ(loop.depth, 0);
    CHECK_EQ(track.received, 1000);
    CHECK_EQ(track.gaps, 0);
    CHECK_EQ(track.bad, 0);
    CHECK_EQ(track.short_frames, 1);           /* 7 * 128 + 104 */
    CHECK_EQ(track.sinfo_index, 1000);
    CHECK_EQ(track.evt_state, ESPIQ_STATE_ENDED);
    CHECK_EQ(track.evt_reason, 1);
    CHECK_EQ(core.state[0], ESPIQ_STATE_IDLE);
    CHECK_EQ(loop.services > 100, 1);          /* 256000 words / 2048 */
    /* a count on a frame boundary, and a count of one */
    setup(); begin_stream(256); espiq_core_poll(&core, 0);
    CHECK_EQ(track.received, 256); CHECK_EQ(track.short_frames, 0);
    setup(); begin_stream(1); espiq_core_poll(&core, 0);
    CHECK_EQ(track.received, 1); CHECK_EQ(track.evt_state, ESPIQ_STATE_ENDED);
}

static void live_script(int k)
{
    if (k == 20) CHECK_EQ(cmd(2, ESPIQ_OP_PING, "abc", 3), ESPIQ_ST_OK);
    if (k == 30) set_u64(3, 0, ESPIQ_KEY_GAIN, 5000, 4, ESPIQ_ST_OK);
    if (k == 31) { CHECK_EQ(track.sinfo_retunes, 0); CHECK_EQ(espiq_get_u32(recent(0)->p + 40), 5000); }
    if (k == 40) set_u64(4, 0, ESPIQ_KEY_FREQ, 2450000000ull, 8, ESPIQ_ST_OK);
    if (k == 42) {
        CHECK_EQ(track.sinfo_retunes, 1);
        CHECK_EQ(track.sinfo_freq, 2450000000ull);
        CHECK_EQ(track.sinfo_dropped, 101);    /* 26000 / 256; the rest of 144 words keeps the phase */
        CHECK_EQ(track.gaps, 101);
    }
    if (k == 50) set_u64(5, 0, ESPIQ_KEY_PROFILE, 1, 2, ESPIQ_ST_RESTART_NEEDED);
    if (k == 51) set_u64(6, ESPIQ_SET_ALLOW_RESTART, ESPIQ_KEY_PROFILE, 7, 2, ESPIQ_ST_NOT_SUPPORTED);   /* snapshot */
    if (k == 60) CHECK_EQ(cmd(7, ESPIQ_OP_STREAM_START, "\0", 1), ESPIQ_ST_STATE);
    if (k == 70) {
        CHECK_EQ(cmd(8, ESPIQ_OP_STREAM_STOP, "\0", 1), ESPIQ_ST_OK);
        CHECK_EQ(cmd(9, ESPIQ_OP_STREAM_START, "\0", 1), ESPIQ_ST_BUSY_RADIO);   /* the engine still runs */
    }
    CHECK(k <= 70);
}

static void test_continuous_live(void)
{
    setup();
    begin_stream(0);
    loop.script = live_script;
    espiq_core_poll(&core, 0);
    CHECK_EQ(loop.calls, 71);
    CHECK_EQ(loop.windows, 1);                 /* interrupts on for the tune only */
    CHECK_EQ(loop.depth, 0);
    CHECK_EQ(track.bad, 0);
    CHECK_EQ(track.gaps, 101);
    CHECK_EQ(track.evt_state, ESPIQ_STATE_IDLE);
    CHECK_EQ(track.evt_reason, 0);
    /* 70 harvests of 8192 words and the 26000 of the retune are 2341 samples; the last frame was open */
    CHECK_EQ((70 * 8192 + 26000) / 256, 2341);
    CHECK(track.next <= 2341 && track.next > 2341 - 128);
    CHECK_EQ(track.sinfo_index, track.next);
    CHECK_EQ(core.state[0], ESPIQ_STATE_IDLE);
}

static void restart_script(int k)
{
    if (k == 20) {
        track.bytes = 2;
        track.frame_bytes = 2 * 256;
        set_u64(2, ESPIQ_SET_ALLOW_RESTART, ESPIQ_KEY_PROFILE, 1, 2, ESPIQ_ST_OK);
        check_state_evt(recent(0), ESPIQ_STATE_RUNNING, 5);
        CHECK_EQ(track.epoch, 2);
        CHECK_EQ(track.sinfo_index, 0);
        CHECK_EQ(recent(1)->p[13], ESPIQ_FMT_CI8);
        track.received = 0;
    }
}

static void test_continuous_restart(void)
{
    setup();
    begin_stream(2000);
    loop.script = restart_script;
    espiq_core_poll(&core, 0);
    CHECK_EQ(fake_calls.streams, 2);
    CHECK_EQ(loop.enters, 2);
    CHECK_EQ(loop.depth, 0);
    CHECK_EQ(track.received, 2000);            /* the count starts anew */
    CHECK_EQ(track.gaps, 0);
    CHECK_EQ(track.bad, 0);
    CHECK_EQ(track.evt_state, ESPIQ_STATE_ENDED);
}

static void refuse_script(int k) { refuse_data = k >= 10 && k < 20; }
static void reboot_script(int k)
{
    if (k == 5) { CHECK_EQ(cmd(2, ESPIQ_OP_REBOOT, "\0", 1), ESPIQ_ST_OK); CHECK_EQ(reboots, 0); }
}

static void test_continuous_faults(void)
{
    /* two lost ring passes: the index moves on, the count ends in time */
    setup();
    fake_calls.gap_at = 10;
    fake_calls.gap_words = 30000;
    begin_stream(1000);
    espiq_core_poll(&core, 0);
    CHECK_EQ(track.gaps, 117);
    CHECK_EQ(track.received, 1000 - 117);
    CHECK_EQ(track.sinfo_missed, 1);
    CHECK_EQ(track.sinfo_dropped, 117);
    CHECK_EQ(track.sinfo_index, 1000);
    CHECK_EQ(track.bad, 0);

    /* a full transport: whole frames are dropped and counted */
    setup();
    begin_stream(2000);
    loop.script = refuse_script;
    espiq_core_poll(&core, 0);
    CHECK(track.gaps > 0);
    CHECK_EQ(track.gaps % 128, 0);
    CHECK_EQ(track.sinfo_dropped, track.gaps);
    CHECK_EQ(track.received + track.gaps, 2000);
    CHECK_EQ(track.sinfo_missed, 0);
    CHECK_EQ(track.bad, 0);

    /* the hardware fails: reported once, then idle */
    setup();
    fake_calls.fail_stream = 1;
    begin_stream(0);
    espiq_core_poll(&core, 0);
    CHECK_EQ(track.evt_state, ESPIQ_STATE_ABORTED);
    CHECK_EQ(track.evt_reason, 2);
    CHECK_EQ(core.state[0], ESPIQ_STATE_IDLE);

    /* REBOOT inside the loop waits until interrupts are on again */
    setup();
    reboots = 0;
    begin_stream(0);
    loop.script = reboot_script;
    espiq_core_poll(&core, 0);
    CHECK_EQ(reboots, 1);
    CHECK_EQ(loop.depth, 0);
}

/* Device features: FREQ_CORR and the correction modes of a chip that has them; EVT LOG. */
static espiq_caps_t corr_caps;
static uint8_t corr_dc;
static const espiq_caps_t *corr_caps_of(uint8_t t, uint32_t baud) { (void)t; (void)baud; return &corr_caps; }
static espiq_err_t corr_set(uint8_t sid, uint8_t dc, uint8_t iq) { (void)sid; (void)iq; corr_dc = dc; return ESPIQ_OK; }
static uint16_t set_corr(uint16_t seq, int32_t ppb)
{
    uint8_t b[16];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ_CORR, 0xFF); espiq_iw_i32(&w, ppb); espiq_iw_end(&w);
    return set(seq, 0, &w);
}
static void test_corrections(void)
{
    setup();
    CHECK_EQ(set_corr(1, 1000), ESPIQ_ST_UNKNOWN_KEY);          /* the plain fake has no FREQ_CORR */

    static espiq_stream_caps_t s;
    espiq_chip_t chip = fake_chip;
    corr_caps = *fake_chip.caps(0, 0);
    s = corr_caps.streams[0];
    s.dc_modes = 1u << 0 | 1u << 1 | 1u << 2;
    corr_caps.streams = &s;
    corr_caps.n_streams = 1;
    corr_caps.device_flags = ESPIQ_DF_FREQ_CORR;
    chip.caps = corr_caps_of;
    chip.set_corrections = corr_set;
    const espiq_device_info_t info = {.max_payload = 1024, .boot_id = 1};
    const espiq_out_t out = {o_begin, o_commit, NULL};
    const espiq_hooks_t hooks = {.reboot = hook_reboot};
    CHECK_EQ(espiq_core_init(&core, &chip, &info, &out, &hooks), ESPIQ_OK);
    CHECK_EQ(core.set[0].dc_corr, 2);                            /* the most thorough one, and the chip knows it */
    CHECK_EQ(corr_dc, 2);
    CHECK_EQ(set_corr(2, -25000), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.last_corr, -25000);
    CHECK_EQ(fake_calls.last_tune_hz, core.set[0].wanted_hz);
    CHECK_EQ(set_corr(3, 100001), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(set_corr(4, -100001), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(core.freq_corr_ppb, -25000);
    fake_calls.fail_tune = 1;
    CHECK_EQ(set_corr(5, 30000), ESPIQ_ST_HW_FAIL);
    CHECK_EQ(core.freq_corr_ppb, -25000);

    char text[200];
    memset(text, 'a', sizeof text);
    text[199] = 0;
    espiq_core_log(&core, 2, text);
    CHECK_EQ(last.kind, ESPIQ_KIND_EVT);
    CHECK_EQ(last.len, 3 + ESPIQ_LOG_MAX);
    CHECK_EQ(espiq_get_u16(last.p), ESPIQ_EVT_LOG);
    CHECK_EQ(last.p[2], 2);

    /* at most 20 in any second (PROTOCOL.md 8), and it goes on afterwards */
    uint32_t sent[1000], n = 0;
    for (uint32_t ms = 0; ms < 5000; ms += 7) {
        last.kind = 0;
        core.now_ms = 5000 + ms;
        espiq_core_log(&core, 2, "x");
        if (last.kind == ESPIQ_KIND_EVT) sent[n++] = ms;
    }
    CHECK(n >= 40);
    for (uint32_t k = 20; k < n; k++) CHECK(sent[k] - sent[k - 20] >= 1000);
}

static void test_reboot(void)
{
    setup();
    reboots = 0;
    CHECK_EQ(cmd(1, ESPIQ_OP_REBOOT, "\1", 1), ESPIQ_ST_NOT_SUPPORTED);   /* bootloader mode: not yet */
    CHECK_EQ(cmd(2, ESPIQ_OP_REBOOT, "\0", 1), ESPIQ_ST_OK);
    CHECK_EQ(reboots, 1);
}

static answer_t send(const uint8_t *b, size_t n)
{
    espiq_rx_t rx;
    const int before = n_out;
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 4096);
    espiq_rx_feed(&rx, b, n, espiq_core_on_frame, &core);
    CHECK(n_out > before);
    const out_t *o = &log_[before % 16];
    CHECK_EQ(o->kind, ESPIQ_KIND_RSP);
    return (answer_t){o->aux, espiq_get_u16(o->p), espiq_get_u16(o->p + 2)};
}
static void test_sequence(void)
{
    setup();
    play_sequence(VECTORS "/sequence_rx.txt", "stream_stop_1", send);     /* this device has one stream */
    CHECK_EQ(fake_calls.last_tune_hz, 2441000000u);
    CHECK_EQ(fake_calls.last_gain, 6000);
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
    RUN(test_continuous_count);
    RUN(test_continuous_live);
    RUN(test_continuous_restart);
    RUN(test_continuous_faults);
    RUN(test_corrections);
    RUN(test_reboot);
    RUN(test_sequence);
    return test_summary();
}
