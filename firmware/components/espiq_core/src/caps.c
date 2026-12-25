/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * GET_INFO (PROTOCOL.md 5.2, 5.3): the device and the chip's capability record as items. */
#include "core_internal.h"

static void put_stream(espiq_iw_t *w, const espiq_stream_caps_t *s, uint8_t sid)
{
    for (uint8_t i = 0; i < s->n_bands; i++) {
        espiq_iw_begin(w, ESPIQ_CAP_FREQ_RANGE, sid);
        espiq_iw_u64(w, s->bands[i].min_hz);
        espiq_iw_u64(w, s->bands[i].max_hz);
        espiq_iw_end(w);
    }
    for (uint8_t i = 0; i < s->n_profiles; i++) {
        const espiq_profile_t *p = &s->profiles[i];
        espiq_iw_begin(w, ESPIQ_CAP_PROFILE, sid);
        espiq_iw_u16(w, p->id);
        espiq_iw_u32(w, p->rate_num);
        espiq_iw_u32(w, p->rate_den);
        espiq_iw_u32(w, p->usable_bw_hz);
        espiq_iw_u8(w, p->formats);
        espiq_iw_u32(w, p->max_samples);
        espiq_iw_end(w);
    }
    espiq_iw_begin(w, ESPIQ_CAP_GAIN, sid);
    espiq_iw_i32(w, s->gain.min_cdb);
    espiq_iw_i32(w, s->gain.max_cdb);
    espiq_iw_i32(w, s->gain.step_cdb);
    espiq_iw_i32(w, s->gain.default_cdb);
    espiq_iw_u8(w, s->gain.agc);
    espiq_iw_end(w);
    for (uint8_t i = 0; i < s->n_levels; i++) {
        espiq_iw_begin(w, ESPIQ_CAP_LEVEL, sid);
        espiq_iw_u8(w, s->levels[i].format);
        espiq_iw_i32(w, s->levels[i].full_scale);
        espiq_iw_end(w);
    }
}

void espiq_put_info(const espiq_core_t *c, espiq_iw_t *w)
{
    const espiq_device_info_t *d = &c->info;
    const uint8_t dev = ESPIQ_SCOPE_DEVICE;
    espiq_iw_begin(w, ESPIQ_INFO_PROTO, dev);
    espiq_iw_u8(w, ESPIQ_PROTO_MAJOR);
    espiq_iw_u8(w, ESPIQ_PROTO_MINOR);
    espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_CHIP, dev);
    espiq_iw_u16(w, d->chip_id);
    espiq_iw_u16(w, d->chip_rev);
    espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_FW, dev); espiq_iw_str(w, d->fw_version); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_SERIAL, dev); espiq_iw_str(w, d->serial); espiq_iw_end(w);
    espiq_iw_begin(w, ESPIQ_INFO_MAX_PAYLOAD, dev); espiq_iw_u16(w, d->max_payload); espiq_iw_end(w);
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) put_stream(w, &c->caps->streams[sid], sid);
}
