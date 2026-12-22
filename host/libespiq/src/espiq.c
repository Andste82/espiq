/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#define _DEFAULT_SOURCE
#include "espiq/espiq.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/file.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "espiq/frame.h"
#include "espiq/items.h"

#define HOST_MAX_PAYLOAD 4096u
#define CMD_TIMEOUT_MS   500     /* PROTOCOL.md 4.2 */
#define START_TIMEOUT_MS 3000
#define CMD_TRIES        4

struct espiq_dev {
    int fd;
    char port[256];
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
};

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Returns the descriptor or a negative ESPIQ_E_* code. The lock keeps two ESPIQ programs from reading each other's
 * frames; it ends with the descriptor.
 * Raw 8N1 without flow control. HUPCL off, so closing does not drop DTR (which can reset a board). */
static int open_serial(const char *path)
{
    int fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return ESPIQ_E_IO;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int r = errno == EWOULDBLOCK ? ESPIQ_E_BUSY : ESPIQ_E_IO;
        close(fd);
        return r;
    }
    struct termios t;
    if (tcgetattr(fd, &t) != 0) { close(fd); return ESPIQ_E_IO; }
    cfmakeraw(&t);
    t.c_cflag &= ~(tcflag_t)(HUPCL | CRTSCTS);
    t.c_cflag |= CLOCAL | CREAD;
    cfsetispeed(&t, B115200);   /* no effect on USB CDC; UART devices run at 2 000 000 baud (2.2) */
    cfsetospeed(&t, B115200);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &t) != 0) { close(fd); return ESPIQ_E_IO; }
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static void on_sinfo(espiq_dev_t *d, const espiq_frame_t *f)
{
    if (f->len < 76 || f->sid != d->rx_sid || !(d->rx_armed || d->rx_open)) return;
    const uint8_t *p = f->payload;
    espiq_rx_status_t *s = &d->rx_st;
    const uint64_t index = espiq_get_u64(p);
    const uint32_t epoch = espiq_get_u32(p + 8);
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

static void on_data(espiq_dev_t *d, const espiq_frame_t *f)
{
    if (!d->rx_open || f->sid != d->rx_sid) return;
    espiq_rx_status_t *s = &d->rx_st;
    const uint32_t bytes = s->format == ESPIQ_FMT_CI8 ? 2 : 4;
    /* 7.3: the 64-bit index with these low 24 bits that is nearest to the expected one */
    const int32_t delta = (int32_t)((f->aux - (uint32_t)s->next) << 8) >> 8;
    if (delta < 0 || f->len % bytes) { s->bad_frames++; return; }
    const uint32_t n = f->len / bytes;
    const uint64_t index = s->next + (uint32_t)delta;
    s->gaps += (uint32_t)delta;
    s->received += n;
    s->next = index + n;
    if (d->on_samples) d->on_samples(d->samples_ctx, index, f->payload, n);
}

static void on_frame(void *ctx, const espiq_frame_t *f)
{
    espiq_dev_t *d = ctx;
    if (f->kind == ESPIQ_KIND_DATA) { on_data(d, f); return; }
    if (f->kind == ESPIQ_KIND_SINFO) { on_sinfo(d, f); return; }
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
static bool rx_ended(const espiq_dev_t *d) { return !espiq_rx_active(d); }

/* Receives frames until done() or the time is up. */
static int receive(espiq_dev_t *d, int timeout_ms, bool (*done)(const espiq_dev_t *))
{
    long long end = now_ms() + timeout_ms;
    uint8_t chunk[4096];
    while (!done(d)) {
        long long left = end - now_ms();
        if (left <= 0) return ESPIQ_E_TIMEOUT;
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(d->fd, &rs);
        struct timeval tv = {.tv_sec = 0, .tv_usec = (left > 10 ? 10 : left) * 1000};
        int r = select(d->fd + 1, &rs, NULL, NULL, &tv);
        if (r < 0 && errno != EINTR) return ESPIQ_E_IO;
        if (r <= 0) { espiq_rx_idle(&d->rx, on_frame, d); continue; }
        ssize_t n = read(d->fd, chunk, sizeof chunk);
        if (n < 0 && errno != EAGAIN && errno != EINTR) return ESPIQ_E_IO;
        if (n > 0) espiq_rx_feed(&d->rx, chunk, (size_t)n, on_frame, d);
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
        if (write(d->fd, fr, m) != (ssize_t)m) return ESPIQ_E_IO;   /* same seq and bytes on every try */
        int r = receive(d, opcode == ESPIQ_OP_STREAM_START ? START_TIMEOUT_MS : CMD_TIMEOUT_MS, rsp_arrived);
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

static int try_port(espiq_dev_t *d, const char *path)
{
    d->fd = open_serial(path);
    if (d->fd < 0) return d->fd;
    snprintf(d->port, sizeof d->port, "%s", path);
    espiq_rx_init(&d->rx, d->rxbuf, sizeof d->rxbuf, HOST_MAX_PAYLOAD);
    int r = identify(d);
    if (r) { close(d->fd); d->fd = -1; }
    return r;
}

/* USB serial ports whose device has an Espressif vendor id (2.2: the host probes only known ids). */
static int known_usb_port(const char *tty)
{
    char p[512], vid[16] = {0};
    snprintf(p, sizeof p, "/sys/class/tty/%s/device/../idVendor", tty);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    if (!fgets(vid, sizeof vid, f)) vid[0] = 0;
    fclose(f);
    return strncmp(vid, "303a", 4) == 0;
}

int espiq_list_ports(char (*paths)[ESPIQ_PORT_LEN], int max)
{
    int n = 0;
    DIR *dir = opendir("/sys/class/tty");
    struct dirent *e;
    while (dir && n < max && (e = readdir(dir))) {
        if (strncmp(e->d_name, "ttyACM", 6) && strncmp(e->d_name, "ttyUSB", 6)) continue;
        if (!known_usb_port(e->d_name)) continue;
        if (snprintf(paths[n], ESPIQ_PORT_LEN, "/dev/%s", e->d_name) < ESPIQ_PORT_LEN) n++;
    }
    if (dir) closedir(dir);
    return n;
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
        r = try_port(d, port);
    } else {
        char paths[16][ESPIQ_PORT_LEN];
        const int n = espiq_list_ports(paths, 16);
        bool busy = false;
        for (int i = 0; i < n && r; i++) {
            r = try_port(d, paths[i]);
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
    while (espiq_ir_next(&ir, &it))
        if (it.key == ESPIQ_INFO_PROTO && it.len >= 1 && it.value[0] != ESPIQ_PROTO_MAJOR) return ESPIQ_E_VERSION;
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

int espiq_set(espiq_dev_t *d, uint8_t flags, const uint8_t *set_items, size_t n, uint8_t *items, size_t cap,
              size_t *len, uint16_t *status)
{
    uint8_t a[ESPIQ_MIN_PAYLOAD];
    if (n + 1 > sizeof a - 2) return ESPIQ_E_SPACE;
    a[0] = flags;
    memcpy(a + 1, set_items, n);
    return espiq_command(d, ESPIQ_OP_SET, a, n + 1, items, cap, len, status);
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

const char *espiq_status_name(uint16_t s)
{
    static const char *names[] = {"OK", "UNKNOWN_OPCODE", "BAD_FRAME", "UNKNOWN_KEY", "OUT_OF_RANGE", "NOT_SUPPORTED",
                                  "RESTART_NEEDED", "BUSY_RADIO", "STATE", "HW_FAIL", "NO_RESOURCE", "BUSY_SESSION"};
    return s < sizeof names / sizeof names[0] ? names[s] : "?";
}
