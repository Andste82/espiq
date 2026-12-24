/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq sweep (PLAN.md 8): tune, take a snapshot, calculate its spectrum, next step. All limits come from the
 * capabilities of the device. One line per sweep in the format of hackrf_sweep and rtl_power:
 *   date, time, Hz low, Hz high, Hz per bin, samples per bin, dBFS, dBFS, ...
 */
#include "sweep.h"

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "espiq/items.h"
#include "spectrum.h"

#define MAX_STEPS 512
#define TRIES     5              /* a UART line can lose a frame: then the snapshot is taken again */
#define SILENCE   10             /* polls of 200 ms without a sample: the device is gone */
#define HOLE_HZ   100e3          /* around the LO, at least; and at least 3 bins */

typedef struct {
    double start, stop, bin;     /* Hz; 0: not given */
    double gain, ppm;            /* dB, crystal error; NAN: as the device has it */
    long profile, sweeps, blocks;
    const char *path;
} options_t;

/* What the capabilities say about the chosen snapshot profile. */
typedef struct {
    uint8_t sid;
    uint16_t id;
    double rate, usable, full;
    uint32_t multiple, longest;
    double lo_min, lo_max, lo_step;
} device_t;

typedef struct { int16_t *iq; size_t room; } sink_t;

static volatile sig_atomic_t interrupted;
static void on_sigint(int s) { (void)s; interrupted = 1; }

static void on_samples(void *ctx, uint64_t index, const void *samples, uint32_t n)
{
    sink_t *s = ctx;
    if (index + n <= s->room) memcpy(s->iq + 2 * index, samples, (size_t)n * 4);
}

static int parse(int argc, char **argv, options_t *o)
{
    *o = (options_t){.bin = 100e3, .gain = NAN, .ppm = NAN, .profile = -1, .blocks = 4};
    for (int i = 0; i < argc; i += 2) {
        const char *k = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        char *end = NULL;
        if (!v) { fprintf(stderr, "%s needs a value\n", k); return 2; }
        if (!strcmp(k, "-o")) { o->path = v; continue; }
        if (!strcmp(k, "-f")) {
            o->start = strtod(v, &end) * 1e6;
            if (*end == ':') o->stop = strtod(end + 1, &end) * 1e6;
            if (!(o->start > 0 && o->stop > o->start)) end = NULL;
        } else if (!strcmp(k, "-w")) { o->bin = strtod(v, &end); if (!(o->bin > 0)) end = NULL; }
        else if (!strcmp(k, "-g")) o->gain = strtod(v, &end);
        else if (!strcmp(k, "-c")) o->ppm = strtod(v, &end);
        else if (!strcmp(k, "-P")) o->profile = strtol(v, &end, 10);
        else if (!strcmp(k, "-N")) { o->sweeps = strtol(v, &end, 10); if (o->sweeps < 1) end = NULL; }
        else if (!strcmp(k, "-a")) { o->blocks = strtol(v, &end, 10); if (o->blocks < 1) end = NULL; }
        if (!end || end == v || *end) { fprintf(stderr, "bad option %s %s\n", k, v); return 2; }
    }
    return 0;
}

/* The widest snapshot profile, of equally wide ones the one with the best alias rejection; and the band that has the
 * middle of the wanted span, or the first one. */
static int learn(espiq_dev_t *d, const options_t *o, device_t *dev)
{
    static uint8_t items[65536];
    size_t n;
    int r = espiq_get_info(d, items, sizeof items, &n);
    if (!r) r = espiq_get_caps(d, items, sizeof items, &n);
    if (r) { fprintf(stderr, "no capabilities: %d\n", r); return 1; }
    int sid = -1, band = -1, bands = 0;
    double nearest = INFINITY;
    espiq_ir_t ir;
    espiq_item_t it;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) {
        const uint8_t *v = it.value;
        if (it.key == ESPIQ_CAP_STREAM && it.len >= 1 && v[0] == 0 && sid < 0) sid = it.scope;
        if (it.key != ESPIQ_CAP_FREQ_RANGE || it.scope != sid || it.len < 28) continue;
        const double lo = (double)espiq_get_u64(v), hi = (double)espiq_get_u64(v + 8), mid = (o->start + o->stop) / 2;
        const double off = !o->stop ? bands : mid < lo ? lo - mid : mid > hi ? mid - hi : 0;
        if (off < nearest) {
            nearest = off;
            band = bands;
            dev->lo_min = lo;
            dev->lo_max = hi;
            dev->lo_step = espiq_get_u32(v + 24) ? espiq_get_u32(v + 24) : 1;
        }
        bands++;
    }
    bool found = false, own_level = false;
    unsigned alias = 0;
    espiq_ir_init(&ir, items, n);
    while (espiq_ir_next(&ir, &it)) {
        const uint8_t *v = it.value;
        if (it.scope != sid) continue;
        if (it.key == ESPIQ_CAP_LEVEL && it.len >= 6 && v[1] == ESPIQ_FMT_CI16 && !own_level &&
            (v[0] == band || v[0] == ESPIQ_BAND_ALL)) {
            dev->full = (int32_t)espiq_get_u32(v + 2);
            own_level = v[0] == band;
        }
        if (it.key != ESPIQ_CAP_PROFILE || it.len < ESPIQ_PROFILE_FIXED_LEN) continue;
        const double usable = espiq_get_u32(v + 10);
        if (!(espiq_get_u16(v + 16) & ESPIQ_PF_SNAPSHOT) || !(v[18] & 1u << ESPIQ_FMT_CI16) || band < 0 ||
            !(espiq_get_u16(v + 42) & 1u << band)) continue;
        const bool worse = usable < dev->usable || (usable == dev->usable && espiq_get_u16(v + 14) <= alias);
        if (o->profile >= 0 ? o->profile != espiq_get_u16(v) : found && worse) continue;
        found = true;
        alias = espiq_get_u16(v + 14);
        dev->sid = (uint8_t)sid;
        dev->id = espiq_get_u16(v);
        dev->rate = (double)espiq_get_u32(v + 2) / espiq_get_u32(v + 6);
        dev->usable = usable;
        dev->multiple = espiq_get_u16(v + 22) ? espiq_get_u16(v + 22) : 1;
        dev->longest = espiq_get_u32(v + 24);
    }
    if (!found) {
        fprintf(stderr, o->profile >= 0 ? "profile %ld is no ci16 snapshot profile of this device\n"
                                        : "this device has no ci16 snapshot profile\n", o->profile);
        return 1;
    }
    if (dev->full <= 0) dev->full = 32768;
    return 0;
}

static int set(espiq_dev_t *d, const espiq_iw_t *w, const uint8_t *buf)
{
    uint8_t items[1024];
    size_t n;
    uint16_t st = 0;
    const int r = espiq_set(d, 0, buf, w->len, items, sizeof items, &n, &st);
    if (r || st) fprintf(stderr, "SET failed: %d, %s\n", r, espiq_status_name(st));
    return r || st;
}

static int configure(espiq_dev_t *d, const options_t *o, const device_t *dev)
{
    uint8_t buf[64];
    espiq_iw_t w;
    espiq_iw_init(&w, buf, sizeof buf);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, dev->sid); espiq_iw_u16(&w, dev->id); espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, dev->sid); espiq_iw_u8(&w, ESPIQ_FMT_CI16); espiq_iw_end(&w);
    if (!isnan(o->gain)) {
        espiq_iw_begin(&w, ESPIQ_KEY_GAIN, dev->sid);
        espiq_iw_i32(&w, (int32_t)lround(o->gain * 100));
        espiq_iw_end(&w);
    }
    put_correction(&w, o->ppm);
    return set(d, &w, buf);
}

/* count samples at lo; *real is where the device really is. */
static int snapshot(espiq_dev_t *d, const device_t *dev, double lo, uint64_t count, sink_t *s, double *real)
{
    uint8_t buf[16];
    espiq_iw_t w;
    espiq_iw_init(&w, buf, sizeof buf);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, dev->sid); espiq_iw_u64(&w, (uint64_t)llround(lo)); espiq_iw_end(&w);
    if (set(d, &w, buf)) return 1;
    const espiq_rx_status_t *q = espiq_rx_status(d);
    for (int t = 0; t < TRIES; t++) {
        uint16_t st = 0;
        int r = espiq_rx_start(d, dev->sid, count, on_samples, s, &st);
        if (r || st) { fprintf(stderr, "STREAM_START failed: %d, %s\n", r, espiq_status_name(st)); return 1; }
        for (int silent = 0; !r && espiq_rx_active(d) && silent < SILENCE;) {
            const uint64_t before = q->next;
            r = espiq_rx_poll(d, 200);
            silent = q->next == before ? silent + 1 : 0;
        }
        if (r) { fprintf(stderr, "receiving failed: %d\n", r); return 1; }
        *real = (double)q->freq_hz;
        if (q->state == ESPIQ_STATE_ENDED && q->received == count && !q->gaps && !q->bad_frames) return 0;
        if (espiq_rx_active(d)) espiq_rx_stop(d, dev->sid, &st);
    }
    fprintf(stderr, "no complete snapshot at %.3f MHz in %d tries: the line loses too much\n", lo / 1e6, TRIES);
    return 1;
}

static int print_line(FILE *f, double start, double width, size_t bins, uint64_t samples, const float *db)
{
    struct timeval now;
    struct tm tm;
    char text[32];
    gettimeofday(&now, NULL);
    localtime_r(&now.tv_sec, &tm);
    strftime(text, sizeof text, "%Y-%m-%d, %H:%M:%S", &tm);
    fprintf(f, "%s.%06ld, %.0f, %.0f, %.2f, %llu", text, (long)now.tv_usec, start, start + width * (double)bins,
            width, (unsigned long long)samples);
    for (size_t k = 0; k < bins; k++) fprintf(f, ", %.2f", db[k]);
    fputc('\n', f);
    return fflush(f) || ferror(f);
}

int cmd_sweep(espiq_dev_t *d, int argc, char **argv)
{
    options_t o;
    device_t dev = {0};
    int r = parse(argc, argv, &o);
    if (r) return r;
    for (uint8_t s = 0; s < 2; s++) { uint16_t st; espiq_rx_stop(d, s, &st); }    /* left by an earlier host */
    if (learn(d, &o, &dev)) return 1;

    size_t n = 16;
    while (dev.rate / (double)n > o.bin * 1.0001) n *= 2;
    const double width = dev.rate / (double)n;
    const sweep_reach_t reach = {.half = dev.usable / 2, .hole = fmax(HOLE_HZ, 3 * width), .lo_min = dev.lo_min,
                                 .lo_max = dev.lo_max, .lo_step = dev.lo_step};
    if (n > dev.longest) {
        size_t most = 16;
        while (most * 2 <= dev.longest) most *= 2;
        fprintf(stderr, "profile %u can resolve %.0f Hz at best (-w), a slower one less (-P)\n", dev.id,
                ceil(dev.rate / (double)most));
        return 1;
    }
    size_t blocks = (size_t)o.blocks;
    if (blocks > dev.longest / n) blocks = dev.longest / n;
    uint64_t count = (n * blocks + dev.multiple - 1) / dev.multiple * dev.multiple;
    if (count > dev.longest) count = n * blocks;

    /* Without -f: all that the band shows. */
    const double margin = 2 * dev.lo_step;
    if (!o.stop) { o.start = dev.lo_min - reach.half + margin; o.stop = dev.lo_max + reach.half - margin; }
    const size_t bins = (size_t)floor((o.stop - o.start) / width + 1e-6);
    double lo[MAX_STEPS];
    const int steps = bins ? sweep_plan(&reach, o.start, o.stop, lo, MAX_STEPS) : -1;
    if (steps < 0) {
        fprintf(stderr, "cannot sweep %.3f to %.3f MHz in bins of %.0f Hz; this band shows %.3f to %.3f MHz\n",
                o.start / 1e6, o.stop / 1e6, width, (dev.lo_min - reach.half + margin) / 1e6,
                (dev.lo_max + reach.half - margin) / 1e6);
        return 1;
    }
    FILE *f = o.path ? fopen(o.path, "w") : stdout;
    if (!f) { perror(o.path); return 1; }
    sink_t sink = {.iq = calloc(count, 4), .room = count};
    double *power = malloc(n * sizeof *power);
    float *db = malloc(bins * sizeof *db);
    int *from = malloc(bins * sizeof *from);
    r = !sink.iq || !power || !db || !from ? 1 : configure(d, &o, &dev);
    if (!r) {
        for (size_t k = 0; k < bins; k++)
            from[k] = sweep_step_for(&reach, lo, steps, o.start + ((double)k + 0.5) * width);
        fprintf(stderr, "%.3f to %.3f MHz: %zu bins of %.0f Hz, %d steps, profile %u\n", o.start / 1e6,
                (o.start + width * (double)bins) / 1e6, bins, width, steps, dev.id);
    }
    signal(SIGINT, on_sigint);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    long done = 0;
    while (!r && !interrupted && (!o.sweeps || done < o.sweeps)) {
        for (int s = 0; s < steps && !r && !interrupted; s++) {
            double real = lo[s];
            r = snapshot(d, &dev, lo[s], count, &sink, &real);
            if (!r) r = spectrum(sink.iq, n, blocks, dev.full, power) != 0;
            for (size_t k = 0; k < bins && !r; k++) {
                if (from[k] != s) continue;
                const long at = lround((o.start + ((double)k + 0.5) * width - real) / width) + (long)(n / 2);
                db[k] = (float)(10 * log10(power[at < 0 ? 0 : at >= (long)n ? (long)n - 1 : at] + 1e-20));
            }
        }
        if (r || interrupted) break;
        if (print_line(f, o.start, width, bins, (uint64_t)n * blocks, db)) { perror("writing"); r = 1; }
        done++;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double took = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    if (done) fprintf(stderr, "%ld sweeps, %.2f per second\n", done, (double)done / took);
    free(sink.iq);
    free(power);
    free(db);
    free(from);
    if (f != stdout && fclose(f) && !r) { perror(o.path); r = 1; }
    return r;
}
