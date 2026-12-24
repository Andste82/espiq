/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq: command line tool (PLAN.md 8).
 *   espiq [-p PORT] info | caps | ping [count] | bench [seconds]
 *   espiq [-p PORT] rx -P PROFILE [-n COUNT] [-f HZ] [-g DB] [-c PPM] [-F ci16|ci8] [-o FILE]
 *   espiq [-p PORT] tx -P PROFILE -i FILE [-f HZ] [-l DB] [-c PPM] [-r REPEAT] [-F ci16|ci8]
 *   espiq [-p PORT] sweep [-f START:STOP] [-w HZ] [-g DB] [-c PPM] [-N SWEEPS] [-a BLOCKS] [-P PROFILE]
 *         [-o FILE]
 * PORT is a path, for a UART also path:baud; without -p the ports of known USB ids are searched.
 * bench receives with every continuous profile and format in turn (default: 5 s each) and shows what arrives.
 * Without -n a continuous profile runs until Ctrl-C. rx writes interleaved I/Q in the chosen
 * format; missing samples are written as zeros, so time stays right. tx sends a file of the same form (- is the
 * standard input); -l lowers the level (0 = full), -r repeats a loop profile (default: until Ctrl-C).
 * sweep shows a span wider than one profile, as lines like those of hackrf_sweep: -f in MHz (default: the whole band),
 * -w widest bin (default 100000), -a spectra averaged per step (default 4), without -N until Ctrl-C.
 * -c corrects the crystal of the device: its error in ppm, positive if it is fast, as in other SDR programs. The device
 * keeps the value until it restarts or gets another one.
 */
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "espiq/espiq.h"
#include "espiq/items.h"
#include "sweep.h"

/* The end of a stream comes behind all samples the device still holds: up to 0.9 s on a UART at 921600 baud. */
#define END_MS 2000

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
        case ESPIQ_INFO_PROTO: printf("  %-16s %u.%u\n", "protocol", v[0], v[1]); break;
        case ESPIQ_INFO_CHIP: {
            uint16_t id = espiq_get_u16(v), rev = espiq_get_u16(v + 2);
            printf("  %-16s %s (id %u), revision v%u.%u\n", "chip", chip_name(id), id, rev / 100, rev % 100);
            break;
        }
        case ESPIQ_INFO_FW: print_str("firmware", &it); break;
        case ESPIQ_INFO_BUILD: print_str("build", &it); break;
        case ESPIQ_INFO_SERIAL: print_str("serial", &it); break;
        case ESPIQ_INFO_REF_CLOCK: printf("  %-16s %.3f MHz\n", "reference", espiq_get_u32(v) / 1e6); break;
        case ESPIQ_INFO_MAX_PAYLOAD: printf("  %-16s %u bytes\n", "max payload", espiq_get_u16(v)); break;
        case ESPIQ_INFO_TRANSPORT: {
            static const char *tp[] = {"USB CDC", "USB vendor FS", "USB vendor HS", "UART", "UDP"};
            printf("  %-16s %s", "transport", v[0] < 5 ? tp[v[0]] : "?");
            if (v[0] == ESPIQ_TP_UART && it.len >= 5) printf(", %" PRIu32 " baud", espiq_get_u32(v + 1));
            printf("\n");
            break;
        }
        case ESPIQ_INFO_FLAGS: printf("  %-16s 0x%08" PRIx32 "\n", "flags", espiq_get_u32(v)); break;
        case ESPIQ_INFO_BOOT_ID: printf("  %-16s %08" PRIx32 "\n", "boot id", espiq_get_u32(v)); break;
        default: printf("  key 0x%04x (%u bytes)\n", it.key, it.len); break;
        }
    }
    return 0;
}

static void print_profile(const uint8_t *v, size_t len)
{
    if (len < ESPIQ_PROFILE_FIXED_LEN) { printf("    profile: short item\n"); return; }
    uint32_t num = espiq_get_u32(v + 2), den = espiq_get_u32(v + 6), flags = espiq_get_u16(v + 16);
    const char *mode = flags & ESPIQ_PF_CONTINUOUS ? "continuous" : flags & ESPIQ_PF_SNAPSHOT ? "snapshot"
                     : flags & ESPIQ_PF_LOOP ? "loop" : "?";
    printf("    profile %u: %.3f kSa/s, usable %.1f kHz, alias rejection %.1f dB, %s%s, formats%s%s, frame %u, load %.1f %%, bands 0x%x\n",
           espiq_get_u16(v), (double)num / den / 1e3, espiq_get_u32(v + 10) / 1e3, espiq_get_u16(v + 14) / 100.0, mode,
           flags & ESPIQ_PF_EXPERIMENTAL ? " (experimental)" : "", v[18] & 1 ? " ci16" : "", v[18] & 2 ? " ci8" : "",
           espiq_get_u16(v + 20), espiq_get_u16(v + 40) / 10.0, espiq_get_u16(v + 42));
    printf("      \"%.*s\"\n", (int)(len - ESPIQ_PROFILE_FIXED_LEN), (const char *)v + ESPIQ_PROFILE_FIXED_LEN);
}

static int cmd_caps(espiq_dev_t *d)
{
    static uint8_t items[65536];
    size_t n;
    int r = espiq_get_caps(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "GET_CAPS failed: %d\n", r); return 1; }
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    int last_scope = -1, band = 0;
    while (espiq_ir_next(&ir, &it)) {
        const uint8_t *v = it.value;
        if (it.scope != last_scope) {
            if (it.scope == ESPIQ_SCOPE_DEVICE) printf("device\n");
            last_scope = it.scope;
            band = 0;
        }
        switch (it.key) {
        case ESPIQ_CAP_STREAM: printf("stream %u: %s \"%.*s\"\n", it.scope, v[0] ? "TX" : "RX", it.len - 1, (const char *)v + 1); break;
        case ESPIQ_CAP_FREQ_RANGE:
            printf("    band %d: %.3f-%.3f MHz, default %.3f MHz, step %" PRIu32 " Hz%s\n", band++,
                   espiq_get_u64(v) / 1e6, espiq_get_u64(v + 8) / 1e6, espiq_get_u64(v + 16) / 1e6, espiq_get_u32(v + 24),
                   v[28] ? ", verified" : "");
            break;
        case ESPIQ_CAP_PROFILE: print_profile(v, it.len); break;
        case ESPIQ_CAP_GAIN: {
            static const char *k[] = {"calibrated dB", "approx. dB", "relative"};
            printf("    gain (band %s): %.2f..%.2f dB step %.2f, default %.2f, %s\n", v[0] == 0xFF ? "all" : "n",
                   (int32_t)espiq_get_u32(v + 1) / 100.0, (int32_t)espiq_get_u32(v + 5) / 100.0,
                   (int32_t)espiq_get_u32(v + 9) / 100.0, (int32_t)espiq_get_u32(v + 13) / 100.0, v[17] < 3 ? k[v[17]] : "?");
            break;
        }
        case ESPIQ_CAP_LIVE_KEYS: printf("    live key 0x%04x\n", espiq_get_u16(v)); break;
        case ESPIQ_CAP_AGC: printf("    AGC: %s\n", v[0] & 1 ? "available" : "no"); break;
        case ESPIQ_CAP_TUNE_TIME: printf("    tune time %" PRIu32 " us, band change %" PRIu32 " us\n", espiq_get_u32(v), espiq_get_u32(v + 4)); break;
        case ESPIQ_CAP_LEVEL: printf("    full scale format %u: %" PRId32 "\n", v[1], (int32_t)espiq_get_u32(v + 2)); break;
        case ESPIQ_CAP_CORR: printf("    corrections: dc modes 0x%x, iq modes 0x%x, calibrate 0x%x\n", v[0], v[1], v[2]); break;
        case ESPIQ_CAP_DUPLEX: printf("    %s duplex\n", v[0] ? "full" : "half"); break;
        case ESPIQ_CAP_THROUGHPUT:
            printf("    throughput up %.0f kB/s, down %.0f kB/s\n", espiq_get_u32(v) / 1e3, espiq_get_u32(v + 4) / 1e3);
            break;
        default: printf("    key 0x%04x (%u bytes)\n", it.key, it.len); break;
        }
    }
    if (ir.bad) { fprintf(stderr, "truncated capability list\n"); return 1; }
    return 0;
}

static int cmd_ping(espiq_dev_t *d, int count)
{
    double sum = 0, mx = 0;
    for (int i = 0; i < count; i++) {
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
    printf("%d pings: mean %.2f ms, max %.2f ms\n", count, sum / count, mx);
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
static int bench_stream(espiq_dev_t *d, uint8_t sid, uint16_t profile, uint8_t format, double seconds)
{
    uint8_t buf[64], out[1024];
    size_t n;
    uint16_t st;
    uint64_t samples = 0;
    espiq_iw_t w;
    espiq_iw_init(&w, buf, sizeof buf);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, sid); espiq_iw_u16(&w, profile); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, sid); espiq_iw_u8(&w, format); espiq_iw_end(&w);
    int r = espiq_set(d, 0, buf, w.len, out, sizeof out, &n, &st);
    if (!r && !st) r = espiq_rx_start(d, sid, 0, count_samples, &samples, &st);
    printf("%7u  %-6s", profile, format == ESPIQ_FMT_CI8 ? "ci8" : "ci16");
    if (r || st) { printf("  not started: %d, %s\n", r, espiq_status_name(st)); return 1; }
    const espiq_rx_status_t *q = espiq_rx_status(d);
    double ping = 0;
    r = espiq_rx_poll(d, 200);                      /* the stream settles */
    const uint64_t first = samples;
    const double t0 = seconds_now();
    double t = t0, next = t0;
    while (!r && espiq_rx_active(d) && t - t0 < seconds) {
        r = espiq_rx_poll(d, 20);
        t = seconds_now();
        if (r || t < next) continue;
        next = t + 0.2;
        r = espiq_command(d, ESPIQ_OP_PING, "espiq", 5, NULL, 64, NULL, &st);
        const double now = seconds_now();
        if (now - t > ping) ping = now - t;
        t = now;
    }
    const double rate = (double)(samples - first) / (t - t0);
    const bool alive = espiq_rx_active(d);
    if (!r) r = espiq_rx_stop(d, sid, &st);
    if (!r) r = espiq_rx_poll(d, END_MS);
    printf("  %10.3f  %10.3f  %7.1f  %8llu  %8llu  %7llu  %8.1f\n",
           q->rate_den ? (double)q->rate_num / q->rate_den / 1e3 : 0, rate / 1e3,
           rate * (format == ESPIQ_FMT_CI8 ? 2 : 4) / 1e3, (unsigned long long)q->gaps, (unsigned long long)q->dropped,
           (unsigned long long)q->missed, ping * 1e3);
    if (r || !alive) fprintf(stderr, "the stream broke off: %d, state %u\n", r, q->state);
    return r || !alive || q->gaps || q->missed;
}

static int cmd_bench(espiq_dev_t *d, double seconds)
{
    static uint8_t items[65536];
    size_t n;
    uint16_t st;
    int r = espiq_get_info(d, items, sizeof items, &n);
    if (!r) r = espiq_get_caps(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "no capabilities: %d\n", r); return 1; }
    for (uint8_t s = 0; s < 2; s++) espiq_rx_stop(d, s, &st);     /* whatever an earlier host left running */
    if (cmd_ping(d, 50)) return 1;
    printf("profile  format        kSa/s    received     kB/s      gaps   dropped   missed   ping ms\n");
    int sid = -1, bad = 0;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) {
        const uint8_t *v = it.value;
        if (it.key == ESPIQ_CAP_STREAM && it.len >= 1 && v[0] == 0 && sid < 0) sid = it.scope;
        if (it.key != ESPIQ_CAP_PROFILE || it.scope != sid || it.len < ESPIQ_PROFILE_FIXED_LEN) continue;
        if (!(espiq_get_u16(v + 16) & ESPIQ_PF_CONTINUOUS)) continue;
        for (uint8_t f = ESPIQ_FMT_CI16; f <= ESPIQ_FMT_CI8; f++)
            if (v[18] & (1u << f)) bad |= bench_stream(d, (uint8_t)sid, espiq_get_u16(v), f, seconds);
    }
    return bad;
}

typedef struct { FILE *f; uint64_t written; size_t bytes; bool failed; } sink_t;

static void on_samples(void *ctx, uint64_t index, const void *samples, uint32_t n)
{
    static const uint8_t zeros[4];
    sink_t *s = ctx;
    if (!s->f) return;
    for (; s->written < index; s->written++) s->failed |= fwrite(zeros, s->bytes, 1, s->f) != 1;
    s->failed |= fwrite(samples, s->bytes, n, s->f) != n;
    s->written += n;
}

static volatile sig_atomic_t interrupted;
static void on_sigint(int s) { (void)s; interrupted = 1; }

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
        else if (!strcmp(o, "-F") && !strcmp(v, "ci16")) format = ESPIQ_FMT_CI16;
        else if (!strcmp(o, "-F") && !strcmp(v, "ci8")) format = ESPIQ_FMT_CI8;
        else { fprintf(stderr, "bad option %s %s\n", o, v); return 2; }
    }
    if (profile < 0) { fprintf(stderr, "rx needs -P\n"); return 2; }

    uint8_t items[1024], buf[128];
    size_t n;
    uint16_t st;
    int r = espiq_get_info(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "GET_INFO failed: %d\n", r); return 1; }
    espiq_rx_stop(d, 0, &st);                       /* whatever an earlier host left running (PROTOCOL.md 2.3) */

    espiq_iw_t w;
    espiq_iw_init(&w, buf, sizeof buf);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, 0); espiq_iw_u16(&w, (uint16_t)profile); espiq_iw_end(&w);
    if (hz) { espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0); espiq_iw_u64(&w, hz); espiq_iw_end(&w); }
    if (gain >= 0) { espiq_iw_begin(&w, ESPIQ_KEY_GAIN, 0); espiq_iw_i32(&w, (int32_t)(gain * 100)); espiq_iw_end(&w); }
    if (format >= 0) { espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, 0); espiq_iw_u8(&w, (uint8_t)format); espiq_iw_end(&w); }
    put_correction(&w, ppm);
    r = espiq_set(d, 0, buf, w.len, items, sizeof items, &n, &st);
    if (r || st) { fprintf(stderr, "SET failed: %d, %s\n", r, espiq_status_name(st)); return 1; }
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) if (it.key == ESPIQ_KEY_FORMAT) format = it.value[0];

    sink_t s = {.f = path ? fopen(path, "wb") : NULL, .bytes = format == ESPIQ_FMT_CI8 ? 2 : 4};
    if (path && !s.f) { perror(path); return 1; }
    r = espiq_rx_start(d, 0, count, on_samples, &s, &st);
    if (r || st) fprintf(stderr, "STREAM_START failed: %d, %s\n", r, espiq_status_name(st));
    const espiq_rx_status_t *q = espiq_rx_status(d);
    int silent = 0;
    signal(SIGINT, on_sigint);
    while (!r && !st && espiq_rx_active(d) && silent < 5 && !interrupted) {
        uint64_t before = q->next;
        r = espiq_rx_poll(d, 200);
        silent = q->next == before ? silent + 1 : 0;
    }
    if (interrupted && espiq_rx_active(d)) {
        espiq_rx_stop(d, 0, &st);
        espiq_rx_poll(d, END_MS);   /* what was still queued, then the final report */
    }
    if (s.f && fclose(s.f)) s.failed = true;
    if (r || st) return 1;
    printf("%llu samples at %.6f MSa/s, %.6f MHz, gain %.2f, gaps %llu, dropped %llu, bad frames %u, state %u\n",
           (unsigned long long)q->received, (double)q->rate_num / q->rate_den / 1e6, q->freq_hz / 1e6,
           q->gain_cdb / 100.0, (unsigned long long)q->gaps, (unsigned long long)q->dropped, q->bad_frames, q->state);
    if (s.failed) { fprintf(stderr, "writing %s failed\n", path); return 1; }
    const bool complete = interrupted ? q->state == ESPIQ_STATE_IDLE
                                      : q->state == ESPIQ_STATE_ENDED && q->received == count;
    return complete && !q->gaps && !q->bad_frames ? 0 : 1;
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
        else if (!strcmp(o, "-F") && !strcmp(v, "ci16")) format = ESPIQ_FMT_CI16;
        else if (!strcmp(o, "-F") && !strcmp(v, "ci8")) format = ESPIQ_FMT_CI8;
        else { fprintf(stderr, "bad option %s %s\n", o, v); return 2; }
    }
    if (profile < 0 || !path) { fprintf(stderr, "tx needs -P and -i\n"); return 2; }
    FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    if (!f) { perror(path); return 1; }

    static uint8_t items[65536], buf[65536];
    size_t n;
    uint16_t st;
    int r = espiq_get_info(d, items, sizeof items, &n);
    if (!r) r = espiq_get_caps(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "no capabilities: %d\n", r); return 1; }
    int sid = -1;
    bool loop = false;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) {
        if (it.key == ESPIQ_CAP_STREAM && it.len >= 1 && it.value[0] == 1 && sid < 0) sid = it.scope;
        if (it.key == ESPIQ_CAP_PROFILE && it.scope == sid && espiq_get_u16(it.value) == profile)
            loop = espiq_get_u16(it.value + 16) & ESPIQ_PF_LOOP;
    }
    if (sid < 0) { fprintf(stderr, "the device cannot transmit\n"); return 1; }
    for (uint8_t s = 0; s < 2; s++) espiq_rx_stop(d, s, &st);     /* whatever an earlier host left running */

    const uint8_t scope = (uint8_t)sid;
    espiq_iw_t w;
    espiq_iw_init(&w, buf, 128);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, scope); espiq_iw_u16(&w, (uint16_t)profile); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_DIG_GAIN, scope); espiq_iw_i32(&w, (int32_t)(level * 100)); espiq_iw_end(&w);
    if (hz) { espiq_iw_begin(&w, ESPIQ_KEY_FREQ, scope); espiq_iw_u64(&w, hz); espiq_iw_end(&w); }
    if (format >= 0) {
        espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, scope);
        espiq_iw_u8(&w, (uint8_t)format);
        espiq_iw_end(&w);
    }
    put_correction(&w, ppm);
    r = espiq_set(d, 0, buf, w.len, items, sizeof items, &n, &st);
    if (r || st) { fprintf(stderr, "SET failed: %d, %s\n", r, espiq_status_name(st)); return 1; }
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) if (it.key == ESPIQ_KEY_FORMAT) format = it.value[0];
    const size_t bytes = format == ESPIQ_FMT_CI8 ? 2 : 4;

    size_t have = 0;
    if (loop) {                                      /* its length is needed at the start */
        have = fread(buf, bytes, sizeof buf / bytes, f);
        start.count = have;
    } else if (f != stdin && fseek(f, 0, SEEK_END) == 0) {
        start.count = (uint64_t)ftell(f) / bytes;    /* the device ends the stream by itself */
        rewind(f);
    }
    r = espiq_tx_start(d, scope, &start, &st);
    if (r || st) { fprintf(stderr, "STREAM_START failed: %d, %s\n", r, espiq_status_name(st)); return 1; }
    const espiq_tx_status_t *q = espiq_tx_status(d);
    signal(SIGINT, on_sigint);
    size_t at = 0;
    unsigned long long total = 0;
    bool eof = loop;
    double t_eof = 0;
    while (!r && espiq_tx_active(d) && !interrupted) {
        if (at == have && !eof) {
            at = 0;
            have = fread(buf, bytes, sizeof buf / 4 / bytes, f);
            eof = have == 0;
        }
        if (at < have) {
            const long k = espiq_tx_write(d, buf + at * bytes, (uint32_t)(have - at), 1000);
            if (k < 0) r = (int)k;
            else { at += (size_t)k; total += (unsigned long long)k; }
        } else {
            r = espiq_tx_poll(d, loop ? 100 : 5);
            if (!t_eof) t_eof = seconds_now();
            if (!loop && q->play >= q->sent) break;  /* everything was played */
            /* The last samples may still be in a bridge: they count when the device has reported them. */
            if (!loop && q->state == ESPIQ_STATE_PREBUF &&
                seconds_now() - t_eof > (q->contig >= q->sent ? 0.2 : 1)) {
                fprintf(stderr, "the file is shorter than the device's buffer (%llu samples)\n",
                        (unsigned long long)q->credit);
                break;
            }
        }
    }
    const unsigned long long underrun = q->underrun, lost = q->lost, discarded = q->discarded;
    if (espiq_tx_active(d)) {
        espiq_tx_stop(d, scope, &st);
        espiq_tx_poll(d, END_MS);
    }
    if (f != stdin) fclose(f);
    printf("%llu samples sent, play %llu, underrun %llu, lost %llu, discarded %llu, state %u\n", total,
           (unsigned long long)q->play, underrun, lost, discarded, q->state);
    if (r) fprintf(stderr, "transfer failed: %d\n", r);
    return r || lost || discarded || (start.count && underrun) ||
           (q->state != ESPIQ_STATE_IDLE && q->state != ESPIQ_STATE_ENDED);
}

static void on_event(void *ctx, const uint8_t *p, size_t n)
{
    (void)ctx;
    if (n >= 2 && espiq_get_u16(p) == ESPIQ_EVT_LOG && n >= 3)
        fprintf(stderr, "[log %u] %.*s\n", p[2], (int)(n - 3), (const char *)p + 3);
}

int main(int argc, char **argv)
{
    const char *port = NULL;
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-p")) { port = argv[i + 1]; i += 2; }
    if (i >= argc) {
        fprintf(stderr, "usage: espiq [-p PORT] info | caps | ping [count] | bench [seconds]\n"
                        "       espiq [-p PORT] rx -P PROFILE [-n COUNT] [-f HZ] [-g DB] [-c PPM] [-F ci16|ci8] [-o FILE]\n"
                        "       espiq [-p PORT] tx -P PROFILE -i FILE [-f HZ] [-l DB] [-c PPM] [-r REPEAT] [-F ci16|ci8]\n"
                        "       espiq [-p PORT] sweep [-f START:STOP] [-w HZ] [-g DB] [-c PPM] [-N SWEEPS] [-a BLOCKS]"
                        " [-P PROFILE] [-o FILE]\n"
                        "PORT: a path, for a UART also path:baud. Without -p known USB ports are searched.\n");
        return 2;
    }
    espiq_dev_t *d;
    int r = espiq_open(&d, port);
    if (r == ESPIQ_E_BUSY) { fprintf(stderr, "the ESPIQ device is in use by another program\n"); return 1; }
    if (r == ESPIQ_E_BAUD) { fprintf(stderr, "%s: the port cannot do this baud rate\n", port); return 1; }
    if (r) { fprintf(stderr, "no ESPIQ device found (%d)\n", r); return 1; }
    espiq_set_event_handler(d, on_event, NULL);
    int rc;
    if (!strcmp(argv[i], "info")) rc = cmd_info(d);
    else if (!strcmp(argv[i], "caps")) rc = cmd_caps(d);
    else if (!strcmp(argv[i], "ping")) rc = cmd_ping(d, i + 1 < argc ? atoi(argv[i + 1]) : 100);
    else if (!strcmp(argv[i], "bench")) rc = cmd_bench(d, i + 1 < argc ? atof(argv[i + 1]) : 5);
    else if (!strcmp(argv[i], "rx")) rc = cmd_rx(d, argc - i - 1, argv + i + 1);
    else if (!strcmp(argv[i], "tx")) rc = cmd_tx(d, argc - i - 1, argv + i + 1);
    else if (!strcmp(argv[i], "sweep")) rc = cmd_sweep(d, argc - i - 1, argv + i + 1);
    else { fprintf(stderr, "unknown command %s\n", argv[i]); rc = 2; }
    espiq_close(d);
    return rc;
}
