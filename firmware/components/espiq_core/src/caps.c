/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * GET_INFO (PROTOCOL.md 6.2) and GET_CAPS (6.3, 6.4): encodes the chip's static capability record into items.
 * GET_CAPS is paged so every reply stays within 1024 bytes (3.4). Pages are cut deterministically: the encoder runs
 * through all items for every request and keeps those of the requested page, so no state is kept between pages.
 */
#include <string.h>

#include "core_internal.h"

typedef struct {
    uint16_t want, page;
    size_t used, cap;
    espiq_iw_t *out;
    bool more;
    uint8_t scratch[ESPIQ_ITEM_HDR + ESPIQ_ITEM_MAX];
    espiq_iw_t w;   /* builds one item in scratch */
} pager_t;

static espiq_iw_t *item(pager_t *pg, uint16_t key, uint8_t scope)
{
    espiq_iw_init(&pg->w, pg->scratch, sizeof pg->scratch);
    espiq_iw_begin(&pg->w, key, scope);
    return &pg->w;
}

static void done(pager_t *pg)
{
    if (!espiq_iw_end(&pg->w)) return;   /* cannot happen with static caps that respect the 255-byte value limit */
    size_t n = pg->w.len;
    if (pg->used + n > pg->cap) { pg->page++; pg->used = 0; }
    pg->used += n;
    if (pg->page == pg->want) {
        memcpy(pg->out->buf + pg->out->len, pg->scratch, n);
        pg->out->len += n;
    } else if (pg->page > pg->want) {
        pg->more = true;
    }
}

static void put_profile(espiq_iw_t *w, const espiq_profile_t *p)
{
    espiq_iw_u16(w, p->id);
    espiq_iw_u32(w, p->rate_num);
    espiq_iw_u32(w, p->rate_den);
    espiq_iw_u32(w, p->usable_bw_hz);
    espiq_iw_u16(w, p->alias_cdb);
    espiq_iw_u16(w, p->flags);
    espiq_iw_u8(w, p->formats);
    espiq_iw_u8(w, p->default_format);
    espiq_iw_u16(w, p->frame_default);
    espiq_iw_u16(w, p->frame_multiple);
    espiq_iw_u32(w, p->max_samples);
    espiq_iw_u32(w, p->length_multiple);
    espiq_iw_u32(w, p->native_num);
    espiq_iw_u32(w, p->native_den);
    espiq_iw_u16(w, p->load_permille);
    espiq_iw_u16(w, p->bands);
    espiq_iw_str(w, p->name);
}

static void emit_stream(pager_t *pg, const espiq_stream_caps_t *s, uint8_t sid)
{
    espiq_iw_t *w;
    w = item(pg, ESPIQ_CAP_STREAM, sid); espiq_iw_u8(w, s->dir); espiq_iw_str(w, s->name); done(pg);
    for (uint8_t i = 0; i < s->n_bands; i++) {
        const espiq_band_t *b = &s->bands[i];
        w = item(pg, ESPIQ_CAP_FREQ_RANGE, sid);
        espiq_iw_u64(w, b->min_hz); espiq_iw_u64(w, b->max_hz); espiq_iw_u64(w, b->default_hz);
        espiq_iw_u32(w, b->step_hz); espiq_iw_u8(w, b->verified);
        done(pg);
    }
    for (uint8_t i = 0; i < s->n_profiles; i++) { w = item(pg, ESPIQ_CAP_PROFILE, sid); put_profile(w, &s->profiles[i]); done(pg); }
    for (uint8_t i = 0; i < s->n_gains; i++) {
        const espiq_gain_cap_t *g = &s->gains[i];
        w = item(pg, ESPIQ_CAP_GAIN, sid);
        espiq_iw_u8(w, g->band); espiq_iw_i32(w, g->min_cdb); espiq_iw_i32(w, g->max_cdb);
        espiq_iw_i32(w, g->step_cdb); espiq_iw_i32(w, g->default_cdb); espiq_iw_u8(w, g->kind);
        done(pg);
    }
    for (uint8_t i = 0; i < s->n_bw_ranges; i++) {
        w = item(pg, ESPIQ_CAP_BW_RANGE, sid);
        espiq_iw_u32(w, s->bw_ranges[i].min_hz); espiq_iw_u32(w, s->bw_ranges[i].max_hz); espiq_iw_u32(w, s->bw_ranges[i].step_hz);
        done(pg);
    }
    for (uint8_t i = 0; i < s->n_bw_values; i++) { w = item(pg, ESPIQ_CAP_BW_VALUE, sid); espiq_iw_u32(w, s->bw_values[i]); done(pg); }
    for (uint8_t i = 0; i < s->n_live_keys; i++) { w = item(pg, ESPIQ_CAP_LIVE_KEYS, sid); espiq_iw_u16(w, s->live_keys[i]); done(pg); }
    w = item(pg, ESPIQ_CAP_AGC, sid); espiq_iw_u8(w, s->agc_flags); done(pg);
    w = item(pg, ESPIQ_CAP_TUNE_TIME, sid); espiq_iw_u32(w, s->tune_us); espiq_iw_u32(w, s->band_change_us); done(pg);
    for (uint8_t i = 0; i < s->n_antennas; i++) { w = item(pg, ESPIQ_CAP_ANTENNA, sid); espiq_iw_str(w, s->antennas[i]); done(pg); }
    if (s->dir == 1) { w = item(pg, ESPIQ_CAP_TX_BUFFER, sid); espiq_iw_u32(w, s->tx_ring); espiq_iw_u32(w, s->tx_reserve); done(pg); }
    for (uint8_t i = 0; i < s->n_levels; i++) {
        w = item(pg, ESPIQ_CAP_LEVEL, sid);
        espiq_iw_u8(w, s->levels[i].band); espiq_iw_u8(w, s->levels[i].format); espiq_iw_i32(w, s->levels[i].full_scale);
        done(pg);
    }
    w = item(pg, ESPIQ_CAP_CORR, sid); espiq_iw_u8(w, s->dc_modes); espiq_iw_u8(w, s->iq_modes); espiq_iw_u8(w, s->calibrate); done(pg);
}

uint16_t espiq_cmd_get_caps(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    if (n < 2) return ESPIQ_ST_BAD_FRAME;
    if (w->cap < 2) return ESPIQ_ST_NO_RESOURCE;
    pager_t pg;
    pg.want = espiq_get_u16(a);
    pg.page = 0;
    pg.used = 0;
    pg.more = false;
    pg.out = w;
    w->len = 2;                 /* next_page goes first */
    pg.cap = w->cap - 2;
    const espiq_caps_t *k = c->caps;
    for (uint8_t sid = 0; sid < k->n_streams; sid++) emit_stream(&pg, &k->streams[sid], sid);
    espiq_iw_t *it = item(&pg, ESPIQ_CAP_DUPLEX, ESPIQ_SCOPE_DEVICE); espiq_iw_u8(it, k->full_duplex); espiq_iw_u32(it, k->switch_us); done(&pg);
    for (uint8_t i = 0; i < k->n_sensors; i++) { it = item(&pg, ESPIQ_CAP_SENSORS, ESPIQ_SCOPE_DEVICE); espiq_iw_u16(it, k->sensors[i]); done(&pg); }
    it = item(&pg, ESPIQ_CAP_THROUGHPUT, ESPIQ_SCOPE_DEVICE); espiq_iw_u32(it, k->throughput_up); espiq_iw_u32(it, k->throughput_down); done(&pg);
    if (pg.page < pg.want) { w->len = 0; return ESPIQ_ST_OUT_OF_RANGE; }
    espiq_put_u16(w->buf, pg.more ? (uint16_t)(pg.want + 1) : 0);
    return ESPIQ_ST_OK;
}

uint16_t espiq_cmd_get_info(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w)
{
    if (n < 2) return ESPIQ_ST_BAD_FRAME;
    uint16_t host_max = espiq_get_u16(a);
    if (host_max < ESPIQ_MIN_PAYLOAD) return ESPIQ_ST_BAD_FRAME;
    c->link_max_payload = host_max < c->info.max_payload ? host_max : c->info.max_payload;
    const espiq_device_info_t *d = &c->info;
    const uint8_t dev = ESPIQ_SCOPE_DEVICE;
    espiq_iw_begin(w, ESPIQ_INFO_PROTO, dev); espiq_iw_u8(w, ESPIQ_PROTO_MAJOR); espiq_iw_u8(w, ESPIQ_PROTO_MINOR); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_CHIP, dev); espiq_iw_u16(w, d->chip_id); espiq_iw_u16(w, d->chip_rev); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_FW, dev); espiq_iw_str(w, d->fw_version); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_BUILD, dev); espiq_iw_str(w, d->build_id); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_SERIAL, dev); espiq_iw_str(w, d->serial); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_REF_CLOCK, dev); espiq_iw_u32(w, d->ref_clock_hz); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_MAX_PAYLOAD, dev); espiq_iw_u16(w, d->max_payload); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_TRANSPORT, dev); espiq_iw_u8(w, d->transport); espiq_iw_u32(w, d->uart_baud); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_FLAGS, dev); espiq_iw_u32(w, d->flags); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_BOOT_ID, dev); espiq_iw_u32(w, d->boot_id); espiq_iw_end(w);
    return w->overflow ? ESPIQ_ST_NO_RESOURCE : ESPIQ_ST_OK;
}
