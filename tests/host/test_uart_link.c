/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The UART transport (uart_link.c with frame_in.c, frame_out.c and BLOC) and the core with engines that work on another
 * core, on a simulated line of 921600 baud, or another one after LINK_BAUD. Time passes in steps of 100 us; in each,
 * the line moves its bytes and the engines make or use their samples. The host sees nothing but bytes. */
#include <string.h>

#include "espiq/core.h"
#include "espiq/items.h"
#include "espiq/spsc.h"
#include "frame_in.h"
#include "frame_out.h"
#include "test.h"
#include "espiq/uart_link.h"

#define BAUD    921600u
#define PER_US  20u              /* samples per ms of both streams */
#define FRAME   256u

/* ---------- a chip whose engines run on another core ---------- */

static const espiq_band_t bands[] = {{.min_hz = 2400000000u, .max_hz = 2480000000u, .default_hz = 2440000000u,
    .step_hz = 1000}};
#define STREAM {.id = 0, .rate_num = 20000, .rate_den = 1, .formats = 3, .native_hz = 16000000}
static const espiq_profile_t rx_p[] = {STREAM,
    {.id = 3, .rate_num = 16000000, .rate_den = 1, .formats = 1, .max_samples = 16380, .native_hz = 16000000},
    {.id = 4, .rate_num = 40000, .rate_den = 1, .formats = 1, .native_hz = 16000000}};    /* more than the line takes */
static const espiq_profile_t tx_p[] = {STREAM};
static const espiq_stream_caps_t streams[] = {
    {.bands = bands, .n_bands = 1, .profiles = rx_p, .n_profiles = 3, .gain = {.max_cdb = 6000, .step_cdb = 100}},
    {.bands = bands, .n_bands = 1, .profiles = tx_p, .n_profiles = 1, .gain = {.min_cdb = -4000, .step_cdb = 1},
     .tx_ring = 16384, .tx_reserve = 1024}};
static const espiq_caps_t caps = {.streams = streams, .n_streams = 2};
static const espiq_caps_t *f_caps(uint32_t baud) { return baud == BAUD || baud == 3000000 ? &caps : NULL; }

static struct {
    /* receiver */
    bool running;
    uint32_t bytes, frame, per_ms, index, overruns, settle;
    uint16_t number;
    uint64_t hz, hz_of[64];
    espiq_block_t *current;
    bool fail, refuse_start;
    uint32_t small_blocks;
    int32_t gain, corr;
    int starts, stops, tunes;
    /* transmitter */
    bool on, playing, refuse_on;
    espiq_tx_source_t src;
    int ons;
} chip;
static void *empty_slots[8], *full_slots[16];
static espiq_spsc_t empty, full;
static int16_t played[2 * 200000];
static uint32_t n_played;

static espiq_err_t f_tune(uint8_t sid, uint64_t hz, int32_t corr, uint64_t *actual)
{
    (void)sid;
    chip.corr = corr;
    CHECK(!chip.running || (chip.number & 1));      /* never without hold() */
    chip.tunes++;
    chip.hz = *actual = hz;
    return ESPIQ_OK;
}
static espiq_err_t f_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual)
{
    (void)sid; (void)automatic;
    chip.gain = *actual = cdb;
    return ESPIQ_OK;
}
static espiq_err_t f_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words)
{
    static uint32_t w[16380];
    (void)p;
    for (uint32_t k = 0; k < n; k++) w[k] = (k & 0x3ffu) | 3u << 10;
    *words = w;
    return ESPIQ_OK;
}
static espiq_err_t r_start(const espiq_profile_t *p, const espiq_rx_frames_cfg_t *cfg)
{
    CHECK(!p->max_samples);
    CHECK(!chip.running);
    chip.per_ms = p->rate_num / 1000;
    if (chip.refuse_start) return ESPIQ_ERR_HW;
    espiq_spsc_init(&empty, empty_slots, 8);
    espiq_spsc_init(&full, full_slots, 16);
    chip.bytes = cfg->format == ESPIQ_FMT_CI8 ? 2 : 4;
    chip.frame = cfg->frame_samples;
    chip.index = chip.overruns = chip.settle = chip.number = 0;
    chip.current = NULL;
    chip.hz_of[0] = chip.hz;
    chip.running = true;
    chip.starts++;
    return ESPIQ_OK;
}
static bool r_give(espiq_block_t *b) { return espiq_spsc_put(&empty, b); }
static espiq_block_t *r_take(void) { return espiq_spsc_take(&full); }
static uint16_t r_hold(bool on)
{
    chip.number++;
    CHECK_EQ(chip.number & 1, on);
    if (!on) { chip.hz_of[chip.number % 64] = chip.hz; chip.settle = 100; }
    return chip.number;
}
static espiq_err_t r_status(uint32_t *overruns)
{
    *overruns = chip.overruns;
    return chip.fail ? ESPIQ_ERR_HW : ESPIQ_OK;
}
static void r_stop(void) { chip.running = false; chip.stops++; }
static espiq_block_t *r_reclaim(void)
{
    CHECK(!chip.running);
    espiq_block_t *b = chip.current;
    chip.current = NULL;
    if (!b) b = espiq_spsc_take(&full);
    if (!b) b = espiq_spsc_take(&empty);
    return b;
}
static void finish_block(void)
{
    if (chip.current) CHECK(espiq_spsc_put(&full, chip.current));     /* there is always room */
    chip.current = NULL;
}
/* One sample carries its index and the number of hold(). */
static void make_sample(void)
{
    const uint32_t k = chip.index++;
    if ((chip.number & 1) || chip.settle) {
        if (!(chip.number & 1)) chip.settle--;
        finish_block();
        return;
    }
    if (!chip.current) {
        chip.current = espiq_spsc_take(&empty);
        if (!chip.current) return;
        chip.current->index = k;
        chip.current->n = 0;
        chip.current->first = chip.number;
    }
    uint8_t *p = (uint8_t *)(chip.current + 1) + chip.current->n++ * chip.bytes;
    if (chip.bytes == 4) { espiq_put_u16(p, (uint16_t)k); espiq_put_u16(p + 2, chip.number); }
    else { p[0] = (uint8_t)k; p[1] = (uint8_t)chip.number; }
    if (chip.current->n == chip.frame) finish_block();
}
static const espiq_rx_frames_t frames = {r_start, r_give, r_take, r_hold, r_status, r_stop, r_reclaim};
static const espiq_rx_engine_t rx_engine = {.snapshot = f_snapshot, .frames = &frames};

static espiq_err_t t_on(const espiq_profile_t *p, uint64_t hz, int32_t corr, uint64_t *actual)
{
    (void)p;
    chip.corr = corr;
    CHECK(!chip.on);
    if (chip.refuse_on) return ESPIQ_ERR_NOT_SUPPORTED;
    chip.on = true;
    chip.ons++;
    *actual = hz;
    return ESPIQ_OK;
}
static void t_off(void) { chip.on = chip.playing = false; }
static void t_feed(void) { CHECK(chip.on); }
static espiq_err_t t_start(const espiq_profile_t *p, const espiq_tx_source_t *s, uint32_t *latency)
{
    (void)p;
    chip.src = *s;
    chip.playing = true;
    *latency = 30;
    return ESPIQ_OK;
}
static void play(uint32_t n)
{
    while (n) {
        uint32_t k;
        const int16_t *p = chip.src.span(chip.src.ctx, n, &k);
        CHECK(k >= 1 && k <= n);
        if (n_played + k <= 200000) {
            if (p) memcpy(played + 2 * n_played, p, 4 * k);
            else memset(played + 2 * n_played, 0, 4 * k);
            n_played += k;
        }
        n -= k;
    }
}
static const espiq_tx_engine_t tx_engine = {.raw_full = 100, .raw_limit = 160, .on = t_on, .off = t_off,
    .feed = t_feed, .stream_start = t_start};
/* Longest time without a sign of life, in ticks of 0.1 ms: a watchdog resets the chip after 3 s of silence. */
static uint32_t now, alive_at, silence;
static void f_alive(void)
{
    if (now - alive_at > silence) silence = now - alive_at;
    alive_at = now;
}
static const espiq_chip_t fake = {.name = "fake", .caps = f_caps, .alive = f_alive, .tune = f_tune, .set_gain = f_gain,
    .rx = &rx_engine, .tx = &tx_engine};

/* ---------- the host ---------- */

static espiq_core_t core;
static _Alignas(8) uint8_t pool[148 * BLOC_BLOCK_STRIDE(ESPIQ_FO_HEADROOM + ESPIQ_FI_BLOCK + ESPIQ_PCRC_LEN)];
static uint8_t to_dev[1 << 20], host_buf[8 + 1024 + 12];
static uint32_t dev_w, dev_r;
static espiq_rx_t host_rx;
static struct {
    uint64_t next, received, gaps, sinfo_index, freq;
    uint32_t tag, bad, sinfos, datas;
    uint8_t bytes;            /* of the format that was set */
    bool snapshot;
    uint16_t status;
    uint8_t state;
    int32_t gain;
    int rsps;
    void (*on_rsp)(void);     /* the host's next command, sent as soon as it has the answer; once */
    /* TX */
    uint64_t sent, target, play, credit, underrun, lost;
    uint32_t stats, frame, damaged, fill;   /* fill: most samples ahead, 0: as many as allowed */
    uint32_t damages;
    uint8_t tx_state;
    bool crc;
} h;
static int16_t wave[2 * 200000];
static uint32_t rng = 11, chunk;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static void host_frame(void *ctx, const espiq_frame_t *f)
{
    (void)ctx;
    const uint8_t *p = f->payload;
    if (f->kind == ESPIQ_KIND_RSP) { 
        h.status = espiq_get_u16(p + 2);
        h.rsps++;
        void (*next)(void) = h.on_rsp;
        h.on_rsp = NULL;
        if (next) next();
    }
    if (f->kind == ESPIQ_KIND_SINFO) {
        h.sinfos++;
        h.tag = espiq_get_u32(p);
        h.state = p[4];
        h.bad += espiq_get_u64(p + 8) < h.next;
        h.gaps += espiq_get_u64(p + 8) - h.next;
        h.next = h.sinfo_index = espiq_get_u64(p + 8);
        h.freq = espiq_get_u64(p + 16);
        h.gain = (int32_t)espiq_get_u32(p + 24);
    }
    if (f->kind == ESPIQ_KIND_DATA) {
        h.datas++;
        const uint32_t d = (f->aux - (uint32_t)h.next) & 0xffffffu, n = f->len / h.bytes;
        h.bad += d > 0x7fffff;
        h.gaps += d;
        h.next += d;
        for (uint32_t k = 0; k < n && !h.snapshot; k++, p += h.bytes) {
            const uint32_t index = h.bytes == 4 ? espiq_get_u16(p) : p[0], mask = h.bytes == 4 ? 0xffff : 0xff,
                number = h.bytes == 4 ? espiq_get_u16(p + 2) : p[1];
            h.bad += index != ((h.next + k) & mask) || (number & 1) || chip.hz_of[number % 64] != h.freq;
        }
        h.next += n;
        h.received += n;
    }
    if (f->kind == ESPIQ_KIND_TXSTAT) {
        h.stats++;
        h.tag = espiq_get_u32(p);
        h.tx_state = p[4];
        h.play = espiq_get_u64(p + 8);
        h.credit = espiq_get_u64(p + 16);
        h.underrun = espiq_get_u64(p + 24);
        h.lost = espiq_get_u64(p + 32);
    }
}

static void to_device(uint8_t kind, uint8_t sid, uint32_t aux, const void *p, uint16_t n, bool crc)
{
    if (dev_r == dev_w) dev_r = dev_w = 0;
    dev_w += (uint32_t)espiq_frame_encode(to_dev + dev_w, sizeof to_dev - dev_w, kind, sid, aux, p, n, crc);
}
static uint16_t seq;
static void cmd(uint16_t op, const void *args, size_t n)
{
    uint8_t p[256];
    espiq_put_u16(p, op);
    if (n) memcpy(p + 2, args, n);
    h.status = 0xffff;
    to_device(ESPIQ_KIND_CMD, 0, ++seq, p, (uint16_t)(n + 2), true);
}
static void set(uint8_t scope, uint16_t key, uint64_t v, unsigned len)
{
    uint8_t a[64];
    espiq_iw_t w;
    espiq_iw_init(&w, a, sizeof a);
    espiq_iw_begin(&w, key, scope);
    for (unsigned k = 0; k < len; k++) espiq_iw_u8(&w, (uint8_t)(v >> 8 * k));
    espiq_iw_end(&w);
    if (key == ESPIQ_KEY_FORMAT) h.bytes = v == ESPIQ_FMT_CI8 ? 2 : 4;
    cmd(ESPIQ_OP_SET, a, w.len);
}
static uint32_t prebuf, tag;
static void start(uint8_t sid, uint64_t count)
{
    uint8_t a[ESPIQ_START_LEN] = {sid};
    espiq_put_u32(a + 1, ++tag);
    espiq_put_u64(a + 5, count);
    espiq_put_u32(a + 13, prebuf);
    h.next = h.received = h.gaps = 0;
    cmd(ESPIQ_OP_START, a, sizeof a);
}
static void send_samples(uint64_t first, uint32_t n, bool damage)
{
    uint8_t p[1024];
    for (uint32_t k = 0; k < 2 * n; k++) espiq_put_u16(p + 2 * k, (uint16_t)wave[2 * first + k]);
    const uint32_t at = dev_w;
    to_device(ESPIQ_KIND_DATA, 1, (uint32_t)first & 0xffffff, p, (uint16_t)(4 * n), h.crc);
    if (damage) to_dev[(at == dev_w ? 0 : dev_w - 4 * n)] ^= 8;
}
static void feed_samples(void)
{
    static uint32_t count;
    if (h.fill && h.credit > h.play + h.fill) h.credit = h.play + h.fill;
    while (h.sent < h.target && h.sent < h.credit && dev_w < sizeof to_dev - 2048) {
        uint64_t n = h.target - h.sent;
        if (n > h.frame) n = h.frame;
        if (n > h.credit - h.sent) n = h.credit - h.sent;
        const bool damage = h.damaged && ++count % h.damaged == 0;
        send_samples(h.sent, (uint32_t)n, damage);
        h.damages += damage;
        if (damage) memset(wave + 2 * h.sent, 0, 4 * n);      /* that is what must be played instead */
        h.sent += n;
    }
}

/* ---------- time ---------- */

static uint32_t now, silent, woken, port_on;       /* now: steps of 100 us */
static bool ticked, feeding;
static void (*script)(uint32_t ms);

static uint32_t dev_baud, host_baud;                /* of the two ends of the line */

static void tick(void)
{
    static uint32_t budget_up, budget_down;
    now++;
    ticked = true;
    budget_up += dev_baud / 10000u;
    budget_down += host_baud / 10000u;
    /* the interrupt: everything the line has moved since */
    while (budget_up >= 10 && port_on) {
        uint32_t n;
        const uint8_t *p = espiq_ul_next(&n);
        if (!p) { port_on = 0; break; }
        const uint32_t fifo = 1u + rnd() % 120u;
        if (n > fifo) n = fifo;
        if (n > budget_up / 10) n = budget_up / 10;
        if (dev_baud == host_baud) espiq_rx_feed(&host_rx, p, n, host_frame, NULL);
        espiq_ul_sent(n);
        budget_up -= 10 * n;
    }
    if (!port_on && budget_up > 1000) budget_up = 1000;
    silent++;
    while (budget_down >= 10 && dev_r < dev_w) {
        uint8_t *dst;
        size_t n = espiq_ul_room(&dst);
        CHECK(n >= 1);
        const uint32_t most = 1u + rnd() % chunk;
        if (n > most) n = most;
        if (n > budget_down / 10) n = budget_down / 10;
        if (n > dev_w - dev_r) n = dev_w - dev_r;
        memcpy(dst, to_dev + dev_r, n);
        for (size_t k = 0; dev_baud != host_baud && k < n; k++) dst[k] = (uint8_t)rnd();
        dev_r += (uint32_t)n;
        espiq_ul_got(n);
        budget_down -= 10 * (uint32_t)n;
        silent = 0;
    }
    if (dev_r == dev_w && budget_down > 1000) budget_down = 1000;
    for (uint32_t k = 0; chip.running && k < chip.per_ms / 10; k++) make_sample();
    if (chip.playing) play(PER_US / 10);
    if (feeding) feed_samples();
    /* the host keeps the stream alive (7.4) */
    if (feeding && h.sent == h.target && now % 1500 == 0) cmd(ESPIQ_OP_PING, "x", 1);
}
static void ticks(uint32_t n) { while (n--) tick(); }

void espiq_ul_port_send(void) { port_on = 1; }
void espiq_ul_port_wake(void) { woken++; }
void espiq_ul_port_pause(void) { tick(); }

static int bauds;
void espiq_ul_port_baud(uint32_t baud) { dev_baud = baud; bauds++; }

static uint32_t now_ms(void) { return now / 10; }
static int reboots;
static void reboot(void) { CHECK(!chip.running); CHECK(!chip.on); reboots++; }

/* As in the chips' uart_driver.c. A pass of the loop that did not wait still takes some time. */
static void receive(void)
{
    static uint32_t last_ms;
    if (!ticked) tick();
    ticked = false;
    if (silent > 100) { silent = 0; espiq_ul_silence(); }
    if (script && now_ms() != last_ms) { last_ms = now_ms(); script(last_ms); }
    espiq_ul_dispatch();
}
/* The control loop of main.c, for ms milliseconds or until no stream runs. */
static void run(uint32_t ms)
{
    for (const uint32_t end = now + 10 * ms; (int32_t)(end - now) > 0;) {
        f_alive();
        const uint32_t wait = espiq_core_poll(&core, now_ms());
        woken = 0;
        for (uint32_t k = 0; k < 10 * wait && !woken; k++) tick();
        receive();
        espiq_ul_rest();
    }
}
static uint16_t answer(void) { run(20); return h.status; }

static void setup(void)
{
    memset(&chip, 0, sizeof chip);
    memset(&h, 0, sizeof h);
    h.bytes = 4; h.frame = FRAME; h.crc = true;
    dev_w = dev_r = n_played = woken = port_on = 0;
    script = NULL; feeding = false; chunk = 64; host_baud = BAUD;
    for (uint32_t k = 0; k < 2 * 200000; k++) wave[k] = (int16_t)(rnd() | 1u);
    espiq_rx_init(&host_rx, host_buf, sizeof host_buf, 1024);
    const espiq_device_info_t info = {.max_payload = 1024, .baud = BAUD};
    espiq_hooks_t hooks = {.reboot = reboot, .now_ms = now_ms, .service = espiq_ul_port_pause, .receive = receive,
        .tx_receive = receive};
    espiq_ul_hooks(&hooks);
    CHECK_EQ(espiq_core_init(&core, &fake, &info, &espiq_ul_frames, &hooks), ESPIQ_OK);
    CHECK(espiq_ul_init(&core, pool, sizeof pool, NULL, 0));
}

/* Nothing is lost for good: the pool can be cut anew (which fails while a block is out), and commands work. */
static void check_clean(void)
{
    feeding = false;
    script = NULL;
    run(50);
    CHECK_EQ(espiq_ul_stats.cut_failed, 0);
    CHECK_EQ(espiq_fo_waiting(), 0);
    CHECK(espiq_fo_carve(1024));
    CHECK_EQ(host_rx.crc_errors, 0);
    cmd(ESPIQ_OP_PING, "x", 1);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    CHECK_EQ(h.bad, 0);
}

/* ---------- receive streams ---------- */

static uint32_t stop_at;
static void stopper(uint32_t ms)
{
    if (chip.running && ms == stop_at) cmd(ESPIQ_OP_STOP, NULL, 0);
}

static void test_rx(void)
{
    setup();
    script = stopper;
    stop_at = now_ms() + 1000;
    start(0, 0);
    run(1500);
    CHECK_EQ(h.state, ESPIQ_STATE_IDLE);
    CHECK_EQ(h.gaps, 0);
    CHECK_EQ(h.tag, tag);
    CHECK(h.received > 18000 && h.received < 21000);
    CHECK_EQ(h.sinfo_index, h.received);              /* the last report closes the stream */
    CHECK(h.sinfos >= 4);
    CHECK_EQ(chip.starts, 1);
    CHECK_EQ(core.ran, ESPIQ_RAN_RX);
    check_clean();
}
static void test_rx_count(void)
{
    static const uint32_t counts[] = {1, 256, 1000, 5120};
    for (int v = 0; v < 8; v++) {
        setup();
        if (v & 1) { set(0, ESPIQ_KEY_FORMAT, 1, 1); CHECK_EQ(answer(), ESPIQ_ST_OK); }
        start(0, counts[v / 2]);
        run(600);
        CHECK_EQ(h.state, ESPIQ_STATE_ENDED);
        CHECK_EQ(h.received, counts[v / 2]);
        CHECK_EQ(h.sinfo_index, counts[v / 2]);
        CHECK_EQ(h.gaps, 0);
        check_clean();
    }
}

/* This core pauses until the engine has no block left: the index runs on, the loss is counted. */
static bool paused;
static void pauser(uint32_t ms)
{
    if (chip.running && h.received > 5000 && !paused) { paused = true; ticks(3000); }
    (void)ms;
}
static void test_rx_pause(void)
{
    setup();
    paused = false;
    script = pauser;
    start(0, 20000);
    run(2000);
    CHECK(paused);
    CHECK_EQ(h.state, ESPIQ_STATE_ENDED);
    CHECK(h.gaps > 2000 && h.gaps < 6000);            /* 300 ms without the 9 blocks */
    CHECK_EQ(core.run.dropped, h.gaps);
    CHECK_EQ(h.received + h.gaps, 20000);
    check_clean();
}

static void overrunner(uint32_t ms)
{
    if (chip.running && ms % 200 == 0 && chip.overruns < 3) {
        chip.overruns++;
        finish_block();
        chip.index += 512;
    }
}
static void test_rx_overrun(void)
{
    setup();
    script = overrunner;
    start(0, 20000);
    run(2000);
    CHECK_EQ(core.run.missed, 3);
    CHECK_EQ(h.gaps, 3 * 512);
    CHECK_EQ(h.received, 20000 - 3 * 512);
    check_clean();
}

/* Every sample belongs to the frequency the last report gave: checked in host_frame(). */
static uint32_t tuned_ms;
static int tune_step;
static void tuner(uint32_t ms)
{
    if (!chip.running || h.received < 3000) { tuned_ms = ms; return; }
    const uint32_t t = ms - tuned_ms;
    if (t == 10) set(0, ESPIQ_KEY_FREQ, 2450000000u, 8);
    if (t == 100) { CHECK_EQ(h.status, ESPIQ_ST_OK); CHECK_EQ(h.freq, 2450000000u); }
    if (t == 110) { set(0, ESPIQ_KEY_FREQ, 2460000000u, 8); set(0, ESPIQ_KEY_FREQ, 2470000000u, 8); }
    if (t == 200) { CHECK_EQ(h.freq, 2470000000u); }
    if (t == 210) set(0, ESPIQ_KEY_GAIN, 3000, 4);
    if (t == 250) { CHECK_EQ(h.status, ESPIQ_ST_OK); CHECK_EQ(chip.gain, 3000); }
    if (t == 260) set(0, ESPIQ_KEY_FORMAT, 0, 1);
    if (t == 280) CHECK_EQ(h.status, ESPIQ_ST_STATE);
    if (t == 300) { cmd(ESPIQ_OP_STOP, NULL, 0); tune_step = 1; }
}
static void test_rx_tune(void)
{
    setup();
    tune_step = 0;
    script = tuner;
    start(0, 0);
    run(800);
    CHECK_EQ(tune_step, 1);
    CHECK_EQ(h.state, ESPIQ_STATE_IDLE);
    CHECK(h.gaps >= 200 && h.gaps < 1000);
    CHECK_EQ(core.run.dropped, h.gaps);
    check_clean();
}

/* A SET that follows the start at once is served before the engine runs: the reports have to know it. */
static void tune_now(void)
{
    uint8_t a[64];
    espiq_iw_t w;
    espiq_iw_init(&w, a, sizeof a);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, 2450000000u); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_GAIN, 0); espiq_iw_i32(&w, 3000); espiq_iw_end(&w);
    cmd(ESPIQ_OP_SET, a, w.len);
}
static void test_rx_early_tune(void)
{
    setup();
    start(0, 9000);
    h.on_rsp = tune_now;
    run(1500);
    CHECK_EQ(h.state, ESPIQ_STATE_ENDED);
    CHECK_EQ(chip.starts, 1);
    CHECK_EQ(chip.hz, 2450000000u);
    CHECK_EQ(h.freq, 2450000000u);
    CHECK_EQ(h.gain, 3000);
    CHECK_EQ(h.received, 9000);
    check_clean();
}

/* The stream needs more than the line carries: DATA is dropped, but every report arrives (PROTOCOL.md 3.5). */
static void test_rx_crowded(void)
{
    setup();
    set(0, ESPIQ_KEY_PROFILE, 4, 2);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    start(0, 200000);
    silence = 0;
    run(200000 / 40 + 1500);
    CHECK(silence > 0 && silence < 10000);
    CHECK_EQ(h.state, ESPIQ_STATE_ENDED);
    CHECK_EQ(core.dropped_out, 0);
    CHECK_EQ(espiq_ul_stats.no_buffer, 0);
    CHECK(h.gaps > 10000);
    CHECK_EQ(h.received + h.gaps, 200000);
    CHECK_EQ(h.sinfo_index, 200000);
    CHECK(h.sinfos >= 45);
    check_clean();
}

static void failer(uint32_t ms) { (void)ms; if (h.received > 3000) chip.fail = true; }
static void test_rx_faults(void)
{
    setup();                                          /* the engine stops by itself */
    script = failer;
    start(0, 0);
    run(600);
    CHECK_EQ(h.state, ESPIQ_STATE_FAULT);
    CHECK_EQ(chip.stops, 1);
    check_clean();

    setup();                                          /* it does not start */
    chip.refuse_start = true;
    start(0, 0);
    run(100);
    CHECK_EQ(h.state, ESPIQ_STATE_FAULT);
    check_clean();
}

static void test_snapshot(void)
{
    setup();
    h.snapshot = true;
    set(0, ESPIQ_KEY_PROFILE, 3, 2);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    start(0, 16380);
    run(1000);
    CHECK_EQ(h.state, ESPIQ_STATE_ENDED);
    CHECK_EQ(h.received, 16380);
    CHECK_EQ(h.gaps, 0);
    CHECK_EQ(h.datas, 64);                            /* full frames: the pool has its ordinary cut */
    check_clean();
}

/* ---------- transmit streams ---------- */

static uint32_t wrong_samples(uint64_t n)
{
    uint32_t bad = 0;
    for (uint64_t k = 0; k < 2 * n; k++) bad += played[k] != wave[k];
    return bad;
}

static void test_tx(void)
{
    for (int v = 0; v < 6; v++) {
        setup();
        chunk = v == 1 ? 1 : 64;
        h.frame = v == 2 ? 128 : v == 3 ? 37 : FRAME;
        h.fill = v == 3 ? 4000 : 0;                   /* short frames fill the blocks badly (7.2) */
        h.crc = v != 4;
        h.damaged = v == 5 ? 13 : 0;
        h.target = 30000;
        feeding = true;
        prebuf = v == 3 ? 2000 : 0;
        start(1, h.target);
        prebuf = 0;
        run(2500);
        CHECK_EQ(h.tx_state, ESPIQ_STATE_ENDED);
        CHECK_EQ(h.play, h.target);
        CHECK_EQ(h.underrun, 0);
        if (h.damaged) CHECK(h.damages > 5 && h.lost == h.damages * FRAME);
        else CHECK_EQ(h.lost, 0);
        CHECK_EQ(wrong_samples(h.target), 0);
        CHECK(!chip.on);
        CHECK_EQ(espiq_ul_stats.frames_lost, 0);
        check_clean();
    }
}

/* The first samples arrive before the core's loop begins; and a long pause overflows the queue. */
static bool tx_paused;
static void tx_pauser(uint32_t ms)
{
    if (h.tx_state == ESPIQ_STATE_PREBUF && h.sent > 1000 && !tx_paused) { tx_paused = true; ticks(4000); }
    (void)ms;
}
static void test_tx_queue(void)
{
    setup();
    h.target = 30000;
    feeding = true;
    start(1, h.target);
    while (!chip.on) { tick(); espiq_ul_dispatch(); }
    ticks(1000);
    CHECK(h.sent > 1000);
    run(2500);
    CHECK_EQ(h.lost, 0);
    CHECK_EQ(h.underrun, 0);
    CHECK_EQ(wrong_samples(h.target), 0);
    check_clean();

    setup();
    tx_paused = false;
    script = tx_pauser;
    h.target = 60000;
    feeding = true;
    start(1, h.target);
    run(4500);
    CHECK(tx_paused);
    CHECK_EQ(h.tx_state, ESPIQ_STATE_ENDED);
    CHECK_EQ(h.play, h.target);
    CHECK(espiq_ul_stats.frames_lost > 0);
    CHECK_EQ(h.lost, espiq_ul_stats.frames_lost * FRAME);
    check_clean();
}

/* A new stream plays only its own samples, although the queue was full of old ones when the last one was stopped. */
static int tx_stops;
static void tx_stopper(uint32_t ms)
{
    (void)ms;
    if (h.play < 2000) return;
    script = NULL;
    feeding = false;
    tx_stops++;
    cmd(ESPIQ_OP_STOP, NULL, 0);
}
static void test_tx_again(void)
{
    setup();
    tx_stops = 0;
    script = tx_stopper;
    h.target = 40000;
    feeding = true;
    start(1, h.target);
    run(1500);
    CHECK_EQ(tx_stops, 1);
    CHECK_EQ(h.tx_state, ESPIQ_STATE_IDLE);
    CHECK_EQ(h.tag, tag);
    for (uint32_t k = 0; k < 2 * 200000; k++) wave[k] = (int16_t)(rnd() | 1u);
    set(0xff, ESPIQ_KEY_FREQ_CORR, (uint32_t)-21500, 4);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    CHECK_EQ(chip.corr, -21500);                      /* the receiver follows at once, the transmitter now */
    chip.corr = 0;
    h.sent = h.play = h.credit = 0;
    n_played = 0;
    feeding = true;
    start(1, h.target);
    run(20);
    CHECK_EQ(chip.corr, -21500);
    run(3500);
    CHECK_EQ(chip.ons, 2);
    CHECK_EQ(h.tx_state, ESPIQ_STATE_ENDED);
    CHECK_EQ(h.tag, tag);
    CHECK_EQ(h.play, h.target);
    CHECK_EQ(h.underrun, 0);
    CHECK_EQ(h.lost, 0);
    CHECK_EQ(wrong_samples(h.target), 0);
    check_clean();
}

/* The pool gets its ordinary cut back when a transmit stream does not start, or ends before its loop began. */
static void test_tx_not_started(void)
{
    for (int v = 0; v < 2; v++) {
        setup();
        h.snapshot = true;
        chip.refuse_on = v == 0;
        start(1, 1000);
        if (v == 0) {
            CHECK_EQ(answer(), ESPIQ_ST_HW_FAIL);
        } else {
            while (!chip.on) { tick(); espiq_ul_dispatch(); }
            cmd(ESPIQ_OP_STOP, NULL, 0);
            while (chip.on) { tick(); espiq_ul_dispatch(); }
        }
        set(0, ESPIQ_KEY_PROFILE, 3, 2);
        CHECK_EQ(answer(), ESPIQ_ST_OK);
        start(0, 2560);
        run(300);
        CHECK_EQ(h.received, 2560);
        CHECK_EQ(h.datas, 10);
        check_clean();
    }
}

/* ---------- commands ---------- */

/* Garbage between frames, repeated commands, more commands than the mailbox holds: the port stays in step. */
static void test_commands(void)
{
    setup();
    for (int k = 0; k < 200; k++) {
        const uint32_t n = rnd() % 40;
        for (uint32_t i = 0; i < n; i++) to_dev[dev_w++] = (uint8_t)rnd();
        cmd(ESPIQ_OP_PING, "abc", 3);
        run(30);
        if (h.status != ESPIQ_ST_OK) {                /* the garbage looked like a header: repeat, as hosts do */
            cmd(ESPIQ_OP_PING, "abc", 3);
            run(60);
        }
        CHECK_EQ(h.status, ESPIQ_ST_OK);
    }
    run(100);
    const int before = h.rsps;
    for (int k = 0; k < 5; k++) cmd(ESPIQ_OP_PING, "abc", 3);
    ticks(100);                                       /* all five arrive while the task does something else */
    run(50);
    CHECK_EQ(h.rsps - before, 2);
    CHECK_EQ(espiq_ul_stats.frames_lost, 3);
    check_clean();
}

static uint32_t rate_wanted;
static void baud(uint32_t v) { uint8_t a[4]; espiq_put_u32(a, v); cmd(ESPIQ_OP_LINK_BAUD, a, 4); rate_wanted = v; }
static void host_follows(void) { host_baud = rate_wanted; }

/* LINK_BAUD (PROTOCOL.md 2.4) */
static void test_baud(void)
{
    setup();
    set(0, ESPIQ_KEY_GAIN, 1200, 4);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    CHECK_EQ(chip.gain, 1200);
    baud(115200);
    CHECK_EQ(answer(), ESPIQ_ST_OUT_OF_RANGE);
    CHECK_EQ(dev_baud, BAUD);
    baud(3000000);
    h.on_rsp = host_follows;                /* the whole RSP came at the old rate */
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    CHECK_EQ(dev_baud, 3000000);
    CHECK_EQ(chip.gain, 0);                 /* the settings are at their defaults */
    cmd(ESPIQ_OP_PING, "x", 1);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    run(2000);                              /* it stays */
    CHECK_EQ(dev_baud, 3000000);
    set(0, ESPIQ_KEY_FREQ, 2450000000u, 8);
    start(0, 2000);
    run(400);
    CHECK_EQ(h.received, 2000);
    CHECK_EQ(h.state, ESPIQ_STATE_ENDED);
    baud(BAUD);
    h.on_rsp = host_follows;
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    CHECK_EQ(dev_baud, BAUD);
    check_clean();
}

/* The host cannot be heard at the new rate: back to the first one, by itself. */
static void test_baud_fails(void)
{
    setup();
    baud(3000000);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    CHECK_EQ(dev_baud, 3000000);
    run(300);
    for (int k = 0; k < 5; k++) cmd(ESPIQ_OP_PING, "abcdefgh", 8);      /* noise */
    CHECK_EQ(dev_baud, 3000000);
    run(300);
    CHECK_EQ(dev_baud, BAUD);
    run(20);
    check_clean();
}

static uint32_t refused_from;
static uint16_t refused;
static void baud_in_stream(uint32_t ms)
{
    if (ms == refused_from + 100) baud(3000000);
    if (ms == refused_from + 200) refused = h.status;
    if (ms == refused_from + 300) cmd(ESPIQ_OP_STOP, NULL, 0);
}
static void test_baud_refused(void)
{
    setup();
    refused_from = now_ms();
    refused = 0;
    script = baud_in_stream;
    start(0, 0);
    run(500);
    CHECK_EQ(refused, ESPIQ_ST_STATE);
    CHECK_EQ(dev_baud, BAUD);
    check_clean();
    /* a stream right behind the command, without waiting for the RSP: the stream wins */
    const int before = bauds;
    baud(3000000);
    start(0, 1000);
    run(500);
    CHECK((dev_baud == BAUD && bauds == before) || bauds == before + 2);
}

/* Another host at the other port, with frames on their way at the old one. */
static int swaps;
static void swap(void) { swaps++; port_on = 0; }
static void test_other_port(void)
{
    setup();
    set(0, ESPIQ_KEY_GAIN, 1200, 4);
    CHECK_EQ(answer(), ESPIQ_ST_OK);
    cmd(ESPIQ_OP_GET_INFO, NULL, 0);
    ticks(3);
    CHECK(espiq_core_idle(&core));
    espiq_ul_restart(swap);
    dev_r = dev_w = 0;
    CHECK_EQ(swaps, 1);
    CHECK_EQ(chip.gain, 0);
    check_clean();
}

int main(int argc, char **argv)
{
    if (argc > 1) rng = (uint32_t)atoi(argv[1]) * 2u + 1u;        /* other chunks and garbage */
    RUN(test_rx);
    RUN(test_rx_count);
    RUN(test_rx_pause);
    RUN(test_rx_overrun);
    RUN(test_rx_tune);
    RUN(test_rx_early_tune);
    RUN(test_rx_crowded);
    RUN(test_rx_faults);
    RUN(test_snapshot);
    RUN(test_tx);
    RUN(test_tx_queue);
    RUN(test_tx_again);
    RUN(test_tx_not_started);
    RUN(test_commands);
    RUN(test_baud);
    RUN(test_baud_fails);
    RUN(test_baud_refused);
    RUN(test_other_port);
    return test_summary();
}
