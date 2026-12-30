/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Transmit streams from the bytes of the link to the samples of the engine: frame_in.c, the core's TX part and
 * frame_out.c's memory together, against a fake engine that keeps everything it pulls. */
#include <string.h>

#include "espiq/core.h"
#include "espiq/items.h"
#include "frame_in.h"
#include "frame_out.h"
#include "sequence.h"
#include "test.h"

#define RING    16384u
#define RESERVE 1024u
#define PER_MS  64u           /* 64 kSa/s */
#define MAXS    200000u

/* ---------- fake chip ---------- */

static const espiq_band_t bands[] = {{.min_hz = 2400000000u, .max_hz = 2480000000u, .default_hz = 2440000000u,
    .step_hz = 1000}};
static const espiq_profile_t rx_p[] = {{.id = 0, .rate_num = 78125, .rate_den = 1, .formats = 1,
    .native_hz = 20000000, .r1 = 20, .r2_log2 = 1, .halfbands = 2}};
static const espiq_profile_t tx_p[] = {
    {.id = 0, .rate_num = 64000, .rate_den = 1, .formats = 7, .native_hz = 40000000},
    {.id = 2, .rate_num = 20000000, .rate_den = 1, .formats = 3, .max_samples = 4000, .native_hz = 20000000}};
static const espiq_stream_caps_t streams[] = {
    {.bands = bands, .n_bands = 1, .profiles = rx_p, .n_profiles = 1, .gain = {.max_cdb = 6000, .step_cdb = 100}},
    {.bands = bands, .n_bands = 1, .profiles = tx_p, .n_profiles = 2, .gain = {.min_cdb = -4000, .step_cdb = 1},
     .tx_ring = RING, .tx_reserve = RESERVE}};
static const espiq_caps_t caps = {.streams = streams, .n_streams = 2};
static const espiq_caps_t *f_caps(uint32_t baud) { (void)baud; return &caps; }

static struct {
    bool on, playing;
    int ons, offs, tunes, feeds, loops;
    uint64_t hz, rx_hz;
    espiq_tx_source_t src;
    uint32_t loop[4000], loop_n, repeats;
    bool loop_over;
    int32_t stage;           /* cdB that the output stage takes over */
} chip;
static int32_t pulled[ESPIQ_TX_UP * MAXS];
static uint32_t n_pulled;
/* The engine filters by itself and takes the samples with span(): the result must be the same. */
static bool by_span;
static espiq_tx_interp_t own;

static espiq_err_t f_tune(uint8_t sid, uint64_t hz, int32_t corr, uint64_t *actual)
{
    CHECK_EQ(sid, 0); CHECK(!chip.on); (void)corr;
    chip.tunes++; chip.rx_hz = *actual = hz;
    return ESPIQ_OK;
}
static espiq_err_t t_on(const espiq_profile_t *p, uint64_t hz, int32_t corr, uint64_t *actual)
{
    (void)p; (void)corr; CHECK(!chip.on);
    chip.on = true; chip.ons++; chip.hz = *actual = hz;
    return ESPIQ_OK;
}
static void t_off(void) { chip.offs++; chip.on = chip.playing = false; }
static int32_t t_power(int32_t cdb) { CHECK(chip.on); return cdb - chip.stage; }
static void t_feed(void) { CHECK(chip.on); chip.feeds++; }
static uint32_t *t_buffer(void) { return chip.loop; }
static espiq_err_t t_play(const espiq_profile_t *p, uint32_t n, uint32_t repeats)
{
    CHECK_EQ(p->id, 2); chip.loops++; chip.loop_n = n; chip.repeats = repeats;
    return ESPIQ_OK;
}
static bool t_done(void) { return chip.loop_over; }
static espiq_err_t t_start(const espiq_profile_t *p, const espiq_tx_source_t *s, uint32_t *latency)
{
    (void)p; CHECK(chip.on); chip.src = *s; chip.playing = true; *latency = 30;
    espiq_tx_interp_init(&own, 0, 200);
    return ESPIQ_OK;
}
static const espiq_tx_engine_t engine = {.raw_full = 150, .raw_limit = 200, .prebuf_min = 300,
    .on = t_on, .off = t_off, .power = t_power, .feed = t_feed,
    .loop_buffer = t_buffer, .loop_play = t_play, .loop_done = t_done, .stream_start = t_start};
static const espiq_chip_t fake = {.name = "fake", .caps = f_caps, .tune = f_tune, .tx = &engine};

/* ---------- transport: memory of frame_out.c, bytes from a script ---------- */

/* About as many blocks as the C5 has; their heads are longer on a 64-bit host. */
#define BLOCK_BYTES BLOC_BLOCK_STRIDE(ESPIQ_FO_HEADROOM + ESPIQ_FI_BLOCK + 4u)
static _Alignas(8) uint8_t fast[32 * BLOCK_BYTES], spill[475 * BLOCK_BYTES];
static espiq_core_t core;
static espiq_fi_t fi;
static espiq_rx_t rx;
static uint8_t rxbuf[8 + 2048 + 12];
static uint8_t link_[1 << 20];
static uint32_t link_w, link_r, now, chunk;
static void (*step)(void);
static struct { uint8_t state; uint64_t play, credit, underrun, lost; uint32_t tag, n; } st;
static uint16_t rsp_status, rsp_op;
static uint32_t rsp_seq;
static uint8_t outbuf[2][1100];
static struct { uint64_t sent, target; uint32_t frame; uint8_t bytes; bool crc, stop_at_end; } host;

static uint8_t *o_begin(void *ctx, uint8_t kind, size_t *cap) { (void)ctx; *cap = 1024;
    return outbuf[kind == ESPIQ_KIND_DATA]; }
static bool o_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx; (void)pcrc;
    const uint8_t *p = outbuf[0];
    if (kind == ESPIQ_KIND_TXSTAT) {
        CHECK_EQ(sid, 1); CHECK_EQ(len, ESPIQ_TXSTAT_LEN);
        st.tag = espiq_get_u32(p); st.state = p[4]; st.play = espiq_get_u64(p + 8); st.credit = espiq_get_u64(p + 16);
        st.underrun = espiq_get_u64(p + 24); st.lost = espiq_get_u64(p + 32); st.n++;
    }
    else if (kind == ESPIQ_KIND_RSP) { rsp_op = espiq_get_u16(p); rsp_status = espiq_get_u16(p + 2); rsp_seq = aux; }
    return true;
}
static uint32_t rng = 7;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static void pump(uint32_t max)
{
    while (link_r < link_w && max) {
        uint8_t *dst;
        if (rnd() & 1) espiq_fi_prepare(&fi);
        size_t n = rnd() & 1 ? espiq_fi_payload(&fi, &dst) : 0;      /* the interrupt's short way */
        const bool direct = n;
        if (!n) n = espiq_fi_room(&fi, &dst);
        CHECK(n >= 1);
        if (n > chunk) n = chunk;
        if (n > max) n = max;
        if (n > link_w - link_r) n = link_w - link_r;
        memcpy(dst, link_ + link_r, n);
        link_r += (uint32_t)n; max -= (uint32_t)n;
        if (direct) espiq_fi_took(&fi, (uint32_t)n);
        else espiq_fi_got(&fi, n);
    }
}
static int depth;
static void h_enter(void)
{
    CHECK_EQ(depth++, 0);
    espiq_fi_reset(&fi);           /* pump() may have prepared a block already */
    CHECK(espiq_fo_carve(ESPIQ_FI_BLOCK));
}
static void h_leave(void) { CHECK_EQ(--depth, 0); espiq_fi_reset(&fi); CHECK(espiq_fo_carve(2048)); }
static void h_service(void) {}
static uint32_t h_now(void) { return now; }
/* CI10: the samples 2k and 2k + 1 are the number k with 40 bits. */
static bool ten;
static uint32_t ten_next, ten_wrong, ten_silent;
static void ten_frame(uint32_t first, uint32_t n)
{
    static uint8_t p[2560];
    memset(p, 0, sizeof p);
    for (uint32_t k = 0; k < n / 2; k++) espiq_put_u32(p + 5 * k, first / 2 + k);
    const espiq_frame_t f = {.kind = ESPIQ_KIND_DATA, .sid = 1, .aux = first, .payload = p,
                             .len = (uint16_t)(n / 2 * 5)};
    espiq_core_on_frame(&core, &f);
}
static void ten_samples(uint32_t n)
{
    for (uint32_t k; n; n -= k) {
        const uint8_t *p = chip.src.span(chip.src.ctx, n, &k);
        CHECK(k >= 2 && k <= n && k % 2 == 0);
        if (!p) ten_silent += k;
        else for (uint32_t i = 0; i < k / 2; i++) ten_wrong += espiq_get_u32(p + 5 * i) != ten_next / 2 + i;
        ten_next += k;
    }
}
static void take_samples(uint32_t n, int32_t *out)
{
    if (ten) { ten_samples(n); return; }
    if (!by_span) { chip.src.pull(chip.src.ctx, n, out); return; }
    own.gain = *chip.src.gain;
    while (n) {
        uint32_t k = 0;
        const void *p = chip.src.span(chip.src.ctx, n, &k);
        CHECK(k >= 1 && k <= n);
        if (host.bytes == 2) espiq_tx_interp8(&own, p, k, out);
        else espiq_tx_interp(&own, p, k, out);
        n -= k; out += ESPIQ_TX_UP * k;
    }
}
static void h_receive(void)          /* one millisecond passes per call */
{
    now++;
    if (chip.playing && n_pulled + PER_MS <= MAXS)
        for (uint32_t k = 0; k < PER_MS; k += 8, n_pulled += 8) {   /* the interrupt */
            take_samples(8, pulled + ESPIQ_TX_UP * n_pulled);
            pump(100);
        }
    if (step) step();
    pump(4096);
}
static int reboots;
static void h_reboot(void) { CHECK_EQ(depth, 0); CHECK(!chip.on); reboots++; }

static void frame(uint8_t kind, uint8_t sid, uint32_t aux, const void *p, uint16_t n, bool crc)
{
    link_w += (uint32_t)espiq_frame_encode(link_ + link_w, sizeof link_ - link_w, kind, sid, aux, p, n, crc);
}
static uint16_t seq;
static void cmd(uint16_t op, const void *args, size_t n)
{
    uint8_t p[256];
    espiq_put_u16(p, op); if (n) memcpy(p + 2, args, n);
    frame(ESPIQ_KIND_CMD, 0, ++seq, p, (uint16_t)(n + 2), true);
}
static void set(uint16_t key, uint32_t v, unsigned len)
{
    uint8_t a[64];
    espiq_iw_t w;
    espiq_iw_init(&w, a, sizeof a);
    espiq_iw_begin(&w, key, 1);
    for (unsigned k = 0; k < len; k++) espiq_iw_u8(&w, (uint8_t)(v >> 8 * k));
    espiq_iw_end(&w);
    cmd(ESPIQ_OP_SET, a, w.len);
}
static uint32_t tag;
static void start_stream(uint8_t sid, uint64_t count, uint32_t prebuf, uint32_t repeat)
{
    uint8_t a[ESPIQ_START_LEN] = {sid};
    espiq_put_u32(a + 1, ++tag);
    espiq_put_u64(a + 5, count);
    espiq_put_u32(a + 13, prebuf);
    espiq_put_u32(a + 17, repeat);
    cmd(ESPIQ_OP_START, a, sizeof a);
}
static void start(uint64_t count, uint32_t prebuf, uint32_t repeat) { start_stream(1, count, prebuf, repeat); }
static uint16_t run_cmd(void) { rsp_status = 0xffff; pump(1u << 30); return rsp_status; }

/* ---------- the host's side of a stream ---------- */

static int16_t wave[2 * MAXS];                  /* what the host sends */
static void sample_bytes(uint64_t first, uint32_t n, uint8_t *p)
{
    for (uint32_t k = 0; k < 2 * n; k++) {
        const int16_t v = wave[2 * first + k];
        if (host.bytes == 4) espiq_put_u16(p + 2 * k, (uint16_t)v);
        else p[k] = (uint8_t)(int8_t)(v / 128);
    }
}
static void send_samples(uint64_t first, uint32_t n)
{
    uint8_t p[2048];
    sample_bytes(first, n, p);
    frame(ESPIQ_KIND_DATA, 1, (uint32_t)first & 0xffffff, p, (uint16_t)(n * host.bytes), host.crc);
}
static void feeder(void)
{
    while (host.sent < host.target && host.sent < st.credit) {
        uint64_t n = host.target - host.sent;
        if (n > host.frame) n = host.frame;
        if (n > st.credit - host.sent) n = st.credit - host.sent;
        send_samples(host.sent, (uint32_t)n);
        host.sent += n;
    }
}

static void setup(void)
{
    espiq_device_info_t info = {.max_payload = 2048};
    const espiq_out_t out = {o_begin, o_commit, NULL};
    const espiq_hooks_t hooks = {.reboot = h_reboot, .service = h_service, .tx_receive = h_receive, .tx_enter = h_enter,
        .tx_leave = h_leave, .block_alloc = espiq_fi_alloc, .block_release = espiq_fi_release, .now_ms = h_now};
    memset(&chip, 0, sizeof chip); memset(&st, 0, sizeof st); memset(&host, 0,
        sizeof host);
    n_pulled = link_r = link_w = 0; step = NULL; chunk = 64; depth = 0;
    for (uint32_t k = 0; k < 2 * MAXS; k++) wave[k] = (int16_t)((int32_t)(rnd() % 256) - 128) * 128;
    if (fi.core) espiq_fi_reset(&fi);
    CHECK(espiq_fo_init(fast, sizeof fast, spill, sizeof spill, 2048));
    CHECK_EQ(espiq_core_init(&core, &fake, &info, &out, &hooks), ESPIQ_OK);
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 2048);
    rx.len_check = espiq_core_len_check; rx.len_ctx = &core; rx.resync = false;
    espiq_fi_init(&fi, &rx, &core, espiq_core_on_frame, espiq_core_on_blocks);
    host.frame = 256; host.bytes = 4; host.crc = true;
}

/* Compares what the engine pulled with the filter run over the samples it should have got. */
static uint32_t compare(const int16_t *want, uint32_t n, int32_t cdb)
{
    static int32_t ref[ESPIQ_TX_UP * MAXS];
    espiq_tx_interp_t f;
    espiq_tx_interp_init(&f, espiq_tx_gain(150, cdb), 200);
    for (uint32_t k = 0; k < n; k += 8) {
        const uint32_t m = n - k < 8 ? n - k : 8;
        int8_t narrow[16];
        for (uint32_t i = 0; i < 2 * m; i++) narrow[i] = (int8_t)(want[2 * k + i] / 128);
        if (host.bytes == 2) espiq_tx_interp8(&f, narrow, m, ref + ESPIQ_TX_UP * k);
        else espiq_tx_interp(&f, want + 2 * k, m, ref + ESPIQ_TX_UP * k);
    }
    uint32_t bad = 0;
    for (uint32_t k = 0; k < ESPIQ_TX_UP * n; k++) bad += ref[k] != pulled[k];
    return bad;
}

static void test_stream(void)
{
    for (int v = 0; v < 6; v++) {
        setup();
        chunk = v == 5 ? 1 : 64;
        chip.stage = v == 4 ? 570 : 0;
        host.bytes = v & 1 ? 2 : 4; host.crc = v != 2; host.frame = v == 3 ? 1000 : v == 4 ? 100 : 256;
        host.target = v == 5 ? 5000 : 50000;
        if (v & 1) { set(ESPIQ_KEY_FORMAT, 1, 1); CHECK_EQ(run_cmd(), ESPIQ_ST_OK); }
        start(host.target, v == 4 ? 2000 : 0, 0);
        CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
        CHECK_EQ(st.state, ESPIQ_STATE_PREBUF); CHECK_EQ(st.credit, RING - RESERVE); CHECK_EQ(st.tag, tag);
        step = feeder;
        espiq_core_poll(&core, now);
        CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(st.play, host.target); CHECK_EQ(st.tag, tag);
        CHECK_EQ(st.underrun, 0); CHECK_EQ(st.lost, 0);
        CHECK(n_pulled >= host.target + 30);
        CHECK_EQ(compare(wave, (uint32_t)host.target, -chip.stage), 0);
        CHECK(!chip.on); CHECK_EQ(chip.ons, 1); CHECK(chip.tunes == 2);
        CHECK(!espiq_core_tx_bytes(&core, 1));
    }
}

/* Frames lost, repeated, damaged; the clock of the samples must not move. */
static int16_t want[2 * MAXS];
static uint32_t fault_lost, fault_crc;
static void faulty_feeder(void)
{
    static uint32_t n;
    while (host.sent + host.frame <= host.target && host.sent + host.frame <= st.credit) {
        n++;
        if (n % 17 == 5) { fault_lost += host.frame; memset(want + 2 * host.sent, 0, 4 * host.frame); }
        else if (n % 23 == 7) {
            const uint32_t at = link_w;
            send_samples(host.sent, host.frame);
            link_[at + 100] ^= 4;
            fault_crc++; fault_lost += host.frame; memset(want + 2 * host.sent, 0, 4 * host.frame);
        } else {
            send_samples(host.sent, host.frame);
            if (n % 11 == 3) send_samples(host.sent, host.frame);
        }
        host.sent += host.frame;
    }
}
/* Fewer samples than the engine takes at once: the output waits for those. A shorter stream is complete anyway. */
static void prebuf_step(void)
{
    if (host.sent < 299) { send_samples(host.sent, 299); host.sent = 299; host.target = 0; return; }
    if (++host.target == 5) CHECK_EQ(st.state, ESPIQ_STATE_PREBUF);
    if (host.target == 5) { send_samples(host.sent, 201); host.sent += 201; }
}
static void test_prebuf(void)
{
    setup();
    start(500, 10, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = prebuf_step;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(st.play, 500); CHECK_EQ(st.underrun, 0);
    setup();
    start(100, 10, 0);
    host.target = 100;
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(st.play, 100); CHECK_EQ(st.underrun, 0);
}

static void test_faults(void)
{
    setup();
    memcpy(want, wave, sizeof want);
    fault_lost = fault_crc = 0;
    host.target = 256 * 200;
    start(host.target, 4000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = faulty_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(st.play, host.target); CHECK_EQ(st.underrun, 0);
    CHECK(fault_crc > 5); CHECK_EQ(st.lost, fault_lost);
    CHECK_EQ(compare(want, (uint32_t)host.target, 0), 0);
}

/* The host stalls: zeros, the clock goes on, late samples are discarded. */
static uint32_t stall_from, stall_ms;
static void stalling_feeder(void)
{
    if (host.sent >= 9000 && !stall_from) stall_from = now;
    if (stall_from && now - stall_from < stall_ms) return;
    feeder();
}
static void test_underrun(void)
{
    setup();
    host.target = 60000; stall_from = 0; stall_ms = 400;      /* more than the 15360 samples,
        less than the dead-man time */
    start(host.target, 4000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = stalling_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED);
    CHECK(st.underrun > 5000); CHECK_EQ(st.lost, 0); CHECK_EQ(st.play, host.target);
    uint32_t zeros = 0, run = 0;
    for (uint32_t k = 0; k < n_pulled; k++) { run = pulled[4 * k] ? 0 : run + 1; if (run > zeros) zeros = run; }
    CHECK(zeros + 20 > st.underrun && zeros < st.underrun + 20);

    setup();
    host.target = 60000; stall_from = 0; stall_ms = 100000;
    start(0, 4000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = stalling_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_SILENT); CHECK(!chip.on);
    /* counted from the last frame, which is still on the link when the stall begins */
    CHECK(now - stall_from >= 500 && now - stall_from < 540);
}

static void controller(void)
{
    static const uint8_t corr[] = {0x21, 0, 0xff, 4, 1, 0, 0, 0},
        rx_freq[] = {0x20, 0, 0, 8, 0x80, 0x08, 0x08, 0x92, 0, 0, 0, 0};       /* 2450 MHz */
    static uint32_t t0;
    if (st.state == ESPIQ_STATE_PREBUF) t0 = now;
    feeder();
    if (now - t0 == 50) set(ESPIQ_KEY_GAIN, (uint32_t)-2000, 4);                   /* live */
    if (now - t0 == 51) CHECK_EQ(rsp_status, ESPIQ_ST_OK);
    if (now - t0 == 60) set(ESPIQ_KEY_FORMAT, 1, 1);
    if (now - t0 == 61) CHECK_EQ(rsp_status, ESPIQ_ST_STATE);
    if (now - t0 == 65) set(ESPIQ_KEY_FREQ, 0, 8);
    if (now - t0 == 66) CHECK_EQ(rsp_status, ESPIQ_ST_STATE);
    if (now - t0 == 70) cmd(ESPIQ_OP_SET, corr, sizeof corr);
    if (now - t0 == 71) CHECK_EQ(rsp_status, ESPIQ_ST_STATE);
    if (now - t0 == 75) cmd(ESPIQ_OP_SET, rx_freq, sizeof rx_freq);     /* the receiver: tuned when the stream ends */
    if (now - t0 == 76) { CHECK_EQ(rsp_status, ESPIQ_ST_OK); CHECK_EQ(chip.rx_hz, 2440000000u); }
    if (now - t0 == 80) cmd(ESPIQ_OP_REBOOT, NULL, 0);
    if (now - t0 == 81) CHECK_EQ(rsp_status, ESPIQ_ST_STATE);
    if (now - t0 == 90) cmd(ESPIQ_OP_STOP, NULL, 0);
}
static void again_feeder(void)
{
    static uint32_t rounds;
    if (!host.sent) {
        rounds = 0;
        for (; host.sent < host.target; host.sent += host.frame) {
            const uint32_t at = link_w;
            send_samples(host.sent, host.frame);
            if (host.sent + host.frame == host.target) link_[at + 100] ^= 4;
        }
    } else if (++rounds == 50) {
        CHECK_EQ(chip.loops, 0);
        send_samples(host.target - host.frame, host.frame);
    } else if (rounds == 100) {
        CHECK_EQ(chip.loops, 1);
        cmd(ESPIQ_OP_STOP, NULL, 0);
    }
}

/* The end of the credit window is lost: the output begins all the same, and the host can go on. */
static void lossy_feeder(void)
{
    while (host.sent < host.target && host.sent < st.credit) {
        const uint32_t at = link_w;
        const uint64_t end = host.sent + host.frame;
        send_samples(host.sent, host.frame);
        if (end == RING - RESERVE) link_[at + 100] ^= 4;
        host.sent = end;
    }
}
static void test_lost_end(void)
{
    setup();
    host.target = 51200;
    start(host.target, 0, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = lossy_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(st.lost, host.frame); CHECK_EQ(st.underrun, 0);

    /* a loop: the last frame comes once more */
    setup();
    set(ESPIQ_KEY_PROFILE, 2, 2); CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    start(1024, 0, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    host.target = 1024;
    step = again_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(chip.loops, 1); CHECK_EQ(st.lost, 0);
}

/* Frames that do not fill their blocks: the memory is full before the credit is used up. */
static void test_odd_frames(void)
{
    static const uint32_t sizes[] = {250, 252, 500, 200};
    for (uint32_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
        setup();
        host.frame = sizes[k]; host.target = 60000;
        start(host.target, 0, 0);
        CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
        step = feeder;
        espiq_core_poll(&core, now);
        CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(st.play, host.target);
    }
}

static void ten_step(void)
{
    static const uint32_t lengths[] = {818, 256, 2, 410};
    while (host.sent < host.target && host.sent + 818 <= st.credit) {
        uint32_t n = lengths[rnd() % 4];
        if (n > host.target - host.sent) n = (uint32_t)(host.target - host.sent);
        ten_frame((uint32_t)host.sent, n);
        if (rnd() % 8 == 0) ten_frame((uint32_t)host.sent, n);             /* twice: discarded */
        ten_frame((uint32_t)host.sent + n + 1, 4);                         /* an odd index is none */
        host.sent += n;
    }
}
static void test_ci10(void)
{
    setup();
    ten = true;
    ten_next = ten_wrong = ten_silent = 0;
    set(ESPIQ_KEY_FORMAT, ESPIQ_FMT_CI10, 1);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    start(20001, 0, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OUT_OF_RANGE);
    CHECK(espiq_core_len_check(&core, ESPIQ_KIND_DATA, 1, 15) && !espiq_core_len_check(&core, ESPIQ_KIND_DATA, 1, 16));
    host.target = 60000;
    start(host.target, 0, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = ten_step;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED);
    CHECK_EQ(st.play, host.target);
    CHECK_EQ(st.lost + st.underrun, 0);
    CHECK_EQ(ten_wrong, 0);
    CHECK_EQ(ten_next - ten_silent, host.target);
    ten = false;
}

/* More than 2^32 samples of silence from the host: then new samples are played, and nothing old. */
static uint32_t loud(uint32_t n)
{
    static int32_t out[ESPIQ_TX_UP * 8];
    uint32_t sum = 0;
    for (uint32_t k = 0; k < n; k += 8) {
        take_samples(8, out);
        for (uint32_t i = 0; i < ESPIQ_TX_UP * 8; i++) sum += out[i] != 0;
    }
    return sum;
}
static void silent_step(void)
{
    static uint8_t p[1024];
    if (!host.sent) { send_samples(0, 512); host.sent = 512; return; }
    if (!chip.playing || host.target) return;
    host.target = 1;
    loud(1024);
    for (int k = 0; k < 6; k++) {
        core.tx.play += 1u << 30;                          /* as if so many had been pulled */
        CHECK_EQ(loud(64), 0);
    }
    const uint64_t at = core.tx.play + 64;
    sample_bytes(0, 256, p);
    frame(ESPIQ_KIND_DATA, 1, (uint32_t)at & 0xffffff, p, sizeof p, true);
    pump(1u << 30);
    const uint64_t underrun = core.tx.underrun;
    loud(64);
    CHECK(loud(256) > 512);
    CHECK_EQ(core.tx.underrun, underrun);
    loud(64);
    CHECK_EQ(core.tx.underrun, underrun + 64);
    cmd(ESPIQ_OP_STOP, NULL, 0);
}
static void test_long_silence(void)
{
    setup();
    start(0, 400, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = silent_step;
    espiq_core_poll(&core, now);
    CHECK_EQ(host.target, 1);
}

/* Bytes lost inside a frame, fewer than the next one has: that one is not lost with it. */
static void hole_step(void)
{
    if (host.sent) return;
    send_samples(0, 256);
    const uint32_t at = link_w, lost = host.target;
    send_samples(256, 256);
    memmove(link_ + at + 300, link_ + at + 300 + lost, link_w - at - 300 - lost);
    link_w -= lost;
    cmd(ESPIQ_OP_STOP, NULL, 0);
    host.sent = now;
}
static void test_lost_bytes(void)
{
    for (uint32_t lost = 1; lost < 14; lost++) {
        setup();
        start(0, 0, 0);
        CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
        host.target = lost;
        step = hole_step;
        espiq_core_poll(&core, now);
        CHECK_EQ(rsp_op, ESPIQ_OP_STOP); CHECK_EQ(rsp_status, ESPIQ_ST_OK);
        CHECK(now - host.sent < 5); CHECK(!chip.on);
    }
}

static void test_control(void)
{
    setup();
    reboots = 0;
    host.target = 60000;
    start(0, 3000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    start(0, 0, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_STATE);
    start_stream(0, 0, 0, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_STATE);
    step = controller;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_IDLE); CHECK(!chip.on); CHECK_EQ(reboots, 0);
    CHECK_EQ(st.lost, 0); CHECK_EQ(st.underrun, 0);
    CHECK_EQ(chip.ons, 1);
    CHECK_EQ(chip.rx_hz, 2450000000u);
    cmd(ESPIQ_OP_STOP, NULL, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);                  /* nothing runs any more */
    n_pulled = 0; host.sent = 0;                       /* the level stays for the next stream */
    host.target = 4000;
    start(4000, 3000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(compare(wave, 4000, -2000), 0);
    cmd(ESPIQ_OP_REBOOT, NULL, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    CHECK_EQ(reboots, 1);
}

static uint32_t raw_of(uint32_t k, double g)
{
    int i = (int)__builtin_floor(wave[2 * k] * g + .5), q = (int)__builtin_floor(wave[2 * k + 1] * g + .5);
    return ((uint32_t)i & 0x3ff) | ((uint32_t)q & 0x3ff) << 10;
}
static uint32_t loop_bad(double g)
{
    uint32_t bad = 0;
    for (uint32_t k = 0; k < chip.loop_n; k++) {
        const uint32_t w = raw_of(k, g);
        const int32_t di = (int32_t)(((w - chip.loop[k]) & 0x3ff) << 22) >> 22,
            dq = (int32_t)((((w >> 10) - (chip.loop[k] >> 10)) & 0x3ff) << 22) >> 22;
        bad += abs(di) > 1 || abs(dq) > 1;
    }
    return bad;
}
static void looper(void)
{
    static uint32_t t0;
    if (st.state == ESPIQ_STATE_PREBUF) t0 = now;
    feeder();
    if (now % 100 == 0) cmd(ESPIQ_OP_PING, "x", 1);
    if (now - t0 == 50) { CHECK_EQ(chip.loops, 1); CHECK_EQ(chip.loop_n, 4000); CHECK_EQ(chip.repeats, 9);
        CHECK_EQ(loop_bad(150. / 16384), 0); }
    if (now - t0 == 60) set(ESPIQ_KEY_GAIN, (uint32_t)-2000, 4);
    if (now - t0 == 70) { CHECK_EQ(chip.loops, 2); CHECK_EQ(loop_bad(15. / 16384), 0); }
    if (now - t0 == 900) { CHECK(st.n > 8 && st.n < 14); chip.loop_over = true; }
}
static void test_loop(void)
{
    setup();
    set(ESPIQ_KEY_PROFILE, 2, 2);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    start(4004, 0, 0); CHECK_EQ(run_cmd(), ESPIQ_ST_OUT_OF_RANGE);
    start(3998, 0, 0); CHECK_EQ(run_cmd(), ESPIQ_ST_OUT_OF_RANGE);
    start(0, 0, 0); CHECK_EQ(run_cmd(), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(chip.ons, 0);
    start(4000, 0, 9);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    CHECK_EQ(st.credit, 4000);
    host.target = 4000; step = looper;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(chip.loops, 2); CHECK(!chip.on);
}

/* Every block comes back, in whatever way the streams end. */
static void test_memory(void)
{
    setup();
    CHECK(espiq_fo_carve(ESPIQ_FI_BLOCK));
    uint32_t cap, n = 0;
    static espiq_block_t *b[1000];
    while (n < 1000 && (b[n] = espiq_fi_alloc(&cap))) n++;
    CHECK(n * 128 > RING);
    for (uint32_t k = 0; k < n; k++) espiq_fi_release(b[k]);
    for (int k = 0; k < 40; k++) {
        host.sent = 0; n_pulled = 0; host.target = 20000;
        memset(&st, 0, sizeof st);
        if (link_r == link_w) link_r = link_w = 0;
        start(20000, 0, 0);
        CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
        step = feeder;
        espiq_core_poll(&core, now);
        CHECK_EQ(st.play, 20000); CHECK_EQ(st.underrun, 0); CHECK_EQ(st.lost, 0);
    }
}

static answer_t send(const uint8_t *b, size_t n)
{
    memcpy(link_ + link_w, b, n);
    link_w += (uint32_t)n;
    run_cmd();
    return (answer_t){rsp_seq, rsp_op, rsp_status};
}
static void test_sequence(void)
{
    setup();
    play_sequence(VECTORS "/sequence_tx.txt", send);
    CHECK_EQ(chip.ons, 1);
    CHECK_EQ(chip.hz, 2441000000u);
    CHECK(!chip.on);
}

int main(void)
{
    RUN(test_stream);
    RUN(test_prebuf);
    RUN(test_faults);
    RUN(test_underrun);
    RUN(test_lost_end);
    RUN(test_odd_frames);
    RUN(test_ci10);
    RUN(test_long_silence);
    RUN(test_lost_bytes);
    RUN(test_control);
    RUN(test_loop);
    RUN(test_memory);
    RUN(test_sequence);
    by_span = true;
    RUN(test_stream);
    RUN(test_faults);
    RUN(test_underrun);
    RUN(test_lost_end);
    RUN(test_odd_frames);
    RUN(test_long_silence);
    RUN(test_lost_bytes);
    RUN(test_control);
    return test_summary();
}
