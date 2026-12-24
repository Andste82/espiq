/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Stream control and reports (PROTOCOL.md 7, 8, 9).
 *
 * PF_SNAPSHOT: the chip captures the whole burst while STREAM_START is executed, espiq_core_poll() then sends it at the
 * pace of the transport.
 * PF_CONTINUOUS: espiq_core_poll() hands the CPU to the chip's engine, which calls the sink functions below with
 * interrupts masked. They run once per block of the chip (C5: 1536 raw words, 18 432 cycles at 20 MSa/s, filter
 * included). A chip that filters on another core has its own loop in rx_frames.c.
 */
#include <string.h>

#include "core_internal.h"
#include "espiq/dsp.h"
#include "espiq/platform.h"

#define SINFO_LEN     80u
#define IDLE_WAIT_MS  10u
#define SINFO_MAX_SAMPLES (1u << 22)   /* 7.3: keeps the 24-bit index unambiguous */
/* Above this data rate one call of the transport per block is not enough for USB-Serial/JTAG (C5 §8.9); more calls cost
 * 7 % of the CPU. */
#define OFTEN_BYTES   700000u
#define RETRY_WAIT_MS 1u      /* the transport was full */

void espiq_send_sinfo(espiq_core_t *c, uint8_t sid)
{
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_SINFO, &cap);
    if (!p || cap < SINFO_LEN) { c->dropped_out++; return; }
    const espiq_stream_settings_t *t = &c->set[sid];
    const espiq_profile_t *pf = espiq_find_profile(&c->caps->streams[sid], t->profile);
    memset(p, 0, SINFO_LEN);          /* dev_time_us stays 0 (no DF_DEV_TIME) */
    espiq_put_u64(p, c->run.next);
    espiq_put_u32(p + 8, c->epoch[sid]);
    p[12] = c->state[sid];
    p[13] = t->format;
    espiq_put_u16(p + 14, t->profile);
    espiq_put_u32(p + 24, pf->rate_num);
    espiq_put_u32(p + 28, pf->rate_den);
    espiq_put_u64(p + 32, c->run.freq_hz);
    espiq_put_u32(p + 40, (uint32_t)c->run.gain_cdb);
    espiq_put_u32(p + 44, t->gain_mode ? 1u : 0u);
    espiq_put_u64(p + 48, c->run.dropped);
    espiq_put_u64(p + 56, c->run.missed);
    espiq_put_u64(p + 64, c->run.retunes);
    espiq_put_u32(p + 72, c->info.boot_id);
    c->out.commit(c->out.ctx, ESPIQ_KIND_SINFO, sid, 0, SINFO_LEN, true);
    c->run.sinfo_ms = c->now_ms;
    c->run.report = false;
    if (c->run.continuous) {
        uint64_t every = (uint64_t)pf->rate_num * t->sinfo_period_ms / (1000u * (uint64_t)pf->rate_den);
        c->run.sinfo_next = c->run.next + (every < SINFO_MAX_SAMPLES ? every : SINFO_MAX_SAMPLES);
    }
}

void espiq_stream_announce(espiq_core_t *c, uint8_t sid, uint16_t reason)
{
    if (c->caps->streams[sid].dir == 1) espiq_tx_report(c, sid);
    else espiq_send_sinfo(c, sid);
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_EVT, &cap);
    if (!p || cap < 6) { c->dropped_out++; return; }
    espiq_put_u16(p, ESPIQ_EVT_STREAM_STATE);
    p[2] = sid;
    p[3] = c->state[sid];
    espiq_put_u16(p + 4, reason);
    c->out.commit(c->out.ctx, ESPIQ_KIND_EVT, 0, 0, 6, true);
}

uint16_t espiq_cmd_stream_start(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    if (n < 1) return ESPIQ_ST_BAD_FRAME;
    const uint8_t sid = a[0];
    if (sid >= c->caps->n_streams) return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, 0, sid, 0);
    if (espiq_stream_active(c, sid)) return ESPIQ_ST_STATE;
    if (c->run.in_loop) return ESPIQ_ST_BUSY_RADIO;   /* STOP and START in one packet: the engine still runs */

    const espiq_stream_caps_t *s = &c->caps->streams[sid];
    uint64_t count = 0;
    uint32_t prebuf = 0, repeat = 0;
    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, a + 1, n - 1);
    while (espiq_ir_next(&r, &it)) {
        if (it.scope != sid) return espiq_fail(w, ESPIQ_ST_BAD_FRAME, it.key, it.scope, 0);
        const bool tx_key = s->dir == 1 && (it.key == ESPIQ_KEY_TX_PREBUF || it.key == ESPIQ_KEY_TX_REPEAT);
        if (it.key != ESPIQ_KEY_START_COUNT && !tx_key) return espiq_fail(w, ESPIQ_ST_UNKNOWN_KEY, it.key, sid, 0);
        if (it.len < (tx_key ? 4 : 8)) return espiq_fail(w, ESPIQ_ST_BAD_FRAME, it.key, sid, 0);
        if (!tx_key) count = espiq_get_u64(it.value);
        else if (it.key == ESPIQ_KEY_TX_PREBUF) prebuf = espiq_get_u32(it.value);
        else repeat = espiq_get_u32(it.value);
    }
    if (r.bad) return ESPIQ_ST_BAD_FRAME;

    const espiq_stream_settings_t *t = &c->set[sid];
    const espiq_profile_t *p = espiq_find_profile(s, t->profile);
    const espiq_rx_engine_t *rx = c->chip->rx;
    /* both take a whole buffer, so they need its length */
    const bool snapshot = p->flags & (ESPIQ_PF_SNAPSHOT | ESPIQ_PF_LOOP);
    if (s->dir == 1 ? !c->chip->tx || !c->hooks.tx_enter
                    : !rx || (snapshot ? !rx->snapshot : !c->hooks.stream_enter ||
                                                         (rx->frames ? !c->hooks.block_send : !rx->stream_run)))
        return ESPIQ_ST_NOT_SUPPORTED;
    if (snapshot && (count < 1 || count > p->max_samples))
        return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_START_COUNT, sid,
                          count < 1 ? ESPIQ_REASON_BELOW_MIN : ESPIQ_REASON_ABOVE_MAX);
    if ((p->frame_multiple > 1 && count % p->frame_multiple) || (snapshot && p->length_multiple > 1 &&
                                                               count % p->length_multiple))
        return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_START_COUNT, sid, ESPIQ_REASON_NOT_ON_STEP);
    /* SET checked this too, but a later GET_INFO may have lowered the limit */
    if (s->dir == 0 && (uint32_t)t->frame_samples * espiq_format_bytes(t->format) > c->link_max_payload)
        return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_FRAME_SAMPLES, sid, ESPIQ_REASON_ABOVE_MAX);
    if (!c->caps->full_duplex)
        for (uint8_t other = 0; other < c->caps->n_streams; other++)
            if (espiq_stream_active(c, other)) return ESPIQ_ST_BUSY_RADIO;

    if (s->dir == 1) {
        const uint16_t st = espiq_tx_start(c, sid, count, prebuf, repeat);
        if (st != ESPIQ_ST_OK) return st;
        memset(&c->run, 0, sizeof c->run);
        goto started;
    }
    espiq_err_t e = c->chip->acquire_radio ? c->chip->acquire_radio(sid) : ESPIQ_OK;
    const uint32_t *words = NULL;
    if (e == ESPIQ_OK && snapshot) e = rx->snapshot(p, (uint32_t)count, &words);
    if (e != ESPIQ_OK) return espiq_status_of(e);

    memset(&c->run, 0, sizeof c->run);
    c->run.continuous = !snapshot;
    c->run.words = words;
    c->run.count = count;
    c->run.freq_hz = t->freq_hz;
    c->run.gain_cdb = t->gain_cdb;
    c->state[sid] = ESPIQ_STATE_RUNNING;
started:
    c->epoch[sid]++;
    c->announce = true;
    c->announce_sid = sid;
    c->announce_reason = 0;
    espiq_put_u32(w->buf, c->epoch[sid]);   /* the result is a plain u32, not an item */
    w->len = 4;
    return ESPIQ_ST_OK;
}

uint16_t espiq_cmd_stream_stop(espiq_core_t *c, const uint8_t *a, size_t n)
{
    if (n < 1) return ESPIQ_ST_BAD_FRAME;
    const uint8_t sid = a[0];
    if (sid >= c->caps->n_streams) return ESPIQ_ST_OUT_OF_RANGE;
    if (!espiq_stream_active(c, sid)) return ESPIQ_ST_STATE;
    if (c->caps->streams[sid].dir == 1) espiq_tx_stop(c);
    c->state[sid] = ESPIQ_STATE_IDLE;
    c->announce = true;
    c->announce_sid = sid;
    c->announce_reason = 0;
    return ESPIQ_ST_OK;
}

/* Sends the next DATA frame; false if the transport has no room now. */
static bool send_data(espiq_core_t *c, uint8_t sid)
{
    const espiq_stream_settings_t *t = &c->set[sid];
    const uint32_t bytes = espiq_format_bytes(t->format);
    const uint64_t left = c->run.count - c->run.next;
    const uint32_t n = left < t->frame_samples ? (uint32_t)left : t->frame_samples;
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_DATA, &cap);
    if (!p || cap < n * bytes) return false;
    espiq_raw_convert(c->run.words + c->run.next, n, c->chip->rx->mirrored, t->format, p);
    if (!c->out.commit(c->out.ctx, ESPIQ_KIND_DATA, sid, (uint32_t)c->run.next & 0xffffffu,
                       (uint16_t)(n * bytes), t->data_crc))
        return false;
    c->run.next += n;
    return true;
}

/* ---------- continuous streams ---------- */

void espiq_stream_changed(espiq_core_t *c, uint8_t sid, bool retuned)
{
    if (!c->run.continuous) return;       /* the samples of a snapshot are already taken */
    /* Another core filters: older samples are still on their way. The first block with new ones changes the report. */
    const bool frames = c->run.in_loop && c->chip->rx->frames;
    if (frames && retuned) return;
    if (!frames) c->run.freq_hz = c->set[sid].freq_hz;
    c->run.gain_cdb = c->set[sid].gain_cdb;
    c->run.report = true;
    c->run.retuned |= retuned;
}

void espiq_stream_restart(espiq_core_t *c, uint8_t sid)
{
    if (c->caps->streams[sid].dir == 1) {
        const espiq_tx_run_t t = c->tx;
        c->chip->tx->off();
        c->epoch[sid]++;
        c->announce = true;
        c->announce_sid = sid;
        c->announce_reason = 5;
        if (espiq_tx_start(c, sid, t.count, t.prebuf, t.repeat) == ESPIQ_ST_OK) return;
        c->state[sid] = ESPIQ_STATE_ABORTED;     /* the next poll makes it idle */
        c->announce_reason = 2;
        return;
    }
    const uint64_t count = c->run.count;
    const bool in_loop = c->run.in_loop;
    memset(&c->run, 0, sizeof c->run);    /* an open DATA frame is abandoned: begin() takes its buffer again */
    c->run.count = count;
    c->run.in_loop = in_loop;
    c->run.continuous = true;
    c->run.restart = true;
    c->run.freq_hz = c->set[sid].freq_hz;
    c->run.gain_cdb = c->set[sid].gain_cdb;
    c->epoch[sid]++;
    c->announce = true;
    c->announce_sid = sid;
    c->announce_reason = 5;
}

typedef struct {
    espiq_core_t *c;
    uint8_t sid;
    uint32_t decimation;
} sink_ctx_t;

static bool count_reached(const espiq_run_t *r) { return r->count && r->next + r->fill >= r->count; }

static void close_frame(espiq_core_t *c, uint8_t sid)
{
    espiq_run_t *r = &c->run;
    if (!r->fill) return;
    const espiq_stream_settings_t *t = &c->set[sid];
    if (!r->frame || !c->out.commit(c->out.ctx, ESPIQ_KIND_DATA, sid, (uint32_t)r->next & 0xffffffu,
                                    (uint16_t)(r->fill * espiq_format_bytes(t->format)), t->data_crc))
        r->dropped += r->fill;
    r->next += r->fill;
    r->fill = 0;
    r->frame = NULL;
}

static bool ESPIQ_HOT filter(const sink_ctx_t *s, const uint32_t *words, uint32_t n, bool pairs)
{
    espiq_core_t *c = s->c;
    espiq_run_t *r = &c->run;
    const uint32_t frame_samples = c->set[s->sid].frame_samples, bytes = espiq_format_bytes(c->set[s->sid].format);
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
        if (end || r->fill == frame_samples) close_frame(c, s->sid);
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

/* The index is time (7.4), so it advances by the whole samples missing. The rest goes through the filters as zeros and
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
    close_frame(s->c, s->sid);
    uint64_t skip = words / s->decimation;
    if (r->count && skip > r->count - r->next) skip = r->count - r->next;
    r->next += skip;
    r->dropped += skip;
    if (overrun) r->missed++;
    else r->retunes++;
}

static void ESPIQ_HOT sink_service(void *ctx) { ((const sink_ctx_t *)ctx)->c->hooks.service(); }

static espiq_ctl_t sink_control(void *ctx)
{
    const sink_ctx_t *s = ctx;
    espiq_core_t *c = s->c;
    espiq_run_t *r = &c->run;
    c->hooks.receive();                   /* may run any command, STREAM_STOP and SET included */
    if (c->state[s->sid] != ESPIQ_STATE_RUNNING || r->restart || c->reboot_due || count_reached(r))
        return ESPIQ_CTL_STOP;
    if (r->retuned) {
        r->retuned = false;
        return ESPIQ_CTL_DISCARD;         /* the SINFO follows in the next call and counts the gap */
    }
    if (r->report || r->next >= r->sinfo_next) espiq_send_sinfo(c, s->sid);
    return ESPIQ_CTL_CONTINUE;
}

/* The end of a stream the host did not stop. */
static void report_end(espiq_core_t *c, uint8_t sid, espiq_err_t e)
{
    if (c->state[sid] != ESPIQ_STATE_RUNNING) return;
    uint8_t state = ESPIQ_STATE_ENDED;
    uint16_t reason = 1;
    if (e != ESPIQ_OK) { state = ESPIQ_STATE_ABORTED; reason = 2; }
    else if (c->reboot_due) { state = ESPIQ_STATE_IDLE; reason = 0; }
    c->state[sid] = state;
    espiq_stream_announce(c, sid, reason);
    c->state[sid] = ESPIQ_STATE_IDLE;
}

/* One run of the engine with the settings of now. */
static espiq_err_t run_engine(espiq_core_t *c, uint8_t sid)
{
    c->run.restart = c->run.retuned = false;
    const espiq_profile_t *p = espiq_find_profile(&c->caps->streams[sid], c->set[sid].profile);
    const espiq_rx_engine_t *rx = c->chip->rx;
    const uint64_t bytes_per_s = (uint64_t)p->rate_num * espiq_format_bytes(c->set[sid].format) / p->rate_den;
    const espiq_rx_chain_cfg_t cfg = {
        .r1 = p->r1, .r2_log2 = p->r2_log2, .halfbands = p->halfbands, .mirrored = rx->mirrored,
        .format = c->set[sid].format, .idle = bytes_per_s > OFTEN_BYTES ? c->hooks.service : NULL};
    sink_ctx_t ctx = {.c = c, .sid = sid, .decimation = espiq_rx_decimation(&cfg)};
    const espiq_rx_sink_t sink = {&ctx, sink_block, sink_gap, sink_service, sink_control};
    return espiq_rx_chain_init(&c->run.chain, &cfg) ? rx->stream_run(p, &sink) : ESPIQ_ERR_ARG;
}

/* Runs the stream until it stops, across restarts. The masked loop is left for a restart, because prepare needs
 * interrupts; what is queued is sent on the way. */
static void run_continuous(espiq_core_t *c, uint8_t sid)
{
    const espiq_rx_engine_t *rx = c->chip->rx;
    espiq_err_t e;
    bool again;
    do {
        const espiq_profile_t *p = espiq_find_profile(&c->caps->streams[sid], c->set[sid].profile);
        e = rx->stream_prepare ? rx->stream_prepare(p) : ESPIQ_OK;
        c->hooks.stream_enter((uint32_t)c->set[sid].frame_samples * espiq_format_bytes(c->set[sid].format));
        c->run.in_loop = true;
        c->run.restart = false;
        c->hooks.receive();               /* bytes that came in before the switch */
        if (e == ESPIQ_OK && c->state[sid] == ESPIQ_STATE_RUNNING && !c->run.restart && !c->reboot_due)
            e = rx->frames ? espiq_rx_frames_run(c, sid) : run_engine(c, sid);
        again = e == ESPIQ_OK && c->state[sid] == ESPIQ_STATE_RUNNING && c->run.restart && !c->reboot_due;
        if (!again) report_end(c, sid, e);
        c->run.in_loop = false;
        c->hooks.stream_leave();
    } while (again);
    c->ran = ESPIQ_RAN_RX;
    if (c->reboot_due) {
        c->reboot_due = false;
        c->hooks.reboot(0);
    }
}

uint32_t espiq_core_poll(espiq_core_t *c, uint32_t now_ms)
{
    c->now_ms = now_ms;
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
        if (c->state[sid] == ESPIQ_STATE_ABORTED) c->state[sid] = ESPIQ_STATE_IDLE;
        if (!espiq_stream_active(c, sid)) continue;
        if (c->caps->streams[sid].dir == 1) {
            espiq_tx_run(c, sid);
            return 0;
        }
        if (c->run.continuous) {
            run_continuous(c, sid);
            return 0;
        }
        if (now_ms - c->run.sinfo_ms >= c->set[sid].sinfo_period_ms) espiq_send_sinfo(c, sid);
        if (!send_data(c, sid)) return RETRY_WAIT_MS;
        if (c->run.next < c->run.count) return 0;
        c->state[sid] = ESPIQ_STATE_ENDED;     /* reported once, then idle (9.2) */
        espiq_stream_announce(c, sid, 1);
        c->state[sid] = ESPIQ_STATE_IDLE;
    }
    return IDLE_WAIT_MS;
}
