/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Stream control and reports (PROTOCOL.md 6).
 *
 * Snapshots: the chip captures the whole burst while START is executed, espiq_core_poll() then sends it at the pace of
 * the transport.
 * Continuous: espiq_core_poll() hands the CPU to the chip's engine, which calls the sink functions below with
 * interrupts masked. They run once per block of the chip (C5: 1536 raw words, 18 432 cycles at 20 MSa/s, filter
 * included). A chip that filters on another core has its own loop in rx_frames.c.
 */
#include <string.h>

#include "core_internal.h"
#include "espiq/dsp.h"
#include "espiq/platform.h"

#define SINFO_MS      100u
#define IDLE_WAIT_MS  10u
#define SINFO_MAX_SAMPLES (1u << 22)   /* 6.3: keeps the 24-bit index unambiguous */
/* Above this data rate one call of the transport per block is not enough for USB-Serial/JTAG (C5 §8.9); more calls cost
 * 7 % of the CPU. */
#define OFTEN_BYTES   700000u
#define RETRY_WAIT_MS 1u      /* the transport was full */

static const espiq_profile_t *rx_profile(const espiq_core_t *c)
{
    return espiq_find_profile(&c->caps->streams[ESPIQ_SID_RX], c->set[ESPIQ_SID_RX].profile);
}

void espiq_send_sinfo(espiq_core_t *c)
{
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_SINFO, &cap);
    if (!p || cap < ESPIQ_SINFO_LEN) { c->dropped_out++; return; }
    memset(p, 0, ESPIQ_SINFO_LEN);
    espiq_put_u32(p, c->tag);
    p[4] = c->state[ESPIQ_SID_RX];
    espiq_put_u64(p + 8, c->run.next);
    espiq_put_u64(p + 16, c->run.freq_hz);
    espiq_put_u32(p + 24, (uint32_t)c->run.gain_cdb);
    c->out.commit(c->out.ctx, ESPIQ_KIND_SINFO, ESPIQ_SID_RX, 0, ESPIQ_SINFO_LEN, true);
    c->run.sinfo_ms = c->now_ms;
    c->run.report = false;
    if (c->run.continuous) {
        const espiq_profile_t *pf = rx_profile(c);
        const uint64_t every = (uint64_t)pf->rate_num * SINFO_MS / (1000u * (uint64_t)pf->rate_den);
        c->run.sinfo_next = c->run.next + (every < SINFO_MAX_SAMPLES ? every : SINFO_MAX_SAMPLES);
    }
}

void espiq_stream_announce(espiq_core_t *c, uint8_t sid)
{
    if (sid == ESPIQ_SID_TX) espiq_tx_report(c);
    else espiq_send_sinfo(c);
}

static uint16_t start_rx(espiq_core_t *c, const espiq_profile_t *p, uint64_t count)
{
    const espiq_rx_engine_t *rx = c->chip->rx;
    const uint32_t *words = NULL;
    if (p->max_samples) {
        const espiq_err_t e = rx->snapshot(p, (uint32_t)count, &words);
        if (e != ESPIQ_OK) return espiq_status_of(e);
    }
    memset(&c->run, 0, sizeof c->run);
    c->run.continuous = !p->max_samples;
    c->run.words = words;
    c->run.count = count;
    c->run.freq_hz = c->set[ESPIQ_SID_RX].freq_hz;
    c->run.gain_cdb = c->set[ESPIQ_SID_RX].gain_cdb;
    c->state[ESPIQ_SID_RX] = ESPIQ_STATE_RUNNING;
    return ESPIQ_ST_OK;
}

uint16_t espiq_cmd_start(espiq_core_t *c, const uint8_t *a, size_t n)
{
    if (n < ESPIQ_START_LEN) return ESPIQ_ST_BAD_FRAME;
    const uint8_t sid = a[0];
    const uint64_t count = espiq_get_u64(a + 5);
    if (sid >= c->caps->n_streams) return ESPIQ_ST_UNKNOWN;
    /* in_loop: STOP and START in one packet, the engine still runs */
    if (!espiq_core_idle(c) || c->run.in_loop) return ESPIQ_ST_STATE;
    const espiq_profile_t *p = espiq_find_profile(&c->caps->streams[sid], c->set[sid].profile);
    if (p->max_samples && (count < 1 || count > p->max_samples)) return ESPIQ_ST_OUT_OF_RANGE;
    if (count % espiq_format_step(c->set[sid].format)) return ESPIQ_ST_OUT_OF_RANGE;
    uint16_t st;
    if (sid == ESPIQ_SID_TX) {
        if (p->max_samples && count % ESPIQ_LOOP_MULTIPLE) return ESPIQ_ST_OUT_OF_RANGE;
        st = espiq_tx_start(c, count, espiq_get_u32(a + 13), espiq_get_u32(a + 17));
        if (st == ESPIQ_ST_OK) memset(&c->run, 0, sizeof c->run);
    } else {
        st = start_rx(c, p, count);
    }
    if (st != ESPIQ_ST_OK) return st;
    c->tag = espiq_get_u32(a + 1);
    c->announce = true;
    c->announce_sid = sid;
    return ESPIQ_ST_OK;
}

uint16_t espiq_cmd_stop(espiq_core_t *c)
{
    if (espiq_core_idle(c)) return ESPIQ_ST_OK;
    const uint8_t sid = espiq_stream_active(c, ESPIQ_SID_TX) ? ESPIQ_SID_TX : ESPIQ_SID_RX;
    if (sid == ESPIQ_SID_TX) espiq_tx_stop(c);
    c->state[sid] = ESPIQ_STATE_IDLE;
    c->announce = true;
    c->announce_sid = sid;
    return ESPIQ_ST_OK;
}

/* Sends the next DATA frame of a snapshot; false if the transport has no room now. */
static bool send_data(espiq_core_t *c)
{
    const uint8_t format = c->set[ESPIQ_SID_RX].format;
    const uint32_t most = espiq_rx_samples(c);
    const uint64_t left = c->run.count - c->run.next;
    const uint32_t n = left < most ? (uint32_t)left : most, bytes = espiq_format_bytes(format, n);
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_DATA, &cap);
    if (!p || cap < bytes) return false;
    espiq_raw_convert(c->run.words + c->run.next, n, c->chip->rx->mirrored, format, p);
    if (!c->out.commit(c->out.ctx, ESPIQ_KIND_DATA, ESPIQ_SID_RX, (uint32_t)c->run.next & 0xffffffu,
                       (uint16_t)bytes, espiq_data_crc(c)))
        return false;
    c->run.next += n;
    return true;
}

/* ---------- continuous streams ---------- */

void espiq_rx_changed(espiq_core_t *c, bool retuned)
{
    if (!c->run.continuous) return;       /* the samples of a snapshot are already taken */
    /* Another core filters: older samples are still on their way. The first block with new ones changes the report. */
    const bool frames = c->run.in_loop && c->chip->rx->frames;
    if (frames && retuned) return;
    if (!frames) c->run.freq_hz = c->set[ESPIQ_SID_RX].freq_hz;
    c->run.gain_cdb = c->set[ESPIQ_SID_RX].gain_cdb;
    c->run.report = true;
    c->run.retuned |= retuned;
}

typedef struct {
    espiq_core_t *c;
    uint32_t decimation;
} sink_ctx_t;

static bool count_reached(const espiq_run_t *r) { return r->count && r->next + r->fill >= r->count; }

static void close_frame(espiq_core_t *c)
{
    espiq_run_t *r = &c->run;
    if (!r->fill) return;
    const uint32_t bytes = espiq_format_bytes(c->set[ESPIQ_SID_RX].format, r->fill);
    if (!r->frame || !c->out.commit(c->out.ctx, ESPIQ_KIND_DATA, ESPIQ_SID_RX, (uint32_t)r->next & 0xffffffu,
                                    (uint16_t)bytes, espiq_data_crc(c)))
        r->dropped += r->fill;
    r->next += r->fill;
    r->fill = 0;
    r->frame = NULL;
}

static bool ESPIQ_HOT filter(const sink_ctx_t *s, const uint32_t *words, uint32_t n, bool pairs)
{
    espiq_core_t *c = s->c;
    espiq_run_t *r = &c->run;
    const uint32_t frame_samples = espiq_rx_samples(c), bytes = c->info.rx_payload / frame_samples;
    const uint32_t m = espiq_rx_push(&r->chain, words, n, pairs);
    for (uint32_t k = 0; k < m;) {
        size_t cap;
        if (!r->fill) r->frame = c->out.begin(c->out.ctx, ESPIQ_KIND_DATA, &cap);
        uint32_t part = m - k;
        if (part > frame_samples - r->fill) part = frame_samples - r->fill;
        if (r->count && part > r->count - r->next - r->fill) part = (uint32_t)(r->count - r->next - r->fill);
        if (r->frame) espiq_rx_convert(&r->chain, k, part, r->frame + r->fill * bytes);
        r->fill += part;
        k += part;
        const bool end = count_reached(r);
        if (end || r->fill == frame_samples) close_frame(c);
        if (end) return false;
    }
    return true;
}

static bool ESPIQ_HOT sink_block(void *ctx, const uint32_t *words, uint32_t n, bool pairs)
{
    const sink_ctx_t *s = ctx;
    const bool more = filter(s, words, n, pairs);
    s->c->hooks.service();
    return more;
}

/* The index is time (6.2), so it advances by the whole samples missing. The rest goes through the filters as zeros and
 * keeps the decimation phase: samples after the gap lie exactly where they would without it. */
static void sink_gap(void *ctx, uint32_t words, bool overrun)
{
    static const uint32_t zeros[256];
    const sink_ctx_t *s = ctx;
    espiq_run_t *r = &s->c->run;
    for (uint32_t rest = words % s->decimation; rest;) {
        const uint32_t n = rest < 256 ? rest : 256;
        if (!filter(s, zeros, n, false)) return;
        rest -= n;
    }
    close_frame(s->c);
    uint64_t skip = words / s->decimation;
    if (r->count && skip > r->count - r->next) skip = r->count - r->next;
    r->next += skip;
    r->dropped += skip;
    if (overrun) r->missed++;
}

static void ESPIQ_HOT sink_service(void *ctx) { ((const sink_ctx_t *)ctx)->c->hooks.service(); }

static espiq_ctl_t sink_control(void *ctx)
{
    const sink_ctx_t *s = ctx;
    espiq_core_t *c = s->c;
    espiq_run_t *r = &c->run;
    c->hooks.receive();                   /* may run any command, STOP and SET included */
    if (c->state[ESPIQ_SID_RX] != ESPIQ_STATE_RUNNING || count_reached(r)) return ESPIQ_CTL_STOP;
    if (r->retuned) {
        r->retuned = false;
        return ESPIQ_CTL_DISCARD;         /* the SINFO follows in the next call, behind the gap */
    }
    if (r->report || r->next >= r->sinfo_next) espiq_send_sinfo(c);
    return ESPIQ_CTL_CONTINUE;
}

/* The end of a stream the host did not stop: reported once, then idle (6.1). */
static void report_end(espiq_core_t *c, espiq_err_t e)
{
    if (c->state[ESPIQ_SID_RX] != ESPIQ_STATE_RUNNING) return;
    c->state[ESPIQ_SID_RX] = e == ESPIQ_OK ? ESPIQ_STATE_ENDED : ESPIQ_STATE_FAULT;
    espiq_send_sinfo(c);
    c->state[ESPIQ_SID_RX] = ESPIQ_STATE_IDLE;
}

static espiq_err_t run_engine(espiq_core_t *c)
{
    c->run.retuned = false;
    const espiq_profile_t *p = rx_profile(c);
    const espiq_rx_engine_t *rx = c->chip->rx;
    const uint8_t format = c->set[ESPIQ_SID_RX].format;
    const uint64_t bytes_per_s = (uint64_t)espiq_format_bytes(format, p->rate_num) / p->rate_den;
    const espiq_rx_chain_cfg_t cfg = {
        .r1 = p->r1, .r2_log2 = p->r2_log2, .halfbands = p->halfbands, .mirrored = rx->mirrored,
        .format = format, .idle = bytes_per_s > OFTEN_BYTES ? c->hooks.service : NULL};
    sink_ctx_t ctx = {.c = c, .decimation = espiq_rx_decimation(&cfg)};
    const espiq_rx_sink_t sink = {&ctx, sink_block, sink_gap, sink_service, sink_control};
    return espiq_rx_chain_init(&c->run.chain, &cfg) ? rx->stream_run(p, &sink) : ESPIQ_ERR_ARG;
}

static void run_continuous(espiq_core_t *c)
{
    const espiq_rx_engine_t *rx = c->chip->rx;
    espiq_err_t e = rx->stream_prepare ? rx->stream_prepare(rx_profile(c)) : ESPIQ_OK;
    c->hooks.stream_enter(c->info.rx_payload);
    c->run.in_loop = true;
    c->hooks.receive();                   /* bytes that came in before the switch */
    if (e == ESPIQ_OK && c->state[ESPIQ_SID_RX] == ESPIQ_STATE_RUNNING)
        e = rx->frames ? espiq_rx_frames_run(c) : run_engine(c);
    report_end(c, e);
    c->run.in_loop = false;
    c->hooks.stream_leave();
    c->ran = ESPIQ_RAN_RX;
}

uint32_t espiq_core_poll(espiq_core_t *c, uint32_t now_ms)
{
    c->now_ms = now_ms;
    if (espiq_stream_active(c, ESPIQ_SID_TX)) {
        espiq_tx_run(c);
        return 0;
    }
    if (!espiq_stream_active(c, ESPIQ_SID_RX)) return IDLE_WAIT_MS;
    if (c->run.continuous) {
        run_continuous(c);
        return 0;
    }
    if (now_ms - c->run.sinfo_ms >= SINFO_MS) espiq_send_sinfo(c);
    if (!send_data(c)) return RETRY_WAIT_MS;
    if (c->run.next < c->run.count) return 0;
    report_end(c, ESPIQ_OK);
    return IDLE_WAIT_MS;
}
