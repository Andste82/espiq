/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Continuous RX on hardware (PLAN.md 9: T6 endurance, T9 commands during a stream). Receive only, no transmitter.
 *
 *   rx_stream [-p PORT] PROFILE SECONDS [quiet | live] [HZ] [ci16 | ci8] [crc]
 *
 * Formats and gains come from the capabilities. A UART has no flow control: up to 0.02 % of the samples and two frames
 * may be lost on the line there (HARDWARE-ACCESS-ESP32.md 8.3); what the device itself drops or misses has to be 0 as
 * everywhere.
 *
 * quiet: nothing but the stream. live: PING every 100 ms, GAIN every second, FREQ every two seconds, one restart at
 * half time. Prints one line per result; exit code 0 if every check passed. In quiet mode no sample may be missing.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "espiq/espiq.h"
#include "espiq/items.h"

static int failures;
static void check(bool ok, const char *text)
{
    printf("%s %s\n", ok ? "ok   " : "FAIL ", text);
    failures += !ok;
}

/* RAW: under WSL2 CLOCK_MONOTONIC ran 7 % fast while the time was being corrected. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

typedef struct { uint64_t next, jumps, constant; int bytes; uint32_t equal; char last[4]; } seen_t;

static void on_samples(void *ctx, uint64_t index, const void *samples, uint32_t n)
{
    seen_t *s = ctx;
    if (index < s->next) s->next = index;       /* a restart begins at 0 */
    s->jumps += index != s->next;
    s->next = index + n;
    /* Noise is always there: many equal samples mean that the receiver or the capture engine stood still. In ci8 the
     * noise can be below one step; up to 309 equal samples were seen while the same signal in ci16 was alive. */
    const uint32_t limit = s->bytes == 2 ? 2048 : 32;
    for (const char *p = samples; n; n--, p += s->bytes) {
        s->equal = memcmp(p, s->last, (size_t)s->bytes) ? 1 : s->equal + 1;
        memcpy(s->last, p, (size_t)s->bytes);
        s->constant += s->equal == limit;
    }
}

static uint16_t set_key(espiq_dev_t *d, uint8_t flags, uint16_t key, uint64_t v, int bytes)
{
    uint8_t b[32], out[1024];
    size_t n;
    uint16_t st = 0xffff;
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, key, 0);
    if (bytes == 8) espiq_iw_u64(&w, v);
    else if (bytes == 4) espiq_iw_i32(&w, (int32_t)v);
    else espiq_iw_u16(&w, (uint16_t)v);
    espiq_iw_end(&w);
    return espiq_set(d, flags, b, w.len, out, sizeof out, &n, &st) ? 0xffff : st;
}

typedef struct { bool ci16, ci8; int32_t gain_max; } offer_t;

/* What the device offers for this profile. */
static bool read_offer(espiq_dev_t *d, uint16_t profile, offer_t *o)
{
    static uint8_t items[65536];
    size_t n;
    espiq_ir_t r;
    espiq_item_t it;
    bool found = false;
    if (espiq_get_caps(d, items, sizeof items, &n)) return false;
    espiq_ir_init(&r, items, n);
    while (espiq_ir_next(&r, &it)) {
        const uint8_t *v = it.value;
        if (it.scope != 0) continue;
        if (it.key == ESPIQ_CAP_GAIN) o->gain_max = (int32_t)espiq_get_u32(v + 5);
        if (it.key != ESPIQ_CAP_PROFILE || espiq_get_u16(v) != profile) continue;
        found = espiq_get_u16(v + 16) & ESPIQ_PF_CONTINUOUS;
        o->ci16 = v[18] & 1u << ESPIQ_FMT_CI16;
        o->ci8 = v[18] & 1u << ESPIQ_FMT_CI8;
    }
    return found;
}

/* The load and the like, reported at the end of a stream */
static void on_event(void *ctx, const uint8_t *p, size_t n)
{
    (void)ctx;
    if (n >= 3 && espiq_get_u16(p) == ESPIQ_EVT_LOG) printf("      device: %.*s\n", (int)(n - 3), (const char *)p + 3);
}

/* Everything in one SET: a profile may be valid only in the new band, and the old one only in the old band. */
static uint16_t configure(espiq_dev_t *d, uint16_t profile, uint64_t hz, int32_t gain, bool ci8, bool crc)
{
    uint8_t b[64], out[1024];
    size_t n;
    uint16_t st;
    espiq_iw_t w;
    espiq_iw_init(&w, b, sizeof b);
    espiq_iw_begin(&w, ESPIQ_KEY_PROFILE, 0);
    espiq_iw_u16(&w, profile);
    espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_FREQ, 0);
    espiq_iw_u64(&w, hz);
    espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_GAIN, 0);
    espiq_iw_i32(&w, gain);
    espiq_iw_end(&w);
    espiq_iw_begin(&w, ESPIQ_KEY_DATA_CRC, 0);
    espiq_iw_u8(&w, crc);
    espiq_iw_end(&w);
    if (ci8) {
        espiq_iw_begin(&w, ESPIQ_KEY_FORMAT, 0);
        espiq_iw_u8(&w, ESPIQ_FMT_CI8);
        espiq_iw_end(&w);
    }
    return espiq_set(d, 0, b, w.len, out, sizeof out, &n, &st) ? 0xffff : st;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *port = NULL;
    int i = 1;
    if (argc > 2 && !strcmp(argv[1], "-p")) { port = argv[2]; i = 3; }
    if (argc - i < 2) {
        fprintf(stderr, "usage: rx_stream [-p PORT] PROFILE SECONDS [quiet | live] [HZ] [ci16 | ci8] [crc]\n");
        return 2;
    }
    const uint16_t profile = (uint16_t)atoi(argv[i]);
    const double seconds = atof(argv[i + 1]);
    const bool live = argc - i > 2 && !strcmp(argv[i + 2], "live");
    const uint64_t hz = argc - i > 3 ? (uint64_t)strtod(argv[i + 3], NULL) : 2440000000ull;
    const bool crc = !strcmp(argv[argc - 1], "crc");      /* DATA_CRC */
    char text[256];

    espiq_dev_t *d = NULL;
    if (espiq_open(&d, port)) { fprintf(stderr, "no device\n"); return 2; }
    uint8_t buf[1024];
    size_t n;
    uint16_t st;
    if (espiq_get_info(d, buf, sizeof buf, &n)) { fprintf(stderr, "no answer\n"); return 2; }
    espiq_rx_stop(d, 0, &st);
    offer_t offer = {0};
    if (!read_offer(d, profile, &offer)) { fprintf(stderr, "no such continuous profile\n"); return 2; }
    const bool ci8 = !offer.ci16 || (offer.ci8 && argc - i > 4 && !strcmp(argv[i + 4], "ci8"));
    const int32_t gain = offer.gain_max < 7600 ? offer.gain_max : 7600;
    const bool uart = espiq_baud(d) != 0;
    espiq_set_event_handler(d, on_event, NULL);
    st = configure(d, profile, hz, gain, ci8, crc || uart);      /* CRC is the default of a UART */
    if (st) { fprintf(stderr, "SET failed: %s\n", espiq_status_name(st)); return 2; }

    seen_t seen = {.bytes = ci8 ? 2 : 4};
    int r = espiq_rx_start(d, 0, 0, on_samples, &seen, &st);
    snprintf(text, sizeof text, "start: %d, %s", r, espiq_status_name(st));
    check(!r && !st, text);
    if (r || st) return 1;
    const espiq_rx_status_t *q = espiq_rx_status(d);
    const double t0 = now();
    double next_ping = t0 + 0.1, next_gain = t0 + 1, next_freq = t0 + 1.5, ping_max = 0, ping_sum = 0;
    int pings = 0, ping_bad = 0, sets_bad = 0, tunes = 0, tunes_before = 0;
    bool restarted = false;
    uint64_t gaps_before = 0, dropped_before = 0;
    double t_restart = t0;
    while (now() - t0 < seconds) {
        if (espiq_rx_poll(d, 20) || !espiq_rx_active(d)) break;
        const double t = now();
        if (!live) continue;
        if (t >= next_ping) {
            const uint8_t msg[8] = "stream?";
            const int e = espiq_command(d, ESPIQ_OP_PING, msg, sizeof msg, buf, sizeof buf, &n, &st);
            const double dt = now() - t;
            ping_bad += e || st || n != sizeof msg || memcmp(buf, msg, sizeof msg);
            ping_sum += dt;
            if (dt > ping_max) ping_max = dt;
            pings++;
            next_ping += 0.1;
        }
        if (t >= next_gain) {
            sets_bad += set_key(d, 0, ESPIQ_KEY_GAIN, pings % 20 < 10 ? gain - 600 : gain, 4) != 0;
            next_gain += 1;
        }
        if (t >= next_freq) {
            sets_bad += set_key(d, 0, ESPIQ_KEY_FREQ, hz + (uint64_t)(++tunes % 5) * 250000u, 8) != 0;
            next_freq += 2;
        }
        if (!restarted && t - t0 > seconds / 2) {
            restarted = true;
            for (int k = 0; k < 5; k++) espiq_rx_poll(d, 20);   /* a retune just now: its gap and SINFO must be in */
            gaps_before = q->gaps;
            dropped_before = q->dropped;
            tunes_before = tunes;
            sets_bad += set_key(d, ESPIQ_SET_ALLOW_RESTART, ESPIQ_KEY_PROFILE, profile, 2) != 0;
            /* same profile and defaults: live, no restart. A frame size is not live. */
            sets_bad += set_key(d, 0, ESPIQ_KEY_FRAME_SAMPLES, 200, 2) != ESPIQ_ST_RESTART_NEEDED;
            const uint32_t epoch = q->epoch;
            sets_bad += set_key(d, ESPIQ_SET_ALLOW_RESTART, ESPIQ_KEY_FRAME_SAMPLES, 200, 2) != 0;
            t_restart = now();
            for (int k = 0; k < 20 && q->epoch == epoch; k++) espiq_rx_poll(d, 20);
            check(q->epoch == epoch + 1, "restart for a setting: new epoch");
        }
    }
    const bool alive = espiq_rx_active(d);
    const double t_stop = now();
    r = espiq_rx_stop(d, 0, &st);
    for (int k = 0; k < 20 && espiq_rx_active(d); k++) espiq_rx_poll(d, 100);
    check(alive && !r && !st && !espiq_rx_active(d) && q->state == ESPIQ_STATE_IDLE,
          "ran to the stop, stopped, final report");

    const double rate = (double)q->rate_num / q->rate_den, took = t_stop - (restarted ? t_restart : t0);
    const double off = (double)q->next / rate - took;
    snprintf(text, sizeof text, "clock: %llu samples of index in %.3f s, off by %+.3f s",
             (unsigned long long)q->next, took, off);
    check(fabs(off) < 0.15 + took * 1e-3, text);
    snprintf(text, sizeof text, "received %llu, gaps %llu, dropped %llu, missed deadlines %llu, bad frames %u",
             (unsigned long long)q->received, (unsigned long long)q->gaps, (unsigned long long)q->dropped,
             (unsigned long long)q->missed, q->bad_frames);
    const uint64_t line = q->gaps - gaps_before - q->dropped, allowed = uart ? q->next / 5000 + 1024 : 0;
    check(q->bad_frames == 0 && q->missed == 0 && (live || (!q->dropped && q->gaps <= allowed)), text);
    snprintf(text, sizeof text, "the device's account of losses matches the host's (%llu before the restart: %llu)",
             (unsigned long long)gaps_before, (unsigned long long)dropped_before);
    check(line <= allowed, text);
    if (uart)
        printf("      lost on the line: %lld samples, %.4f %%\n", (long long)line,
               100.0 * (double)line / (double)q->next);
    snprintf(text, sizeof text, "%llu times constant samples", (unsigned long long)seen.constant);
    check(!seen.constant, text);
    if (live) {
        snprintf(text, sizeof text, "%d pings: %d bad, mean %.2f ms, max %.2f ms", pings, ping_bad,
                 pings ? ping_sum / pings * 1e3 : 0, ping_max * 1e3);
        check(pings > 0 && !ping_bad, text);
        snprintf(text, sizeof text, "%d retunes, %d failed settings; lost per retune %.0f us", tunes, sets_bad,
                 tunes > tunes_before ? (double)q->dropped / rate / (tunes - tunes_before) * 1e6 : 0);
        check(!sets_bad, text);
    }
    espiq_command(d, ESPIQ_OP_PING, "end", 3, buf, sizeof buf, &n, &st);
                                                    /* brings what the device reported behind the end */
    espiq_close(d);
    printf("%d failures\n", failures);
    return failures != 0;
}
