/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Command dispatcher and settings (PROTOCOL.md 4, 5). Capability and information encoding: caps.c; streams:
 * stream.c.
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
    case ESPIQ_ERR_ARG: return ESPIQ_ST_BAD_FRAME;
    case ESPIQ_ERR_RANGE: return ESPIQ_ST_OUT_OF_RANGE;
    case ESPIQ_ERR_NOT_SUPPORTED: return ESPIQ_ST_NOT_SUPPORTED;
    case ESPIQ_ERR_STATE: return ESPIQ_ST_STATE;
    case ESPIQ_ERR_BUSY: return ESPIQ_ST_BUSY_RADIO;
    case ESPIQ_ERR_NO_RESOURCE: return ESPIQ_ST_NO_RESOURCE;
    case ESPIQ_ERR_HW:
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

static int band_of(const espiq_stream_caps_t *s, uint64_t hz)
{
    for (uint8_t i = 0; i < s->n_bands; i++)
        if (hz >= s->bands[i].min_hz && hz <= s->bands[i].max_hz) return i;
    return -1;
}

const espiq_gain_cap_t *espiq_gain_cap(const espiq_stream_caps_t *s, uint8_t band)
{
    const espiq_gain_cap_t *all = NULL;
    for (uint8_t i = 0; i < s->n_gains; i++) {
        if (s->gains[i].band == band) return &s->gains[i];
        if (s->gains[i].band == ESPIQ_BAND_ALL) all = &s->gains[i];
    }
    return all;
}

static bool is_live(const espiq_stream_caps_t *s, uint16_t key)
{
    for (uint8_t i = 0; i < s->n_live_keys; i++)
        if (s->live_keys[i] == key) return true;
    return false;
}

/* Error result: drops partial results and adds ERR_DETAIL (5.3). */
uint16_t espiq_fail(espiq_iw_t *w, uint16_t status, uint16_t key, uint8_t scope, uint16_t reason)
{
    w->len = 0;
    w->overflow = false;
    espiq_iw_begin(w, ESPIQ_KEY_ERR_DETAIL, scope);
    espiq_iw_u16(w, key);
    espiq_iw_u16(w, reason);
    espiq_iw_end(w);
    return status;
}

static int32_t round_step(int64_t v, int64_t base, int64_t step)
{
    if (step <= 0) return (int32_t)v;
    int64_t k = (v - base + step / 2) / step;
    if (v - base < 0) k = -((base - v + step / 2) / step);
    return (int32_t)(base + k * step);
}

/* ---------- defaults ---------- */

static void defaults(espiq_core_t *c, uint8_t sid)
{
    const espiq_stream_caps_t *s = &c->caps->streams[sid];
    espiq_stream_settings_t *st = &c->set[sid];
    memset(st, 0, sizeof *st);
    st->freq_hz = st->wanted_hz = s->n_bands ? s->bands[0].default_hz : 0;
    st->band = 0;
    const espiq_profile_t *p = espiq_find_profile(s, 0);
    st->profile = 0;
    st->format = p ? p->default_format : 0;
    st->frame_samples = p ? p->frame_default : 0;
    const espiq_gain_cap_t *g = espiq_gain_cap(s, 0);
    st->gain_cdb = g ? g->default_cdb : 0;
    for (uint8_t m = 0; m < 8; m++)
        if (s->dc_modes & (1u << m)) st->dc_corr = m;      /* 5.5: the most thorough one */
    st->iq_corr = (s->iq_modes & 0x2u) ? 1 : 0;
    st->data_crc = c->info.transport == ESPIQ_TP_UART ? 1 : 0;
    st->sinfo_period_ms = 100;
}

espiq_err_t espiq_core_init(espiq_core_t *c, const espiq_chip_t *chip, const espiq_device_info_t *info,
                            const espiq_out_t *out, const espiq_hooks_t *hooks)
{
    memset(c, 0, sizeof *c);
    c->chip = chip;
    c->info = *info;
    c->out = *out;
    if (hooks) c->hooks = *hooks;
    return espiq_core_link(c, info->uart_baud);
}

bool espiq_core_idle(const espiq_core_t *c)
{
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++)
        if (espiq_stream_active(c, sid)) return false;
    return true;
}

espiq_err_t espiq_core_link(espiq_core_t *c, uint32_t baud)
{
    const espiq_chip_t *chip = c->chip;
    const espiq_caps_t *caps = chip->caps(c->info.transport, baud);
    if (!caps || caps->n_streams > ESPIQ_MAX_SID + 1) return ESPIQ_ERR_ARG;
    c->caps = caps;
    c->info.uart_baud = baud;
    c->info.flags |= caps->device_flags;
    c->link_max_payload = ESPIQ_MIN_PAYLOAD;
    c->freq_corr_ppb = 0;
    c->have_last = false;
    espiq_err_t first = ESPIQ_OK;
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
        defaults(c, sid);
        espiq_stream_settings_t *st = &c->set[sid];
        if (c->caps->streams[sid].dir != 0) continue;   /* TX streams are tuned when they start */
        espiq_err_t e = ESPIQ_OK;
        if (chip->tune) e = chip->tune(sid, st->wanted_hz, 0, &st->freq_hz);
        if (e == ESPIQ_OK && chip->set_gain) e = chip->set_gain(sid, st->gain_cdb, st->gain_mode != 0, &st->gain_cdb);
        if (e == ESPIQ_OK && chip->set_corrections) e = chip->set_corrections(sid, st->dc_corr, st->iq_corr);
        if (e != ESPIQ_OK && first == ESPIQ_OK) first = e;
    }
    return first;
}

/* ---------- settings encoding ---------- */

static void put_setting(const espiq_core_t *c, espiq_iw_t *w, uint16_t key, uint8_t scope)
{
    const espiq_stream_settings_t *st = scope == ESPIQ_SCOPE_DEVICE ? NULL : &c->set[scope];
    espiq_iw_begin(w, key, scope);
    switch (key) {
    case ESPIQ_KEY_FREQ: espiq_iw_u64(w, st->freq_hz); break;
    case ESPIQ_KEY_FREQ_CORR: espiq_iw_i32(w, c->freq_corr_ppb); break;
    case ESPIQ_KEY_PROFILE: espiq_iw_u16(w, st->profile); break;
    case ESPIQ_KEY_FORMAT: espiq_iw_u8(w, st->format); break;
    case ESPIQ_KEY_BANDWIDTH: espiq_iw_u32(w, st->bandwidth_hz); break;
    case ESPIQ_KEY_GAIN_MODE: espiq_iw_u8(w, st->gain_mode); break;
    case ESPIQ_KEY_GAIN: espiq_iw_i32(w, st->gain_cdb); break;
    case ESPIQ_KEY_DIG_GAIN: espiq_iw_i32(w, st->dig_gain_cdb); break;
    case ESPIQ_KEY_LO_OFFSET: espiq_iw_i32(w, st->lo_offset_hz); break;
    case ESPIQ_KEY_DC_CORR: espiq_iw_u8(w, st->dc_corr); break;
    case ESPIQ_KEY_IQ_CORR: espiq_iw_u8(w, st->iq_corr); break;
    case ESPIQ_KEY_ANTENNA: espiq_iw_u8(w, st->antenna); break;
    case ESPIQ_KEY_FRAME_SAMPLES: espiq_iw_u16(w, st->frame_samples); break;
    case ESPIQ_KEY_DATA_CRC: espiq_iw_u8(w, st->data_crc); break;
    case ESPIQ_KEY_SINFO_PERIOD: espiq_iw_u16(w, st->sinfo_period_ms); break;
    default: break;
    }
    espiq_iw_end(w);
}

/* The settings of a stream, in key order (5.5). */
static const uint16_t rx_keys[] = {
    ESPIQ_KEY_FREQ, ESPIQ_KEY_PROFILE, ESPIQ_KEY_FORMAT, ESPIQ_KEY_BANDWIDTH, ESPIQ_KEY_GAIN_MODE, ESPIQ_KEY_GAIN,
    ESPIQ_KEY_LO_OFFSET, ESPIQ_KEY_DC_CORR, ESPIQ_KEY_IQ_CORR, ESPIQ_KEY_ANTENNA, ESPIQ_KEY_FRAME_SAMPLES,
    ESPIQ_KEY_DATA_CRC, ESPIQ_KEY_SINFO_PERIOD,
};
static const uint16_t tx_keys[] = {
    ESPIQ_KEY_FREQ, ESPIQ_KEY_PROFILE, ESPIQ_KEY_FORMAT, ESPIQ_KEY_BANDWIDTH, ESPIQ_KEY_GAIN, ESPIQ_KEY_DIG_GAIN,
    ESPIQ_KEY_LO_OFFSET, ESPIQ_KEY_DC_CORR, ESPIQ_KEY_IQ_CORR, ESPIQ_KEY_ANTENNA, ESPIQ_KEY_DATA_CRC,
};

static bool key_in(const uint16_t *keys, size_t n, uint16_t key)
{
    for (size_t i = 0; i < n; i++)
        if (keys[i] == key) return true;
    return false;
}

/* Whether (key, scope) names a setting of this device; *vlen = the value's minimum length. */
static bool setting_exists(const espiq_core_t *c, uint16_t key, uint8_t scope, uint8_t *vlen)
{
    static const struct { uint16_t key; uint8_t len; } lens[] = {
        {ESPIQ_KEY_FREQ, 8}, {ESPIQ_KEY_FREQ_CORR, 4}, {ESPIQ_KEY_PROFILE, 2}, {ESPIQ_KEY_FORMAT, 1},
        {ESPIQ_KEY_BANDWIDTH, 4}, {ESPIQ_KEY_GAIN_MODE, 1}, {ESPIQ_KEY_GAIN, 4}, {ESPIQ_KEY_DIG_GAIN, 4},
        {ESPIQ_KEY_LO_OFFSET, 4}, {ESPIQ_KEY_DC_CORR, 1}, {ESPIQ_KEY_IQ_CORR, 1}, {ESPIQ_KEY_ANTENNA, 1},
        {ESPIQ_KEY_FRAME_SAMPLES, 2}, {ESPIQ_KEY_DATA_CRC, 1}, {ESPIQ_KEY_SINFO_PERIOD, 2}, {ESPIQ_KEY_TEMP, 2},
    };
    *vlen = 0;
    for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++)
        if (lens[i].key == key) *vlen = lens[i].len;
    if (!*vlen) return false;
    if (scope == ESPIQ_SCOPE_DEVICE) {
        if (key == ESPIQ_KEY_FREQ_CORR) return (c->info.flags & ESPIQ_DF_FREQ_CORR) != 0;
        if (key == ESPIQ_KEY_TEMP) return c->chip->temperature != NULL;
        return false;
    }
    if (scope >= c->caps->n_streams) return false;
    if (c->caps->streams[scope].dir == 0) return key_in(rx_keys, sizeof rx_keys / sizeof rx_keys[0], key);
    return key_in(tx_keys, sizeof tx_keys / sizeof tx_keys[0], key);
}

static void put_stream_settings(const espiq_core_t *c, espiq_iw_t *w, uint8_t sid)
{
    bool rx = c->caps->streams[sid].dir == 0;
    const uint16_t *k = rx ? rx_keys : tx_keys;
    size_t n = rx ? sizeof rx_keys / sizeof rx_keys[0] : sizeof tx_keys / sizeof tx_keys[0];
    for (size_t i = 0; i < n; i++) put_setting(c, w, k[i], sid);
}

/* ---------- GET ---------- */

static uint16_t cmd_get(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    if (n % 3) return ESPIQ_ST_BAD_FRAME;
    for (size_t i = 0; i < n; i += 3) {
        uint16_t key = espiq_get_u16(a + i);
        uint8_t scope = a[i + 2], vlen;
        if (!setting_exists(c, key, scope, &vlen)) return espiq_fail(w, ESPIQ_ST_UNKNOWN_KEY, key, scope, 0);
        if (key == ESPIQ_KEY_TEMP) {
            int16_t t = 0;
            espiq_err_t e = c->chip->temperature(&t);
            if (e != ESPIQ_OK) return espiq_fail(w, espiq_status_of(e), key, scope, 0);
            espiq_iw_begin(w, key, scope);
            espiq_iw_i16(w, t);
            espiq_iw_end(w);
        } else {
            put_setting(c, w, key, scope);
        }
        if (w->overflow) return espiq_fail(w, ESPIQ_ST_BAD_FRAME, key, scope, 0);   /* reply would exceed 1024 bytes */
    }
    return ESPIQ_ST_OK;
}

/* ---------- SET (5.2) ---------- */

#define FREQ_CORR_MAX 100000     /* ppb; no crystal is worse */

enum { CH_TUNE = 1, CH_GAIN = 2, CH_BW = 4, CH_CORR = 8, CH_ANT = 16, CH_BAND = 32, CH_DIG = 64 };

static uint16_t cmd_set(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    if (n < 1) return ESPIQ_ST_BAD_FRAME;
    const uint8_t flags = a[0];
    espiq_stream_settings_t tmp[ESPIQ_MAX_SID + 1];
    memcpy(tmp, c->set, sizeof tmp);
    int32_t corr = c->freq_corr_ppb;
    uint8_t ch[ESPIQ_MAX_SID + 1] = {0};
    bool touched[ESPIQ_MAX_SID + 1] = {0}, gain_given[ESPIQ_MAX_SID + 1] = {0}, nonlive[ESPIQ_MAX_SID + 1] = {0};
    bool touched_dev = false, corr_changed = false;
    espiq_ir_t r;
    espiq_item_t it;

    /* pass 0: every item names an existing, writable setting with a long enough value */
    espiq_ir_init(&r, a + 1, n - 1);
    while (espiq_ir_next(&r, &it)) {
        uint8_t vlen;
        if (!setting_exists(c, it.key, it.scope, &vlen))
            return espiq_fail(w, ESPIQ_ST_UNKNOWN_KEY, it.key, it.scope, 0);
        if (it.len < vlen) return espiq_fail(w, ESPIQ_ST_BAD_FRAME, it.key, it.scope, 0);
        if (it.key == ESPIQ_KEY_TEMP)
            return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, it.scope, ESPIQ_REASON_READ_ONLY);
    }
    if (r.bad) return ESPIQ_ST_BAD_FRAME;

    /* pass 1: PROFILE first, it resets FORMAT, FRAME_SAMPLES and BANDWIDTH */
    espiq_ir_init(&r, a + 1, n - 1);
    while (espiq_ir_next(&r, &it)) {
        if (it.key != ESPIQ_KEY_PROFILE) continue;
        const espiq_profile_t *p = espiq_find_profile(&c->caps->streams[it.scope], espiq_get_u16(it.value));
        if (!p) return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, it.scope, ESPIQ_REASON_UNSPECIFIED);
        espiq_stream_settings_t *t = &tmp[it.scope];
        if (t->profile != p->id || t->format != p->default_format || t->frame_samples != p->frame_default ||
            t->bandwidth_hz)
            nonlive[it.scope] = true;
        t->profile = p->id;
        t->format = p->default_format;
        t->frame_samples = p->frame_default;
        t->bandwidth_hz = 0;
        ch[it.scope] |= CH_BW;
        touched[it.scope] = true;
    }

    /* pass 2: the other items in order */
    espiq_ir_init(&r, a + 1, n - 1);
    while (espiq_ir_next(&r, &it)) {
        if (it.key == ESPIQ_KEY_PROFILE) continue;
        if (it.scope == ESPIQ_SCOPE_DEVICE) {          /* only FREQ_CORR is writable at device scope */
            int32_t v = (int32_t)espiq_get_u32(it.value);
            if (v < -FREQ_CORR_MAX || v > FREQ_CORR_MAX)
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, it.scope,
                                  v < 0 ? ESPIQ_REASON_BELOW_MIN : ESPIQ_REASON_ABOVE_MAX);
            if (v != corr) corr_changed = true;
            corr = v;
            touched_dev = true;
            continue;
        }
        const uint8_t sid = it.scope;
        const espiq_stream_caps_t *s = &c->caps->streams[sid];
        espiq_stream_settings_t *t = &tmp[sid];
        const espiq_profile_t *p = espiq_find_profile(s, t->profile);
        touched[sid] = true;
        if (!is_live(s, it.key)) nonlive[sid] = true;
        switch (it.key) {
        case ESPIQ_KEY_FREQ: {
            uint64_t hz = espiq_get_u64(it.value);
            int b = band_of(s, hz);
            if (b < 0) {
                uint16_t why = s->n_bands && hz < s->bands[0].min_hz ? ESPIQ_REASON_BELOW_MIN : ESPIQ_REASON_ABOVE_MAX;
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, why);
            }
            const espiq_band_t *bd = &s->bands[b];
            if (bd->step_hz > 1) {
                uint64_t k = (hz - bd->min_hz + bd->step_hz / 2) / bd->step_hz;
                hz = bd->min_hz + k * bd->step_hz;
                if (hz > bd->max_hz) hz -= bd->step_hz;
            }
            if ((uint8_t)b != t->band) { ch[sid] |= CH_BAND | CH_GAIN; nonlive[sid] = true; }
            t->freq_hz = t->wanted_hz = hz;
            t->band = (uint8_t)b;
            ch[sid] |= CH_TUNE;
            break;
        }
        case ESPIQ_KEY_FORMAT: {
            uint8_t f = it.value[0];
            if (f > 7 || !(p->formats & (1u << f)))
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, ESPIQ_REASON_COMBINATION);
            t->format = f;
            break;
        }
        case ESPIQ_KEY_BANDWIDTH: {
            uint32_t hz = espiq_get_u32(it.value);
            bool ok = hz == 0;
            for (uint8_t i = 0; !ok && i < s->n_bw_values; i++) ok = s->bw_values[i] == hz;
            for (uint8_t i = 0; !ok && i < s->n_bw_ranges; i++) {
                const espiq_bw_range_t *br = &s->bw_ranges[i];
                ok = hz >= br->min_hz && hz <= br->max_hz && (!br->step_hz || (hz - br->min_hz) % br->step_hz == 0);
            }
            if (!ok) return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, ESPIQ_REASON_UNSPECIFIED);
            t->bandwidth_hz = hz;
            ch[sid] |= CH_BW;
            break;
        }
        case ESPIQ_KEY_GAIN_MODE: {
            uint8_t m = it.value[0];
            if (m > 1 || (m == 1 && !(s->agc_flags & 1u)))
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, ESPIQ_REASON_UNSPECIFIED);
            t->gain_mode = m;
            ch[sid] |= CH_GAIN;
            break;
        }
        case ESPIQ_KEY_GAIN:
            t->gain_cdb = (int32_t)espiq_get_u32(it.value);   /* checked below, against the final band */
            gain_given[sid] = true;
            ch[sid] |= CH_GAIN;
            break;
        case ESPIQ_KEY_DIG_GAIN: {
            int32_t v = (int32_t)espiq_get_u32(it.value);
            if (v > 0) return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, ESPIQ_REASON_ABOVE_MAX);
            t->dig_gain_cdb = v;
            ch[sid] |= CH_DIG;
            break;
        }
        case ESPIQ_KEY_LO_OFFSET:
            t->lo_offset_hz = (int32_t)espiq_get_u32(it.value);   /* checked below (PF_SHIFT) */
            ch[sid] |= CH_TUNE;
            break;
        case ESPIQ_KEY_DC_CORR:
        case ESPIQ_KEY_IQ_CORR: {
            uint8_t m = it.value[0], modes = it.key == ESPIQ_KEY_DC_CORR ? s->dc_modes : s->iq_modes;
            if (m > 7 || !(modes & (1u << m)))
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, ESPIQ_REASON_UNSPECIFIED);
            if (it.key == ESPIQ_KEY_DC_CORR) t->dc_corr = m; else t->iq_corr = m;
            ch[sid] |= CH_CORR;
            break;
        }
        case ESPIQ_KEY_ANTENNA: {
            uint8_t i = it.value[0];
            if (i >= (s->n_antennas ? s->n_antennas : 1))
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, ESPIQ_REASON_ABOVE_MAX);
            t->antenna = i;
            ch[sid] |= CH_ANT;
            break;
        }
        case ESPIQ_KEY_FRAME_SAMPLES:
            t->frame_samples = espiq_get_u16(it.value);   /* checked below, against the final format */
            break;
        case ESPIQ_KEY_DATA_CRC:
            if (it.value[0] > 1) return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid, ESPIQ_REASON_ABOVE_MAX);
            t->data_crc = it.value[0];
            break;
        case ESPIQ_KEY_SINFO_PERIOD: {
            uint16_t ms = espiq_get_u16(it.value);
            if (ms < 10 || ms > 1000)
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, it.key, sid,
                                  ms < 10 ? ESPIQ_REASON_BELOW_MIN : ESPIQ_REASON_ABOVE_MAX);
            t->sinfo_period_ms = ms;
            break;
        }
        default:
            return espiq_fail(w, ESPIQ_ST_UNKNOWN_KEY, it.key, sid, 0);
        }
    }

    if (corr_changed)   /* like a new FREQ for every stream tuned now; an idle TX stream is tuned at its start */
        for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
            const espiq_stream_caps_t *s = &c->caps->streams[sid];
            if (s->dir == 1 && !espiq_stream_active(c, sid)) continue;
            ch[sid] |= CH_TUNE;
            touched[sid] = true;
            if (!is_live(s, ESPIQ_KEY_FREQ)) nonlive[sid] = true;
        }

    /* final checks: the combination must be valid as a whole */
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
        if (!touched[sid]) continue;
        const espiq_stream_caps_t *s = &c->caps->streams[sid];
        espiq_stream_settings_t *t = &tmp[sid];
        const espiq_profile_t *p = espiq_find_profile(s, t->profile);
        if (!(p->bands & (1u << t->band)))
            return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_PROFILE, sid, ESPIQ_REASON_COMBINATION);
        if (!(p->formats & (1u << t->format)))
            return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_FORMAT, sid, ESPIQ_REASON_COMBINATION);
        if (t->lo_offset_hz && !(p->flags & ESPIQ_PF_SHIFT))
            return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_LO_OFFSET, sid, ESPIQ_REASON_COMBINATION);
        if (s->dir == 0) {
            uint16_t fs = t->frame_samples, mult = p->frame_multiple ? p->frame_multiple : 1;
            if (!fs || fs % mult)
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_FRAME_SAMPLES, sid, ESPIQ_REASON_NOT_ON_STEP);
            if ((uint32_t)fs * espiq_format_bytes(t->format) > c->link_max_payload)
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_FRAME_SAMPLES, sid, ESPIQ_REASON_ABOVE_MAX);
        }
        const espiq_gain_cap_t *g = espiq_gain_cap(s, t->band);
        if (g && (gain_given[sid] || (ch[sid] & CH_BAND))) {
            int32_t v = t->gain_cdb;
            if (gain_given[sid] && (v < g->min_cdb || v > g->max_cdb))
                return espiq_fail(w, ESPIQ_ST_OUT_OF_RANGE, ESPIQ_KEY_GAIN, sid,
                            v < g->min_cdb ? ESPIQ_REASON_BELOW_MIN : ESPIQ_REASON_ABOVE_MAX);
            if (v < g->min_cdb) v = g->min_cdb;     /* band change without GAIN: clamp to the new band (5.2) */
            if (v > g->max_cdb) v = g->max_cdb;
            t->gain_cdb = round_step(v, g->min_cdb, g->step_cdb);
        } else if (!g && gain_given[sid]) {
            return espiq_fail(w, ESPIQ_ST_NOT_SUPPORTED, ESPIQ_KEY_GAIN, sid, 0);
        }
        if (espiq_stream_active(c, sid) && nonlive[sid]) {
            if (!(flags & ESPIQ_SET_ALLOW_RESTART)) return espiq_fail(w, ESPIQ_ST_RESTART_NEEDED, 0, sid, 0);
            /* a snapshot has nothing to continue: the host stops it and starts a new one */
            if (s->dir == 0 && (!c->run.continuous || !(p->flags & ESPIQ_PF_CONTINUOUS)))
                return espiq_fail(w, ESPIQ_ST_NOT_SUPPORTED, 0, sid, 0);
        }
    }

    /* apply: everything is valid, now the hardware */
    const int32_t corr_before = c->freq_corr_ppb;
    c->freq_corr_ppb = corr;
    bool tx_active = false;
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++)
        tx_active |= c->caps->streams[sid].dir == 1 && espiq_stream_active(c, sid);
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
        if (!touched[sid]) continue;
        espiq_stream_settings_t *t = &tmp[sid];
        const espiq_chip_t *chip = c->chip;
        bool rx = c->caps->streams[sid].dir == 0;
        espiq_err_t e = ESPIQ_OK;
        /* while a TX stream has the radio, its end applies the settings of the receiver (espiq_tx_stop) */
        const bool radio = c->caps->full_duplex || !tx_active;
        if (rx && radio && (ch[sid] & CH_TUNE) && chip->tune) {
            uint64_t actual = t->freq_hz;
            /* PHY calls may wait for an interrupt. The samples of a retune are dropped anyway (9.3). */
            const bool unmask = c->run.in_loop && c->hooks.stream_interrupts;
            const espiq_rx_frames_t *frames = c->run.in_loop && c->run.continuous ? chip->rx->frames : NULL;
            if (unmask) c->hooks.stream_interrupts(true);
            if (frames) frames->hold(true);
            e = chip->tune(sid, t->wanted_hz, corr, &actual);
            if (frames) c->run.frames.newest = frames->hold(false);
            if (unmask) c->hooks.stream_interrupts(false);
            t->freq_hz = actual;
            if (e != ESPIQ_OK) c->freq_corr_ppb = corr_before;
        }
        if (e == ESPIQ_OK && rx && radio && (ch[sid] & CH_GAIN) && chip->set_gain)
            e = chip->set_gain(sid, t->gain_cdb, t->gain_mode != 0, &t->gain_cdb);
        if (e == ESPIQ_OK && (ch[sid] & CH_BW) && chip->set_bandwidth) {
            uint32_t actual = t->bandwidth_hz;
            e = chip->set_bandwidth(sid, t->bandwidth_hz, &actual);
            t->bandwidth_hz = actual;
        }
        if (e == ESPIQ_OK && (ch[sid] & CH_CORR) && chip->set_corrections) e = chip->set_corrections(sid, t->dc_corr, t->iq_corr);
        if (e == ESPIQ_OK && (ch[sid] & CH_ANT) && chip->set_antenna) e = chip->set_antenna(sid, t->antenna);
        if (e != ESPIQ_OK) return espiq_fail(w, espiq_status_of(e), 0, sid, 0);
        c->set[sid] = *t;
        if (espiq_stream_active(c, sid)) {
            if (nonlive[sid]) espiq_stream_restart(c, sid);
            else if (rx) espiq_stream_changed(c, sid, ch[sid] & CH_TUNE);
            else if (ch[sid] & CH_DIG) espiq_tx_set_gain(c, sid);
        }
    }

    /* reply: the effective value of every setting of every scope touched */
    if (touched_dev) put_setting(c, w, ESPIQ_KEY_FREQ_CORR, ESPIQ_SCOPE_DEVICE);
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++)
        if (touched[sid]) put_stream_settings(c, w, sid);
    return ESPIQ_ST_OK;
}

/* ---------- dispatcher (4.1, 4.2) ---------- */

static bool idempotent(uint16_t op)
{
    return op == ESPIQ_OP_PING || op == ESPIQ_OP_GET_INFO || op == ESPIQ_OP_GET_CAPS || op == ESPIQ_OP_GET ||
           op == ESPIQ_OP_REG_READ;
}

static uint16_t cmd_link_baud(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    if (n < 4) return ESPIQ_ST_BAD_FRAME;
    if (!c->hooks.link_baud) return ESPIQ_ST_NOT_SUPPORTED;
    if (!espiq_core_idle(c)) return ESPIQ_ST_STATE;
    const uint32_t baud = espiq_get_u32(a);
    if (!c->chip->caps(c->info.transport, baud)) return ESPIQ_ST_OUT_OF_RANGE;
    espiq_put_u32(w->buf, baud);
    w->len = 4;
    c->hooks.link_baud(baud);
    return ESPIQ_ST_OK;
}

static void send_rsp(espiq_core_t *c, uint16_t seq, const uint8_t *payload, uint16_t len)
{
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_RSP, &cap);
    if (!p || cap < len) { c->dropped_out++; return; }
    memcpy(p, payload, len);
    c->out.commit(c->out.ctx, ESPIQ_KIND_RSP, 0, seq, len, true);
}

void espiq_core_on_frame(void *core, const espiq_frame_t *f)
{
    espiq_core_t *c = core;
    c->tx.heard = true;                /* 10.4: any valid frame shows that the host is alive */
    if (f->kind == ESPIQ_KIND_DATA) espiq_tx_data(c, f);
    if (f->kind != ESPIQ_KIND_CMD) return;
    const uint16_t seq = (uint16_t)f->aux;
    c->commands++;
    const uint16_t op = f->len >= 2 ? espiq_get_u16(f->payload) : 0;

    if (!idempotent(op) && c->have_last && seq == c->last_seq && op == c->last_op && f->pcrc_value == c->last_pcrc) {
        c->repeats++;
        send_rsp(c, seq, c->last_rsp, c->last_len);
        return;
    }

    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_RSP, &cap);
    if (!p) { c->dropped_out++; return; }
    if (cap > ESPIQ_MIN_PAYLOAD) cap = ESPIQ_MIN_PAYLOAD;
    espiq_iw_t w;
    espiq_iw_init(&w, p + 4, cap - 4);
    const uint8_t *a = f->payload + 2;
    const size_t n = f->len >= 2 ? f->len - 2u : 0u;
    uint16_t st;

    if (f->len < 2) st = ESPIQ_ST_BAD_FRAME;
    else switch (op) {
    case ESPIQ_OP_PING:
        if (n > ESPIQ_PING_MAX) { st = ESPIQ_ST_BAD_FRAME; break; }
        memcpy(p + 4, a, n);
        w.len = n;           /* PING echoes raw bytes, not items */
        st = ESPIQ_ST_OK;
        break;
    case ESPIQ_OP_GET_INFO: st = espiq_cmd_get_info(c, a, n, &w); break;
    case ESPIQ_OP_GET_CAPS: st = espiq_cmd_get_caps(c, a, n, &w); break;
    case ESPIQ_OP_GET: st = cmd_get(c, a, n, &w); break;
    case ESPIQ_OP_SET: st = cmd_set(c, a, n, &w); break;
    case ESPIQ_OP_STREAM_START: st = espiq_cmd_stream_start(c, a, n, &w); break;
    case ESPIQ_OP_STREAM_STOP: st = espiq_cmd_stream_stop(c, a, n); break;
    case ESPIQ_OP_CALIBRATE: st = ESPIQ_ST_NOT_SUPPORTED; break;
    case ESPIQ_OP_REBOOT:
        st = (n >= 1 && a[0] == 0 && c->hooks.reboot) ? ESPIQ_ST_OK : (n < 1 ? ESPIQ_ST_BAD_FRAME : ESPIQ_ST_NOT_SUPPORTED);
        break;
    case ESPIQ_OP_LINK_BAUD: st = cmd_link_baud(c, a, n, &w); break;
    default: st = ESPIQ_ST_UNKNOWN_OPCODE; break;
    }

    espiq_put_u16(p, op);
    espiq_put_u16(p + 2, st);
    const uint16_t len = (uint16_t)(4 + w.len);
    if (op == ESPIQ_OP_GET_INFO) {
        c->have_last = false;          /* a new host starts here (4.2) */
    } else if (!idempotent(op)) {
        c->have_last = true;
        c->last_seq = seq;
        c->last_op = op;
        c->last_pcrc = f->pcrc_value;
        c->last_len = len;
        memcpy(c->last_rsp, p, len);
    }
    c->out.commit(c->out.ctx, ESPIQ_KIND_RSP, 0, seq, len, true);
    if (c->announce) {
        c->announce = false;
        espiq_stream_announce(c, c->announce_sid, c->announce_reason);
    }
    if (op == ESPIQ_OP_REBOOT && st == ESPIQ_ST_OK) {
        if (c->run.in_loop) c->reboot_due = true;     /* the RSP leaves with the loop */
        else c->hooks.reboot(a[0]);
    }
}

void espiq_core_send_boot(espiq_core_t *c)
{
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_EVT, &cap);
    if (!p || cap < 6) { c->dropped_out++; return; }
    espiq_put_u16(p, ESPIQ_EVT_BOOT);
    espiq_put_u32(p + 2, c->info.reset_reason);
    c->out.commit(c->out.ctx, ESPIQ_KIND_EVT, 0, 0, 6, true);
}

/* Per period of a second. Any second overlaps two of them, so it has at most the 20 events of PROTOCOL.md 8. */
#define LOGS_MAX 10u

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
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_EVT, &cap);
    if (!p || cap < 3) { c->dropped_out++; return; }
    if (n > ESPIQ_LOG_MAX) n = ESPIQ_LOG_MAX;
    if (n > cap - 3) n = cap - 3;
    espiq_put_u16(p, ESPIQ_EVT_LOG);
    p[2] = level;
    memcpy(p + 3, text, n);
    c->out.commit(c->out.ctx, ESPIQ_KIND_EVT, 0, 0, (uint16_t)(3 + n), true);
}

bool espiq_core_len_check(void *core, uint8_t kind, uint8_t sid, uint16_t len)
{
    const espiq_core_t *c = core;
    if (kind != ESPIQ_KIND_DATA) return true;
    if (sid >= c->caps->n_streams) return false;
    const espiq_stream_settings_t *t = &c->set[sid];
    const espiq_profile_t *p = espiq_find_profile(&c->caps->streams[sid], t->profile);
    uint32_t unit = (uint32_t)espiq_format_bytes(t->format) * (p && p->frame_multiple ? p->frame_multiple : 1u);
    return len % unit == 0;
}
