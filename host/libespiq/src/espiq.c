/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#define _DEFAULT_SOURCE
#include "espiq/espiq.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "espiq/frame.h"
#include "espiq/items.h"
#include "serial.h"

#define HOST_MAX_PAYLOAD 4096u
#define CMD_TIMEOUT_MS   500     /* PROTOCOL.md 4.2 */
#define START_TIMEOUT_MS 3000
#define WRITE_TIMEOUT_MS 1000    /* without the device taking a single byte */
#define CMD_TRIES        4
#define TX_FRAME_BYTES 2048u     /* at most; the device handles whole frames fastest: few headers */
/* Frames per write. Every write ends with a USB packet that is not full; with one frame each that costs enough to let
 * the fastest profile run dry (C5 §10.9). */
#define TX_BATCH         8
/* On a UART a write lasts as long as its bytes on the line, and commands wait behind it: write no more than this. */
#define UART_BATCH_MS    20
/* Opening a port can reset the board: it answers when it has booted. In the search a port that stays silent was not
 * reset (the boot ROM prints text) and has no ESPIQ device at this rate. */
#define UART_BOOT_MS     2500
#define UART_SILENT_MS   600
#define UART_PING_MS     100     /* for one rate in the first round; more in every later one */
#define UART_SWITCH_MS   30      /* until the device has changed its rate */
#define UART_BACK_MS     700     /* until a device that hears nothing at a new rate is back at the old one */
#define UART_CHECKS      16      /* PINGs without a fault that make a new rate good */
#define UART_LONG_CHECKS 40      /* and answers of up to 1 KB, 0.1 s to 0.2 s in all */
#define TX_PING_MS       150     /* the device gives up after 500 ms of silence (10.4) */

struct espiq_dev {
    int fd;
    char port[272];
    uint32_t baud;               /* 0: USB */
    uint16_t max_payload;        /* INFO_MAX_PAYLOAD, 0: not asked yet */
    bool heard;                  /* any byte arrived since the port was opened */
    uint16_t seq;
    espiq_rx_t rx;
    uint8_t rxbuf[ESPIQ_HDR_LEN + HOST_MAX_PAYLOAD + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
    /* the reply being waited for */
    uint16_t want_seq;
    bool got;
    uint16_t got_op, got_status;
    uint8_t got_payload[ESPIQ_MIN_PAYLOAD];
    size_t got_len;
    espiq_event_fn on_event;
    void *event_ctx;
    /* RX stream */
    uint8_t rx_sid;
    bool rx_armed;               /* STREAM_START was sent; the first SINFO starts the accounting */
    bool rx_open;                /* DATA is accepted */
    espiq_rx_status_t rx_st;
    espiq_samples_fn on_samples;
    void *samples_ctx;
    /* TX stream */
    uint8_t tx_sid;
    bool tx_armed, tx_open, tx_crc;
    uint32_t tx_fill;
    uint64_t tx_ahead;           /* samples of reserve to build after an underrun */
    bool tx_late;                /* jump before the next sample */
    uint64_t tx_resume;          /* everything below was sent before the last jump */
    long long tx_spoke;          /* time of the last frame to the device */
    espiq_tx_status_t tx_st;
};

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void on_sinfo(espiq_dev_t *d, const espiq_frame_t *f)
{
    if (f->len < 76 || f->sid != d->rx_sid || !(d->rx_armed || d->rx_open)) return;
    const uint8_t *p = f->payload;
    espiq_rx_status_t *s = &d->rx_st;
    const uint64_t index = espiq_get_u64(p);
    const uint32_t epoch = espiq_get_u32(p + 8);
    if (d->rx_armed && p[12] == ESPIQ_STATE_IDLE) return;      /* the last report of an earlier stream */
    if (d->rx_armed) {
        d->rx_armed = false;
        d->rx_open = true;
        s->next = index;
    } else if (epoch != s->epoch) {
        s->next = index;                       /* the device restarted the stream */
    }
    s->epoch = epoch;
    s->state = p[12];
    s->format = p[13];
    s->rate_num = espiq_get_u32(p + 24);
    s->rate_den = espiq_get_u32(p + 28);
    s->freq_hz = espiq_get_u64(p + 32);
    s->gain_cdb = (int32_t)espiq_get_u32(p + 40);
    s->dropped = espiq_get_u64(p + 48);
    s->missed = espiq_get_u64(p + 56);
    if (index > s->next) {                     /* everything below index was sent or dropped before this report */
        s->gaps += index - s->next;
        s->next = index;
    }
    if (s->state != ESPIQ_STATE_RUNNING && s->state != ESPIQ_STATE_PREBUF) d->rx_open = false;
}

static void on_txstat(espiq_dev_t *d, const espiq_frame_t *f)
{
    if (f->len < 72 || f->sid != d->tx_sid || !(d->tx_armed || d->tx_open)) return;
    const uint8_t *p = f->payload;
    espiq_tx_status_t *s = &d->tx_st;
    const uint32_t epoch = espiq_get_u32(p + 4);
    if (d->tx_armed && p[0] == ESPIQ_STATE_IDLE) return;       /* the last report of an earlier stream */
    if (d->tx_armed || epoch != s->epoch) {     /* a new stream, or the device restarted it */
        s->sent = s->discarded = d->tx_resume = 0;
        d->tx_late = false;
    }
    d->tx_armed = false;
    d->tx_open = true;
    s->epoch = epoch;
    s->state = p[0];
    s->play = espiq_get_u64(p + 8);
    s->contig = espiq_get_u64(p + 16);
    s->credit = espiq_get_u64(p + 24);
    s->underrun = espiq_get_u64(p + 32);
    s->lost = espiq_get_u64(p + 40);
    const uint64_t discarded = s->discarded;
    s->discarded = espiq_get_u64(p + 48);
    s->crc_err = espiq_get_u64(p + 56);
    if (s->state == ESPIQ_STATE_PREBUF && !d->tx_ahead) d->tx_ahead = (d->tx_fill ? d->tx_fill : s->credit) / 2;
    /* 10.3: samples below contig are discarded. If that happens, or the device has passed the host, everything still on
     * its way is late too, and a link that is only just fast enough never catches up. So jump ahead: a gap, then a
     * reserve again (with the next samples, tx_catch_up()). What was on its way at the last jump does not count. */
    const bool late = s->contig > s->sent || s->discarded > discarded;
    if (s->state == ESPIQ_STATE_RUNNING && late && s->contig >= d->tx_resume) d->tx_late = true;
    if (s->state != ESPIQ_STATE_RUNNING && s->state != ESPIQ_STATE_PREBUF) d->tx_open = false;
}

static void on_data(espiq_dev_t *d, const espiq_frame_t *f)
{
    if (!d->rx_open || f->sid != d->rx_sid) return;
    espiq_rx_status_t *s = &d->rx_st;
    const uint32_t bytes = s->format == ESPIQ_FMT_CI8 ? 2 : 4;
    const uint64_t index = espiq_index_near(s->next, f->aux);
    if ((int64_t)(index - s->next) < 0 || f->len % bytes) { s->bad_frames++; return; }
    const uint32_t n = f->len / bytes;
    s->gaps += index - s->next;
    s->received += n;
    s->next = index + n;
    if (d->on_samples) d->on_samples(d->samples_ctx, index, f->payload, n);
}

static void on_frame(void *ctx, const espiq_frame_t *f)
{
    espiq_dev_t *d = ctx;
    if (f->kind == ESPIQ_KIND_DATA) { on_data(d, f); return; }
    if (f->kind == ESPIQ_KIND_SINFO) { on_sinfo(d, f); return; }
    if (f->kind == ESPIQ_KIND_TXSTAT) { on_txstat(d, f); return; }
    if (f->kind == ESPIQ_KIND_EVT) {
        if (d->on_event) d->on_event(d->event_ctx, f->payload, f->len);
        return;
    }
    if (f->kind != ESPIQ_KIND_RSP || f->len < 4 || (uint16_t)f->aux != d->want_seq) return;
    d->got = true;
    d->got_op = espiq_get_u16(f->payload);
    d->got_status = espiq_get_u16(f->payload + 2);
    d->got_len = f->len - 4u;
    memcpy(d->got_payload, f->payload + 4, d->got_len);
}

static bool rsp_arrived(const espiq_dev_t *d) { return d->got; }
static bool tx_ended(const espiq_dev_t *d) { return !espiq_tx_active(d); }
static bool tx_reported(const espiq_dev_t *d) { return !d->tx_armed; }
static bool tx_room(const espiq_dev_t *d);
static bool rx_ended(const espiq_dev_t *d) { return !espiq_rx_active(d); }

/* Writes a whole frame. A device that hangs takes nothing any more: then this ends with an error instead of waiting for
 * ever, and the rest is thrown away, because closing the port would wait for it. */
static int send_all(espiq_dev_t *d, const uint8_t *p, size_t n)
{
    long long end = now_ms() + WRITE_TIMEOUT_MS;
    while (n) {
        const ssize_t w = write(d->fd, p, n);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            end = now_ms() + WRITE_TIMEOUT_MS;
            continue;
        }
        if (w < 0 && errno != EINTR && errno != EAGAIN) return ESPIQ_E_IO;
        if (now_ms() >= end) {
            tcflush(d->fd, TCOFLUSH);
            return ESPIQ_E_IO;
        }
        fd_set ws;
        FD_ZERO(&ws);
        FD_SET(d->fd, &ws);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 10000};
        if (select(d->fd + 1, NULL, &ws, NULL, &tv) < 0 && errno != EINTR) return ESPIQ_E_IO;
    }
    return ESPIQ_E_OK;
}

/* Receives frames until done() or the time is up. */
static int receive(espiq_dev_t *d, int timeout_ms, bool (*done)(const espiq_dev_t *))
{
    long long end = now_ms() + timeout_ms;
    uint8_t chunk[4096];
    bool once = false;           /* look at least once, even without time to wait */
    while (!done(d)) {
        long long left = end - now_ms();
        if (left <= 0) {
            if (once) return ESPIQ_E_TIMEOUT;
            left = 0;
        }
        once = true;
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(d->fd, &rs);
        struct timeval tv = {.tv_sec = 0, .tv_usec = (left > 10 ? 10 : left) * 1000};
        int r = select(d->fd + 1, &rs, NULL, NULL, &tv);
        if (r < 0 && errno != EINTR) return ESPIQ_E_IO;
        if (r <= 0) {
            if (left) espiq_rx_idle(&d->rx, on_frame, d);
            continue;
        }
        ssize_t n = read(d->fd, chunk, sizeof chunk);
        if (n < 0 && errno != EAGAIN && errno != EINTR) return ESPIQ_E_IO;
        if (n <= 0) continue;
        d->heard = true;
        espiq_rx_feed(&d->rx, chunk, (size_t)n, on_frame, d);
    }
    return ESPIQ_E_OK;
}

int espiq_command(espiq_dev_t *d, uint16_t opcode, const void *args, size_t n, uint8_t *rsp, size_t cap,
                  size_t *rsp_len, uint16_t *status)
{
    uint8_t pl[ESPIQ_MIN_PAYLOAD], fr[ESPIQ_HDR_LEN + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN];
    if (n + 2 > sizeof pl) return ESPIQ_E_SPACE;
    espiq_put_u16(pl, opcode);
    if (n) memcpy(pl + 2, args, n);
    d->seq++;
    size_t m = espiq_frame_encode(fr, sizeof fr, ESPIQ_KIND_CMD, 0, d->seq, pl, (uint16_t)(n + 2), true);
    d->want_seq = d->seq;
    int tries = opcode == ESPIQ_OP_REBOOT ? 1 : CMD_TRIES;   /* REBOOT is never repeated (4.2) */
    for (int i = 0; i < tries; i++) {
        d->got = false;
        int r = send_all(d, fr, m);              /* same seq and bytes on every try */
        if (r) return r;
        r = receive(d, opcode == ESPIQ_OP_STREAM_START ? START_TIMEOUT_MS : CMD_TIMEOUT_MS, rsp_arrived);
        if (r == ESPIQ_E_TIMEOUT) continue;
        if (r) return r;
        if (d->got_op != opcode) return ESPIQ_E_PROTO;
        if (d->got_len > cap) return ESPIQ_E_SPACE;
        if (rsp && d->got_len) memcpy(rsp, d->got_payload, d->got_len);
        if (rsp_len) *rsp_len = d->got_len;
        if (status) *status = d->got_status;
        return ESPIQ_E_OK;
    }
    return ESPIQ_E_TIMEOUT;
}

/* PING with a random token; the echo identifies the device (6.1 step 1). */
static int identify(espiq_dev_t *d)
{
    uint8_t tok[8], echo[64];
    for (int i = 0; i < 8; i++) tok[i] = (uint8_t)(rand() >> 7);
    size_t n = 0;
    uint16_t st = 0;
    int r = espiq_command(d, ESPIQ_OP_PING, tok, sizeof tok, echo, sizeof echo, &n, &st);
    if (r) return r;
    return st == ESPIQ_ST_OK && n == sizeof tok && memcmp(echo, tok, n) == 0 ? ESPIQ_E_OK : ESPIQ_E_PROTO;
}

/* The same on a UART: the rate may have to be found, and the board may be booting. One PING per rate in turn, all with
 * one token, so a late answer counts too. */
static int identify_uart(espiq_dev_t *d, serial_port_t *p, bool search)
{
    uint8_t pl[2 + 8], fr[ESPIQ_HDR_LEN + sizeof pl + ESPIQ_PCRC_LEN];
    const long long start = now_ms();
    espiq_put_u16(pl, ESPIQ_OP_PING);
    for (size_t i = 2; i < sizeof pl; i++) pl[i] = (uint8_t)(rand() >> 7);
    d->want_seq = ++d->seq;
    const size_t m = espiq_frame_encode(fr, sizeof fr, ESPIQ_KIND_CMD, 0, d->seq, pl, sizeof pl, true);
    d->got = false;
    for (int wait = UART_PING_MS;; wait += UART_PING_MS / 2) {
        for (int i = 0; i < p->nrates; i++) {
            if (d->baud != p->rates[i]) {
                int r = serial_set_rate(d->fd, p->rates[i]);
                if (r == ESPIQ_E_BAUD) {                /* the bridge cannot do it */
                    p->nrates--;
                    memmove(&p->rates[i], &p->rates[i + 1], (size_t)(p->nrates - i) * sizeof p->rates[0]);
                    i--;
                    continue;
                }
                if (r) return r;
                d->baud = p->rates[i];
                espiq_rx_init(&d->rx, d->rxbuf, sizeof d->rxbuf, HOST_MAX_PAYLOAD);   /* noise of the old rate */
            }
            int r = send_all(d, fr, m);
            if (!r) r = receive(d, wait, rsp_arrived);
            if (r == ESPIQ_E_TIMEOUT) continue;
            if (r) return r;
            if (d->got_op == ESPIQ_OP_PING && d->got_status == ESPIQ_ST_OK && d->got_len == sizeof pl - 2 &&
                memcmp(d->got_payload, pl + 2, d->got_len) == 0) return ESPIQ_E_OK;
            d->got = false;
        }
        if (!p->nrates) return ESPIQ_E_BAUD;
        const long long took = now_ms() - start;
        if (took >= (search && !d->heard ? UART_SILENT_MS : UART_BOOT_MS)) return ESPIQ_E_TIMEOUT;
    }
}

static void pause_ms(int ms)
{
    struct timeval tv = {.tv_sec = 0, .tv_usec = ms * 1000};
    select(0, NULL, NULL, NULL, &tv);
}

/* The line at its new rate: the longest PINGs, then the longest answers a device gives, none repeated. Drivers and USB
 * tunnels with little room lose bytes only of long frames. */
static bool line_is_good(espiq_dev_t *d)
{
    uint8_t pl[2 + ESPIQ_PING_MAX], fr[ESPIQ_HDR_LEN + sizeof pl + ESPIQ_PCRC_LEN];
    espiq_put_u16(pl, ESPIQ_OP_PING);
    for (int i = 0; i < UART_CHECKS; i++) {
        for (size_t k = 2; k < sizeof pl; k++) pl[k] = (uint8_t)(rand() >> 7);
        d->want_seq = ++d->seq;
        d->got = false;
        const size_t m = espiq_frame_encode(fr, sizeof fr, ESPIQ_KIND_CMD, 0, d->seq, pl, sizeof pl, true);
        if (send_all(d, fr, m) || receive(d, UART_PING_MS, rsp_arrived) || d->got_len != ESPIQ_PING_MAX ||
            memcmp(d->got_payload, pl + 2, ESPIQ_PING_MAX)) return false;
    }
    espiq_put_u16(pl, ESPIQ_OP_GET_CAPS);
    uint16_t page = 0;
    for (int i = 0; i < UART_LONG_CHECKS; i++) {
        espiq_put_u16(pl + 2, page);
        d->want_seq = ++d->seq;
        d->got = false;
        const size_t m = espiq_frame_encode(fr, sizeof fr, ESPIQ_KIND_CMD, 0, d->seq, pl, 4, true);
        if (send_all(d, fr, m) || receive(d, UART_PING_MS, rsp_arrived) || d->got_status != ESPIQ_ST_OK ||
            d->got_len < 2) return false;
        page = espiq_get_u16(d->got_payload);             /* the next one, 0 after the last */
    }
    return true;
}

/* PROTOCOL.md 2.4: from the rate the device was found at to the best one both ends and the line can do. */
static int raise_rate(espiq_dev_t *d, serial_port_t *p)
{
    for (int i = 0; i < p->nwanted; i++) {
        const uint32_t from = d->baud, to = p->wanted[i];
        if (to == from) return ESPIQ_E_OK;
        const int can = serial_set_rate(d->fd, to);          /* asks the bridge; nothing is on the line */
        int r = serial_set_rate(d->fd, from);
        if (r) return r;
        if (can == ESPIQ_E_BAUD) continue;
        uint8_t a[4];
        uint16_t st = 0;
        espiq_put_u32(a, to);
        r = espiq_command(d, ESPIQ_OP_LINK_BAUD, a, sizeof a, NULL, sizeof d->got_payload, NULL, &st);
        if (r && r != ESPIQ_E_TIMEOUT) return r;
        if (!r && st == ESPIQ_ST_OUT_OF_RANGE) continue;
        if (!r && st != ESPIQ_ST_OK) break;                  /* a device with a fixed rate, or a stream is running */
        if (!r) {
            r = serial_set_rate(d->fd, to);
            if (r) return r;
            d->baud = to;
            pause_ms(UART_SWITCH_MS);
            tcflush(d->fd, TCIFLUSH);
            espiq_rx_init(&d->rx, d->rxbuf, sizeof d->rxbuf, HOST_MAX_PAYLOAD);
            if (line_is_good(d)) return ESPIQ_E_OK;
            /* If it heard anything it stays at this rate: send it back. */
            espiq_put_u32(a, from);
            espiq_command(d, ESPIQ_OP_LINK_BAUD, a, sizeof a, NULL, sizeof d->got_payload, NULL, &st);
        }
        pause_ms(UART_BACK_MS);
        serial_search_rates(p);
        r = identify_uart(d, p, false);
        if (r) return r;
    }
    return p->fixed ? ESPIQ_E_BAUD : ESPIQ_E_OK;
}

static int try_port(espiq_dev_t *d, const char *name, bool search)
{
    serial_port_t p;
    int r = serial_describe(&p, name);
    if (r) return r;
    d->fd = serial_open(&p);
    if (d->fd < 0) return d->fd;
    d->baud = 0;
    d->heard = false;
    espiq_rx_init(&d->rx, d->rxbuf, sizeof d->rxbuf, HOST_MAX_PAYLOAD);
    r = p.usb ? identify(d) : identify_uart(d, &p, search);
    if (!r && !p.usb) {
        serial_low_latency(&p, d->fd);
        r = raise_rate(d, &p);
    }
    if (r) {
        serial_give_back(&p, d->fd);
        d->fd = -1;
        return r;
    }
    if (p.usb) snprintf(d->port, sizeof d->port, "%s", p.path);
    else snprintf(d->port, sizeof d->port, "%s:%u", p.path, (unsigned)d->baud);
    return ESPIQ_E_OK;
}

int espiq_open(espiq_dev_t **out, const char *port)
{
    espiq_dev_t *d = calloc(1, sizeof *d);
    if (!d) return ESPIQ_E_IO;
    d->fd = -1;
    srand((unsigned)(now_ms() ^ getpid()));
    d->seq = (uint16_t)rand();
    int r = ESPIQ_E_NOTFOUND;
    if (port) {
        r = try_port(d, port, false);
    } else {
        char paths[16][ESPIQ_PORT_LEN];
        const int n = espiq_list_ports(paths, 16);
        bool busy = false;
        for (int i = 0; i < n && r; i++) {
            r = try_port(d, paths[i], true);
            busy |= r == ESPIQ_E_BUSY;
        }
        if (r) r = busy ? ESPIQ_E_BUSY : ESPIQ_E_NOTFOUND;
    }
    if (r) { free(d); return r; }
    *out = d;
    return ESPIQ_E_OK;
}

void espiq_close(espiq_dev_t *d)
{
    if (!d) return;
    if (d->fd >= 0) close(d->fd);
    free(d);
}

const char *espiq_port(const espiq_dev_t *d) { return d->port; }
uint32_t espiq_baud(const espiq_dev_t *d) { return d->baud; }

void espiq_set_event_handler(espiq_dev_t *d, espiq_event_fn fn, void *ctx)
{
    d->on_event = fn;
    d->event_ctx = ctx;
}

int espiq_get_info(espiq_dev_t *d, uint8_t *items, size_t cap, size_t *len)
{
    uint8_t a[2];
    espiq_put_u16(a, HOST_MAX_PAYLOAD);
    uint16_t st;
    int r = espiq_command(d, ESPIQ_OP_GET_INFO, a, 2, items, cap, len, &st);
    if (r) return r;
    if (st != ESPIQ_ST_OK) return ESPIQ_E_PROTO;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, *len);
    while (espiq_ir_next(&ir, &it)) {
        if (it.key == ESPIQ_INFO_PROTO && it.len >= 1 && it.value[0] != ESPIQ_PROTO_MAJOR) return ESPIQ_E_VERSION;
        if (it.key == ESPIQ_INFO_MAX_PAYLOAD && it.len >= 2) d->max_payload = espiq_get_u16(it.value);
    }
    return ir.bad ? ESPIQ_E_PROTO : ESPIQ_E_OK;
}

int espiq_get_caps(espiq_dev_t *d, uint8_t *items, size_t cap, size_t *len)
{
    *len = 0;
    uint16_t page = 0;
    for (int guard = 0; guard < 256; guard++) {
        uint8_t a[2], buf[ESPIQ_MIN_PAYLOAD];
        espiq_put_u16(a, page);
        size_t n = 0;
        uint16_t st;
        int r = espiq_command(d, ESPIQ_OP_GET_CAPS, a, 2, buf, sizeof buf, &n, &st);
        if (r) return r;
        if (st != ESPIQ_ST_OK || n < 2) return ESPIQ_E_PROTO;
        if (*len + n - 2 > cap) return ESPIQ_E_SPACE;
        memcpy(items + *len, buf + 2, n - 2);
        *len += n - 2;
        uint16_t next = espiq_get_u16(buf);
        if (!next) return ESPIQ_E_OK;
        if (next != page + 1) return ESPIQ_E_PROTO;
        page = next;
    }
    return ESPIQ_E_PROTO;
}

/* What espiq_tx_write() has to know of the effective settings. */
static void tx_settings(espiq_dev_t *d, uint8_t sid, const uint8_t *items, size_t len)
{
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, len);
    while (espiq_ir_next(&ir, &it)) {
        if (it.scope != sid || it.len < 1) continue;
        if (it.key == ESPIQ_KEY_FORMAT) d->tx_st.format = it.value[0];
        if (it.key == ESPIQ_KEY_DATA_CRC) d->tx_crc = it.value[0] != 0;
    }
}

int espiq_set(espiq_dev_t *d, uint8_t flags, const uint8_t *set_items, size_t n, uint8_t *items, size_t cap,
              size_t *len, uint16_t *status)
{
    uint8_t a[ESPIQ_MIN_PAYLOAD];
    if (n + 1 > sizeof a - 2) return ESPIQ_E_SPACE;
    a[0] = flags;
    memcpy(a + 1, set_items, n);
    const int r = espiq_command(d, ESPIQ_OP_SET, a, n + 1, items, cap, len, status);
    /* a restart can give a running TX stream another format */
    if (!r && *status == ESPIQ_ST_OK && (d->tx_armed || d->tx_open)) tx_settings(d, d->tx_sid, items, *len);
    return r;
}

int espiq_rx_start(espiq_dev_t *d, uint8_t sid, uint64_t count, espiq_samples_fn fn, void *ctx, uint16_t *status)
{
    uint8_t a[16] = {sid}, rsp[ESPIQ_MIN_PAYLOAD];
    size_t n = 1, len;
    if (count) {
        espiq_iw_t w;
        espiq_iw_init(&w, a + 1, sizeof a - 1);
        espiq_iw_begin(&w, ESPIQ_KEY_START_COUNT, sid);
        espiq_iw_u64(&w, count);
        espiq_iw_end(&w);
        n += w.len;
    }
    memset(&d->rx_st, 0, sizeof d->rx_st);
    d->rx_sid = sid;
    d->on_samples = fn;
    d->samples_ctx = ctx;
    d->rx_open = false;
    d->rx_armed = true;
    int r = espiq_command(d, ESPIQ_OP_STREAM_START, a, n, rsp, sizeof rsp, &len, status);
    if (r || *status != ESPIQ_ST_OK) d->rx_armed = d->rx_open = false;
    return r;
}

int espiq_rx_stop(espiq_dev_t *d, uint8_t sid, uint16_t *status)
{
    uint8_t rsp[ESPIQ_MIN_PAYLOAD];
    size_t len;
    return espiq_command(d, ESPIQ_OP_STREAM_STOP, &sid, 1, rsp, sizeof rsp, &len, status);
}

int espiq_rx_poll(espiq_dev_t *d, int timeout_ms)
{
    int r = receive(d, timeout_ms, rx_ended);
    return r == ESPIQ_E_TIMEOUT ? ESPIQ_E_OK : r;
}

bool espiq_rx_active(const espiq_dev_t *d) { return d->rx_armed || d->rx_open; }

const espiq_rx_status_t *espiq_rx_status(const espiq_dev_t *d) { return &d->rx_st; }

/* ---------- TX ---------- */

/* Samples the device takes now. */
static uint64_t tx_free(const espiq_dev_t *d)
{
    const espiq_tx_status_t *s = &d->tx_st;
    uint64_t end = s->credit;
    if (d->tx_fill && s->state == ESPIQ_STATE_RUNNING && end > s->play + d->tx_fill) end = s->play + d->tx_fill;
    return d->tx_open && end > s->sent ? end - s->sent : 0;
}

static bool tx_room(const espiq_dev_t *d) { return !d->tx_open || tx_free(d) > 0; }

int espiq_tx_start(espiq_dev_t *d, uint8_t sid, const espiq_tx_start_t *start, uint16_t *status)
{
    uint8_t a[64], rsp[ESPIQ_MIN_PAYLOAD];
    size_t len;
    if (!d->max_payload) {                     /* the frame size depends on it (3.4) */
        const int e = espiq_get_info(d, rsp, sizeof rsp, &len);
        if (e) return e;
    }
    espiq_put_u16(a, ESPIQ_KEY_FORMAT);
    a[2] = sid;
    espiq_put_u16(a + 3, ESPIQ_KEY_DATA_CRC);
    a[5] = sid;
    int r = espiq_command(d, ESPIQ_OP_GET, a, 6, rsp, sizeof rsp, &len, status);
    if (r || *status != ESPIQ_ST_OK) return r;
    memset(&d->tx_st, 0, sizeof d->tx_st);
    tx_settings(d, sid, rsp, len);
    a[0] = sid;
    espiq_iw_t w;
    espiq_iw_init(&w, a + 1, sizeof a - 1);
    if (start->count) {
        espiq_iw_begin(&w, ESPIQ_KEY_START_COUNT, sid);
        espiq_iw_u64(&w, start->count);
        espiq_iw_end(&w);
    }
    if (start->prebuf) {
        espiq_iw_begin(&w, ESPIQ_KEY_TX_PREBUF, sid);
        espiq_iw_u32(&w, start->prebuf);
        espiq_iw_end(&w);
    }
    if (start->repeat) {
        espiq_iw_begin(&w, ESPIQ_KEY_TX_REPEAT, sid);
        espiq_iw_u32(&w, start->repeat);
        espiq_iw_end(&w);
    }
    d->tx_sid = sid;
    d->tx_fill = start->fill;
    d->tx_ahead = 0;
    d->tx_late = false;
    d->tx_open = false;
    d->tx_armed = true;
    r = espiq_command(d, ESPIQ_OP_STREAM_START, a, 1 + w.len, rsp, sizeof rsp, &len, status);
    if (!r && *status == ESPIQ_ST_OK) r = receive(d, CMD_TIMEOUT_MS, tx_reported);
    if (r || *status != ESPIQ_ST_OK) d->tx_armed = d->tx_open = false;
    d->tx_spoke = now_ms();
    return r;
}

int espiq_tx_stop(espiq_dev_t *d, uint8_t sid, uint16_t *status)
{
    return espiq_rx_stop(d, sid, status);      /* the same command; the final TXSTAT follows */
}

static int tx_ping(espiq_dev_t *d)
{
    uint8_t fr[ESPIQ_HDR_LEN + 2 + ESPIQ_PCRC_LEN], pl[2];
    if (now_ms() - d->tx_spoke < TX_PING_MS) return ESPIQ_E_OK;
    espiq_put_u16(pl, ESPIQ_OP_PING);
    const size_t m = espiq_frame_encode(fr, sizeof fr, ESPIQ_KIND_CMD, 0, ++d->seq, pl, 2,
                                        true);   /* RSP not awaited */
    d->tx_spoke = now_ms();
    return send_all(d, fr, m);
}

static int tx_wait(espiq_dev_t *d, long long end, bool (*done)(const espiq_dev_t *))
{
    for (;;) {
        const long long left = end - now_ms();
        int r = tx_ping(d);
        if (r) return r;
        r = receive(d, left > TX_PING_MS ? TX_PING_MS : left > 0 ? (int)left : 0, done);
        if (r != ESPIQ_E_TIMEOUT) return r;
        if (left <= 0) return r;
    }
}

static void tx_catch_up(espiq_dev_t *d)
{
    espiq_tx_status_t *s = &d->tx_st;
    if (!d->tx_late) return;
    d->tx_late = false;
    d->tx_resume = s->contig > s->sent ? s->contig : s->sent;
    s->sent = d->tx_resume + d->tx_ahead;
}

/* Payload bytes of a TX frame, and frames per write. */
static uint32_t tx_frame_bytes(const espiq_dev_t *d)
{
    return d->max_payload < ESPIQ_MIN_PAYLOAD ? ESPIQ_MIN_PAYLOAD
         : d->max_payload < TX_FRAME_BYTES ? d->max_payload / 512u * 512u : TX_FRAME_BYTES;
}

static int tx_batch(const espiq_dev_t *d)
{
    if (!d->baud) return TX_BATCH;
    const uint32_t n = d->baud / 10u * UART_BATCH_MS / 1000u / (ESPIQ_HDR_LEN + tx_frame_bytes(d) + ESPIQ_PCRC_LEN);
    return n < 1 ? 1 : n > TX_BATCH ? TX_BATCH : (int)n;
}

long espiq_tx_write(espiq_dev_t *d, const void *samples, uint32_t n, int timeout_ms)
{
    const uint32_t bytes = d->tx_st.format == ESPIQ_FMT_CI8 ? 2 : 4, frame = tx_frame_bytes(d);
    const int batch = tx_batch(d);
    const long long end = now_ms() + timeout_ms;
    const uint32_t epoch = d->tx_st.epoch;
    uint32_t done = 0;
    receive(d, 0, tx_ended);                   /* reports that have already arrived */
    while (done < n) {
        const int r = tx_wait(d, end, tx_room);
        if (r == ESPIQ_E_TIMEOUT) break;
        if (r) return r;
        if (!d->tx_open || d->tx_st.epoch != epoch) break;
        if (d->tx_late) { tx_catch_up(d); continue; }
        uint8_t fr[TX_BATCH * (ESPIQ_HDR_LEN + TX_FRAME_BYTES + ESPIQ_PCRC_LEN)];
        size_t m = 0;
        for (int i = 0; i < batch && done < n && tx_free(d); i++) {
            uint32_t k = frame / bytes;
            if (k > n - done) k = n - done;
            if (k > tx_free(d)) k = (uint32_t)tx_free(d);
            m += espiq_frame_encode(fr + m, sizeof fr - m, ESPIQ_KIND_DATA, d->tx_sid,
                                    (uint32_t)d->tx_st.sent & 0xffffffu,
                                    (const uint8_t *)samples + (size_t)done * bytes, (uint16_t)(k * bytes), d->tx_crc);
            d->tx_st.sent += k;
            done += k;
        }
        const int e = send_all(d, fr, m);
        if (e) return e;
        d->tx_spoke = now_ms();
        receive(d, 0, tx_ended);
        if (d->baud && now_ms() >= end) break;     /* here the line takes the time, not the credit */
    }
    return (long)done;
}

int espiq_tx_poll(espiq_dev_t *d, int timeout_ms)
{
    const int r = tx_wait(d, now_ms() + timeout_ms, tx_ended);
    return r == ESPIQ_E_TIMEOUT ? ESPIQ_E_OK : r;
}

bool espiq_tx_active(const espiq_dev_t *d) { return d->tx_armed || d->tx_open; }

const espiq_tx_status_t *espiq_tx_status(const espiq_dev_t *d) { return &d->tx_st; }

const char *espiq_status_name(uint16_t s)
{
    static const char *names[] = {"OK", "UNKNOWN_OPCODE", "BAD_FRAME", "UNKNOWN_KEY", "OUT_OF_RANGE", "NOT_SUPPORTED",
                                  "RESTART_NEEDED", "BUSY_RADIO", "STATE", "HW_FAIL", "NO_RESOURCE", "BUSY_SESSION"};
    return s < sizeof names / sizeof names[0] ? names[s] : "?";
}
