/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq: command line tool (PLAN.md 8).
 *   espiq [-p PORT] info | caps | ping [count] | bench [seconds] | reboot
 *   espiq [-p PORT] rx -P PROFILE [-n COUNT] [-f HZ] [-g DB] [-c PPM] [-F ci16|ci8|ci10] [-o FILE]
 *   espiq [-p PORT] tx -P PROFILE -i FILE [-f HZ] [-l DB] [-c PPM] [-r REPEAT] [-F ci16|ci8|ci10]
 *   espiq [-p PORT] sweep [-f START:STOP] [-w HZ] [-g DB] [-c PPM] [-N SWEEPS] [-a BLOCKS] [-P PROFILE]
 *         [-o FILE]
 * PORT is a path, for a UART also path:baud; without -p the ports of known USB ids are searched.
 * bench receives with every continuous profile and format in turn (default: 5 s each) and shows what arrives.
 * Without -n a continuous profile runs until Ctrl-C. rx writes interleaved I/Q in the chosen
 * format; missing samples are written as zeros, so time stays right. tx sends a file of the same form (- is the
 * standard input); -l sets the level in dB (default 0, "caps" shows the range), -r repeats a loop profile (default:
 * until Ctrl-C).
 * sweep shows a span wider than one profile, as lines like those of hackrf_sweep: -f in MHz (default: the whole band),
 * -w widest bin (default 100000), -a spectra averaged per step (default 4), without -N until Ctrl-C.
 * -c corrects the crystal of the device: its error in ppm, positive if it is fast, as in other SDR programs. The device
 * keeps the value until it restarts or gets another one.
 */
#include <inttypes.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "espiq/espiq.h"
#include "espiq/items.h"
#include "sweep.h"

/* The end of a stream comes behind all samples the device still holds: up to 0.9 s on a UART at 921600 baud. */
#define END_MS 2000
#define LOOP_TRIES 5             /* to load a loop without a loss */

static void print_str(const char *label, const espiq_item_t *it)
{
    printf("  %-16s %.*s\n", label, it->len, (const char *)it->value);
}

static const char *chip_name(uint16_t id)
{
    switch (id) {
    case 1: return "ESP32"; case 2: return "ESP32-S2"; case 9: return "ESP32-S3"; case 5: return "ESP32-C3";
    case 12: return "ESP32-C2"; case 13: return "ESP32-C6"; case 16: return "ESP32-H2"; case 20: return "ESP32-C61";
    case 23: return "ESP32-C5"; case 32: return "ESP32-S31"; default: return "unknown";
    }
}

static int cmd_info(espiq_dev_t *d)
{
    uint8_t items[1024];
    size_t n;
    int r = espiq_get_info(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "GET_INFO failed: %d\n", r); return 1; }
    printf("device on %s\n", espiq_port(d));
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) {
        const uint8_t *v = it.value;
        switch (it.key) {
        case ESPIQ_INFO_PROTO: if (it.len >= 2) printf("  %-16s %u.%u\n", "protocol", v[0], v[1]); break;
        case ESPIQ_INFO_CHIP: {
            if (it.len < 4) break;
            uint16_t id = espiq_get_u16(v), rev = espiq_get_u16(v + 2);
            printf("  %-16s %s (id %u), revision v%u.%u\n", "chip", chip_name(id), id, rev / 100, rev % 100);
            break;
        }
        case ESPIQ_INFO_FW: print_str("firmware", &it); break;
        case ESPIQ_INFO_SERIAL: print_str("serial", &it); break;
        case ESPIQ_INFO_MAX_PAYLOAD:
            if (it.len >= 2) printf("  %-16s %u bytes\n", "max payload", espiq_get_u16(v));
            break;
        default: break;                /* capabilities */
        }
    }
    if (espiq_baud(d)) printf("  %-16s UART, %" PRIu32 " baud\n", "link", espiq_baud(d));
    else printf("  %-16s USB\n", "link");
    return 0;
}

static const char *const formats[] = {"ci16", "ci8", "ci10"};       /* by number */
static const char *format_name(uint8_t f) { return f < sizeof formats / sizeof *formats ? formats[f] : "?"; }
static int format_of(const char *name)
{
    for (int f = 0; f < (int)(sizeof formats / sizeof *formats); f++)
        if (!strcmp(name, formats[f])) return f;
    return -1;
}

static int cmd_caps(espiq_dev_t *d)
{
    uint8_t items[1024];
    size_t n;
    const int r = espiq_get_info(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "GET_INFO failed: %d\n", r); return 1; }
    espiq_ir_t ir;
    espiq_item_t it;
    int stream = -1, band = 0;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) {
        const uint8_t *v = it.value;
        if (it.scope == ESPIQ_SCOPE_DEVICE) continue;
        if (it.scope != stream) {
            stream = it.scope;
            band = 0;
            printf("%s\n", stream == ESPIQ_SID_TX ? "TX" : "RX");
        }
        if (it.key == ESPIQ_CAP_FREQ_RANGE && it.len >= 16)
            printf("    band %d: %.3f-%.3f MHz\n", band++, espiq_get_u64(v) / 1e6, espiq_get_u64(v + 8) / 1e6);
        if (it.key == ESPIQ_CAP_PROFILE && it.len >= ESPIQ_PROFILE_LEN) {
            const uint32_t most = espiq_get_u32(v + 15);
            printf("    profile %u: %.3f kSa/s, usable %.1f kHz, formats%s%s%s, ", espiq_get_u16(v),
                   (double)espiq_get_u32(v + 2) / espiq_get_u32(v + 6) / 1e3, espiq_get_u32(v + 10) / 1e3,
                   v[14] & 1 ? " ci16" : "", v[14] & 2 ? " ci8" : "", v[14] & 4 ? " ci10" : "");
            if (most) printf("%s of up to %" PRIu32 " samples\n", stream == ESPIQ_SID_TX ? "loop" : "snapshot", most);
            else printf("continuous\n");
        }
        if (it.key == ESPIQ_CAP_GAIN && it.len >= 17)
            printf("    gain: %.2f..%.2f dB step %.2f, default %.2f%s\n", (int32_t)espiq_get_u32(v) / 100.0,
                   (int32_t)espiq_get_u32(v + 4) / 100.0, (int32_t)espiq_get_u32(v + 8) / 100.0,
                   (int32_t)espiq_get_u32(v + 12) / 100.0, v[16] ? ", AGC" : "");
        if (it.key == ESPIQ_CAP_LEVEL && it.len >= 5)
            printf("    full scale %s: %" PRId32 "\n", format_name(v[0]),
                   (int32_t)espiq_get_u32(v + 1));
    }
    return ir.bad;
}

volatile sig_atomic_t interrupted;
static void on_signal(int s) { (void)s; interrupted = 1; }

static int cmd_reboot(espiq_dev_t *d)
{
    uint16_t st = ESPIQ_ST_OK;
    const int r = espiq_command(d, ESPIQ_OP_REBOOT, NULL, 0, NULL, 64, NULL, &st);
    if (!r && !st) return 0;
    fprintf(stderr, "REBOOT failed: %d, %s\n", r, espiq_status_name(st));
    return 1;
}

static int cmd_ping(espiq_dev_t *d, int count)
{
    double sum = 0, mx = 0;
    int i = 0;
    for (; i < count && !interrupted; i++) {
        struct timespec a, b;
        uint16_t st;
        clock_gettime(CLOCK_MONOTONIC, &a);
        int r = espiq_command(d, ESPIQ_OP_PING, "espiq", 5, NULL, 64, NULL, &st);
        clock_gettime(CLOCK_MONOTONIC, &b);
        if (r) { fprintf(stderr, "PING %d failed: %d\n", i, r); return 1; }
        double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
        sum += ms;
        if (ms > mx) mx = ms;
    }
    if (i) printf("%d pings: mean %.2f ms, max %.2f ms\n", i, sum / i, mx);
    return 0;
}

/* RAW: under WSL2 CLOCK_MONOTONIC can run several percent fast. */
static double seconds_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void count_samples(void *ctx, uint64_t index, const void *samples, uint32_t n)
{
    (void)index;
    (void)samples;
    *(uint64_t *)ctx += n;
}

/* One line of bench: a stream of the given length, with a PING every 200 ms. */
static int bench_stream(espiq_dev_t *d, uint16_t profile, uint8_t format, double seconds)
{
    uint8_t buf[64], out[1024];
    size_t n;
    uint16_t st;
    static uint64_t samples;
    samples = 0;
    espiq_iw_t w;
    espiq_iw_init(&w, buf, sizeof buf);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, ESPIQ_SID_RX); espiq_iw_u16(&w, profile); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, ESPIQ_SID_RX); espiq_iw_u8(&w, format); espiq_iw_end(&w);
    int r = espiq_set(d, buf, w.len, out, sizeof out, &n, &st);
    if (!r && !st) r = espiq_rx_start(d, 0, count_samples, &samples, &st);
    printf("%7u  %-6s", profile, format_name(format));
    if (r || st) { printf("  not started: %d, %s\n", r, espiq_status_name(st)); return 1; }
    const espiq_rx_status_t *q = espiq_rx_status(d);
    double ping = 0;
    r = espiq_rx_poll(d, 200);                      /* the stream settles */
    const uint64_t first = samples;
    const double t0 = seconds_now();
    double t = t0, next = t0;
    while (!r && espiq_rx_active(d) && t - t0 < seconds && !interrupted) {
        r = espiq_rx_poll(d, 20);
        t = seconds_now();
        if (r || t < next) continue;
        next = t + 0.2;
        r = espiq_command(d, ESPIQ_OP_PING, "espiq", 5, NULL, 64, NULL, &st);
        const double now = seconds_now();
        if (now - t > ping) ping = now - t;
        t = now;
    }
    const double rate = t > t0 ? (double)(samples - first) / (t - t0) : 0;
    const bool alive = espiq_rx_active(d);
    /* Always: the next stream needs a device without one. */
    int e = espiq_stop(d, &st);
    if (!e) e = espiq_rx_poll(d, END_MS);
    if (e) interrupted = 1;                         /* it does not answer: no further streams */
    if (!r) r = e;
    printf("  %10.3f  %10.3f  %7.1f  %8llu  %8.1f\n",
           q->rate_den ? (double)q->rate_num / q->rate_den / 1e3 : 0, rate / 1e3,
           rate * espiq_format_unit(format) / espiq_format_step(format) / 1e3, (unsigned long long)q->gaps, ping * 1e3);
    if (r || !alive) fprintf(stderr, "the stream broke off: %d, state %u\n", r, q->state);
    return r || !alive || q->gaps;
}

static int cmd_bench(espiq_dev_t *d, double seconds)
{
    uint8_t items[1024];
    size_t n;
    const int r = espiq_get_info(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "GET_INFO failed: %d\n", r); return 1; }
    if (cmd_ping(d, 50)) return 1;
    printf("profile  format        kSa/s    received     kB/s      gaps   ping ms\n");
    int bad = 0;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (!interrupted && espiq_ir_next(&ir, &it)) {
        const uint8_t *v = it.value;
        if (it.key != ESPIQ_CAP_PROFILE || it.scope != ESPIQ_SID_RX || it.len < ESPIQ_PROFILE_LEN) continue;
        if (espiq_get_u32(v + 15)) continue;               /* a snapshot */
        for (uint8_t f = ESPIQ_FMT_CI16; f <= ESPIQ_FMT_CI10; f++)
            if (v[14] & (1u << f)) bad |= bench_stream(d, espiq_get_u16(v), f, seconds);
    }
    return bad;
}

/* ci10 is ci16 in the file. */
typedef struct { FILE *f; uint64_t written; size_t bytes; bool ten, failed; } sink_t;

static void on_samples(void *ctx, uint64_t index, const void *samples, uint32_t n)
{
    static const uint8_t zeros[4];
    sink_t *s = ctx;
    if (!s->f) return;
    for (; s->written < index; s->written++) s->failed |= fwrite(zeros, s->bytes, 1, s->f) != 1;
    if (s->ten) {
        int16_t wide[2 * 1024];
        const uint8_t *in = samples;
        for (uint32_t k; n; n -= k, in += espiq_format_bytes(ESPIQ_FMT_CI10, k)) {
            k = n < 1024 ? n : 1024;
            espiq_ci10_unpack(in, k, wide);
            s->failed |= fwrite(wide, s->bytes, k, s->f) != k;
            s->written += k;
        }
        return;
    }
    s->failed |= fwrite(samples, s->bytes, n, s->f) != n;
    s->written += n;
}

/* ppm: error of the crystal, NAN = leave the device's setting. FREQ_CORR counts the other way round. */
void put_correction(espiq_iw_t *w, double ppm)
{
    if (isnan(ppm)) return;
    espiq_iw_begin(w, ESPIQ_KEY_FREQ_CORR, ESPIQ_SCOPE_DEVICE);
    espiq_iw_i32(w, (int32_t)lround(-1000 * ppm));
    espiq_iw_end(w);
}

static int cmd_rx(espiq_dev_t *d, int argc, char **argv)
{
    long profile = -1;
    unsigned long long count = 0, hz = 0;
    double gain = -1, ppm = NAN;
    int format = -1;
    const char *path = NULL;
    for (int i = 0; i < argc; i += 2) {
        const char *o = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!v) { fprintf(stderr, "%s needs a value\n", o); return 2; }
        if (!strcmp(o, "-P")) profile = atol(v);
        else if (!strcmp(o, "-n")) count = strtoull(v, NULL, 0);
        else if (!strcmp(o, "-f")) hz = (unsigned long long)strtod(v, NULL);
        else if (!strcmp(o, "-g")) gain = atof(v);
        else if (!strcmp(o, "-c")) ppm = atof(v);
        else if (!strcmp(o, "-o")) path = v;
        else if (!strcmp(o, "-F") && format_of(v) >= 0) format = format_of(v);
        else { fprintf(stderr, "bad option %s %s\n", o, v); return 2; }
    }
    if (profile < 0) { fprintf(stderr, "rx needs -P\n"); return 2; }

    uint8_t items[1024], buf[128];
    size_t n;
    uint16_t st;
    espiq_iw_t w;
    espiq_iw_init(&w, buf, sizeof buf);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, 0); espiq_iw_u16(&w, (uint16_t)profile); espiq_iw_end(&w);
    if (hz) { espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, hz); espiq_iw_end(&w); }
    if (gain >= 0) { espiq_iw_begin(&w, ESPIQ_KEY_GAIN, 0); espiq_iw_i32(&w, (int32_t)(gain * 100)); espiq_iw_end(&w); }
    if (gain >= 0) { espiq_iw_begin(&w, ESPIQ_KEY_GAIN_MODE, 0); espiq_iw_u8(&w, 0); espiq_iw_end(&w); }
    if (format >= 0) { espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, 0); espiq_iw_u8(&w, (uint8_t)format); espiq_iw_end(&w); }
    put_correction(&w, ppm);
    int r = espiq_set(d, buf, w.len, items, sizeof items, &n, &st);
    if (r || st) { fprintf(stderr, "SET failed: %d, %s\n", r, espiq_status_name(st)); return 1; }
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it))
        if (it.key == ESPIQ_KEY_FORMAT && it.scope == ESPIQ_SID_RX) format = it.value[0];

    sink_t s = {.f = path ? fopen(path, "wb") : NULL, .bytes = format == ESPIQ_FMT_CI8 ? 2 : 4,
                .ten = format == ESPIQ_FMT_CI10};
    if (path && !s.f) { perror(path); return 1; }
    r = espiq_rx_start(d, count, on_samples, &s, &st);
    if (r || st) fprintf(stderr, "START failed: %d, %s\n", r, espiq_status_name(st));
    const espiq_rx_status_t *q = espiq_rx_status(d);
    int silent = 0;
    while (!r && !st && espiq_rx_active(d) && silent < 5 && !interrupted && !s.failed) {
        uint64_t before = q->next;
        r = espiq_rx_poll(d, 200);
        silent = q->next == before ? silent + 1 : 0;
    }
    if (interrupted && espiq_rx_active(d)) {
        espiq_stop(d, &st);
        espiq_rx_poll(d, END_MS);   /* what was still queued, then the final report */
    }
    if (s.f && fclose(s.f)) s.failed = true;
    if (r || st) return 1;
    /* The device's messages about the stream come before this answer. */
    uint16_t answer;
    espiq_command(d, ESPIQ_OP_PING, "espiq", 5, NULL, 64, NULL, &answer);
    printf("%llu samples at %.6f MSa/s, %.6f MHz, gain %.2f, gaps %llu, bad frames %u, state %u\n",
           (unsigned long long)q->received, (double)q->rate_num / q->rate_den / 1e6, q->freq_hz / 1e6,
           q->gain_cdb / 100.0, (unsigned long long)q->gaps, q->bad_frames, q->state);
    if (s.failed) { fprintf(stderr, "writing %s failed\n", path); return 1; }
    const bool complete = interrupted ? q->state == ESPIQ_STATE_IDLE
                                      : q->state == ESPIQ_STATE_ENDED && q->received == count;
    return complete && !q->gaps && !q->bad_frames ? 0 : 1;
}

/* The next samples of a file or a pipe into buf, 0 at its end. Returns less than cap when the source pauses, and keeps
 * a running stream alive while there is nothing. */
static size_t read_samples(espiq_dev_t *d, int fd, uint8_t *buf, size_t cap, size_t bytes)
{
    size_t n = 0;
    while (n < cap && !interrupted) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        const int ready = poll(&p, 1, 20);
        if (ready <= 0) {
            if (n && n % bytes == 0) break;
            if (d && espiq_tx_status(d)->sent && (espiq_tx_poll(d, 0) || !espiq_tx_active(d))) break;
            continue;
        }
        const ssize_t k = read(fd, buf + n, cap - n);
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (k <= 0) break;
        n += (size_t)k;
    }
    return n / bytes;
}

static int cmd_tx(espiq_dev_t *d, int argc, char **argv)
{
    long profile = -1;
    unsigned long long hz = 0;
    double level = 0, ppm = NAN;
    int format = -1;
    const char *path = NULL;
    espiq_tx_start_t start = {0};
    for (int i = 0; i < argc; i += 2) {
        const char *o = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!v) { fprintf(stderr, "%s needs a value\n", o); return 2; }
        if (!strcmp(o, "-P")) profile = atol(v);
        else if (!strcmp(o, "-f")) hz = (unsigned long long)strtod(v, NULL);
        else if (!strcmp(o, "-l")) level = atof(v);
        else if (!strcmp(o, "-c")) ppm = atof(v);
        else if (!strcmp(o, "-r")) start.repeat = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(o, "-i")) path = v;
        else if (!strcmp(o, "-F") && format_of(v) >= 0) format = format_of(v);
        else { fprintf(stderr, "bad option %s %s\n", o, v); return 2; }
    }
    if (profile < 0 || !path) { fprintf(stderr, "tx needs -P and -i\n"); return 2; }
    FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    if (!f) { perror(path); return 1; }

    static _Alignas(4) uint8_t items[1024], buf[65536];
    size_t n;
    uint16_t st;
    int r = espiq_get_info(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "GET_INFO failed: %d\n", r); return 1; }
    bool loop = false;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it))
        if (it.key == ESPIQ_CAP_PROFILE && it.scope == ESPIQ_SID_TX && it.len >= ESPIQ_PROFILE_LEN &&
            espiq_get_u16(it.value) == profile)
            loop = espiq_get_u32(it.value + 15) != 0;

    const uint8_t scope = ESPIQ_SID_TX;
    espiq_iw_t w;
    espiq_iw_init(&w, buf, 128);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, scope); espiq_iw_u16(&w, (uint16_t)profile); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_GAIN, scope); espiq_iw_i32(&w, (int32_t)(level * 100)); espiq_iw_end(&w);
    if (hz) { espiq_iw_begin(&w, ESPIQ_KEY_FREQ, scope); espiq_iw_u64(&w, hz); espiq_iw_end(&w); }
    if (format >= 0) {
        espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, scope);
        espiq_iw_u8(&w, (uint8_t)format);
        espiq_iw_end(&w);
    }
    put_correction(&w, ppm);
    r = espiq_set(d, buf, w.len, items, sizeof items, &n, &st);
    if (r || st) { fprintf(stderr, "SET failed: %d, %s\n", r, espiq_status_name(st)); return 1; }
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it))
        if (it.key == ESPIQ_KEY_FORMAT && it.scope == scope) format = it.value[0];
    const size_t bytes = format == ESPIQ_FMT_CI8 ? 2 : 4;      /* in the file: ci10 is ci16 there */
    const size_t step = espiq_format_step((uint8_t)format);
    static uint8_t packed[sizeof buf];

    const uint32_t frame = espiq_tx_frame_samples(d, (uint8_t)format);
    const uint32_t most = espiq_format_samples((uint8_t)format, sizeof buf / 4);
    const size_t piece = (most - most % frame) * bytes;
    size_t have = 0;
    if (loop) {                                      /* its length is needed at the start */
        have = fread(buf, bytes, sizeof buf / bytes, f);
        start.count = have;
    } else {
        const off_t end = f != stdin ? lseek(fileno(f), 0, SEEK_END) : 0;
        if (end > 0) {
            start.count = (uint64_t)end / bytes / step * step;     /* the device ends the stream by itself */
            lseek(fileno(f), 0, SEEK_SET);
        }
        have = read_samples(d, fileno(f), buf, piece, bytes * step) * step;     /* the source may need a while */
    }
    r = espiq_tx_start(d, &start, &st);
    if (r || st) { fprintf(stderr, "START failed: %d, %s\n", r, espiq_status_name(st)); return 1; }
    const espiq_tx_status_t *q = espiq_tx_status(d);
    size_t at = 0;
    unsigned long long total = 0;
    bool eof = loop || !have;
    int loads = 1;
    double t_eof = 0;
    while (!r && espiq_tx_active(d) && !interrupted) {
        if (at == have && !eof) {
            at = 0;
            have = read_samples(d, fileno(f), buf, piece, bytes * step) * step;
            eof = have == 0;
        }
        if (at < have) {
            const uint8_t *p = buf + at * bytes;
            if (format == ESPIQ_FMT_CI10) {
                espiq_ci10_pack((const int16_t *)(const void *)p, (uint32_t)(have - at), packed);
                p = packed;
            }
            const long k = espiq_tx_write(d, p, (uint32_t)(have - at), 1000);
            if (k < 0) r = (int)k;
            else { at += (size_t)k; total += (unsigned long long)k; }
        } else {
            r = espiq_tx_poll(d, loop ? 100 : 5);
            if (loop && !start.repeat && q->state == ESPIQ_STATE_RUNNING && q->lost && loads < LOOP_TRIES) {
                loads++;                             /* it plays with a hole: load it again */
                r = espiq_stop(d, &st);
                if (!r) r = espiq_tx_poll(d, END_MS);
                if (!r) r = espiq_tx_start(d, &start, &st);
                if (!r && st) r = ESPIQ_E_PROTO;
                at = 0;
                total = 0;
                continue;
            }
            if (!t_eof) t_eof = seconds_now();
            if (!loop && q->play >= q->sent) break;  /* everything was played */
            /* the last samples may still be in a bridge */
            if (!loop && q->state == ESPIQ_STATE_PREBUF && seconds_now() - t_eof > 1) {
                fprintf(stderr, "the file is shorter than the device's buffer (%llu samples)\n",
                        (unsigned long long)q->credit);
                break;
            }
        }
    }
    const unsigned long long underrun = q->underrun, lost = q->lost;
    if (espiq_tx_active(d)) {
        espiq_stop(d, &st);
        espiq_tx_poll(d, END_MS);
    }
    /* The device's messages about the stream come before this answer. */
    espiq_command(d, ESPIQ_OP_PING, "espiq", 5, NULL, 64, NULL, &st);
    if (f != stdin) fclose(f);
    printf("%llu samples sent, play %llu, underrun %llu, lost %llu, state %u\n", total,
           (unsigned long long)q->play, underrun, lost, q->state);
    if (r) fprintf(stderr, "transfer failed: %d\n", r);
    return r || lost || (start.count && underrun) ||
           (q->state != ESPIQ_STATE_IDLE && q->state != ESPIQ_STATE_ENDED);
}

static void on_log(void *ctx, uint8_t level, const char *text)
{
    (void)ctx;
    fprintf(stderr, "[log %u] %s\n", level, text);
}

int main(int argc, char **argv)
{
    const char *port = NULL;
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-p")) { port = argv[i + 1]; i += 2; }
    if (i >= argc) {
        fprintf(stderr, "usage: espiq [-p PORT] info | caps | ping [count] | bench [seconds] | reboot\n"
                        "       espiq [-p PORT] rx -P PROFILE [-n COUNT] [-f HZ] [-g DB] [-c PPM] [-F FORMAT] [-o FILE]\n"
                        "       espiq [-p PORT] tx -P PROFILE -i FILE [-f HZ] [-l DB] [-c PPM] [-r REPEAT] [-F FORMAT]\n"
                        "       espiq [-p PORT] sweep [-f START:STOP] [-w HZ] [-g DB] [-c PPM] [-N SWEEPS] [-a BLOCKS]"
                        " [-P PROFILE] [-o FILE]\n"
                        "FORMAT: ci16, ci8, or ci10, which only goes over USB: its files have ci16.\n"
                        "PORT: a path, for a UART also path:baud. Without -p known USB ports are searched.\n");
        return 2;
    }
    /* However the program ends, it has to reach espiq_close(). */
    const struct sigaction stop = {.sa_handler = on_signal};      /* no SA_RESTART: a blocked read ends too */
    sigaction(SIGINT, &stop, NULL);
    sigaction(SIGTERM, &stop, NULL);
    struct sigaction hup;
    sigaction(SIGHUP, NULL, &hup);
    if (hup.sa_handler != SIG_IGN) sigaction(SIGHUP, &stop, NULL);    /* the terminal was closed; not with nohup */
    signal(SIGPIPE, SIG_IGN);
    espiq_dev_t *d;
    int r = espiq_open(&d, port);
    if (r == ESPIQ_E_BUSY) { fprintf(stderr, "the ESPIQ device is in use by another program\n"); return 1; }
    if (r == ESPIQ_E_BAUD) { fprintf(stderr, "%s: the port cannot do this baud rate\n", port); return 1; }
    if (r) { fprintf(stderr, "no ESPIQ device found (%d)\n", r); return 1; }
    espiq_set_log_handler(d, on_log, NULL);
    int rc;
    if (!strcmp(argv[i], "info")) rc = cmd_info(d);
    else if (!strcmp(argv[i], "caps")) rc = cmd_caps(d);
    else if (!strcmp(argv[i], "ping")) rc = cmd_ping(d, i + 1 < argc ? atoi(argv[i + 1]) : 100);
    else if (!strcmp(argv[i], "bench")) rc = cmd_bench(d, i + 1 < argc ? atof(argv[i + 1]) : 5);
    else if (!strcmp(argv[i], "reboot")) rc = cmd_reboot(d);
    else if (!strcmp(argv[i], "rx")) rc = cmd_rx(d, argc - i - 1, argv + i + 1);
    else if (!strcmp(argv[i], "tx")) rc = cmd_tx(d, argc - i - 1, argv + i + 1);
    else if (!strcmp(argv[i], "sweep")) rc = cmd_sweep(d, argc - i - 1, argv + i + 1);
    else { fprintf(stderr, "unknown command %s\n", argv[i]); rc = 2; }
    espiq_close(d);
    return rc;
}
