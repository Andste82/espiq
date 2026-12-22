/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Stream control and reports (PROTOCOL.md 7, 8, 9). So far PF_SNAPSHOT: the chip captures the whole burst while
 * STREAM_START is executed, espiq_core_poll() then sends it at the pace of the transport.
 */
#include <string.h>

#include "core_internal.h"
#include "espiq/dsp.h"

#define SINFO_LEN     80u
#define IDLE_WAIT_MS  10u
#define RETRY_WAIT_MS 1u      /* the transport was full */

static void send_sinfo(espiq_core_t *c, uint8_t sid)
{
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_SINFO, &cap);
    if (!p || cap < SINFO_LEN) { c->dropped_out++; return; }
    const espiq_stream_settings_t *t = &c->set[sid];
    const espiq_profile_t *pf = espiq_find_profile(&c->caps->streams[sid], t->profile);
    memset(p, 0, SINFO_LEN);          /* dev_time_us (no DF_DEV_TIME), dropped, missed, retunes: 0 */
    espiq_put_u64(p, c->snap.next);
    espiq_put_u32(p + 8, c->epoch[sid]);
    p[12] = c->state[sid];
    p[13] = t->format;
    espiq_put_u16(p + 14, t->profile);
    espiq_put_u32(p + 24, pf->rate_num);
    espiq_put_u32(p + 28, pf->rate_den);
    espiq_put_u64(p + 32, c->snap.freq_hz);
    espiq_put_u32(p + 40, (uint32_t)c->snap.gain_cdb);
    espiq_put_u32(p + 44, t->gain_mode ? 1u : 0u);
    espiq_put_u32(p + 72, c->info.boot_id);
    c->out.commit(c->out.ctx, ESPIQ_KIND_SINFO, sid, 0, SINFO_LEN, true);
    c->snap.sinfo_ms = c->now_ms;
}

void espiq_stream_announce(espiq_core_t *c, uint8_t sid, uint16_t reason)
{
    send_sinfo(c, sid);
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

    uint64_t count = 0;
    espiq_ir_t r;
    espiq_item_t it;
    espiq_ir_init(&r, a + 1, n - 1);
    while (espiq_ir_next(&r, &it)) {
        if (it.scope != sid) return espiq_fail(w, ESPIQ_ST_BAD_FRAME, it.key, it.scope, 0);
        if (it.key != ESPIQ_KEY_START_COUNT) return espiq_fail(w, ESPIQ_ST_UNKNOWN_KEY, it.key, sid, 0);
        if (it.len < 8) return espiq_fail(w, ESPIQ_ST_BAD_FRAME, it.key, sid, 0);
        count = espiq_get_u64(it.value);
    }
    if (r.bad) return ESPIQ_ST_BAD_FRAME;

    const espiq_stream_caps_t *s = &c->caps->streams[sid];
    const espiq_stream_settings_t *t = &c->set[sid];
    const espiq_profile_t *p = espiq_find_profile(s, t->profile);
    const espiq_rx_engine_t *rx = c->chip->rx;
    if (s->dir != 0 || !(p->flags & ESPIQ_PF_SNAPSHOT) || !rx || !rx->snapshot) return ESPIQ_ST_NOT_SUPPORTED;
    if (count < 1 || count > p->max_samples)
        return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_START_COUNT, sid,
                          count < 1 ? ESPIQ_REASON_BELOW_MIN : ESPIQ_REASON_ABOVE_MAX);
    if (p->frame_multiple > 1 && count % p->frame_multiple)
        return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_START_COUNT, sid, ESPIQ_REASON_NOT_ON_STEP);
    /* SET checked this too, but a later GET_INFO may have lowered the limit */
    if ((uint32_t)t->frame_samples * espiq_format_bytes(t->format) > c->link_max_payload)
        return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_FRAME_SAMPLES, sid, ESPIQ_REASON_ABOVE_MAX);
    if (!c->caps->full_duplex)
        for (uint8_t other = 0; other < c->caps->n_streams; other++)
            if (espiq_stream_active(c, other)) return ESPIQ_ST_BUSY_RADIO;

    espiq_err_t e = c->chip->acquire_radio ? c->chip->acquire_radio(sid) : ESPIQ_OK;
    if (e == ESPIQ_OK) e = rx->snapshot(p, (uint32_t)count, &c->snap.words);
    if (e != ESPIQ_OK) return espiq_status_of(e);

    c->snap.count = (uint32_t)count;
    c->snap.next = 0;
    c->snap.freq_hz = t->freq_hz;
    c->snap.gain_cdb = t->gain_cdb;
    c->state[sid] = ESPIQ_STATE_RUNNING;
    c->epoch[sid]++;
    c->announce = true;
    c->announce_sid = sid;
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
    c->state[sid] = ESPIQ_STATE_IDLE;
    c->announce = true;
    c->announce_sid = sid;
    return ESPIQ_ST_OK;
}

/* Sends the next DATA frame; false if the transport has no room now. */
static bool send_data(espiq_core_t *c, uint8_t sid)
{
    const espiq_stream_settings_t *t = &c->set[sid];
    const uint32_t bytes = espiq_format_bytes(t->format);
    uint32_t n = c->snap.count - c->snap.next;
    if (n > t->frame_samples) n = t->frame_samples;
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_DATA, &cap);
    if (!p || cap < n * bytes) return false;
    espiq_raw_convert(c->snap.words + c->snap.next, n, c->chip->rx->mirrored, t->format, p);
    if (!c->out.commit(c->out.ctx, ESPIQ_KIND_DATA, sid, c->snap.next & 0xffffffu, (uint16_t)(n * bytes), t->data_crc))
        return false;
    c->snap.next += n;
    return true;
}

uint32_t espiq_core_poll(espiq_core_t *c, uint32_t now_ms)
{
    c->now_ms = now_ms;
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
        if (c->state[sid] != ESPIQ_STATE_RUNNING) continue;
        if (now_ms - c->snap.sinfo_ms >= c->set[sid].sinfo_period_ms) send_sinfo(c, sid);
        if (!send_data(c, sid)) return RETRY_WAIT_MS;
        if (c->snap.next < c->snap.count) return 0;
        c->state[sid] = ESPIQ_STATE_ENDED;     /* reported once, then idle (9.2) */
        espiq_stream_announce(c, sid, 1);
        c->state[sid] = ESPIQ_STATE_IDLE;
    }
    return IDLE_WAIT_MS;
}
