/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#define _GNU_SOURCE
#include "fake_device.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "espiq/frame.h"
#include "espiq/items.h"

#define RING        16384u
#define RESERVE     1024u
#define FRAME_BYTES 1024u
#define POOL        76       /* DATA frames that wait at most */
#define RX_SID      0
#define TX_SID      1

typedef struct node { struct node *next; size_t len; uint8_t bytes[]; } node_t;
typedef struct { node_t *head, **tail; int n; } list_t;
typedef struct { uint16_t id; uint32_t num, den; uint8_t formats; } profile_t;
typedef struct { uint64_t freq; int32_t gain, dig_gain; uint16_t profile; uint8_t format, crc; } settings_t;

struct fake {
    fake_config_t cfg;
    int master, slave;
    char path[64];
    pthread_t thread;
    pthread_mutex_t lock;
    bool quit;
    fake_stats_t stats;
    espiq_rx_t rx;
    uint8_t rxbuf[8192];
    list_t urgent, queue;                 /* RSP; everything else in order */
    node_t *now;                          /* being sent */
    size_t sent;
    double boot_end;
    int rsps;
    uint32_t baud, wanted;                /* now; after the RSP */
    double trial_end;                     /* > 0: nothing valid yet at the new rate */
    settings_t set[2];
    uint32_t epoch[2];
    uint8_t state[2];
    double t0, next_report, heard;
    uint64_t count, next, dropped;        /* RX */
    uint64_t play, contig, prebuf;        /* TX */
};

/* RAW: under WSL2 CLOCK_MONOTONIC can run several percent fast. */
static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static speed_t speed_of(uint32_t baud)
{
    return baud == 921600 ? B921600 : baud == 2000000 ? B2000000 : baud == 3000000 ? B3000000 : B115200;
}

static const profile_t *profiles(const fake_t *f, int *n)
{
    static const profile_t slow[] = {{0, 125000, 3, 2}, {2, 62500, 3, 3}};
    static const profile_t fast[] = {{0, 125000, 1, 2}, {1, 62500, 1, 3}};
    static const profile_t usb[] = {{0, 78125, 1, 3}};
    *n = f->baud ? 2 : 1;
    return !f->baud ? usb : f->baud < 3000000 ? slow : fast;
}

static const profile_t *profile(const fake_t *f, int sid)
{
    int n;
    const profile_t *p = profiles(f, &n);
    for (int i = 0; i < n; i++)
        if (p[i].id == f->set[sid].profile) return &p[i];
    return p;
}

static uint32_t sample_bytes(const fake_t *f, int sid) { return f->set[sid].format == ESPIQ_FMT_CI8 ? 2 : 4; }

void fake_pattern(uint64_t i, uint8_t format, uint8_t *out)
{
    out[0] = (uint8_t)i;
    out[1] = (uint8_t)(i >> 8);
    if (format == ESPIQ_FMT_CI8) return;
    out[2] = (uint8_t)(i >> 16);
    out[3] = (uint8_t)~i;
}

/* ---------- sending ---------- */

static void put(list_t *l, uint8_t kind, uint8_t sid, uint32_t aux, const void *payload, uint16_t len, bool crc)
{
    const size_t cap = ESPIQ_HDR_LEN + (size_t)len + ESPIQ_PCRC_LEN;
    node_t *n = malloc(sizeof *n + cap);
    n->next = NULL;
    n->len = espiq_frame_encode(n->bytes, cap, kind, sid, aux, payload, len, crc);
    if (!l->head) l->tail = &l->head;
    *l->tail = n;
    l->tail = &n->next;
    l->n++;
}

static node_t *take(list_t *l)
{
    node_t *n = l->head;
    if (!n) return NULL;
    l->head = n->next;
    l->n--;
    return n;
}

static void send_bytes(fake_t *f, double *budget)
{
    while (*budget >= 1) {
        if (!f->now) {
            f->now = f->urgent.head ? take(&f->urgent) : take(&f->queue);
            f->sent = 0;
            if (!f->now) return;
        }
        size_t k = f->now->len - f->sent;
        if ((double)k > *budget) k = (size_t)*budget;
        ssize_t w = write(f->master, f->now->bytes + f->sent, k);
        if (w <= 0) {
            if (!f->baud) return;                /* USB waits, a UART goes on */
            f->stats.overrun += (uint32_t)k;
            w = (ssize_t)k;
        }
        f->sent += (size_t)w;
        *budget -= (double)w;
        if (f->sent == f->now->len) { free(f->now); f->now = NULL; }
    }
}

/* ---------- streams ---------- */

static void report(fake_t *f, int sid)
{
    uint8_t p[80] = {0};
    const profile_t *r = profile(f, sid);
    if (sid == RX_SID) {
        espiq_put_u64(p, f->next);
        espiq_put_u32(p + 8, f->epoch[sid]);
        p[12] = f->state[sid];
        p[13] = f->set[sid].format;
        espiq_put_u16(p + 14, r->id);
        espiq_put_u32(p + 24, r->num);
        espiq_put_u32(p + 28, r->den);
        espiq_put_u64(p + 32, f->set[sid].freq);
        espiq_put_u64(p + 48, f->dropped);
        put(&f->queue, ESPIQ_KIND_SINFO, RX_SID, 0, p, 80, true);
    } else {
        p[0] = f->state[sid];
        espiq_put_u32(p + 4, f->epoch[sid]);
        espiq_put_u64(p + 8, f->play);
        espiq_put_u64(p + 16, f->contig);
        espiq_put_u64(p + 24, f->play + RING - RESERVE);
        espiq_put_u64(p + 32, f->stats.underrun);
        espiq_put_u64(p + 40, f->stats.lost);
        espiq_put_u64(p + 48, f->stats.discarded);
        put(&f->queue, ESPIQ_KIND_TXSTAT, TX_SID, 0, p, 72, true);
    }
}

static void enter(fake_t *f, int sid, uint8_t state, uint16_t reason)
{
    uint8_t e[6];
    f->state[sid] = state;
    report(f, sid);
    espiq_put_u16(e, ESPIQ_EVT_STREAM_STATE);
    e[2] = (uint8_t)sid;
    e[3] = state;
    espiq_put_u16(e + 4, reason);
    put(&f->queue, ESPIQ_KIND_EVT, 0, 0, e, sizeof e, true);
    if (state >= ESPIQ_STATE_ENDED) f->state[sid] = ESPIQ_STATE_IDLE;
}

static bool running(const fake_t *f, int sid) { return f->state[sid] != ESPIQ_STATE_IDLE; }

static void run_rx(fake_t *f, double t)
{
    if (!running(f, RX_SID)) return;
    const profile_t *r = profile(f, RX_SID);
    const uint32_t bytes = sample_bytes(f, RX_SID);
    const uint64_t have = (uint64_t)((t - f->t0) * r->num / r->den);
    uint8_t p[FRAME_BYTES];
    for (;;) {
        uint32_t n = FRAME_BYTES / bytes;
        if (f->count && f->count - f->next < n) n = (uint32_t)(f->count - f->next);
        if (!n) { enter(f, RX_SID, ESPIQ_STATE_ENDED, 1); return; }
        if (have < f->next + n) break;
        for (uint32_t i = 0; i < n; i++) fake_pattern(f->next + i, f->set[RX_SID].format, p + i * bytes);
        if (f->queue.n < POOL)
            put(&f->queue, ESPIQ_KIND_DATA, RX_SID, (uint32_t)f->next & 0xffffffu, p, (uint16_t)(n * bytes),
                f->set[RX_SID].crc);
        else f->dropped += n;
        f->next += n;
    }
    if (t >= f->next_report) { f->next_report = t + 0.1; report(f, RX_SID); }
}

static void run_tx(fake_t *f, double t)
{
    if (!running(f, TX_SID)) return;
    const profile_t *r = profile(f, TX_SID);
    if (t - f->heard > 0.5) { enter(f, TX_SID, ESPIQ_STATE_ABORTED, 4); return; }
    if (f->state[TX_SID] == ESPIQ_STATE_PREBUF && f->contig >= f->prebuf) {
        f->t0 = t;
        enter(f, TX_SID, ESPIQ_STATE_RUNNING, 0);
    }
    if (f->state[TX_SID] == ESPIQ_STATE_RUNNING) {
        f->play = (uint64_t)((t - f->t0) * r->num / r->den);
        if (f->count && f->play >= f->count) f->play = f->count;
        if (f->play > f->contig) {
            f->stats.underrun += f->play - f->contig;
            f->contig = f->play;
        }
        if (f->count && f->play == f->count) { enter(f, TX_SID, ESPIQ_STATE_ENDED, 1); return; }
    }
    if (t >= f->next_report) { f->next_report = t + 0.045; report(f, TX_SID); }
}

static void tx_data(fake_t *f, const espiq_frame_t *q)
{
    const uint32_t bytes = sample_bytes(f, TX_SID), n = q->len / bytes;
    if (q->len > f->stats.longest) f->stats.longest = q->len;
    if (!running(f, TX_SID) || q->sid != TX_SID) return;
    const int32_t delta = (int32_t)((q->aux - (uint32_t)f->contig) << 8) >> 8;
    if (delta < 0 || f->contig + (uint32_t)delta + n > f->play + RING - RESERVE) { f->stats.discarded += n; return; }
    f->stats.lost += (uint32_t)delta;
    f->contig += (uint32_t)delta;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t want[4];
        fake_pattern(f->contig + i, f->set[TX_SID].format, want);
        f->stats.wrong += memcmp(want, q->payload + i * bytes, bytes) != 0;
    }
    f->contig += n;
    f->stats.played += n;
}

/* ---------- commands ---------- */

static void put_setting(const fake_t *f, espiq_iw_t *w, uint16_t key, uint8_t sid)
{
    const settings_t *s = &f->set[sid];
    espiq_iw_begin(w, key, sid);
    if (key == ESPIQ_KEY_FREQ) espiq_iw_u64(w, s->freq);
    else if (key == ESPIQ_KEY_GAIN) espiq_iw_i32(w, s->gain);
    else if (key == ESPIQ_KEY_DIG_GAIN) espiq_iw_i32(w, s->dig_gain);
    else if (key == ESPIQ_KEY_PROFILE) espiq_iw_u16(w, s->profile);
    else espiq_iw_u8(w, key == ESPIQ_KEY_FORMAT ? s->format : s->crc);
    espiq_iw_end(w);
}

static void put_info(const fake_t *f, espiq_iw_t *w)
{
    const uint8_t dev = ESPIQ_SCOPE_DEVICE;
    espiq_iw_begin(w, ESPIQ_INFO_PROTO, dev); espiq_iw_u8(w, 1); espiq_iw_u8(w, 0); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_CHIP, dev); espiq_iw_u16(w, 1); espiq_iw_u16(w, 100); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_FW, dev); espiq_iw_str(w, "simulated"); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_SERIAL, dev); espiq_iw_str(w, "fake"); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_MAX_PAYLOAD, dev); espiq_iw_u16(w, f->cfg.max_payload); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_TRANSPORT, dev);
    espiq_iw_u8(w, f->baud ? ESPIQ_TP_UART : ESPIQ_TP_USB_CDC);
    espiq_iw_u32(w, f->baud);
    espiq_iw_end(w);
}

static void put_caps(const fake_t *f, espiq_iw_t *w)
{
    int n;
    const profile_t *p = profiles(f, &n);
    for (uint8_t sid = 0; sid < 2; sid++) {
        espiq_iw_begin(w, ESPIQ_CAP_STREAM, sid); espiq_iw_u8(w, sid); espiq_iw_str(w, "fake"); espiq_iw_end(w);
        espiq_iw_begin(w, ESPIQ_CAP_FREQ_RANGE, sid);
        espiq_iw_u64(w, 2402000000u); espiq_iw_u64(w, 2484000000u); espiq_iw_u64(w, 2441000000u);
        espiq_iw_u32(w, 1000); espiq_iw_u8(w, 0);
        espiq_iw_end(w);
        for (int i = 0; i < n; i++) {
            espiq_iw_begin(w, ESPIQ_CAP_PROFILE, sid);
            espiq_iw_u16(w, p[i].id); espiq_iw_u32(w, p[i].num); espiq_iw_u32(w, p[i].den);
            espiq_iw_u32(w, p[i].num / p[i].den); espiq_iw_u16(w, 3900); espiq_iw_u16(w, ESPIQ_PF_CONTINUOUS);
            espiq_iw_u8(w, p[i].formats); espiq_iw_u8(w, p[i].formats & 1 ? ESPIQ_FMT_CI16 : ESPIQ_FMT_CI8);
            espiq_iw_u16(w, 256); espiq_iw_u16(w, 1); espiq_iw_u32(w, 0); espiq_iw_u32(w, 1);
            espiq_iw_u32(w, 16000000); espiq_iw_u32(w, 1); espiq_iw_u16(w, 0); espiq_iw_u16(w, 1);
            espiq_iw_str(w, "simulated");
            espiq_iw_end(w);
        }
        for (uint8_t fmt = 0; fmt < 2; fmt++) {
            espiq_iw_begin(w, ESPIQ_CAP_LEVEL, sid);
            espiq_iw_u8(w, ESPIQ_BAND_ALL); espiq_iw_u8(w, fmt); espiq_iw_i32(w, fmt ? 128 : 32768);
            espiq_iw_end(w);
        }
    }
}

/* p: flags and items. *restart: the RX stream has to start again (5.2). */
static uint16_t set_items(fake_t *f, const uint8_t *p, size_t n, espiq_iw_t *w, bool *restart)
{
    espiq_ir_t r;
    espiq_item_t it;
    bool touched[2] = {false, false};
    espiq_ir_init(&r, p + 1, n - 1);
    while (espiq_ir_next(&r, &it))
        if (it.scope == RX_SID && (it.key == ESPIQ_KEY_PROFILE || it.key == ESPIQ_KEY_FORMAT))
            *restart = running(f, RX_SID);
    if (*restart && !(p[0] & ESPIQ_SET_ALLOW_RESTART)) { *restart = false; return ESPIQ_ST_RESTART_NEEDED; }
    espiq_ir_init(&r, p + 1, n - 1);
    while (espiq_ir_next(&r, &it)) {
        if (it.scope > 1) return ESPIQ_ST_UNKNOWN_KEY;
        settings_t *s = &f->set[it.scope];
        touched[it.scope] = true;
        if (it.key == ESPIQ_KEY_FREQ) {
            const uint64_t hz = espiq_get_u64(it.value);
            if (hz < 2402000000u || hz > 2484000000u) return ESPIQ_ST_OUT_OF_RANGE;
            s->freq = hz;
        } else if (it.key == ESPIQ_KEY_GAIN) s->gain = (int32_t)espiq_get_u32(it.value);
        else if (it.key == ESPIQ_KEY_DIG_GAIN) s->dig_gain = (int32_t)espiq_get_u32(it.value);
        else if (it.key == ESPIQ_KEY_FORMAT) s->format = it.value[0];
        else if (it.key == ESPIQ_KEY_DATA_CRC) s->crc = it.value[0];
        else if (it.key == ESPIQ_KEY_PROFILE) {
            s->profile = espiq_get_u16(it.value);
            s->format = profile(f, it.scope)->formats & 1 ? ESPIQ_FMT_CI16 : ESPIQ_FMT_CI8;
        } else return ESPIQ_ST_UNKNOWN_KEY;
    }
    static const uint16_t keys[] = {ESPIQ_KEY_FREQ, ESPIQ_KEY_PROFILE, ESPIQ_KEY_FORMAT, ESPIQ_KEY_DATA_CRC,
                                    ESPIQ_KEY_GAIN, ESPIQ_KEY_DIG_GAIN};
    for (uint8_t sid = 0; sid < 2; sid++)
        for (size_t k = 0; touched[sid] && k < sizeof keys / sizeof keys[0]; k++) put_setting(f, w, keys[k], sid);
    return ESPIQ_ST_OK;
}

static uint16_t start(fake_t *f, const uint8_t *a, size_t n)
{
    const int sid = a[0];
    espiq_ir_t r;
    espiq_item_t it;
    uint32_t prebuf = RING - RESERVE;
    if (sid > 1 || running(f, 0) || running(f, 1)) return ESPIQ_ST_STATE;
    f->count = 0;
    espiq_ir_init(&r, a + 1, n - 1);
    while (espiq_ir_next(&r, &it)) {
        if (it.key == ESPIQ_KEY_START_COUNT) f->count = espiq_get_u64(it.value);
        if (it.key == ESPIQ_KEY_TX_PREBUF && espiq_get_u32(it.value) < prebuf) prebuf = espiq_get_u32(it.value);
    }
    f->prebuf = f->count && f->count < prebuf ? f->count : prebuf;
    f->epoch[sid]++;
    f->next = f->dropped = f->play = f->contig = 0;
    f->t0 = f->heard = now_s();
    f->next_report = f->t0 + 0.045;
    f->stats.underrun = f->stats.lost = f->stats.discarded = f->stats.wrong = f->stats.played = 0;
    return ESPIQ_ST_OK;
}

static void on_frame(void *ctx, const espiq_frame_t *q)
{
    fake_t *f = ctx;
    f->heard = now_s();
    f->trial_end = 0;
    if (q->kind == ESPIQ_KIND_DATA) { tx_data(f, q); return; }
    if (q->kind != ESPIQ_KIND_CMD || q->len < 2 || f->cfg.mute) return;
    uint8_t out[ESPIQ_MIN_PAYLOAD];
    const uint16_t op = espiq_get_u16(q->payload);
    const uint8_t *a = q->payload + 2;
    const size_t n = q->len - 2u;
    uint16_t st = ESPIQ_ST_OK;
    int begin = -1, end = -1;
    bool restart = false;
    espiq_iw_t w;
    espiq_iw_init(&w, out + 4, sizeof out - 4);
    if (op == ESPIQ_OP_PING) { memcpy(out + 4, a, n); w.len = n; }
    else if (op == ESPIQ_OP_GET_INFO) put_info(f, &w);
    else if (op == ESPIQ_OP_GET_CAPS) {
        espiq_put_u16(out + 4, 0);
        espiq_iw_init(&w, out + 6, sizeof out - 6);
        put_caps(f, &w);
        w.len += 2;
    } else if (op == ESPIQ_OP_GET) {
        for (size_t i = 0; i + 3 <= n; i += 3) put_setting(f, &w, espiq_get_u16(a + i), a[i + 2] & 1);
    } else if (op == ESPIQ_OP_SET && n) st = set_items(f, a, n, &w, &restart);
    else if (op == ESPIQ_OP_STREAM_START && n) {
        st = start(f, a, n);
        if (!st) { begin = a[0]; espiq_iw_u32(&w, 0); espiq_put_u32(out + 4, f->epoch[begin]); w.len = 4; }
    } else if (op == ESPIQ_OP_STREAM_STOP && n) {
        if (a[0] < 2 && running(f, a[0])) end = a[0];
        else st = ESPIQ_ST_STATE;
    } else if (op == ESPIQ_OP_LINK_BAUD && f->cfg.fastest && n >= 4) {
        const uint32_t baud = espiq_get_u32(a);
        if (running(f, 0) || running(f, 1)) st = ESPIQ_ST_STATE;
        else if (baud < 921600 || baud > f->cfg.fastest) st = ESPIQ_ST_OUT_OF_RANGE;
        else { f->wanted = baud; memcpy(out + 4, a, 4); w.len = 4; }
    } else st = ESPIQ_ST_UNKNOWN_OPCODE;
    espiq_put_u16(out, op);
    espiq_put_u16(out + 2, st);
    const int lose = f->baud && f->baud == f->cfg.flaky_at ? 5 : f->cfg.lose_rsp;
    const bool torn = f->baud && f->baud == f->cfg.short_at && w.len > 256;
    if ((!lose || ++f->rsps % lose) && !torn)
        put(&f->urgent, ESPIQ_KIND_RSP, 0, q->aux, out, (uint16_t)(4 + w.len), true);
    if (begin >= 0) enter(f, begin, begin == TX_SID ? ESPIQ_STATE_PREBUF : ESPIQ_STATE_RUNNING, 0);
    if (restart && !st) {
        f->epoch[RX_SID]++;
        f->next = f->dropped = 0;
        f->t0 = now_s();
        enter(f, RX_SID, ESPIQ_STATE_RUNNING, 5);
    }
    if (end >= 0) enter(f, end, ESPIQ_STATE_IDLE, 0);
}

/* ---------- the line ---------- */

static bool rate_matches(const fake_t *f)
{
    struct termios t;                    /* on the master this returns the settings of the slave */
    if (f->baud && f->baud == f->cfg.deaf_at) return false;
    return !f->baud || (tcgetattr(f->master, &t) == 0 && cfgetospeed(&t) == speed_of(f->baud));
}

/* With all settings back at their defaults. */
static void set_rate(fake_t *f, uint32_t baud)
{
    int n;
    f->baud = baud;
    f->wanted = 0;
    f->trial_end = 0;
    espiq_rx_init(&f->rx, f->rxbuf, sizeof f->rxbuf, f->cfg.max_payload);
    memset(f->set, 0, sizeof f->set);
    for (int sid = 0; sid < 2; sid++) {
        f->set[sid].freq = 2441000000u;
        f->set[sid].crc = baud != 0;
        f->set[sid].format = profiles(f, &n)->formats & 1 ? ESPIQ_FMT_CI16 : ESPIQ_FMT_CI8;
    }
}

static void *run(void *ctx)
{
    static const char rom[] = "ets Jul 29 2019 12:21:46\r\n\r\nrst:0x1 (POWERON_RESET)\r\n";
    fake_t *f = ctx;
    double last = now_s(), in = 0, out = 0;
    for (;;) {
        usleep(500);
        pthread_mutex_lock(&f->lock);
        const double line = f->baud ? f->baud / 10.0 : 1e8, most = f->baud ? line * 0.005 : 65536;
        const double t = now_s();
        const bool quit = f->quit, right = rate_matches(f);
        in += (t - last) * line;
        out += (t - last) * line;
        /* A thread that slept too long catches up, within limits. */
        if (in > most * 4) in = most * 4;
        if (out > most * 4) out = most * 4;
        last = t;
        uint8_t buf[4096];
        while (in >= 1) {
            const ssize_t n = read(f->master, buf, in < sizeof buf ? (size_t)in : sizeof buf);
            if (n <= 0) break;
            in -= (double)n;
            if (f->cfg.boot_ms > 0 && !f->boot_end) {
                f->boot_end = t + f->cfg.boot_ms / 1000.0;
                if (write(f->master, rom, sizeof rom - 1) < 0) f->stats.overrun++;
            }
            if (!right) f->stats.foreign_bytes += (uint64_t)n;
            else f->stats.bytes += (uint64_t)n;
            if (right && t >= f->boot_end) espiq_rx_feed(&f->rx, buf, (size_t)n, on_frame, f);
        }
        f->stats.bad_frames = f->rx.discarded_bytes + f->rx.crc_errors;
        run_rx(f, t);
        run_tx(f, t);
        send_bytes(f, &out);
        if (!f->now && !f->queue.head && out > 1 && f->baud) out = 1;     /* an idle line saves nothing up */
        if (f->wanted && !f->now && !f->urgent.head && !f->queue.head) {
            const bool trial = f->wanted != 921600;
            set_rate(f, f->wanted);
            if (trial) f->trial_end = t + 0.5;
        } else if (f->trial_end > 0 && t > f->trial_end) set_rate(f, 921600);
        pthread_mutex_unlock(&f->lock);
        if (quit) return NULL;
    }
}

fake_t *fake_start(const fake_config_t *cfg)
{
    fake_t *f = calloc(1, sizeof *f);
    f->cfg = *cfg;
    f->baud = cfg->baud;
    if (!f->cfg.max_payload) f->cfg.max_payload = 1024;
    f->master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (f->master < 0 || grantpt(f->master) || unlockpt(f->master)) abort();
    ptsname_r(f->master, f->path, sizeof f->path);
    f->slave = open(f->path, O_RDWR | O_NOCTTY | O_CLOEXEC);       /* so the line survives the host's close */
    struct termios t;
    if (f->slave < 0 || tcgetattr(f->slave, &t)) abort();
    cfmakeraw(&t);
    tcsetattr(f->slave, TCSANOW, &t);
    fcntl(f->master, F_SETFL, O_NONBLOCK);
    set_rate(f, cfg->baud);
    pthread_mutex_init(&f->lock, NULL);
    if (pthread_create(&f->thread, NULL, run, f)) abort();
    return f;
}

const char *fake_path(const fake_t *f) { return f->path; }

fake_stats_t fake_stats(fake_t *f)
{
    pthread_mutex_lock(&f->lock);
    const fake_stats_t s = f->stats;
    pthread_mutex_unlock(&f->lock);
    return s;
}

uint32_t fake_baud(fake_t *f)
{
    pthread_mutex_lock(&f->lock);
    const uint32_t baud = f->baud;
    pthread_mutex_unlock(&f->lock);
    return baud;
}

void fake_stop(fake_t *f)
{
    pthread_mutex_lock(&f->lock);
    f->quit = true;
    pthread_mutex_unlock(&f->lock);
    pthread_join(f->thread, NULL);
    node_t *n;
    while ((n = take(&f->urgent)) || (n = take(&f->queue))) free(n);
    free(f->now);
    close(f->slave);
    close(f->master);
    free(f);
}
