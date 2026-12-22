/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq: command line tool (PLAN.md 8). Phase 0: info, caps, ping.
 *   espiq [-p PORT] info | caps | ping [count]
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "espiq/espiq.h"
#include "espiq/items.h"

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
            printf("  %-16s %s\n", "transport", v[0] < 5 ? tp[v[0]] : "?");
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

static void on_event(void *ctx, const uint8_t *p, size_t n)
{
    (void)ctx;
    if (n >= 2 && espiq_get_u16(p) == ESPIQ_EVT_LOG && n >= 3) printf("[log %u] %.*s\n", p[2], (int)(n - 3), (const char *)p + 3);
}

int main(int argc, char **argv)
{
    const char *port = NULL;
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-p")) { port = argv[i + 1]; i += 2; }
    if (i >= argc) {
        fprintf(stderr, "usage: espiq [-p PORT] info | caps | ping [count]\n");
        return 2;
    }
    espiq_dev_t *d;
    int r = espiq_open(&d, port);
    if (r) { fprintf(stderr, "no ESPIQ device found (%d)\n", r); return 1; }
    espiq_set_event_handler(d, on_event, NULL);
    int rc;
    if (!strcmp(argv[i], "info")) rc = cmd_info(d);
    else if (!strcmp(argv[i], "caps")) rc = cmd_caps(d);
    else if (!strcmp(argv[i], "ping")) rc = cmd_ping(d, i + 1 < argc ? atoi(argv[i + 1]) : 100);
    else { fprintf(stderr, "unknown command %s\n", argv[i]); rc = 2; }
    espiq_close(d);
    return rc;
}
