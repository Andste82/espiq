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
static const espiq_profile_t rx_p[] = {{.id = 0, .rate_num = 78125, .rate_den = 1, .flags = ESPIQ_PF_CONTINUOUS,
    .formats = 1,
    .frame_default = 128, .frame_multiple = 1, .native_num = 20000000, .native_den = 1, .r1 = 16, .r2_log2 = 1,
        .halfbands = 2, .bands = 1, .name = "rx"}};
static const espiq_profile_t tx_p[] = {
    {.id = 0, .rate_num = 64000, .rate_den = 1, .flags = ESPIQ_PF_CONTINUOUS, .formats = 3, .frame_default = 256,
     .frame_multiple = 1, .native_num = 40000000, .native_den = 1, .bands = 1, .name = "stream"},
    {.id = 2, .rate_num = 20000000, .rate_den = 1, .flags = ESPIQ_PF_LOOP, .formats = 3, .frame_default = 256,
     .frame_multiple = 1, .max_samples = 4000, .length_multiple = 4, .native_num = 20000000, .native_den = 1,
         .bands = 1, .name = "loop"}};
static const uint16_t tx_live[] = {ESPIQ_KEY_DIG_GAIN};
static const espiq_stream_caps_t streams[] = {
    {.dir = 0, .name = "rx", .bands = bands, .n_bands = 1, .profiles = rx_p, .n_profiles = 1, .dc_modes = 2,
        .iq_modes = 2},
    {.dir = 1, .name = "tx", .bands = bands, .n_bands = 1, .profiles = tx_p, .n_profiles = 2, .live_keys = tx_live,
     .n_live_keys = 1, .tx_ring = RING, .tx_reserve = RESERVE, .dc_modes = 2, .iq_modes = 2}};
static const espiq_caps_t caps = {.streams = streams, .n_streams = 2};
static const espiq_caps_t *f_caps(uint8_t t, uint32_t baud) { (void)t; (void)baud; return &caps; }

static struct {
    bool on, playing;
    int ons, offs, tunes, feeds, loops;
    uint64_t hz, rx_hz;
    espiq_tx_source_t src;
    uint32_t loop[4000], loop_n, repeats;
    bool loop_over;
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
    .on = t_on, .off = t_off, .feed = t_feed,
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
static struct { uint8_t state; uint64_t play, contig, credit, underrun, lost, discarded, crc_err; uint32_t epoch, n;
    } st;
static struct { uint8_t state; uint16_t reason; int n; } evt;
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
        CHECK_EQ(sid, 1); CHECK_EQ(len, 72);
        st.state = p[0]; st.epoch = espiq_get_u32(p + 4); st.play = espiq_get_u64(p + 8);
        st.contig = espiq_get_u64(p + 16);
        st.credit = espiq_get_u64(p + 24); st.underrun = espiq_get_u64(p + 32); st.lost = espiq_get_u64(p + 40);
        st.discarded = espiq_get_u64(p + 48); st.crc_err = espiq_get_u64(p + 56); st.n++;
        CHECK_EQ(espiq_get_u32(p + 64), 77);
        CHECK(st.contig >= st.play);
    } else if (kind == ESPIQ_KIND_EVT) { evt.state = p[3]; evt.reason = espiq_get_u16(p + 4); evt.n++; }
    else if (kind == ESPIQ_KIND_RSP) { rsp_op = espiq_get_u16(p); rsp_status = espiq_get_u16(p + 2); rsp_seq = aux; }
    return true;
}
void espiq_fi_deliver_frame(void *c, const espiq_frame_t *f) { espiq_core_on_frame(c, f); }
void espiq_fi_deliver_blocks(espiq_core_t *c, const espiq_frame_t *f, espiq_block_t *l)
{
    espiq_core_on_blocks(c, f, l);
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
static void take_samples(uint32_t n, int32_t *out)
{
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
static void h_reboot(uint8_t m) { (void)m; CHECK_EQ(depth, 0); CHECK(!chip.on); reboots++; }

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
static void set(uint8_t flags, uint16_t key, uint32_t v, unsigned len)
{
    uint8_t a[64] = {flags}; espiq_iw_t w;
    espiq_iw_init(&w, a + 1, sizeof a - 1); espiq_iw_begin(&w, key, 1);
    if (len == 1) espiq_iw_u8(&w, (uint8_t)v); else if (len == 2) espiq_iw_u16(&w, (uint16_t)v); else espiq_iw_u32(&w,
        v);
    espiq_iw_end(&w); cmd(ESPIQ_OP_SET, a, 1 + w.len);
}
static void start(uint64_t count, uint32_t prebuf, uint32_t repeat)
{
    uint8_t a[64] = {1}; espiq_iw_t w;
    espiq_iw_init(&w, a + 1, sizeof a - 1);
    if (count) { espiq_iw_begin(&w, ESPIQ_KEY_START_COUNT, 1); espiq_iw_u64(&w, count); espiq_iw_end(&w); }
    if (prebuf) { espiq_iw_begin(&w, ESPIQ_KEY_TX_PREBUF, 1); espiq_iw_u32(&w, prebuf); espiq_iw_end(&w); }
    if (repeat) { espiq_iw_begin(&w, ESPIQ_KEY_TX_REPEAT, 1); espiq_iw_u32(&w, repeat); espiq_iw_end(&w); }
    cmd(ESPIQ_OP_STREAM_START, a, 1 + w.len);
}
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
    espiq_device_info_t info = {.max_payload = 2048, .transport = ESPIQ_TP_USB_CDC, .boot_id = 77};
    const espiq_out_t out = {o_begin, o_commit, NULL};
    const espiq_hooks_t hooks = {.reboot = h_reboot, .service = h_service, .tx_receive = h_receive, .tx_enter = h_enter,
        .tx_leave = h_leave, .block_alloc = espiq_fi_alloc, .block_release = espiq_fi_release, .now_ms = h_now,
        .data_crc_errors = &rx.data_crc_errors};
    memset(&chip, 0, sizeof chip); memset(&st, 0, sizeof st); memset(&evt, 0, sizeof evt); memset(&host, 0,
        sizeof host);
    n_pulled = link_r = link_w = 0; step = NULL; chunk = 64; depth = 0;
    for (uint32_t k = 0; k < 2 * MAXS; k++) wave[k] = (int16_t)((int32_t)(rnd() % 256) - 128) * 128;
    if (fi.core) espiq_fi_reset(&fi);
    CHECK(espiq_fo_init(fast, sizeof fast, spill, sizeof spill, 2048));
    CHECK_EQ(espiq_core_init(&core, &fake, &info, &out, &hooks), ESPIQ_OK);
    espiq_rx_init(&rx, rxbuf, sizeof rxbuf, 2048);
    rx.len_check = espiq_core_len_check; rx.len_ctx = &core; rx.resync = false;
    espiq_fi_init(&fi, &rx, &core);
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
        host.bytes = v & 1 ? 2 : 4; host.crc = v != 2; host.frame = v == 3 ? 1000 : v == 4 ? 100 : 256;
        host.target = v == 5 ? 5000 : 50000;
        if (v & 1) { set(0, ESPIQ_KEY_FORMAT, 1, 1); CHECK_EQ(run_cmd(), ESPIQ_ST_OK); }
        start(host.target, v == 4 ? 2000 : 0, 0);
        CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
        CHECK_EQ(st.state, ESPIQ_STATE_PREBUF); CHECK_EQ(st.credit, RING - RESERVE); CHECK_EQ(evt.state,
            ESPIQ_STATE_PREBUF);
        step = feeder;
        espiq_core_poll(&core, now);
        CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(evt.reason, 1); CHECK_EQ(st.play, host.target);
        CHECK_EQ(st.underrun, 0); CHECK_EQ(st.lost, 0); CHECK_EQ(st.discarded, 0); CHECK_EQ(st.crc_err, 0);
        CHECK(n_pulled >= host.target + 30);
        CHECK_EQ(compare(wave, (uint32_t)host.target, 0), 0);
        CHECK(!chip.on); CHECK_EQ(chip.ons, 1); CHECK(chip.tunes == 2);
        CHECK(!espiq_core_tx_bytes(&core, 1));
    }
}

/* Frames lost, repeated, damaged; the clock of the samples must not move. */
static int16_t want[2 * MAXS];
static uint32_t fault_lost, fault_crc, fault_dup;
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
            if (n % 11 == 3) { send_samples(host.sent, host.frame); fault_dup += host.frame; }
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
    fault_lost = fault_crc = fault_dup = 0;
    host.target = 256 * 200;
    start(host.target, 4000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = faulty_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ENDED); CHECK_EQ(st.play, host.target); CHECK_EQ(st.underrun, 0);
    CHECK(fault_crc > 5); CHECK_EQ(st.crc_err, fault_crc); CHECK_EQ(st.lost, fault_lost); CHECK_EQ(st.discarded,
        fault_dup);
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
    CHECK(st.underrun > 5000); CHECK_EQ(st.discarded, st.underrun); CHECK_EQ(st.lost, 0); CHECK_EQ(st.play,
        host.target);
    uint32_t zeros = 0, run = 0;
    for (uint32_t k = 0; k < n_pulled; k++) { run = pulled[4 * k] ? 0 : run + 1; if (run > zeros) zeros = run; }
    CHECK(zeros + 20 > st.underrun && zeros < st.underrun + 20);

    setup();
    host.target = 60000; stall_from = 0; stall_ms = 100000;
    start(0, 4000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = stalling_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.state, ESPIQ_STATE_ABORTED); CHECK_EQ(evt.reason, 4); CHECK(!chip.on);
    /* counted from the last frame, which is still on the link when the stall begins */
    CHECK(now - stall_from >= 500 && now - stall_from < 540);
}

static void controller(void)
{
    static uint32_t t0;
    if (st.state == ESPIQ_STATE_PREBUF) t0 = now;
    feeder();
    if (now - t0 == 50) set(0, ESPIQ_KEY_DIG_GAIN, (uint32_t)-2000, 4);                   /* live */
    if (now - t0 == 51) CHECK_EQ(rsp_status, ESPIQ_ST_OK);
    if (now - t0 == 60) set(0, ESPIQ_KEY_FORMAT, 1, 1);
    if (now - t0 == 61) CHECK_EQ(rsp_status, ESPIQ_ST_RESTART_NEEDED);
    if (now - t0 == 70 && st.epoch == 1) set(1, ESPIQ_KEY_FORMAT, 1, 1);
    if (now - t0 == 90 && st.epoch == 2) cmd(ESPIQ_OP_STREAM_STOP, "\1", 1);
}
static void restart_feeder(void)
{
    if (st.epoch == 2 && host.bytes == 4) {
        CHECK_EQ(st.state, ESPIQ_STATE_PREBUF); CHECK_EQ(evt.reason, 5);
        host.sent = 0; host.bytes = 2; n_pulled = 0;
    }
    controller();
}
static void test_control(void)
{
    setup();
    host.target = 60000;
    start(0, 3000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    start(0, 0, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_STATE);
    cmd(ESPIQ_OP_STREAM_START, "\0", 1);
    CHECK_EQ(run_cmd(), ESPIQ_ST_NOT_SUPPORTED);       /* this fake cannot receive */
    step = restart_feeder;
    espiq_core_poll(&core, now);
    CHECK_EQ(st.epoch, 2); CHECK_EQ(st.state, ESPIQ_STATE_IDLE); CHECK_EQ(evt.reason, 0); CHECK(!chip.on);
    CHECK_EQ(st.lost, 0); CHECK_EQ(st.underrun, 0);
    CHECK_EQ(chip.ons, 2);
    CHECK_EQ(compare(wave, 4000, -2000), 0);           /* the level stays across the restart */
}

static void reboot_step(void) { feeder(); static uint32_t n; if (++n == 40) cmd(ESPIQ_OP_REBOOT, "\0", 1); }
static void test_reboot(void)
{
    setup();
    reboots = 0; host.target = 60000;
    start(0, 3000, 0);
    CHECK_EQ(run_cmd(), ESPIQ_ST_OK);
    step = reboot_step;
    espiq_core_poll(&core, now);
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
    if (now - t0 == 60) set(0, ESPIQ_KEY_DIG_GAIN, (uint32_t)-2000, 4);
    if (now - t0 == 70) { CHECK_EQ(chip.loops, 2); CHECK_EQ(loop_bad(15. / 16384), 0); }
    if (now - t0 == 900) { CHECK(st.n > 8 && st.n < 14); chip.loop_over = true; }
}
static void test_loop(void)
{
    setup();
    set(0, ESPIQ_KEY_PROFILE, 2, 2);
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
    play_sequence(VECTORS "/sequence_tx.txt", "get_caps_1", send);     /* one page is enough for this device */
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
    RUN(test_control);
    RUN(test_reboot);
    RUN(test_loop);
    RUN(test_memory);
    RUN(test_sequence);
    by_span = true;
    RUN(test_stream);
    RUN(test_faults);
    RUN(test_underrun);
    RUN(test_control);
    return test_summary();
}
