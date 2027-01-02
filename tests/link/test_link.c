/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * libespiq over a serial line (PROTOCOL.md 2.1, 2.2): names and baud rates, search, a board that boots when its port is
 * opened, streams at the speed of a UART. The device is simulated (fake_device.h); the directories /sys/class/tty and
 * /dev of the search are replaced by "sys" and "dev" in a temporary directory.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "espiq/espiq.h"
#include "espiq/items.h"
#include "fake_device.h"
#include "test.h"

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* ---------- a USB port in the replaced directories ---------- */

static void write_id(const char *dir, const char *file, const char *id)
{
    char p[128];
    snprintf(p, sizeof p, "%s/%s", dir, file);
    FILE *f = fopen(p, "w");
    if (!f) abort();
    fprintf(f, "%s\n", id);
    fclose(f);
}

/* levels: 1 for a CDC port, 2 for a bridge, as in the real sysfs. */
static void plug(const char *tty, const char *vid, const char *pid, int levels, const char *target)
{
    char dev[64], p[128], to[160];
    snprintf(dev, sizeof dev, "usb_%s", tty);
    mkdir(dev, 0700);
    write_id(dev, "idVendor", vid);
    write_id(dev, "idProduct", pid);
    snprintf(p, sizeof p, "%s/if", dev);
    mkdir(p, 0700);
    if (levels == 2) { strcat(p, "/port"); mkdir(p, 0700); }
    snprintf(to, sizeof to, "../../%s", p);
    snprintf(p, sizeof p, "sys/%s", tty);
    mkdir(p, 0700);
    strcat(p, "/device");
    if (symlink(to, p)) abort();
    snprintf(p, sizeof p, "dev/%s", tty);
    if (symlink(target, p)) abort();
}

static void unplug(const char *tty)
{
    char p[128];
    snprintf(p, sizeof p, "sys/%s/device", tty); unlink(p);
    snprintf(p, sizeof p, "sys/%s", tty); rmdir(p);
    snprintf(p, sizeof p, "dev/%s", tty); unlink(p);
    snprintf(p, sizeof p, "usb_%s/idVendor", tty); unlink(p);
    snprintf(p, sizeof p, "usb_%s/idProduct", tty); unlink(p);
    snprintf(p, sizeof p, "usb_%s/if/port", tty); rmdir(p);
    snprintf(p, sizeof p, "usb_%s/if", tty); rmdir(p);
    snprintf(p, sizeof p, "usb_%s", tty); rmdir(p);
}

static void set(espiq_dev_t *d, uint8_t sid, uint16_t profile, uint8_t format)
{
    uint8_t b[64], out[1024];
    size_t n;
    uint16_t st = 0xffff;
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, sid); espiq_iw_u16(&w, profile); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, sid); espiq_iw_u8(&w, format); espiq_iw_end(&w);
    CHECK_EQ(espiq_set(d, b, w.len, out, sizeof out, &n, &st), ESPIQ_E_OK);
    CHECK_EQ(st, ESPIQ_ST_OK);
}

static void count_calls(void *ctx, uint64_t index, const void *samples, uint32_t n)
{
    (void)index; (void)samples; (void)n;
    ++*(int *)ctx;
}

/* ---------- names and rates ---------- */

static void test_names(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600});
    espiq_dev_t *d = NULL, *second = NULL;
    char want[300];
    snprintf(want, sizeof want, "%s:921600", fake_path(f));
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (d) CHECK(espiq_baud(d) == 921600 && !strcmp(espiq_port(d), want));
    CHECK_EQ(espiq_open(&second, want), ESPIQ_E_BUSY);
    espiq_close(d);
    d = NULL;
    CHECK_EQ(espiq_open(&d, want), ESPIQ_E_OK);                     /* the name leads back to it */
    espiq_close(d);
    fake_stop(f);
}

static void test_wrong_rate(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600});
    espiq_dev_t *d = NULL;
    char name[128];
    snprintf(name, sizeof name, "%s:3000000", fake_path(f));
    const double t = now_s();
    CHECK_EQ(espiq_open(&d, name), ESPIQ_E_BAUD);                   /* the device has a fixed rate */
    CHECK(now_s() - t < 1);
    snprintf(name, sizeof name, "%s:1234567", fake_path(f));
    CHECK_EQ(espiq_open(&d, name), ESPIQ_E_BAUD);
    CHECK_EQ(espiq_open(&d, "/nonexistent:921600"), ESPIQ_E_IO);
    fake_stop(f);
}

/* The rate both ends agree on (PROTOCOL.md 2.4). */
static void test_raise(void)
{
    static const struct { fake_config_t c; const char *pid; const char *rate; int want; uint32_t baud; } run[] = {
        {{.baud = 921600, .fastest = 3000000}, "55d4", "", ESPIQ_E_OK, 3000000},
        {{.baud = 921600, .fastest = 3000000}, "7523", "", ESPIQ_E_OK, 2000000},       /* a CH340 */
        {{.baud = 921600, .fastest = 2000000}, "55d4", "", ESPIQ_E_OK, 2000000},
        {{.baud = 921600, .fastest = 3000000}, "55d4", ":2000000", ESPIQ_E_OK, 2000000},
        {{.baud = 921600, .fastest = 3000000, .boot_ms = 900}, "55d4", "", ESPIQ_E_OK, 3000000},
        {{.baud = 921600, .fastest = 3000000, .deaf_at = 3000000}, "55d4", "", ESPIQ_E_OK, 2000000},
        {{.baud = 921600, .fastest = 3000000, .flaky_at = 3000000}, "55d4", "", ESPIQ_E_OK, 2000000},
        {{.baud = 921600, .fastest = 3000000, .short_at = 3000000}, "55d4", "", ESPIQ_E_OK, 2000000},
        {{.baud = 921600, .fastest = 2000000, .short_at = 2000000}, "7523", "", ESPIQ_E_OK, 921600},
        {{.baud = 921600, .fastest = 3000000, .deaf_at = 3000000}, "55d4", ":3000000", ESPIQ_E_BAUD, 921600},
        {{.baud = 921600, .fastest = 3000000, .lose_rsp = 3}, "55d4", ":921600", ESPIQ_E_OK, 921600},
    };
    for (size_t i = 0; i < sizeof run / sizeof run[0]; i++) {
        fake_t *f = fake_start(&run[i].c);
        plug("ttyUSB0", "1a86", run[i].pid, 2, fake_path(f));
        espiq_dev_t *d = NULL;
        int calls = 0;
        char name[64], want[64];
        snprintf(name, sizeof name, "dev/ttyUSB0%s", run[i].rate);
        CHECK_EQ(espiq_open(&d, name), run[i].want);
        CHECK_EQ(fake_baud(f), run[i].baud);
        if (d) {
            uint16_t st = 0xffff;
            CHECK_EQ(espiq_baud(d), run[i].baud);
            snprintf(want, sizeof want, "dev/ttyUSB0:%u", run[i].baud);
            CHECK(!strcmp(espiq_port(d), want));
            CHECK_EQ(espiq_command(d, ESPIQ_OP_PING, "x", 1, NULL, 64, NULL, &st), ESPIQ_E_OK);
            set(d, 0, 0, ESPIQ_FMT_CI8);
            CHECK_EQ(espiq_rx_start(d, 0, count_calls, &calls, &st), ESPIQ_E_OK);
            CHECK_EQ(espiq_rx_poll(d, 100), ESPIQ_E_OK);
            CHECK(calls > 0);
        }
        calls = 0;
        espiq_close(d);                                             /* with a stream running */
        CHECK_EQ(calls, 0);
        CHECK_EQ(fake_baud(f), 921600);
        d = NULL;
        CHECK_EQ(espiq_open(&d, name), run[i].want);                /* the next program */
        espiq_close(d);
        unplug("ttyUSB0");
        fake_stop(f);
    }
}

static void test_boot(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600, .boot_ms = 1500});
    espiq_dev_t *d = NULL;
    const double t = now_s();
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    CHECK(now_s() - t > 1.4);
    uint8_t items[1024];
    size_t n;
    if (d) CHECK_EQ(espiq_get_info(d, items, sizeof items, &n), ESPIQ_E_OK);
    espiq_close(d);
    fake_stop(f);
}

/* ---------- search ---------- */

static void test_search(void)
{
    fake_t *other = fake_start(&(fake_config_t){.baud = 921600, .mute = true});
    fake_t *bridge = fake_start(&(fake_config_t){.baud = 921600, .boot_ms = 900});
    fake_t *usb = fake_start(&(fake_config_t){.baud = 0});
    char paths[8][ESPIQ_PORT_LEN];
    espiq_dev_t *d = NULL;
    CHECK_EQ(espiq_open(&d, NULL), ESPIQ_E_NOTFOUND);
    plug("ttyUSB0", "10c4", "ea60", 2, fake_path(other));
    plug("ttyUSB1", "1a86", "7523", 2, fake_path(bridge));
    plug("ttyUSB2", "067b", "2303", 2, fake_path(usb));             /* not a known id */
    CHECK_EQ(espiq_list_ports(paths, 8), 2);
    CHECK(!strcmp(paths[0], "dev/ttyUSB0") && !strcmp(paths[1], "dev/ttyUSB1"));

    /* A port without an ESPIQ device costs little time and few bytes, and keeps its settings. */
    const int fd = open(fake_path(other), O_RDWR | O_NOCTTY);
    struct termios before, after;
    tcgetattr(fd, &before);
    cfsetispeed(&before, B57600);
    cfsetospeed(&before, B57600);
    before.c_cflag |= HUPCL | PARENB;
    tcsetattr(fd, TCSANOW, &before);
    tcgetattr(fd, &before);
    const double t = now_s();
    CHECK_EQ(espiq_open(&d, NULL), ESPIQ_E_OK);                     /* the one behind it, which boots first */
    CHECK(now_s() - t < 3);
    if (d) CHECK(!strcmp(espiq_port(d), "dev/ttyUSB1:921600"));
    espiq_close(d);
    d = NULL;
    tcgetattr(fd, &after);
    CHECK(before.c_cflag == after.c_cflag && before.c_iflag == after.c_iflag && before.c_lflag == after.c_lflag &&
          before.c_oflag == after.c_oflag && cfgetospeed(&before) == cfgetospeed(&after));
    const fake_stats_t s = fake_stats(other);
    CHECK(s.bytes + s.foreign_bytes > 0 && s.bytes + s.foreign_bytes <= 200);
    close(fd);

    /* The chip's own USB comes first, at any rate; nothing else is touched then. */
    plug("ttyACM0", "303a", "1001", 1, fake_path(usb));
    CHECK_EQ(espiq_list_ports(paths, 8), 3);
    CHECK(!strcmp(paths[0], "dev/ttyACM0"));
    CHECK_EQ(espiq_open(&d, NULL), ESPIQ_E_OK);
    if (d) CHECK(!strcmp(espiq_port(d), "dev/ttyACM0") && espiq_baud(d) == 0);
    const fake_stats_t s2 = fake_stats(other);
    CHECK_EQ(s2.bytes + s2.foreign_bytes, s.bytes + s.foreign_bytes);
    espiq_close(d);
    d = NULL;
    unplug("ttyACM0");
    unplug("ttyUSB0");
    unplug("ttyUSB1");
    unplug("ttyUSB2");
    fake_stop(other);
    fake_stop(bridge);
    fake_stop(usb);
}

/* ---------- streams ---------- */

typedef struct { uint64_t next, wrong; uint8_t format; } seen_t;

static void on_samples(void *ctx, uint64_t index, const void *samples, uint32_t n)
{
    seen_t *s = ctx;
    const uint32_t bytes = espiq_format_unit(s->format), step = espiq_format_step(s->format);
    s->wrong += index != s->next || n % step;
    for (uint32_t i = 0; i < n; i += step) {
        uint8_t want[5];
        fake_pattern(index + i, s->format, want);
        s->wrong += memcmp(want, (const uint8_t *)samples + i / step * bytes, bytes) != 0;
    }
    s->next = index + n;
}

/* Two seconds at 92 % of the line, commands in between. */
static void test_rx(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600});
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (!d) { fake_stop(f); return; }
    static const struct { uint16_t profile; uint8_t format; uint64_t count; } run[] = {
        {0, ESPIQ_FMT_CI8, 83333}, {2, ESPIQ_FMT_CI16, 41666}, {0, ESPIQ_FMT_CI8, 0}};
    for (int i = 0; i < 3; i++) {
        seen_t seen = {.format = run[i].format};
        set(d, 0, run[i].profile, run[i].format);
        CHECK_EQ(espiq_rx_start(d, run[i].count, on_samples, &seen, &st), ESPIQ_E_OK);
        CHECK_EQ(st, ESPIQ_ST_OK);
        for (int k = 0; k < 10; k++) {
            CHECK_EQ(espiq_rx_poll(d, 50), ESPIQ_E_OK);
            CHECK_EQ(espiq_command(d, ESPIQ_OP_PING, "x", 1, NULL, 64, NULL, &st), ESPIQ_E_OK);
        }
        if (!run[i].count) CHECK_EQ(espiq_stop(d, &st), ESPIQ_E_OK);
        espiq_rx_poll(d, 4000);
        const espiq_rx_status_t *q = espiq_rx_status(d);
        CHECK(!espiq_rx_active(d));
        CHECK(q->rate_num == (run[i].profile ? 62500 : 125000) && q->rate_den == 3 && q->format == run[i].format);
        CHECK_EQ(q->state, run[i].count ? ESPIQ_STATE_ENDED : ESPIQ_STATE_IDLE);
        CHECK(q->received > 0 && (!run[i].count || q->received == run[i].count));
        CHECK_EQ(q->gaps + q->bad_frames + seen.wrong, 0);
    }
    espiq_close(d);
    fake_stop(f);
}

/* Sends seconds of samples as fast as credit allows; the device checks every one. */
static void send_stream(fake_t *f, uint16_t profile, uint8_t format, double rate, double seconds, uint32_t fill)
{
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (!d) return;
    set(d, 1, profile, format);
    const espiq_tx_start_t start = {.count = (uint64_t)(rate * seconds), .fill = fill, .prebuf = fill};
    CHECK_EQ(espiq_tx_start(d, &start, &st), ESPIQ_E_OK);
    CHECK_EQ(st, ESPIQ_ST_OK);
    const espiq_tx_status_t *q = espiq_tx_status(d);
    const uint32_t bytes = format == ESPIQ_FMT_CI8 ? 2 : 4;
    static uint8_t block[8192 * 4];
    double longest = 0;
    uint64_t most = 0;
    while (espiq_tx_active(d) && q->sent < start.count) {
        uint32_t n = 8192;
        if (n > start.count - q->sent) n = (uint32_t)(start.count - q->sent);
        for (uint32_t i = 0; i < n; i++) fake_pattern(q->sent + i, format, block + i * bytes);
        const double t = now_s();
        const long k = espiq_tx_write(d, block, n, 2);
        CHECK(k >= 0);
        if (k < 0) break;
        if (now_s() - t > longest) longest = now_s() - t;
        if (fill && q->sent - q->play > most) most = q->sent - q->play;
    }
    CHECK(most <= fill);                               /* also before the output begins */
    CHECK_EQ(espiq_tx_poll(d, 3000), ESPIQ_E_OK);
    CHECK_EQ(q->state, ESPIQ_STATE_ENDED);
    const fake_stats_t s = fake_stats(f);
    CHECK_EQ(s.played, start.count);
    CHECK_EQ(s.wrong + s.lost + s.late + s.underrun + s.bad_frames, 0);
    CHECK_EQ(s.longest, espiq_baud(d) ? 1024 : 2048);
    if (espiq_baud(d)) CHECK(longest < 0.1);           /* the call ends near its time-out, not after all 16 KiB */
    espiq_close(d);
}

/* Two samples in five bytes */
static void test_ci10(void)
{
    static const int16_t in[8] = {32, -32, 16352, -16384, 0, 2048, -2048, 64};
    static const uint8_t packed[10] = {0x01, 0xfc, 0xff, 0x1f, 0x80, 0x00, 0x00, 0x01, 0xbc, 0x00};   /* data_ci10 */
    static const int16_t rough[4] = {15, -17, 32767, -32768}, clean[4] = {0, -32, 16352, -16384};
    uint8_t p[10];
    int16_t out[8];
    espiq_ci10_pack(in, 4, p);
    CHECK(!memcmp(p, packed, sizeof p));
    espiq_ci10_unpack(p, 4, out);
    CHECK(!memcmp(in, out, sizeof in));
    espiq_ci10_pack(rough, 2, p);
    espiq_ci10_unpack(p, 2, out);
    CHECK(!memcmp(clean, out, sizeof clean));
    for (int v = -512; v < 512; v++) {
        const int16_t four[4] = {(int16_t)(v * 32), (int16_t)(-v * 31), (int16_t)((v ^ 341) * 32), (int16_t)(v * 32)};
        espiq_ci10_pack(four, 2, p);
        espiq_ci10_unpack(p, 2, out);
        CHECK(out[0] == four[0] && abs(out[1] - four[1]) <= 32 && out[2] == four[2] && out[3] == four[3]);
    }

    fake_t *f = fake_start(&(fake_config_t){.baud = 0, .max_payload = 2048});
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (d) {
        seen_t seen = {.format = ESPIQ_FMT_CI10};
        set(d, 0, 0, ESPIQ_FMT_CI10);
        CHECK_EQ(espiq_rx_start(d, 78124, on_samples, &seen, &st), ESPIQ_E_OK);
        espiq_rx_poll(d, 3000);
        const espiq_rx_status_t *q = espiq_rx_status(d);
        CHECK(q->state == ESPIQ_STATE_ENDED && q->format == ESPIQ_FMT_CI10 && q->received == 78124);
        CHECK_EQ(q->gaps + q->bad_frames + seen.wrong, 0);

        static uint8_t block[4096 / 2 * 5];
        set(d, 1, 0, ESPIQ_FMT_CI10);
        CHECK_EQ(espiq_tx_frame_samples(d, ESPIQ_FMT_CI10), 818);
        CHECK_EQ(espiq_tx_start(d, &(espiq_tx_start_t){.count = 78124, .fill = 8001}, &st), ESPIQ_E_OK);
        const espiq_tx_status_t *t = espiq_tx_status(d);
        CHECK_EQ(espiq_tx_write(d, block, 3, 2), ESPIQ_E_ARG);
        while (espiq_tx_active(d) && t->sent < 78124) {
            const uint32_t n = 78124 - t->sent < 4096 ? (uint32_t)(78124 - t->sent) : 4096;
            for (uint32_t i = 0; i < n; i += 2) fake_pattern(t->sent + i, ESPIQ_FMT_CI10, block + i / 2 * 5);
            if (espiq_tx_write(d, block, n, 2) < 0) break;
        }
        espiq_tx_poll(d, 2000);
        const fake_stats_t s = fake_stats(f);
        CHECK_EQ(t->state, ESPIQ_STATE_ENDED);
        CHECK_EQ(s.played, 78124);
        CHECK_EQ(s.wrong + s.lost + s.late + s.underrun + s.bad_frames, 0);
    }
    espiq_close(d);
    fake_stop(f);
}

static void test_tx(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600});
    send_stream(f, 0, ESPIQ_FMT_CI8, 125000 / 3.0, 3, 0);
    send_stream(f, 2, ESPIQ_FMT_CI16, 62500 / 3.0, 2, (uint32_t)(0.25 * 62500 / 3));
    fake_stop(f);
    f = fake_start(&(fake_config_t){.baud = 921600, .fastest = 3000000});
    send_stream(f, 0, ESPIQ_FMT_CI8, 125000, 2, 0);
    fake_stop(f);
}

/* Less on the way than a frame holds: shorter frames, not none. */
static void test_tx_short_fill(void)
{
    static const uint8_t block[1024 * 4];
    fake_t *f = fake_start(&(fake_config_t){.baud = 0, .max_payload = 2048});
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (d) {
        set(d, 1, 0, ESPIQ_FMT_CI16);
        CHECK(espiq_tx_frame_samples(d, ESPIQ_FMT_CI16) > 200);
        CHECK_EQ(espiq_tx_start(d, &(espiq_tx_start_t){.fill = 200, .prebuf = 200}, &st), ESPIQ_E_OK);
        const double end = now_s() + 1;
        long sent = 0;
        while (now_s() < end) {
            const long k = espiq_tx_write(d, block, 1024, 2);
            CHECK(k >= 0);
            if (k < 0) break;
            sent += k;
        }
        CHECK(sent > 2000);
        espiq_stop(d, &st);
        espiq_tx_poll(d, 2000);
    }
    espiq_close(d);
    fake_stop(f);
}

/* The last samples of a short stream are lost: they are sent once more, otherwise it would never begin. */
static void test_tx_lost_end(void)
{
    static uint8_t block[8192 * 2];
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600, .lose_end = 4000});
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (!d) return;
    set(d, 1, 0, ESPIQ_FMT_CI8);
    for (uint32_t i = 0; i < 4000; i++) fake_pattern(i, ESPIQ_FMT_CI8, block + i * 2);
    CHECK_EQ(espiq_tx_start(d, &(espiq_tx_start_t){.count = 4000}, &st), ESPIQ_E_OK);
    CHECK_EQ(espiq_tx_write(d, block, 4000, 1000), 4000);
    CHECK_EQ(espiq_tx_poll(d, 2000), ESPIQ_E_OK);
    const fake_stats_t s = fake_stats(f);
    CHECK_EQ(espiq_tx_status(d)->state, ESPIQ_STATE_ENDED);
    CHECK_EQ(s.played, 4000);
    CHECK_EQ(s.lost + s.wrong + s.underrun, 0);
    espiq_close(d);
    fake_stop(f);
}

/* A lost command does not end the stream: it comes again before the dead-man time is over. */
static void test_tx_lost_commands(void)
{
    static uint8_t block[8192 * 2];
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600, .lose_cmd = 2});
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (!d) return;
    set(d, 1, 0, ESPIQ_FMT_CI8);
    CHECK_EQ(espiq_tx_start(d, &(espiq_tx_start_t){.prebuf = 4000}, &st), ESPIQ_E_OK);
    for (int i = 0; i < 4; i++) {
        CHECK(espiq_tx_write(d, block, 8192, 1000) > 0);
        uint8_t items[16], out[1024];
        size_t n;
        espiq_iw_t w;
        espiq_iw_init(&w, items, sizeof items);
        espiq_iw_begin(&w, ESPIQ_KEY_GAIN, 1); espiq_iw_i32(&w, -100 * i); espiq_iw_end(&w);
        const double t = now_s();
        CHECK_EQ(espiq_set(d, items, w.len, out, sizeof out, &n, &st), ESPIQ_E_OK);
        CHECK_EQ(st, ESPIQ_ST_OK);
        CHECK(now_s() - t < 0.4);
        CHECK(espiq_tx_active(d));
    }
    espiq_close(d);
    fake_stop(f);
}

/* The line loses the end of the last DATA frame: the answer to STOP is not taken for its rest. */
static void test_torn_end(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600, .fastest = 3000000, .tear = true});
    seen_t seen = {.format = ESPIQ_FMT_CI8};
    plug("ttyUSB0", "1a86", "55d4", 2, fake_path(f));
    for (int i = 0; i < 3; i++) {
        espiq_dev_t *d = NULL;
        uint16_t st = 0xffff;
        CHECK_EQ(espiq_open(&d, "dev/ttyUSB0"), ESPIQ_E_OK);
        if (!d) break;
        seen.next = 0;
        CHECK_EQ(espiq_rx_start(d, 0, on_samples, &seen, &st), ESPIQ_E_OK);
        CHECK_EQ(espiq_rx_poll(d, 100), ESPIQ_E_OK);
        const double t = now_s();
        if (i) CHECK_EQ(espiq_stop(d, &st), ESPIQ_E_OK);
        espiq_close(d);
        CHECK(now_s() - t < 0.4);
        CHECK_EQ(fake_baud(f), 921600);
    }
    unplug("ttyUSB0");
    fake_stop(f);
}

/* The device is unplugged while a stream runs. */
static void test_unplugged(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600});
    seen_t seen = {.format = ESPIQ_FMT_CI8};
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    if (!d) return;
    CHECK_EQ(espiq_rx_start(d, 0, on_samples, &seen, &st), ESPIQ_E_OK);
    fake_stop(f);
    const double t = now_s();
    CHECK_EQ(espiq_rx_poll(d, 2000), ESPIQ_E_IO);
    espiq_close(d);
    CHECK(now_s() - t < 0.5);
}

/* The chip's own USB: frames of 2048 bytes, as before. */
static void test_usb(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 0, .max_payload = 2048});
    plug("ttyACM0", "303a", "1001", 1, fake_path(f));
    espiq_dev_t *d = NULL;
    CHECK_EQ(espiq_open(&d, "dev/ttyACM0:115200"), ESPIQ_E_OK);     /* a rate has no effect */
    if (d) CHECK_EQ(espiq_baud(d), 0);
    if (d) {
        uint16_t st = 0xffff;
        set(d, 1, 0, ESPIQ_FMT_CI16);
        const espiq_tx_start_t start = {.count = 78125};
        CHECK_EQ(espiq_tx_start(d, &start, &st), ESPIQ_E_OK);
        const espiq_tx_status_t *q = espiq_tx_status(d);
        CHECK_EQ(q->format, ESPIQ_FMT_CI16);
        static uint8_t block[8192 * 4];
        while (espiq_tx_active(d) && q->sent < start.count) {
            uint32_t n = 8192;
            if (n > start.count - q->sent) n = (uint32_t)(start.count - q->sent);
            for (uint32_t i = 0; i < n; i++) fake_pattern(q->sent + i, ESPIQ_FMT_CI16, block + i * 4);
            if (espiq_tx_write(d, block, n, 2) < 0) break;
        }
        espiq_tx_poll(d, 2000);
        const fake_stats_t s = fake_stats(f);
        CHECK_EQ(q->state, ESPIQ_STATE_ENDED);
        CHECK_EQ(s.longest, 2048);
        CHECK_EQ(s.played, 78125);
        CHECK_EQ(s.wrong + s.lost + s.late + s.underrun + s.bad_frames, 0);
    }
    espiq_close(d);
    unplug("ttyACM0");
    fake_stop(f);
}

/* A stream that an earlier program left running: a new one gets the device in order. */
static void test_left_running(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600});
    seen_t seen = {.format = ESPIQ_FMT_CI8};
    for (int i = 0; i < 2; i++) {
        espiq_dev_t *d = NULL;
        uint16_t st = 0xffff;
        CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
        if (!d) break;
        seen.next = 0;
        CHECK_EQ(espiq_rx_start(d, 0, on_samples, &seen, &st), ESPIQ_E_OK);
        CHECK_EQ(st, ESPIQ_ST_OK);
        espiq_rx_poll(d, 100);
        CHECK(seen.next > 0 && !seen.wrong);
        espiq_close(d);
    }
    fake_stop(f);
}

/* Lost replies: the command is repeated with the same number. */
static void test_lost_replies(void)
{
    fake_t *f = fake_start(&(fake_config_t){.baud = 921600, .lose_rsp = 3});
    espiq_dev_t *d = NULL;
    uint16_t st = 0xffff;
    CHECK_EQ(espiq_open(&d, fake_path(f)), ESPIQ_E_OK);
    for (int i = 0; d && i < 6; i++)
        CHECK_EQ(espiq_command(d, ESPIQ_OP_PING, "x", 1, NULL, 64, NULL, &st), ESPIQ_E_OK);
    espiq_close(d);
    fake_stop(f);
}

int main(void)
{
    char dir[] = "/tmp/espiq_link_XXXXXX";
    if (!mkdtemp(dir) || chdir(dir) || mkdir("sys", 0700) || mkdir("dev", 0700)) { perror(dir); return 2; }
    RUN(test_names);
    RUN(test_wrong_rate);
    RUN(test_raise);
    RUN(test_boot);
    RUN(test_search);
    RUN(test_rx);
    RUN(test_ci10);
    RUN(test_tx);
    RUN(test_tx_short_fill);
    RUN(test_tx_lost_end);
    RUN(test_tx_lost_commands);
    RUN(test_torn_end);
    RUN(test_unplugged);
    RUN(test_usb);
    RUN(test_left_running);
    RUN(test_lost_replies);
    rmdir("sys");
    rmdir("dev");
    if (chdir("/") || rmdir(dir)) perror(dir);
    return test_summary();
}
