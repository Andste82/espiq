/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#define _DEFAULT_SOURCE
#include "espiq/espiq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "espiq/frame.h"
#include "espiq/items.h"
#include "link.h"
#include "serial.h"

#define CMD_TIMEOUT_MS   500     /* PROTOCOL.md 4.2 */
#define START_TIMEOUT_MS 3000
#define TX_REPEAT_MS     150     /* while transmitting: a lost command must not end in the dead-man rule (7.4) */
#define WRITE_TIMEOUT_MS 1000    /* without the device taking a single byte */
#define CMD_TRIES        4
#define TX_FRAME_BYTES 2048u     /* at most; the device handles whole frames fastest: few headers */
#define TX_FRAME_MAX   16376u    /* the same over USB bulk: one transfer with its header (usb.c) */
/* Frames per write. Every write ends with a USB packet that is not full; with one frame each that costs enough to let
 * the fastest profile run dry (C5 §10.9). */
#define TX_BATCH         8
/* On a UART a write lasts as long as its bytes on the line, and commands wait behind it: write no more than this. */
#define UART_BATCH_MS    20
/* Opening a port can reset the board: it answers when it has booted. In the search a port that stays silent was not
 * reset (the boot ROM prints text) and has no ESPIQ device at this rate. */
#define UART_BOOT_MS     2500
#define UART_SILENT_MS   600
#define UART_PING_MS     100     /* for the first PING; more for every later one */
#define UART_SWITCH_MS   30      /* until the device has changed its rate */
#define UART_BACK_MS     700     /* until a device that hears nothing at a new rate is back at the old one */
#define UART_CHECKS      24      /* PINGs of 1 KB without a fault that make a new rate good: 0.2 s to 0.3 s */
#define REQUESTS_MAX     128     /* more than the link ever has open */
#define CUT_MS           100     /* a pause inside a frame: its rest was lost (3.3) */
#define TX_PING_MS       150     /* the device gives up after 500 ms of silence (7.4) */
#define TX_ROUNDS        7       /* of TX_PING_MS: 1 s, as the fullest line needs 0.9 s */

struct espiq_dev {
    link_t link;
    bool bulk;                   /* USB bulk: long frames, one per write */
    bool receiving;              /* the link knows that an RX stream runs */
    char port[272];
    uint32_t baud;               /* 0: USB */
    uint8_t info[ESPIQ_MIN_PAYLOAD];     /* the answer to GET_INFO */
    size_t info_len;             /* 0: not asked yet */
    uint16_t max_payload;        /* INFO_MAX_PAYLOAD */
    bool heard;                  /* any byte arrived since the port was opened */
    long long heard_ms;          /* when the last one did */
    uint16_t seq;
    espiq_rx_t rx;
    uint8_t rxbuf[ESPIQ_HDR_LEN + ESPIQ_BULK_BYTES + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
    /* the reply being waited for */
    uint16_t want_seq;
    bool got;
    uint16_t got_op, got_status;
    uint8_t got_payload[ESPIQ_MIN_PAYLOAD];
    size_t got_len;
    espiq_log_fn on_log;
    void *log_ctx;
    uint32_t tag;                /* of the last START: reports of other streams are ignored */
    /* RX stream */
    bool rx_armed;               /* START was sent */
    bool rx_open;                /* DATA is accepted */
    espiq_rx_status_t rx_st;
    espiq_samples_fn on_samples;
    void *samples_ctx;
    /* TX stream */
    bool tx_armed, tx_open;
    uint32_t tx_fill;
    uint32_t tx_rounds;          /* without an answer, all of them sent */
    uint32_t tx_first;           /* most samples before the output begins; 0: the credit */
    uint64_t tx_ahead;           /* samples of reserve to build after an underrun */
    bool tx_late;                /* jump before the next sample */
    uint32_t tx_want;            /* samples of the next frame */
    uint64_t tx_resume;          /* first index sent after the last jump */
    long long tx_spoke;          /* time of the last frame to the device */
    uint8_t tx_last[ESPIQ_HDR_LEN + TX_FRAME_MAX + ESPIQ_PCRC_LEN];    /* the last frame of samples */
    size_t tx_last_len;
    espiq_tx_status_t tx_st;
};

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool goes_on(uint8_t state) { return state == ESPIQ_STATE_RUNNING || state == ESPIQ_STATE_PREBUF; }

static void on_sinfo(espiq_dev_t *d, const espiq_frame_t *f)
{
    const uint8_t *p = f->payload;
    espiq_rx_status_t *s = &d->rx_st;
    if (f->len < ESPIQ_SINFO_LEN || !espiq_rx_active(d) || espiq_get_u32(p) != d->tag) return;
    const uint64_t index = espiq_get_u64(p + 8);
    s->state = p[4];
    s->freq_hz = espiq_get_u64(p + 16);
    s->gain_cdb = (int32_t)espiq_get_u32(p + 24);
    if (index > s->next) {                     /* everything below index was sent or dropped before this report */
        s->gaps += index - s->next;
        s->next = index;
    }
    d->rx_armed = false;
    d->rx_open = goes_on(s->state);
}

static void on_txstat(espiq_dev_t *d, const espiq_frame_t *f)
{
    const uint8_t *p = f->payload;
    espiq_tx_status_t *s = &d->tx_st;
    if (f->len < ESPIQ_TXSTAT_LEN || !espiq_tx_active(d) || espiq_get_u32(p) != d->tag) return;
    const uint64_t play = s->play, underrun = s->underrun;
    s->state = p[4];
    s->play = espiq_get_u64(p + 8);
    s->credit = espiq_get_u64(p + 16);
    s->underrun = espiq_get_u64(p + 24);
    s->lost = espiq_get_u64(p + 32);
    if (s->state == ESPIQ_STATE_PREBUF && !d->tx_ahead) d->tx_ahead = (d->tx_fill ? d->tx_fill : s->credit) / 2;
    /* 7.3: the device has passed the host, or it had to play zeros: then everything on its way is late too, and a link
     * that is only just fast enough never catches up. So jump ahead: a gap, then a reserve again (with the next
     * samples, tx_catch_up()). Zeros in front of the target of the last jump do not count. */
    if (s->state == ESPIQ_STATE_RUNNING && (s->play > s->sent || (s->underrun > underrun && play >= d->tx_resume)))
        d->tx_late = true;
    d->tx_armed = false;
    d->tx_open = goes_on(s->state);
}

static void on_data(espiq_dev_t *d, const espiq_frame_t *f)
{
    if (!d->rx_open) return;
    espiq_rx_status_t *s = &d->rx_st;
    const uint64_t index = espiq_index_near(s->next, f->aux);
    if ((int64_t)(index - s->next) < 0 || f->len % espiq_format_unit(s->format)) { s->bad_frames++; return; }
    const uint32_t n = espiq_format_samples(s->format, f->len);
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
    if (f->kind == ESPIQ_KIND_LOG && f->len >= 1 && d->on_log) {
        char text[ESPIQ_MIN_PAYLOAD];
        memcpy(text, f->payload + 1, f->len - 1u);
        text[f->len - 1u] = 0;
        d->on_log(d->log_ctx, f->payload[0], text);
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

/* Writes whole frames. A device that hangs takes nothing any more: then this ends with an error instead of waiting for
 * ever, and the rest is thrown away, because closing the port would wait for it. */
static int send_all(espiq_dev_t *d, const uint8_t *p, size_t n)
{
    long long end = now_ms() + WRITE_TIMEOUT_MS;
    while (n) {
        const long w = d->link.ops->write(&d->link, p, n, 10);
        if (w < 0) return (int)w;
        if (w) {
            p += w;
            n -= (size_t)w;
            end = now_ms() + WRITE_TIMEOUT_MS;
        } else if (now_ms() >= end) {
            d->link.ops->drop_output(&d->link);
            return ESPIQ_E_IO;
        }
    }
    return ESPIQ_E_OK;
}

/* Receives frames until done() or the time is up. */
static int receive(espiq_dev_t *d, int timeout_ms, bool (*done)(const espiq_dev_t *))
{
    long long end = now_ms() + timeout_ms;
    bool once = false;           /* look at least once, even without time to wait */
    if (d->link.ops->receiving && d->receiving != espiq_rx_active(d))
        d->link.ops->receiving(&d->link, d->receiving = espiq_rx_active(d));
    while (!done(d)) {
        long long left = end - now_ms();
        if (left <= 0) {
            if (once) return ESPIQ_E_TIMEOUT;
            left = 0;
        }
        once = true;
        const uint8_t *data;
        const long n = d->link.ops->read(&d->link, &data, left > 10 ? 10 : (int)left);
        if (n < 0) return (int)n;
        if (!n) {
            if (d->rx.used && now_ms() - d->heard_ms >= CUT_MS) espiq_rx_cut(&d->rx, on_frame, d);
            else if (left) espiq_rx_idle(&d->rx, on_frame, d);
            continue;
        }
        d->heard = true;
        d->heard_ms = now_ms();
        espiq_rx_feed(&d->rx, data, (size_t)n, on_frame, d);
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
    int wait = opcode == ESPIQ_OP_START ? START_TIMEOUT_MS : CMD_TIMEOUT_MS;
    int tries = opcode == ESPIQ_OP_REBOOT ? 1 : CMD_TRIES;   /* REBOOT is never repeated (4.2) */
    if (espiq_tx_active(d) && tries > 1) {
        tries = tries * wait / TX_REPEAT_MS;
        wait = TX_REPEAT_MS;
    }
    for (int i = 0; i < tries; i++) {
        d->got = false;
        int r = send_all(d, fr, m);              /* same seq and bytes on every try */
        if (r) return r;
        r = receive(d, wait, rsp_arrived);
        d->tx_spoke = now_ms();
        if (r == ESPIQ_E_TIMEOUT) continue;
        if (r) return r;
        if (d->got_op != opcode) return ESPIQ_E_PROTO;
        if (d->got_len > cap) return ESPIQ_E_SPACE;
        if (rsp && d->got_len) memcpy(rsp, d->got_payload, d->got_len);
        if (rsp_len) *rsp_len = d->got_len;
        if (status) *status = d->got_status;
        if (opcode == ESPIQ_OP_REBOOT && d->got_status == ESPIQ_ST_OK && d->baud) d->baud = SERIAL_START_RATE;
        return ESPIQ_E_OK;
    }
    return ESPIQ_E_TIMEOUT;
}

/* PING with a random token; the echo identifies the device (2.3). */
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

/* The same on a UART, where the board may be booting. All PINGs have one token, so a late answer counts too. */
static int identify_uart(espiq_dev_t *d, bool search)
{
    uint8_t pl[2 + 8], fr[ESPIQ_HDR_LEN + sizeof pl + ESPIQ_PCRC_LEN];
    const long long start = now_ms();
    espiq_put_u16(pl, ESPIQ_OP_PING);
    for (size_t i = 2; i < sizeof pl; i++) pl[i] = (uint8_t)(rand() >> 7);
    d->want_seq = ++d->seq;
    const size_t m = espiq_frame_encode(fr, sizeof fr, ESPIQ_KIND_CMD, 0, d->seq, pl, sizeof pl, true);
    for (int wait = UART_PING_MS;; wait += UART_PING_MS / 2) {
        d->got = false;
        int r = send_all(d, fr, m);
        if (!r) r = receive(d, wait, rsp_arrived);
        if (r && r != ESPIQ_E_TIMEOUT) return r;
        if (!r && d->got_op == ESPIQ_OP_PING && d->got_status == ESPIQ_ST_OK && d->got_len == sizeof pl - 2 &&
            memcmp(d->got_payload, pl + 2, d->got_len) == 0) return ESPIQ_E_OK;
        if (now_ms() - start >= (search && !d->heard ? UART_SILENT_MS : UART_BOOT_MS)) return ESPIQ_E_TIMEOUT;
    }
}

static void pause_ms(int ms)
{
    struct timeval tv = {.tv_sec = 0, .tv_usec = ms * 1000};
    select(0, NULL, NULL, NULL, &tv);
}

/* The line at its new rate: the longest PINGs, none repeated. Drivers and USB tunnels with little room lose bytes only
 * of long frames. */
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
    return true;
}

static int change_port_rate(espiq_dev_t *d, uint32_t rate)
{
    const int r = serial_set_rate(d->link.fd, rate);
    if (r) return r;
    d->baud = rate;
    pause_ms(UART_SWITCH_MS);
    tcflush(d->link.fd, TCIFLUSH);
    espiq_rx_init(&d->rx, d->rxbuf, sizeof d->rxbuf, ESPIQ_MIN_PAYLOAD);
    return ESPIQ_E_OK;
}

static int link_baud(espiq_dev_t *d, uint32_t rate, uint16_t *st)
{
    uint8_t a[4];
    espiq_put_u32(a, rate);
    return espiq_command(d, ESPIQ_OP_LINK_BAUD, a, sizeof a, NULL, sizeof d->got_payload, NULL, st);
}

/* PROTOCOL.md 2.4: to the best rate both ends and the line can do. */
static int raise_rate(espiq_dev_t *d, const serial_port_t *p)
{
    for (int i = 0; i < p->nwanted; i++) {
        const uint32_t to = p->wanted[i];
        if (to == d->baud) return ESPIQ_E_OK;
        const int can = serial_set_rate(d->link.fd, to);          /* asks the bridge; nothing is on the line */
        int r = serial_set_rate(d->link.fd, d->baud);
        if (r) return r;
        if (can == ESPIQ_E_BAUD) continue;
        uint16_t st = 0;
        r = link_baud(d, to, &st);
        if (r && r != ESPIQ_E_TIMEOUT) return r;
        if (!r && st == ESPIQ_ST_OUT_OF_RANGE) continue;
        if (!r && st != ESPIQ_ST_OK) break;                  /* a device with a fixed rate */
        if (!r) {
            r = change_port_rate(d, to);
            if (r) return r;
            if (line_is_good(d)) return ESPIQ_E_OK;
            /* If it heard anything it stays at this rate: send it back. */
            link_baud(d, SERIAL_START_RATE, &st);
        }
        pause_ms(UART_BACK_MS);
        r = change_port_rate(d, SERIAL_START_RATE);
        if (!r) r = identify_uart(d, false);
        if (r) return r;
    }
    return p->fixed ? ESPIQ_E_BAUD : ESPIQ_E_OK;
}

static void close_link(espiq_dev_t *d)
{
    if (d->link.ops) d->link.ops->close(&d->link);
    d->link.ops = NULL;
}

static int try_usb(espiq_dev_t *d, const char *name)
{
    int r = usb_link_open(&d->link, name);
    if (r) return r;
    d->bulk = true;
    d->baud = 0;
    espiq_rx_init(&d->rx, d->rxbuf, sizeof d->rxbuf, ESPIQ_BULK_BYTES);
    uint16_t st;
    r = identify(d);
    if (!r) r = espiq_stop(d, &st);
    if (r) { close_link(d); return r; }
    snprintf(d->port, sizeof d->port, "%s", name);
    return ESPIQ_E_OK;
}

static int try_port(espiq_dev_t *d, const char *name, bool search)
{
    if (!strncmp(name, USB_PORT_PREFIX, strlen(USB_PORT_PREFIX))) return try_usb(d, name);
    serial_port_t p;
    int r = serial_describe(&p, name);
    if (r) return r;
    const int fd = serial_open(&p);
    if (fd < 0) return fd;
    serial_link(&d->link, fd);
    d->bulk = false;
    d->baud = p.usb ? 0 : SERIAL_START_RATE;
    d->heard = false;
    espiq_rx_init(&d->rx, d->rxbuf, sizeof d->rxbuf, ESPIQ_MIN_PAYLOAD);
    r = p.usb ? identify(d) : identify_uart(d, search);
    uint16_t st;
    if (!r) r = espiq_stop(d, &st);            /* whatever an earlier program left running (2.3) */
    if (!r && !p.usb) {
        serial_tune(&p, fd);
        r = raise_rate(d, &p);
    }
    if (r) {
        serial_give_back(&p, fd);
        d->link.ops = NULL;
        return r;
    }
    if (p.usb) snprintf(d->port, sizeof d->port, "%s", p.path);
    else snprintf(d->port, sizeof d->port, "%s:%u", p.path, (unsigned)d->baud);
    return ESPIQ_E_OK;
}

int espiq_list_ports(char (*paths)[ESPIQ_PORT_LEN], int max)
{
    const int n = usb_list(paths, max);
    return n + serial_list(paths + n, max - n);
}

int espiq_open(espiq_dev_t **out, const char *port)
{
    espiq_dev_t *d = calloc(1, sizeof *d);
    if (!d) return ESPIQ_E_IO;
    srand((unsigned)(now_ms() ^ getpid()));
    d->seq = (uint16_t)rand();
    d->tag = (uint32_t)rand();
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
    uint16_t st;
    d->on_samples = NULL;                    /* what they use may be gone already */
    d->on_log = NULL;
    /* The next program looks for the device at this rate (PROTOCOL.md 2.4). */
    const bool raised = d->baud && d->baud != SERIAL_START_RATE;
    if (raised || espiq_rx_active(d) || espiq_tx_active(d)) {
        if (espiq_stop(d, &st)) d->link.ops->drop_output(&d->link);     /* close() would wait for the rest */
        else if (raised) link_baud(d, SERIAL_START_RATE, &st);
    }
    close_link(d);
    free(d);
}

const char *espiq_port(const espiq_dev_t *d) { return d->port; }
uint32_t espiq_baud(const espiq_dev_t *d) { return d->baud; }

void espiq_set_log_handler(espiq_dev_t *d, espiq_log_fn fn, void *ctx)
{
    d->on_log = fn;
    d->log_ctx = ctx;
}

/* Fills d->info. */
static int read_info(espiq_dev_t *d)
{
    uint16_t st;
    size_t n = 0;
    if (d->info_len) return ESPIQ_E_OK;
    const int r = espiq_command(d, ESPIQ_OP_GET_INFO, NULL, 0, d->info, sizeof d->info, &n, &st);
    if (r) return r;
    if (st != ESPIQ_ST_OK) return ESPIQ_E_VERSION;
    bool known = false;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, d->info, n);
    while (espiq_ir_next(&ir, &it)) {
        if (it.key == ESPIQ_INFO_PROTO && it.len >= 1) known = it.value[0] == ESPIQ_PROTO_MAJOR;
        if (it.key == ESPIQ_INFO_MAX_PAYLOAD && it.len >= 2) d->max_payload = espiq_get_u16(it.value);
    }
    if (!known) return ESPIQ_E_VERSION;
    if (ir.bad) return ESPIQ_E_PROTO;
    d->info_len = n;
    return ESPIQ_E_OK;
}

int espiq_get_info(espiq_dev_t *d, uint8_t *items, size_t cap, size_t *len)
{
    const int r = read_info(d);
    if (r) return r;
    if (d->info_len > cap) return ESPIQ_E_SPACE;
    memcpy(items, d->info, d->info_len);
    *len = d->info_len;
    return ESPIQ_E_OK;
}

int espiq_set(espiq_dev_t *d, const uint8_t *set_items, size_t n, uint8_t *items, size_t cap, size_t *len,
              uint16_t *status)
{
    return espiq_command(d, ESPIQ_OP_SET, set_items, n, items, cap, len, status);
}

/* Format and rate of a stream that is about to start: the reports do not repeat them. */
static int read_mode(espiq_dev_t *d, uint8_t sid, uint8_t *format, uint32_t *num, uint32_t *den)
{
    uint8_t items[ESPIQ_MIN_PAYLOAD];
    size_t n = 0;
    uint16_t st = 0;
    int r = read_info(d);
    if (!r) r = espiq_set(d, NULL, 0, items, sizeof items, &n, &st);
    if (r) return r;
    uint32_t profile = 0x10000u;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) {
        if (it.scope != sid) continue;
        if (it.key == ESPIQ_KEY_FORMAT && it.len >= 1) *format = it.value[0];
        if (it.key == ESPIQ_KEY_PROFILE && it.len >= 2) profile = espiq_get_u16(it.value);
    }
    espiq_ir_init(&ir, d->info, d->info_len);
    while (espiq_ir_next(&ir, &it)) {
        if (it.key != ESPIQ_CAP_PROFILE || it.scope != sid || it.len < ESPIQ_PROFILE_LEN) continue;
        if (espiq_get_u16(it.value) != profile) continue;
        *num = espiq_get_u32(it.value + 2);
        *den = espiq_get_u32(it.value + 6);
        return ESPIQ_E_OK;
    }
    return ESPIQ_E_PROTO;                      /* also: the device has no such stream */
}

static int send_start(espiq_dev_t *d, uint8_t sid, uint64_t count, uint32_t prebuf, uint32_t repeat, uint16_t *status)
{
    uint8_t a[ESPIQ_START_LEN];
    a[0] = sid;
    espiq_put_u32(a + 1, d->tag);
    espiq_put_u64(a + 5, count);
    espiq_put_u32(a + 13, prebuf);
    espiq_put_u32(a + 17, repeat);
    return espiq_command(d, ESPIQ_OP_START, a, sizeof a, NULL, ESPIQ_MIN_PAYLOAD, NULL, status);
}

int espiq_stop(espiq_dev_t *d, uint16_t *status)
{
    return espiq_command(d, ESPIQ_OP_STOP, NULL, 0, NULL, ESPIQ_MIN_PAYLOAD, NULL, status);
}

int espiq_rx_start(espiq_dev_t *d, uint64_t count, espiq_samples_fn fn, void *ctx, uint16_t *status)
{
    espiq_rx_status_t *s = &d->rx_st;
    d->rx_armed = d->rx_open = d->tx_armed = d->tx_open = false;
    memset(s, 0, sizeof *s);
    int r = read_mode(d, ESPIQ_SID_RX, &s->format, &s->rate_num, &s->rate_den);
    if (r) return r;
    d->on_samples = fn;
    d->samples_ctx = ctx;
    d->tag++;
    d->rx_armed = true;
    r = send_start(d, ESPIQ_SID_RX, count, 0, 0, status);
    if (r || *status != ESPIQ_ST_OK) d->rx_armed = d->rx_open = false;
    return r;
}

int espiq_rx_poll(espiq_dev_t *d, int timeout_ms)
{
    int r = receive(d, timeout_ms, rx_ended);
    return r == ESPIQ_E_TIMEOUT ? ESPIQ_E_OK : r;
}

bool espiq_rx_active(const espiq_dev_t *d) { return d->rx_armed || d->rx_open; }

const espiq_rx_status_t *espiq_rx_status(const espiq_dev_t *d) { return &d->rx_st; }

/* ---------- CI10 (PROTOCOL.md 5.5) ---------- */

void espiq_ci10_unpack(const void *in, uint32_t n, int16_t *iq)
{
    const uint8_t *p = in;
    for (uint32_t k = 0; k < 2 * n; k += 4, p += 5) {
        /* the upper bits of each value to the upper bits of the result, times 32 */
        iq[k] = (int16_t)((uint16_t)(p[0] << 6 | p[1] << 14)) / 2;
        iq[k + 1] = (int16_t)((uint16_t)((p[1] & 0xfc) << 4 | p[2] << 12)) / 2;
        iq[k + 2] = (int16_t)((uint16_t)((p[2] & 0xf0) << 2 | p[3] << 10)) / 2;
        iq[k + 3] = (int16_t)((uint16_t)((p[3] & 0xc0) | p[4] << 8)) / 2;
    }
}

static uint32_t ten_bits(int16_t v)
{
    const int32_t r = (v + 16) >> 5;
    return (uint32_t)(r > 511 ? 511 : r < -512 ? -512 : r) & 0x3ffu;
}

void espiq_ci10_pack(const int16_t *iq, uint32_t n, void *out)
{
    uint8_t *p = out;
    for (uint32_t k = 0; k < 2 * n; k += 4, p += 5) {
        const uint32_t d = ten_bits(iq[k + 3]);
        espiq_put_u32(p, ten_bits(iq[k]) | ten_bits(iq[k + 1]) << 10 | ten_bits(iq[k + 2]) << 20 | d << 30);
        p[4] = (uint8_t)(d >> 2);
    }
}

/* ---------- TX ---------- */

/* Samples the device takes now. */
static uint64_t tx_free(const espiq_dev_t *d)
{
    const espiq_tx_status_t *s = &d->tx_st;
    uint64_t end = s->credit;
    const uint64_t ahead = s->state == ESPIQ_STATE_PREBUF ? d->tx_first : d->tx_fill;
    if (ahead && end > s->play + ahead) end = s->play + ahead;
    return d->tx_open && end > s->sent ? end - s->sent : 0;
}

/* Room for a whole frame: in the device every frame takes at least one block, however short it is, so frames cut to the
 * room left would use up its blocks. While it collects samples the room does not grow. */
static bool tx_room(const espiq_dev_t *d)
{
    return !d->tx_open || tx_free(d) >= (d->tx_st.state == ESPIQ_STATE_PREBUF ? 1u : d->tx_want);
}

int espiq_tx_start(espiq_dev_t *d, const espiq_tx_start_t *start, uint16_t *status)
{
    uint32_t num, den;
    d->rx_armed = d->rx_open = d->tx_armed = d->tx_open = false;
    memset(&d->tx_st, 0, sizeof d->tx_st);
    int r = read_mode(d, ESPIQ_SID_TX, &d->tx_st.format, &num, &den);
    if (r) return r;
    /* An RX stream has left many: every answer uses one up. */
    const link_ops_t *link = d->link.ops;
    for (int i = 0; i < REQUESTS_MAX && !r && link->open_requests && link->open_requests(&d->link) > 1; i++)
        r = espiq_command(d, ESPIQ_OP_PING, NULL, 0, NULL, 0, NULL, status);
    if (r) return r;
    d->tx_fill = start->fill + start->fill % espiq_format_step(d->tx_st.format);
    d->tx_first = !start->fill || !start->prebuf ? 0 : start->fill > start->prebuf ? start->fill : start->prebuf;
    d->tx_first += d->tx_first % espiq_format_step(d->tx_st.format);
    d->tx_rounds = 0;
    d->tx_ahead = d->tx_resume = 0;
    d->tx_late = false;
    d->tx_last_len = 0;
    d->tag++;
    d->tx_armed = true;
    r = send_start(d, ESPIQ_SID_TX, start->count, start->prebuf, start->repeat, status);
    if (!r && *status == ESPIQ_ST_OK) r = receive(d, CMD_TIMEOUT_MS, tx_reported);
    if (r || *status != ESPIQ_ST_OK) d->tx_armed = d->tx_open = false;
    d->tx_spoke = now_ms();
    return r;
}

/* Keeps the device from giving up. While it still collects samples, the last frame may be what it waits for: then that
 * one goes out once more (7.1). */
static int tx_ping(espiq_dev_t *d)
{
    uint8_t fr[ESPIQ_HDR_LEN + 2 + ESPIQ_PCRC_LEN], pl[2];
    if (now_ms() - d->tx_spoke < TX_PING_MS) return ESPIQ_E_OK;
    if (d->tx_st.state == ESPIQ_STATE_PREBUF && d->tx_last_len) {
        d->tx_spoke = now_ms();
        /* Or the device wants more than tx_first to begin. At a UART the line alone can take some of these rounds. */
        if (d->tx_st.sent >= d->tx_first && ++d->tx_rounds >= TX_ROUNDS) d->tx_first = 0;
        return send_all(d, d->tx_last, d->tx_last_len);
    }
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
    d->tx_resume = (s->play > s->sent ? s->play : s->sent) + d->tx_ahead;
    d->tx_resume += d->tx_resume % espiq_format_step(s->format);
    s->sent = d->tx_resume;
}

/* The longest payload */
static uint32_t frame_bytes(const espiq_dev_t *d)
{
    if (d->max_payload < ESPIQ_MIN_PAYLOAD) return ESPIQ_MIN_PAYLOAD;
    if (d->bulk) return d->max_payload < TX_FRAME_MAX ? d->max_payload / 4u * 4u : TX_FRAME_MAX;
    return d->max_payload < TX_FRAME_BYTES ? d->max_payload / 512u * 512u : TX_FRAME_BYTES;
}

uint32_t espiq_tx_frame_samples(const espiq_dev_t *d, uint8_t format)
{
    return espiq_format_samples(format, frame_bytes(d));
}

static int tx_batch(const espiq_dev_t *d)
{
    if (d->bulk) return 1;
    if (!d->baud) return TX_BATCH;
    const uint32_t frame = ESPIQ_HDR_LEN + frame_bytes(d) + ESPIQ_PCRC_LEN;
    const uint32_t n = d->baud / 10u * UART_BATCH_MS / 1000u / frame;
    return n < 1 ? 1 : n > TX_BATCH ? TX_BATCH : (int)n;
}

long espiq_tx_write(espiq_dev_t *d, const void *samples, uint32_t n, int timeout_ms)
{
    const uint8_t format = d->tx_st.format;
    uint32_t frame = espiq_tx_frame_samples(d, format);
    /* At a low rate the next report can come only after 100 ms (7.2), and room for less than a frame stays empty until
     * then: with long frames a short fill would run out. */
    if (d->tx_fill && frame > d->tx_fill / 8u) {
        const uint32_t step = espiq_format_step(format), whole = espiq_format_samples(format, 512);
        frame = d->tx_fill / 8u;
        frame -= frame % (format != ESPIQ_FMT_CI10 && frame >= whole ? whole : step);
        if (!frame) frame = step;
    }
    if (n % espiq_format_step(format)) return ESPIQ_E_ARG;
    const int batch = tx_batch(d);
    const long long end = now_ms() + timeout_ms;
    uint32_t done = 0;
    receive(d, 0, tx_ended);                   /* reports that have already arrived */
    while (done < n) {
        d->tx_want = n - done < frame ? n - done : frame;
        const int r = tx_wait(d, end, tx_room);
        if (r == ESPIQ_E_TIMEOUT) break;
        if (r) return r;
        if (!d->tx_open) break;
        if (d->tx_late) { tx_catch_up(d); continue; }
        uint8_t fr[TX_BATCH * (ESPIQ_HDR_LEN + TX_FRAME_BYTES + ESPIQ_PCRC_LEN)];
        _Static_assert(sizeof fr >= sizeof d->tx_last, "one frame over USB bulk");
        size_t m = 0, last = 0;
        for (int i = 0; i < batch && done < n && tx_room(d); i++) {
            uint32_t k = frame;
            if (k > n - done) k = n - done;
            if (k > tx_free(d)) k = (uint32_t)tx_free(d);      /* only before the output begins */
            last = m;
            m += espiq_frame_encode(fr + m, sizeof fr - m, ESPIQ_KIND_DATA, ESPIQ_SID_TX,
                                    (uint32_t)d->tx_st.sent & 0xffffffu,
                                    (const uint8_t *)samples + espiq_format_bytes(format, done),
                                    (uint16_t)espiq_format_bytes(format, k),
                                    d->baud != 0);
            d->tx_st.sent += k;
            done += k;
        }
        d->tx_last_len = m - last;
        memcpy(d->tx_last, fr + last, m - last);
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
    static const char *names[] = {"OK", "UNKNOWN", "BAD_FRAME", "OUT_OF_RANGE", "STATE", "HW_FAIL"};
    return s < sizeof names / sizeof names[0] ? names[s] : "?";
}
