/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Continuous receive streams of a chip that filters on another core (espiq_rx_frames_t). The engine writes finished
 * samples into the transport's blocks; this loop only passes the blocks round: empty ones to the engine, full ones to
 * the link. It runs in the control task with interrupts on. No sample is copied or even read here.
 *
 * Every decision about a sample depends on the index in its block, so nothing here is critical in time: the empty
 * blocks at the engine cover the pauses of this core.
 */
#include <string.h>

#include "core_internal.h"

/* Moves the stream to the index of block b; what is missing in between was lost at the engine. */
static void skip_to(espiq_run_t *r, const espiq_block_t *b)
{
    const int32_t gap = (int32_t)(b->index - (uint32_t)r->next);
    if (gap <= 0) return;
    const uint64_t left = r->count ? r->count - r->next : (uint64_t)gap;
    const uint64_t lost = (uint64_t)gap < left ? (uint64_t)gap : left;
    r->next += lost;
    r->dropped += lost;
}

static void send_block(espiq_core_t *c, uint8_t sid, espiq_block_t *b)
{
    espiq_run_t *r = &c->run;
    const espiq_stream_settings_t *t = &c->set[sid];
    if (b->first != r->frames.sent && b->first != r->frames.newest) {     /* between two retunes */
        c->hooks.block_release(b);
        return;
    }
    skip_to(r, b);
    if (b->first != r->frames.sent) {
        /* The settings of a retune take effect with the first sample behind it: the report goes out right before it. */
        r->retunes += (uint16_t)(r->frames.newest - r->frames.sent) / 2u;
        r->frames.sent = r->frames.newest;
        r->freq_hz = c->set[sid].freq_hz;
        r->gain_cdb = c->set[sid].gain_cdb;
        espiq_send_sinfo(c, sid);
    }
    uint32_t n = b->n;
    if (r->count && n > r->count - r->next) n = (uint32_t)(r->count - r->next);
    if (!n) {
        c->hooks.block_release(b);
        return;
    }
    if (!c->hooks.block_send(b, sid, (uint32_t)r->next & 0xffffffu, (uint16_t)(n * espiq_format_bytes(t->format)),
                             t->data_crc))
        r->dropped += n;
    r->next += n;
}

static bool ended(const espiq_core_t *c, uint8_t sid)
{
    const espiq_run_t *r = &c->run;
    return c->state[sid] != ESPIQ_STATE_RUNNING || r->restart || c->reboot_due || (r->count && r->next >= r->count);
}

espiq_err_t espiq_rx_frames_run(espiq_core_t *c, uint8_t sid)
{
    const espiq_rx_frames_t *engine = c->chip->rx->frames;
    espiq_run_t *r = &c->run;
    const espiq_profile_t *p = espiq_find_profile(&c->caps->streams[sid], c->set[sid].profile);
    const espiq_rx_frames_cfg_t cfg = {.format = c->set[sid].format, .frame_samples = c->set[sid].frame_samples};
    const uint32_t bytes = (uint32_t)cfg.frame_samples * espiq_format_bytes(cfg.format);
    espiq_block_t *spare = NULL;            /* an empty block the engine did not want yet */
    memset(&r->frames, 0, sizeof r->frames);
    /* A command between the start and here may have tuned: no block will tell, all samples have these settings. */
    r->report |= r->freq_hz != c->set[sid].freq_hz || r->gain_cdb != c->set[sid].gain_cdb;
    r->freq_hz = c->set[sid].freq_hz;
    r->gain_cdb = c->set[sid].gain_cdb;
    espiq_err_t e = engine->start(p, &cfg);
    while (e == ESPIQ_OK) {
        bool idle = true;
        if (c->chip->alive) c->chip->alive();
        /* Full ones first: then every block the engine holds has room in its ring of full ones. */
        for (espiq_block_t *b; !ended(c, sid) && (b = engine->take());) {
            send_block(c, sid, b);
            idle = false;
        }
        for (uint32_t cap = 0;;) {
            if (!spare && (spare = c->hooks.block_alloc(&cap)) && cap < bytes) e = ESPIQ_ERR_NO_RESOURCE;
            if (!spare || e != ESPIQ_OK || !engine->give(spare)) break;
            spare = NULL;
        }
        if (e != ESPIQ_OK) break;
        c->hooks.receive();                 /* may run any command, STREAM_STOP and SET included */
        c->now_ms = c->hooks.now_ms ? c->hooks.now_ms() : c->now_ms;
        uint32_t overruns = 0;
        e = engine->status(&overruns);
        if (!r->restart) r->missed = overruns;      /* the counters of a restart begin at 0 */
        if (ended(c, sid)) { e = ESPIQ_OK; break; }
        if (r->report || r->next >= r->sinfo_next) espiq_send_sinfo(c, sid);
        if (idle) c->hooks.service();
    }
    engine->stop();
    if (spare) c->hooks.block_release(spare);
    for (espiq_block_t *b; (b = engine->reclaim());) c->hooks.block_release(b);
    return e;
}
