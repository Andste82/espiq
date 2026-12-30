/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Command dispatcher and settings (PROTOCOL.md 4, 5.4). Information about the device: caps.c; streams: stream.c.
 */
#include "espiq/core.h"

#include <string.h>

#include "espiq/items.h"
#include "core_internal.h"

/* ---------- helpers ---------- */

uint16_t espiq_status_of(espiq_err_t e)
{
    switch (e) {
    case ESPIQ_OK: return ESPIQ_ST_OK;
    case ESPIQ_ERR_RANGE: return ESPIQ_ST_OUT_OF_RANGE;
    case ESPIQ_ERR_STATE: return ESPIQ_ST_STATE;
    default: return ESPIQ_ST_HW_FAIL;
    }
}

uint8_t espiq_format_bytes(uint8_t format) { return format == ESPIQ_FMT_CI8 ? 2u : 4u; }

const espiq_profile_t *espiq_find_profile(const espiq_stream_caps_t *s, uint16_t id)
{
    for (uint8_t i = 0; i < s->n_profiles; i++)
        if (s->profiles[i].id == id) return &s->profiles[i];
    return NULL;
}

static uint8_t default_format(const espiq_profile_t *p)
{
    return p->formats & 1u << ESPIQ_FMT_CI16 ? ESPIQ_FMT_CI16 : ESPIQ_FMT_CI8;
}

static const espiq_band_t *band_of(const espiq_stream_caps_t *s, uint64_t hz)
{
    for (uint8_t i = 0; i < s->n_bands; i++)
        if (hz >= s->bands[i].min_hz && hz <= s->bands[i].max_hz) return &s->bands[i];
    return NULL;
}

/* ---------- defaults ---------- */

espiq_err_t espiq_core_init(espiq_core_t *c, const espiq_chip_t *chip, const espiq_device_info_t *info,
                            const espiq_out_t *out, const espiq_hooks_t *hooks)
{
    memset(c, 0, sizeof *c);
    c->chip = chip;
    c->info = *info;
    if (!c->info.rx_payload) c->info.rx_payload = ESPIQ_RX_BYTES;
    c->out = *out;
    if (hooks) c->hooks = *hooks;
    return espiq_core_link(c, info->baud);
}

bool espiq_core_idle(const espiq_core_t *c)
{
    return !espiq_stream_active(c, ESPIQ_SID_RX) && !espiq_stream_active(c, ESPIQ_SID_TX);
}

espiq_err_t espiq_core_link(espiq_core_t *c, uint32_t baud)
{
    const espiq_chip_t *chip = c->chip;
    const espiq_caps_t *caps = chip->caps(baud);
    if (!caps || caps->n_streams > ESPIQ_STREAMS) return ESPIQ_ERR_ARG;
    c->caps = caps;
    c->info.baud = baud;
    c->freq_corr_ppb = 0;
    c->have_last = false;
    memset(c->set, 0, sizeof c->set);
    for (uint8_t sid = 0; sid < caps->n_streams; sid++) {
        const espiq_stream_caps_t *s = &caps->streams[sid];
        c->set[sid].freq_hz = c->set[sid].wanted_hz = s->bands[0].default_hz;
        c->set[sid].profile = s->profiles[0].id;
        c->set[sid].format = default_format(&s->profiles[0]);
        c->set[sid].gain_cdb = s->gain.default_cdb;
    }
    /* the transmitter is tuned when it starts */
    espiq_stream_settings_t *rx = &c->set[ESPIQ_SID_RX];
    espiq_err_t e = chip->tune ? chip->tune(ESPIQ_SID_RX, rx->wanted_hz, 0, &rx->freq_hz) : ESPIQ_OK;
    if (e == ESPIQ_OK && chip->set_gain) e = chip->set_gain(ESPIQ_SID_RX, rx->gain_cdb, false, &rx->gain_cdb);
    return e;
}

/* ---------- SET (5.4) ---------- */

#define FREQ_CORR_MAX 100000     /* ppb; no crystal is worse */

static uint8_t value_len(uint16_t key)
{
    switch (key) {
    case ESPIQ_KEY_FREQ: return 8;
    case ESPIQ_KEY_FREQ_CORR:
    case ESPIQ_KEY_GAIN: return 4;
    case ESPIQ_KEY_PROFILE: return 2;
    case ESPIQ_KEY_FORMAT:
    case ESPIQ_KEY_GAIN_MODE: return 1;
    default: return 0;
    }
}

static void put_settings(const espiq_core_t *c, espiq_iw_t *w)
{
    espiq_iw_begin(w, ESPIQ_KEY_FREQ_CORR, ESPIQ_SCOPE_DEVICE); espiq_iw_i32(w, c->freq_corr_ppb); espiq_iw_end(w);
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
        const espiq_stream_settings_t *t = &c->set[sid];
        espiq_iw_begin(w, ESPIQ_KEY_FREQ, sid); espiq_iw_u64(w, t->freq_hz); espiq_iw_end(w);
        espiq_iw_begin(w, ESPIQ_KEY_PROFILE, sid); espiq_iw_u16(w, t->profile); espiq_iw_end(w);
        espiq_iw_begin(w, ESPIQ_KEY_FORMAT, sid); espiq_iw_u8(w, t->format); espiq_iw_end(w);
        espiq_iw_begin(w, ESPIQ_KEY_GAIN_MODE, sid); espiq_iw_u8(w, t->gain_mode); espiq_iw_end(w);
        espiq_iw_begin(w, ESPIQ_KEY_GAIN, sid); espiq_iw_i32(w, t->gain_cdb); espiq_iw_end(w);
    }
}

/* One item into the settings t of its stream, or *corr. PROFILE is not checked again: its pass came first. */
static uint16_t take_item(const espiq_core_t *c, const espiq_item_t *it, espiq_stream_settings_t *t, int32_t *corr)
{
    if (it->scope == ESPIQ_SCOPE_DEVICE) {
        *corr = (int32_t)espiq_get_u32(it->value);
        return *corr < -FREQ_CORR_MAX || *corr > FREQ_CORR_MAX ? ESPIQ_ST_OUT_OF_RANGE : ESPIQ_ST_OK;
    }
    const espiq_stream_caps_t *s = &c->caps->streams[it->scope];
    const espiq_gain_cap_t *g = &s->gain;
    if (it->key == ESPIQ_KEY_FREQ) {
        const uint64_t hz = espiq_get_u64(it->value);
        const espiq_band_t *b = band_of(s, hz);
        if (!b) return ESPIQ_ST_OUT_OF_RANGE;
        t->wanted_hz = b->min_hz + (hz - b->min_hz + b->step_hz / 2) / b->step_hz * b->step_hz;
        if (t->wanted_hz > b->max_hz) t->wanted_hz -= b->step_hz;
        t->freq_hz = t->wanted_hz;
    } else if (it->key == ESPIQ_KEY_FORMAT) {
        const uint8_t f = it->value[0];
        if (f > 7 || !(espiq_find_profile(s, t->profile)->formats & 1u << f)) return ESPIQ_ST_OUT_OF_RANGE;
        t->format = f;
    } else if (it->key == ESPIQ_KEY_GAIN_MODE) {
        if (it->value[0] > g->agc) return ESPIQ_ST_OUT_OF_RANGE;
        t->gain_mode = it->value[0];
    } else if (it->key == ESPIQ_KEY_GAIN) {
        const int32_t v = (int32_t)espiq_get_u32(it->value);
        if (v < g->min_cdb || v > g->max_cdb) return ESPIQ_ST_OUT_OF_RANGE;
        t->gain_cdb = g->min_cdb + (v - g->min_cdb + g->step_cdb / 2) / g->step_cdb * g->step_cdb;
    }
    return ESPIQ_ST_OK;
}

/* The receiver's radio settings into the hardware. */
static espiq_err_t apply_rx(espiq_core_t *c, espiq_stream_settings_t *t, int32_t corr, bool tune, bool gain)
{
    const espiq_chip_t *chip = c->chip;
    espiq_err_t e = ESPIQ_OK;
    if (tune && chip->tune) {
        /* PHY calls may wait for an interrupt. The samples of a retune are dropped anyway (6.3). */
        const bool in_loop = c->run.in_loop && c->run.continuous;
        const bool unmask = in_loop && c->hooks.stream_interrupts;
        const espiq_rx_frames_t *frames = in_loop ? chip->rx->frames : NULL;
        if (unmask) c->hooks.stream_interrupts(true);
        if (frames) frames->hold(true);
        e = chip->tune(ESPIQ_SID_RX, t->wanted_hz, corr, &t->freq_hz);
        if (frames) c->run.frames.newest = frames->hold(false);
        if (unmask) c->hooks.stream_interrupts(false);
    }
    if (e == ESPIQ_OK && gain && chip->set_gain)
        e = chip->set_gain(ESPIQ_SID_RX, t->gain_cdb, t->gain_mode != 0, &t->gain_cdb);
    return e;
}

static uint16_t cmd_set(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    espiq_stream_settings_t t[ESPIQ_STREAMS];
    memcpy(t, c->set, sizeof t);
    int32_t corr = c->freq_corr_ppb;
    bool tune = false, gain[ESPIQ_STREAMS] = {false, false};
    const bool tx_active = espiq_stream_active(c, ESPIQ_SID_TX);
    espiq_ir_t r;
    espiq_item_t it;

    /* first pass: every item is a setting that may change now; PROFILE, because it resets FORMAT */
    espiq_ir_init(&r, a, n);
    while (espiq_ir_next(&r, &it)) {
        const uint8_t len = value_len(it.key);
        const bool device = it.key == ESPIQ_KEY_FREQ_CORR;
        if (!len || (device ? it.scope != ESPIQ_SCOPE_DEVICE : it.scope >= c->caps->n_streams)) return ESPIQ_ST_UNKNOWN;
        if (it.len < len) return ESPIQ_ST_BAD_FRAME;
        const bool level = it.key == ESPIQ_KEY_GAIN || it.key == ESPIQ_KEY_GAIN_MODE;
        const bool live = level || (it.key == ESPIQ_KEY_FREQ && it.scope == ESPIQ_SID_RX);
        if (device ? tx_active : !live && espiq_stream_active(c, it.scope)) return ESPIQ_ST_STATE;
        if (device || (it.key == ESPIQ_KEY_FREQ && it.scope == ESPIQ_SID_RX)) tune = true;
        if (level) gain[it.scope] = true;
        if (it.key != ESPIQ_KEY_PROFILE) continue;
        const espiq_profile_t *p = espiq_find_profile(&c->caps->streams[it.scope], espiq_get_u16(it.value));
        if (!p) return ESPIQ_ST_OUT_OF_RANGE;
        t[it.scope].profile = p->id;
        t[it.scope].format = default_format(p);
    }
    if (r.bad) return ESPIQ_ST_BAD_FRAME;
    espiq_ir_init(&r, a, n);
    while (espiq_ir_next(&r, &it)) {
        const uint16_t st = take_item(c, &it, it.scope < ESPIQ_STREAMS ? &t[it.scope] : NULL, &corr);
        if (st != ESPIQ_ST_OK) return st;
    }

    /* Everything is valid: now the hardware. While the transmitter has the radio, its end applies the settings of the
     * receiver (espiq_tx_stop). */
    if (!tx_active && (tune || gain[ESPIQ_SID_RX])) {
        const espiq_err_t e = apply_rx(c, &t[ESPIQ_SID_RX], corr, tune, gain[ESPIQ_SID_RX]);
        if (e != ESPIQ_OK) return espiq_status_of(e);
    }
    memcpy(c->set, t, sizeof t);
    c->freq_corr_ppb = corr;
    if (espiq_stream_active(c, ESPIQ_SID_RX) && (tune || gain[ESPIQ_SID_RX])) espiq_rx_changed(c, tune);
    if (tx_active && gain[ESPIQ_SID_TX]) espiq_tx_set_gain(c);
    put_settings(c, w);
    return ESPIQ_ST_OK;
}

/* ---------- dispatcher (4.1, 4.2) ---------- */

static uint16_t cmd_link_baud(espiq_core_t *c, const uint8_t *a, size_t n)
{
    if (n < 4) return ESPIQ_ST_BAD_FRAME;
    if (!c->hooks.link_baud) return ESPIQ_ST_UNKNOWN;
    if (!espiq_core_idle(c)) return ESPIQ_ST_STATE;
    const uint32_t baud = espiq_get_u32(a);
    if (!baud || !c->chip->caps(baud)) return ESPIQ_ST_OUT_OF_RANGE;
    c->hooks.link_baud(baud);
    return ESPIQ_ST_OK;
}

static uint16_t execute(espiq_core_t *c, uint16_t op, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    switch (op) {
    case ESPIQ_OP_PING:
        if (n > w->cap) return ESPIQ_ST_BAD_FRAME;
        memcpy(w->buf, a, n);
        w->len = n;           /* raw bytes, not items */
        return ESPIQ_ST_OK;
    case ESPIQ_OP_GET_INFO: espiq_put_info(c, w); return ESPIQ_ST_OK;
    case ESPIQ_OP_SET: return cmd_set(c, a, n, w);
    case ESPIQ_OP_START: return espiq_cmd_start(c, a, n);
    case ESPIQ_OP_STOP: return espiq_cmd_stop(c);
    case ESPIQ_OP_LINK_BAUD: return cmd_link_baud(c, a, n);
    case ESPIQ_OP_REBOOT:
        if (!c->hooks.reboot) return ESPIQ_ST_UNKNOWN;
        if (!espiq_core_idle(c) || c->run.in_loop) return ESPIQ_ST_STATE;
        c->reboot_due = true;
        return ESPIQ_ST_OK;
    default: return ESPIQ_ST_UNKNOWN;
    }
}

void espiq_core_on_frame(void *core, const espiq_frame_t *f)
{
    espiq_core_t *c = core;
    c->tx.heard = true;                /* 7.4: any valid frame shows that the host is alive */
    if (f->kind == ESPIQ_KIND_DATA) espiq_tx_data(c, f);
    if (f->kind != ESPIQ_KIND_CMD) return;
    c->commands++;
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_RSP, &cap);
    if (!p || cap < ESPIQ_MIN_PAYLOAD) { c->dropped_out++; return; }

    const uint16_t seq = (uint16_t)f->aux;
    if (c->have_last && seq == c->last_seq && f->pcrc_value == c->last_pcrc) {      /* a repeat is not executed */
        c->repeats++;
        memcpy(p, c->last_rsp, c->last_len);
        c->out.commit(c->out.ctx, ESPIQ_KIND_RSP, 0, seq, c->last_len, true);
        return;
    }
    espiq_iw_t w;
    espiq_iw_init(&w, p + 4, ESPIQ_MIN_PAYLOAD - 4);
    const uint16_t op = f->len >= 2 ? espiq_get_u16(f->payload) : 0;
    const uint16_t st = f->len >= 2 ? execute(c, op, f->payload + 2, f->len - 2u, &w) : ESPIQ_ST_BAD_FRAME;
    espiq_put_u16(p, op);
    espiq_put_u16(p + 2, st);
    c->have_last = true;
    c->last_seq = seq;
    c->last_pcrc = f->pcrc_value;
    c->last_len = (uint16_t)(4 + w.len);
    memcpy(c->last_rsp, p, c->last_len);
    c->out.commit(c->out.ctx, ESPIQ_KIND_RSP, 0, seq, c->last_len, true);
    if (c->announce) {
        c->announce = false;
        espiq_stream_announce(c, c->announce_sid);
    }
    if (c->reboot_due) {
        c->reboot_due = false;
        c->hooks.reboot();
    }
}

#define LOGS_MAX 10u              /* per second: they share the line with the samples */

void espiq_core_log(espiq_core_t *c, uint8_t level, const char *text)
{
    const uint32_t now = c->hooks.now_ms ? c->hooks.now_ms() : c->now_ms;
    if (now - c->log_ms >= 1000u) {
        c->log_ms = now;
        c->logs = 0;
    }
    if (c->logs >= LOGS_MAX) return;
    c->logs++;
    size_t cap, n = strlen(text);
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_LOG, &cap);
    if (!p || cap < 1) { c->dropped_out++; return; }
    if (n > ESPIQ_LOG_MAX) n = ESPIQ_LOG_MAX;
    if (n > cap - 1) n = cap - 1;
    p[0] = level;
    memcpy(p + 1, text, n);
    c->out.commit(c->out.ctx, ESPIQ_KIND_LOG, 0, 0, (uint16_t)(1 + n), true);
}

bool espiq_core_len_check(void *core, uint8_t kind, uint8_t sid, uint16_t len)
{
    const espiq_core_t *c = core;
    if (kind != ESPIQ_KIND_DATA) return true;
    return sid < c->caps->n_streams && len % espiq_format_bytes(c->set[sid].format) == 0;
}
