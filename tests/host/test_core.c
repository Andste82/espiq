/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq_core against the fake chip: dispatcher, GET_INFO, SET, repeated commands, streams. */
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
static out_t last, log_[16];   /* the last RSP or LOG; the last 16 frames */
static int n_out, data_refused, refuse_data;

/* Hooks of continuous streams; the test script runs in receive(), call number loop.calls. */
static struct { uint32_t payload; int depth, enters, services, calls, windows; void (*script)(int call); } loop;
static uint8_t *o_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx;
    *cap = ESPIQ_MIN_PAYLOAD;
    return obufs[kind == ESPIQ_KIND_DATA] + ESPIQ_HDR_LEN;
}
static espiq_core_t core;
/* What a host sees of a continuous stream, checked frame by frame. */
static struct {
    bool on;
    uint64_t next, received, gaps, sinfo_index, sinfo_freq;
    uint32_t tag, bad, short_frames, sinfos;
    int32_t sinfo_gain;
    uint8_t bytes, state;
} track;

static void track_frame(uint8_t kind, uint32_t aux, uint16_t len, const uint8_t *p)
{
    if (kind == ESPIQ_KIND_DATA) {
        uint32_t d = (aux - (uint32_t)track.next) & 0xffffffu;
        if (d > 0x7fffff) track.bad++;
        track.gaps += d;
        track.next += d + len / track.bytes;
        track.received += len / track.bytes;
        track.short_frames += len != core.info.rx_payload;
        /* the filtered constant: I = 100 * 32, Q = +7 * 32 after the orientation fix */
        if (track.bytes == 4 && track.received > 256 && !track.gaps)
            track.bad += abs((int16_t)espiq_get_u16(p) - 3200) > 40 || abs((int16_t)espiq_get_u16(p + 2) - 224) > 5;
    } else if (kind == ESPIQ_KIND_SINFO) {
        track.sinfos++;
        track.tag = espiq_get_u32(p);
        track.state = p[4];
        track.sinfo_index = espiq_get_u64(p + 8);
        track.bad += track.sinfo_index < track.next;
        track.gaps += track.sinfo_index - track.next;
        track.next = track.sinfo_index;
        track.sinfo_freq = espiq_get_u64(p + 16);
        track.sinfo_gain = (int32_t)espiq_get_u32(p + 24);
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
    if (kind == ESPIQ_KIND_RSP || kind == ESPIQ_KIND_LOG) last = *o;
    return true;
}
/* Frame k counted from the newest (0). */
static const out_t *recent(int k) { return &log_[(n_out - 1 - k) % 16]; }

static int reboots;
static void hook_reboot(void) { CHECK_EQ(loop.depth, 0); reboots++; }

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

static void setup_link(uint16_t rx_payload)
{
    memset(&fake_calls, 0, sizeof fake_calls);
    espiq_device_info_t info = {.chip_id = 23, .chip_rev = 100, .fw_version = "0.0.1",
                                .serial = "00:11", .max_payload = 4096, .rx_payload = rx_payload};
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

static void setup(void) { setup_link(0); }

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

/* Finds item (key, scope) in the last RSP's results; returns its value or NULL. */
static const uint8_t *find(uint16_t key, uint8_t scope, uint8_t *len)
{
    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, last.p + 4, last.len - 4u);
    while (espiq_ir_next(&r, &it))
        if (it.key == key && it.scope == scope) { if (len) *len = it.len; return it.value; }
    return NULL;
}

/* An item of a SET: the value in len bytes. */
typedef struct { uint16_t key; uint8_t scope, len; uint64_t v; } want_t;
static uint16_t set(uint16_t seq, const want_t *t, int n)
{
    uint8_t b[256];
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    for (int i = 0; i < n; i++) {
        espiq_iw_begin(&w, t[i].key, t[i].scope);
        for (int k = 0; k < t[i].len; k++) espiq_iw_u8(&w, (uint8_t)(t[i].v >> 8 * k));
        espiq_iw_end(&w);
    }
    return cmd(seq, ESPIQ_OP_SET, b, w.len);
}
#define SET(seq, ...) set(seq, (const want_t[]){__VA_ARGS__}, sizeof((const want_t[]){__VA_ARGS__}) / sizeof(want_t))
#define FREQ(hz)     {ESPIQ_KEY_FREQ, 0, 8, hz}
#define GAIN(cdb)    {ESPIQ_KEY_GAIN, 0, 4, (uint32_t)(cdb)}
#define PROFILE(id)  {ESPIQ_KEY_PROFILE, 0, 2, id}
#define FORMAT(f)    {ESPIQ_KEY_FORMAT, 0, 1, f}
#define MODE(m)      {ESPIQ_KEY_GAIN_MODE, 0, 1, m}
#define CORR(ppb)    {ESPIQ_KEY_FREQ_CORR, 0xFF, 4, (uint32_t)(ppb)}

/* ---------- commands ---------- */

static void test_init_defaults(void)
{
    setup();
    CHECK_EQ(fake_calls.tune, 1);
    CHECK_EQ(fake_calls.last_tune_hz, 2440000000ull);
    CHECK_EQ(fake_calls.gain, 1);
    CHECK_EQ(core.set[0].gain_cdb, 7600);
    CHECK_EQ(core.set[0].format, ESPIQ_FMT_CI16);
}

static void test_ping_and_unknown(void)
{
    setup();
    static uint8_t tok[ESPIQ_PING_MAX + 1];
    for (size_t k = 0; k < sizeof tok; k++) tok[k] = (uint8_t)(k * 7);
    CHECK_EQ(cmd(1, ESPIQ_OP_PING, tok, ESPIQ_PING_MAX), ESPIQ_ST_OK);
    CHECK_EQ(last.len, 4 + ESPIQ_PING_MAX);
    CHECK(memcmp(last.p + 4, tok, ESPIQ_PING_MAX) == 0);
    CHECK_EQ(cmd(2, ESPIQ_OP_PING, tok, ESPIQ_PING_MAX + 1), ESPIQ_ST_BAD_FRAME);
    CHECK_EQ(cmd(3, ESPIQ_OP_PING, NULL, 0), ESPIQ_ST_OK);
    CHECK_EQ(cmd(4, 0x7777, NULL, 0), ESPIQ_ST_UNKNOWN);
    CHECK_EQ(cmd(5, ESPIQ_OP_LINK_BAUD, "\0\0\0\1", 4), ESPIQ_ST_UNKNOWN);      /* not a UART */
}

/* Everything in one answer: the device, then what the stream can do. */
static void test_get_info(void)
{
    setup();
    CHECK_EQ(cmd(1, ESPIQ_OP_GET_INFO, NULL, 0), ESPIQ_ST_OK);
    uint8_t len;
    const uint8_t *v = find(ESPIQ_INFO_PROTO, 0xFF, &len);
    CHECK(v && len == 2 && v[0] == 1 && v[1] == 0);
    v = find(ESPIQ_INFO_CHIP, 0xFF, &len);
    CHECK(v && len == 4 && espiq_get_u16(v) == 23 && espiq_get_u16(v + 2) == 100);
    v = find(ESPIQ_INFO_FW, 0xFF, &len);
    CHECK(v && len == 5 && memcmp(v, "0.0.1", 5) == 0);
    v = find(ESPIQ_INFO_MAX_PAYLOAD, 0xFF, &len);
    CHECK(v && len == 2 && espiq_get_u16(v) == 4096);
    v = find(ESPIQ_CAP_FREQ_RANGE, 0, &len);
    CHECK(v && len == 16 && espiq_get_u64(v) == 2400000000ull && espiq_get_u64(v + 8) == 2500000000ull);
    v = find(ESPIQ_CAP_PROFILE, 0, &len);
    CHECK(v && len == ESPIQ_PROFILE_LEN && espiq_get_u32(v + 2) == 62500 && espiq_get_u32(v + 6) == 1);
    CHECK(v && espiq_get_u32(v + 10) == 50000 && v[14] == 3 && espiq_get_u32(v + 15) == 0);
    v = find(ESPIQ_CAP_GAIN, 0, &len);
    CHECK(v && len == 17 && espiq_get_u32(v + 4) == 8100 && espiq_get_u32(v + 12) == 7600 && v[16] == 1);
    v = find(ESPIQ_CAP_LEVEL, 0, &len);
    CHECK(v && len == 5 && v[0] == ESPIQ_FMT_CI16 && espiq_get_u32(v + 1) == 16384);
    int bands = 0, profiles = 0;
    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, last.p + 4, last.len - 4u);
    while (espiq_ir_next(&r, &it)) { bands += it.key == ESPIQ_CAP_FREQ_RANGE; profiles += it.key == ESPIQ_CAP_PROFILE; }
    CHECK(!r.bad);
    CHECK_EQ(bands, 2);
    CHECK_EQ(profiles, 3);
}

static void test_set(void)
{
    setup();
    int tunes = fake_calls.tune;
    CHECK_EQ(cmd(1, ESPIQ_OP_SET, NULL, 0), ESPIQ_ST_OK);              /* reads all of them */
    const uint8_t *v = find(ESPIQ_KEY_FREQ, 0, NULL);
    CHECK(v && espiq_get_u64(v) == 2440000000ull);
    CHECK(find(ESPIQ_KEY_FREQ_CORR, 0xFF, NULL) && find(ESPIQ_KEY_PROFILE, 0, NULL) && find(ESPIQ_KEY_FORMAT, 0, NULL));
    CHECK(find(ESPIQ_KEY_GAIN_MODE, 0, NULL) && find(ESPIQ_KEY_GAIN, 0, NULL));
    CHECK_EQ(fake_calls.tune, tunes);

    /* one bad item: nothing is applied */
    CHECK_EQ(SET(2, FREQ(2450000400ull), GAIN(9000)), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(last.len, 4);
    CHECK_EQ(SET(3, FREQ(2450000400ull), {0x7777, 0, 1, 0}), ESPIQ_ST_UNKNOWN);
    CHECK_EQ(SET(4, FREQ(2450000400ull), {ESPIQ_KEY_GAIN, 1, 4, 0}), ESPIQ_ST_UNKNOWN);      /* no such stream */
    CHECK_EQ(SET(5, FREQ(2450000400ull), {ESPIQ_KEY_FREQ_CORR, 0, 4, 0}), ESPIQ_ST_UNKNOWN); /* not of a stream */
    CHECK_EQ(SET(6, FREQ(2450000400ull), {ESPIQ_KEY_GAIN, 0, 2, 0}), ESPIQ_ST_BAD_FRAME);
    CHECK_EQ(SET(7, FREQ(2600000000ull)), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(fake_calls.tune, tunes);
    CHECK_EQ(core.set[0].freq_hz, 2440000000ull);

    /* rounded to the steps; the answer has the effective values */
    CHECK_EQ(SET(8, FREQ(2450000400ull), GAIN(4040)), ESPIQ_ST_OK);
    v = find(ESPIQ_KEY_FREQ, 0, NULL);
    CHECK(v && espiq_get_u64(v) == 2450000000ull);
    v = find(ESPIQ_KEY_GAIN, 0, NULL);
    CHECK(v && espiq_get_u32(v) == 4000);

    /* PROFILE first, wherever it stands; it resets FORMAT */
    CHECK_EQ(SET(9, FORMAT(ESPIQ_FMT_CI8), PROFILE(1)), ESPIQ_ST_OK);
    CHECK_EQ(core.set[0].profile, 1);
    CHECK_EQ(SET(10, FORMAT(ESPIQ_FMT_CI16)), ESPIQ_ST_OUT_OF_RANGE);    /* profile 1 has only ci8 */
    CHECK_EQ(SET(11, PROFILE(0)), ESPIQ_ST_OK);
    CHECK_EQ(core.set[0].format, ESPIQ_FMT_CI16);
    CHECK_EQ(SET(12, PROFILE(3)), ESPIQ_ST_OUT_OF_RANGE);

    CHECK_EQ(SET(13, MODE(1)), ESPIQ_ST_OK);
    CHECK(fake_calls.automatic);
    CHECK_EQ(SET(14, MODE(2)), ESPIQ_ST_OUT_OF_RANGE);

    CHECK_EQ(SET(15, CORR(-25000)), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.last_corr, -25000);
    CHECK_EQ(fake_calls.last_tune_hz, 2450000000ull);
    CHECK_EQ(SET(16, CORR(100001)), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(SET(17, CORR(-100001)), ESPIQ_ST_OUT_OF_RANGE);

    fake_calls.fail_tune = 1;
    CHECK_EQ(SET(18, FREQ(2460000000ull)), ESPIQ_ST_HW_FAIL);
    CHECK_EQ(SET(19, CORR(30000)), ESPIQ_ST_HW_FAIL);
    CHECK_EQ(core.set[0].freq_hz, 2450000000ull);
    CHECK_EQ(core.freq_corr_ppb, -25000);
}

/* 4.2: a repeat (same seq and content) is answered from memory, not executed; the same seq with other content is a new
 * command. */
static void test_repeats(void)
{
    setup();
    const int t0 = fake_calls.tune;
    CHECK_EQ(SET(5, FREQ(2450000000ull)), ESPIQ_ST_OK);
    CHECK_EQ(SET(5, FREQ(2450000000ull)), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.tune, t0 + 1);
    CHECK_EQ(core.repeats, 1);
    CHECK(find(ESPIQ_KEY_FREQ, 0, NULL) != NULL);      /* the stored answer is complete */
    CHECK_EQ(SET(5, FREQ(2460000000ull)), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.tune, t0 + 2);
    CHECK_EQ(SET(6, FREQ(2460000000ull)), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.tune, t0 + 3);
}

static uint16_t start(uint16_t seq, uint8_t sid, uint32_t tag, uint64_t count)
{
    uint8_t a[ESPIQ_START_LEN] = {sid};
    espiq_put_u32(a + 1, tag);
    espiq_put_u64(a + 5, count);
    return cmd(seq, ESPIQ_OP_START, a, sizeof a);
}

static void test_reboot(void)
{
    setup();
    reboots = 0;
    CHECK_EQ(cmd(1, ESPIQ_OP_REBOOT, NULL, 0), ESPIQ_ST_OK);
    CHECK_EQ(reboots, 1);
    CHECK_EQ(start(2, 0, 1, 0), ESPIQ_ST_OK);
    CHECK_EQ(cmd(3, ESPIQ_OP_REBOOT, NULL, 0), ESPIQ_ST_STATE);
    CHECK_EQ(reboots, 1);
}

static void test_log(void)
{
    setup();
    char text[200];
    memset(text, 'a', sizeof text);
    text[199] = 0;
    core.now_ms = 5000;
    espiq_core_log(&core, 2, text);
    CHECK_EQ(last.kind, ESPIQ_KIND_LOG);
    CHECK_EQ(last.len, 1 + ESPIQ_LOG_MAX);
    CHECK_EQ(last.p[0], 2);
    CHECK_EQ(last.p[1], 'a');
    for (int k = 0; k < 50; k++) espiq_core_log(&core, 2, "x");
    CHECK_EQ(n_out, 10);                               /* 3.2: at most 10 in a second */
    core.now_ms = 6000;
    espiq_core_log(&core, 2, "x");
    CHECK_EQ(n_out, 11);
}

/* ---------- snapshots ---------- */

static void check_sinfo(const out_t *f, uint32_t tag, uint64_t index, uint8_t state)
{
    CHECK_EQ(f->kind, ESPIQ_KIND_SINFO);
    CHECK(f->pcrc);
    CHECK_EQ(f->sid, 0);
    CHECK_EQ(f->len, ESPIQ_SINFO_LEN);
    CHECK_EQ(espiq_get_u32(f->p), tag);
    CHECK_EQ(f->p[4], state);
    CHECK_EQ(espiq_get_u64(f->p + 8), index);
}

static void test_snapshot(void)
{
    setup();
    CHECK_EQ(SET(1, PROFILE(7)), ESPIQ_ST_OK);
    CHECK_EQ(start(2, 0, 0xCAFE0001u, 600), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.last_count, 600);
    CHECK_EQ(last.len, 4);
    check_sinfo(recent(0), 0xCAFE0001u, 0, ESPIQ_STATE_RUNNING);          /* right after the RSP, before any DATA */
    CHECK_EQ(start(3, 0, 2, 600), ESPIQ_ST_STATE);

    /* 256 + 256 + 88 samples, consecutive, mirrored spectrum corrected */
    uint32_t pos = 0;
    static const uint32_t sizes[] = {256, 256, 88};
    for (int k = 0; k < 3; k++) {
        int before = n_out;
        uint32_t wait = espiq_core_poll(&core, 5);
        const out_t *f = &log_[before % 16];
        CHECK_EQ(f->kind, ESPIQ_KIND_DATA);
        CHECK(!f->pcrc);                               /* USB */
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
    check_sinfo(recent(0), 0xCAFE0001u, 600, ESPIQ_STATE_ENDED);
    int before = n_out;
    CHECK(espiq_core_poll(&core, 6) > 0);
    CHECK_EQ(n_out, before);
    CHECK_EQ(cmd(4, ESPIQ_OP_STOP, NULL, 0), ESPIQ_ST_OK);                /* idle already: no report */
    CHECK_EQ(n_out, before + 1);
    CHECK_EQ(start(5, 0, 7, 1), ESPIQ_ST_OK);
    check_sinfo(recent(0), 7, 0, ESPIQ_STATE_RUNNING);
}

static void test_snapshot_errors(void)
{
    setup();
    CHECK_EQ(SET(2, PROFILE(7)), ESPIQ_ST_OK);
    CHECK_EQ(start(3, 1, 1, 100), ESPIQ_ST_UNKNOWN);            /* no such stream */
    CHECK_EQ(start(4, 0, 1, 0), ESPIQ_ST_OUT_OF_RANGE);         /* a snapshot has a length */
    CHECK_EQ(start(5, 0, 1, 16381), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(cmd(6, ESPIQ_OP_START, "\0", 1), ESPIQ_ST_BAD_FRAME);
    CHECK_EQ(fake_calls.snapshots, 0);
    fake_calls.fail_snapshot = 1;
    CHECK_EQ(start(7, 0, 1, 100), ESPIQ_ST_HW_FAIL);
    CHECK_EQ(recent(0)->kind, ESPIQ_KIND_RSP);                  /* no report */
    CHECK(espiq_core_idle(&core));
}

static void test_snapshot_flow(void)
{
    setup();
    CHECK_EQ(SET(1, PROFILE(7)), ESPIQ_ST_OK);
    CHECK_EQ(espiq_core_poll(&core, 1000) > 0, 1);
    CHECK_EQ(start(2, 0, 1, 1000), ESPIQ_ST_OK);
    int snaps = fake_calls.snapshots;
    CHECK_EQ(start(2, 0, 1, 1000), ESPIQ_ST_OK);                /* a repeat gets the stored RSP, no second capture */
    CHECK_EQ(fake_calls.snapshots, snaps);
    CHECK_EQ(recent(0)->kind, ESPIQ_KIND_RSP);

    /* a full transport delays, it does not lose samples; reports continue */
    refuse_data = 1;
    int before = n_out;
    CHECK_EQ(espiq_core_poll(&core, 1050), 1);
    CHECK_EQ(n_out, before);
    CHECK_EQ(espiq_core_poll(&core, 1100), 1);
    CHECK_EQ(n_out, before + 1);
    check_sinfo(recent(0), 1, 0, ESPIQ_STATE_RUNNING);
    CHECK_EQ(data_refused, 2);
    refuse_data = 0;
    espiq_core_poll(&core, 1101);
    CHECK_EQ(recent(0)->kind, ESPIQ_KIND_DATA);
    CHECK_EQ(recent(0)->aux, 0);

    /* a live retune tunes the chip, but the reports keep the frequency of the captured samples */
    CHECK_EQ(SET(3, FREQ(2450000000ull)), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.last_tune_hz, 2450000000ull);
    CHECK_EQ(SET(4, PROFILE(7)), ESPIQ_ST_STATE);

    CHECK_EQ(cmd(5, ESPIQ_OP_STOP, NULL, 0), ESPIQ_ST_OK);
    check_sinfo(recent(0), 1, 256, ESPIQ_STATE_IDLE);
    CHECK_EQ(espiq_get_u64(recent(0)->p + 16), 2440000000ull);
    before = n_out;
    espiq_core_poll(&core, 1200);
    CHECK_EQ(n_out, before);
}

/* ---------- continuous streams ---------- */

static void begin_stream(uint64_t count)
{
    track.on = true;
    track.bytes = 4;
    CHECK_EQ(start(1, 0, 9, count), ESPIQ_ST_OK);
    CHECK_EQ(fake_calls.streams, 0);           /* the engine starts after the report, from poll() */
    check_sinfo(recent(0), 9, 0, ESPIQ_STATE_RUNNING);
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
    CHECK_EQ(track.short_frames, 1);           /* 3 * 256 + 232 */
    CHECK_EQ(track.sinfo_index, 1000);
    CHECK_EQ(track.state, ESPIQ_STATE_ENDED);
    CHECK_EQ(track.tag, 9);
    CHECK_EQ(core.state[0], ESPIQ_STATE_IDLE);
    CHECK_EQ(loop.services > 100, 1);          /* 320000 words / 2048 */
    /* a count on a frame boundary, and a count of one */
    setup(); begin_stream(256); espiq_core_poll(&core, 0);
    CHECK_EQ(track.received, 256); CHECK_EQ(track.short_frames, 0);
    setup(); begin_stream(1); espiq_core_poll(&core, 0);
    CHECK_EQ(track.received, 1); CHECK_EQ(track.state, ESPIQ_STATE_ENDED);
    /* a link with frames of another length */
    setup_link(512); begin_stream(1000); espiq_core_poll(&core, 0);
    CHECK_EQ(loop.payload, 512);
    CHECK_EQ(track.received, 1000); CHECK_EQ(track.gaps, 0); CHECK_EQ(track.bad, 0);
    CHECK_EQ(track.short_frames, 1);           /* 7 * 128 + 104 */
}

static void live_script(int k)
{
    if (k == 20) CHECK_EQ(cmd(2, ESPIQ_OP_PING, "abc", 3), ESPIQ_ST_OK);
    if (k == 30) CHECK_EQ(SET(3, GAIN(5000)), ESPIQ_ST_OK);
    if (k == 31) { CHECK_EQ(track.gaps, 0); CHECK_EQ(track.sinfo_gain, 5000); }
    if (k == 35) { CHECK_EQ(SET(4, MODE(1)), ESPIQ_ST_OK); CHECK(fake_calls.automatic); }
    if (k == 40) CHECK_EQ(SET(5, FREQ(2450000000ull)), ESPIQ_ST_OK);
    if (k == 42) {
        CHECK_EQ(track.sinfo_freq, 2450000000ull);
        CHECK_EQ(track.gaps, 81);              /* 26000 / 320; the rest of 80 words keeps the phase */
    }
    if (k == 50) CHECK_EQ(SET(6, PROFILE(1)), ESPIQ_ST_STATE);
    if (k == 51) CHECK_EQ(SET(7, GAIN(6000), FORMAT(0)), ESPIQ_ST_STATE);
    if (k == 60) CHECK_EQ(start(8, 0, 1, 0), ESPIQ_ST_STATE);
    if (k == 65) CHECK_EQ(cmd(9, ESPIQ_OP_REBOOT, NULL, 0), ESPIQ_ST_STATE);
    if (k == 70) {
        CHECK_EQ(cmd(10, ESPIQ_OP_STOP, NULL, 0), ESPIQ_ST_OK);
        CHECK_EQ(start(11, 0, 1, 0), ESPIQ_ST_STATE);                 /* the engine still runs */
        CHECK_EQ(cmd(12, ESPIQ_OP_REBOOT, NULL, 0), ESPIQ_ST_STATE);
    }
    CHECK(k <= 70);
}

static void test_continuous_live(void)
{
    setup();
    reboots = 0;
    begin_stream(0);
    loop.script = live_script;
    espiq_core_poll(&core, 0);
    CHECK_EQ(loop.calls, 71);
    CHECK_EQ(loop.windows, 1);                 /* interrupts on for the tune only */
    CHECK_EQ(loop.depth, 0);
    CHECK_EQ(reboots, 0);
    CHECK_EQ(core.set[0].gain_cdb, 5000);
    CHECK_EQ(track.bad, 0);
    CHECK_EQ(track.gaps, 81);
    CHECK_EQ(track.state, ESPIQ_STATE_IDLE);
    /* 70 harvests of 8192 words and the 26000 of the retune are 1873.25 samples, and the filters give one after the
     * first quarter of its words; the last frame was open */
    CHECK_EQ((70 * 8192 + 26000 + 240) / 320, 1874);
    CHECK(track.next <= 1874 && track.next > 1874 - 256);
    CHECK_EQ(track.sinfo_index, track.next);
    CHECK_EQ(core.state[0], ESPIQ_STATE_IDLE);
}

static void refuse_script(int k) { refuse_data = k >= 10 && k < 20; }

static void test_continuous_faults(void)
{
    /* two lost ring passes: the index moves on, the count ends in time */
    setup();
    fake_calls.gap_at = 10;
    fake_calls.gap_words = 30000;
    begin_stream(1000);
    espiq_core_poll(&core, 0);
    CHECK_EQ(track.gaps, 93);
    CHECK_EQ(track.received, 1000 - 93);
    CHECK_EQ(core.run.missed, 1);
    CHECK_EQ(core.run.dropped, 93);
    CHECK_EQ(track.sinfo_index, 1000);
    CHECK_EQ(track.bad, 0);

    /* a full transport: whole frames are dropped and counted */
    setup();
    begin_stream(2000);
    loop.script = refuse_script;
    espiq_core_poll(&core, 0);
    CHECK(track.gaps > 0);
    CHECK_EQ(track.gaps % 256, 0);
    CHECK_EQ(core.run.dropped, track.gaps);
    CHECK_EQ(track.received + track.gaps, 2000);
    CHECK_EQ(core.run.missed, 0);
    CHECK_EQ(track.bad, 0);

    /* the hardware fails: reported once, then idle */
    setup();
    fake_calls.fail_stream = 1;
    begin_stream(0);
    espiq_core_poll(&core, 0);
    CHECK_EQ(track.state, ESPIQ_STATE_FAULT);
    CHECK_EQ(core.state[0], ESPIQ_STATE_IDLE);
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
    play_sequence(VECTORS "/sequence_rx.txt", send);
    CHECK_EQ(fake_calls.last_tune_hz, 2441000000u);
    CHECK_EQ(fake_calls.last_gain, 6000);
}

int main(void)
{
    RUN(test_init_defaults);
    RUN(test_ping_and_unknown);
    RUN(test_get_info);
    RUN(test_set);
    RUN(test_repeats);
    RUN(test_snapshot);
    RUN(test_snapshot_errors);
    RUN(test_snapshot_flow);
    RUN(test_continuous_count);
    RUN(test_continuous_live);
    RUN(test_continuous_faults);
    RUN(test_log);
    RUN(test_reboot);
    RUN(test_sequence);
    return test_summary();
}
