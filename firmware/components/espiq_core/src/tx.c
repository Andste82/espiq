/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Transmit streams (PROTOCOL.md 10): the samples between the host and the chip's engine, credit, reports, dead-man
 * rule.
 *
 * Two contexts share espiq_tx_run_t: the control task appends blocks of samples; the engine's interrupt reads them in
 * tx_pull() and advances `play`. The interrupt never waits: what has not arrived is played as zero, and the task then
 * finds `play` ahead of `contig` and moves on. An engine with its own filter takes the samples with tx_span() instead,
 * from the control task.
 */
#include <string.h>

#include "core_internal.h"
#include "espiq/platform.h"

#define TXSTAT_LEN    72u
#define DEADMAN_MS    500u     /* 10.4 */
#define LOOP_STAT_MS  100u     /* 10.2 */
#define PULL_MAX      16u      /* samples per piece in the interrupt, for its stack */

/* A 64-bit counter of the interrupt. The task may be interrupted between the two halves, so it reads twice. */
static uint64_t read_counter(const volatile uint64_t *v)
{
    uint64_t a = *v, b;
    while ((b = *v) != a) a = b;
    return b;
}

static const espiq_stream_caps_t *caps_of(const espiq_core_t *c, uint8_t sid) { return &c->caps->streams[sid]; }

/* The index the host must not reach (10.2). */
static uint64_t credit(const espiq_core_t *c, uint8_t sid)
{
    const espiq_stream_caps_t *s = caps_of(c, sid);
    if (c->tx.loop) return c->tx.count;
    return read_counter(&c->tx.play) + s->tx_ring - s->tx_reserve;
}

/* After an underrun the samples up to play count as arrived: they went out as zeros. */
static void catch_up(espiq_tx_run_t *t)
{
    const uint64_t play = read_counter(&t->play);
    if (play > t->contig) t->contig = play;
}

void espiq_tx_report(espiq_core_t *c, uint8_t sid)
{
    espiq_tx_run_t *t = &c->tx;
    size_t cap;
    uint8_t *p = c->out.begin(c->out.ctx, ESPIQ_KIND_TXSTAT, &cap);
    if (!p || cap < TXSTAT_LEN) { c->dropped_out++; return; }
    if (!t->loop) catch_up(t);
    memset(p, 0, TXSTAT_LEN);
    p[0] = c->state[sid];
    espiq_put_u32(p + 4, c->epoch[sid]);
    espiq_put_u64(p + 8, read_counter(&t->play));
    espiq_put_u64(p + 16, t->contig);
    espiq_put_u64(p + 24, credit(c, sid));
    espiq_put_u64(p + 32, read_counter(&t->underrun));
    espiq_put_u64(p + 40, t->lost);
    espiq_put_u64(p + 48, t->discarded);
    espiq_put_u64(p + 56, c->hooks.data_crc_errors ? *c->hooks.data_crc_errors - t->crc_before : 0u);
    espiq_put_u32(p + 64, c->info.boot_id);
    c->out.commit(c->out.ctx, ESPIQ_KIND_TXSTAT, sid, 0, TXSTAT_LEN, true);
    t->stat_ms = c->now_ms;
    t->stat_due = false;
}

/* ---------- samples in ---------- */

/* Releases the blocks in front of the one the interrupt reads. */
static void reclaim(espiq_core_t *c)
{
    espiq_tx_run_t *t = &c->tx;
    if (t->loop) return;                                   /* a loop keeps its samples for a change of the gain */
    while (t->oldest != t->current) {
        espiq_block_t *b = t->oldest;
        t->oldest = b->next;
        c->hooks.block_release(b);
    }
}

static void release_list(espiq_core_t *c, espiq_block_t *b)
{
    while (b) {
        espiq_block_t *next = b->next;
        c->hooks.block_release(b);
        b = next;
    }
}

static void release_all(espiq_core_t *c)
{
    release_list(c, c->tx.oldest);
    c->tx.oldest = c->tx.last = c->tx.current = NULL;
}

static void append(espiq_tx_run_t *t, espiq_block_t *b)
{
    b->next = NULL;
    __asm__ volatile("" ::: "memory");     /* the block is complete before the interrupt can see it; same core */
    if (t->last) t->last->next = b;
    else t->oldest = t->current = b;       /* only before the output starts */
    t->last = b;
}

uint32_t espiq_core_tx_bytes(const espiq_core_t *c, uint8_t sid)
{
    return sid < c->caps->n_streams && caps_of(c, sid)->dir == 1 && espiq_stream_active(c, sid) ? c->tx.bytes : 0u;
}

void espiq_core_on_blocks(espiq_core_t *c, const espiq_frame_t *f, espiq_block_t *list)
{
    espiq_tx_run_t *t = &c->tx;
    t->heard = true;
    if (!espiq_core_tx_bytes(c, f->sid)) { release_list(c, list); return; }
    if (!t->loop) catch_up(t);
    uint64_t end = credit(c, f->sid);
    if (t->count && end > t->count) end = t->count;
    /* 10.2: the index with these low 24 bits that is nearest to contig */
    uint64_t index = t->contig + (uint64_t)(int64_t)((int32_t)((f->aux - (uint32_t)t->contig) << 8) >> 8);
    while (list) {
        espiq_block_t *b = list;
        list = b->next;
        const uint64_t next = index + b->n;
        if ((int64_t)(t->contig - index) > 0) {            /* duplicate or too late */
            const uint64_t late = t->contig - index;
            const uint16_t cut = late < b->n ? (uint16_t)late : b->n;
            b->first += cut;
            b->n -= cut;
            index += cut;
            t->discarded += cut;
        }
        if (b->n && index + b->n > end) {
            const uint16_t keep = index < end ? (uint16_t)(end - index) : 0u;
            t->discarded += b->n - keep;
            b->n = keep;
        }
        if (b->n) {
            t->lost += index - t->contig;                  /* a gap plays as zeros */
            b->index = (uint32_t)index;
            t->contig = index + b->n;
            append(t, b);
        } else {
            c->hooks.block_release(b);
        }
        index = next;
    }
}

espiq_block_t *espiq_core_to_blocks(const espiq_core_t *c, const espiq_frame_t *f)
{
    const uint32_t bytes = espiq_core_tx_bytes(c, f->sid);
    if (!bytes) return NULL;
    espiq_block_t *list = NULL, *last = NULL;
    for (uint32_t at = 0; at < f->len;) {
        uint32_t cap;
        espiq_block_t *b = c->hooks.block_alloc(&cap);
        if (!b) break;                                     /* the rest becomes a gap */
        uint32_t n = f->len - at < cap ? f->len - at : cap;
        n -= n % bytes;
        memcpy(b + 1, f->payload + at, n);
        b->first = 0;
        b->n = (uint16_t)(n / bytes);
        b->next = NULL;
        if (last) last->next = b;
        else list = b;
        last = b;
        at += n;
    }
    return list;
}

/* A frame that came through the ordinary receiver, for example right after a disturbed one. */
void espiq_tx_data(espiq_core_t *c, const espiq_frame_t *f)
{
    espiq_core_on_blocks(c, f, espiq_core_to_blocks(c, f));
}

/* ---------- samples out, in the engine's interrupt ---------- */

static void ESPIQ_HOT tx_pull(void *ctx, uint32_t n, int32_t *out)
{
    espiq_tx_run_t *t = &((espiq_core_t *)ctx)->tx;
    espiq_block_t *b = t->current;
    uint64_t play = t->play;
    while (n) {
        uint32_t k = n < PULL_MAX ? n : PULL_MAX;
        int16_t s[2 * PULL_MAX];
        const int16_t *in = NULL;
        const int8_t *in8 = NULL;
        const bool over = t->count && play >= t->count;
        if (over) {
            t->tail += k;
        } else {
            if (t->count && k > t->count - play) k = (uint32_t)(t->count - play);
            int32_t at = (int32_t)((uint32_t)play - b->index);
            while (at >= b->n && b->next) {
                b = b->next;
                at = (int32_t)((uint32_t)play - b->index);
            }
            if (at < 0) {                                  /* a gap, already counted as lost */
                if (k > (uint32_t)-at) k = (uint32_t)-at;
            } else if (at >= b->n) {
                t->underrun += k;
            } else {
                if (k > b->n - (uint32_t)at) k = b->n - (uint32_t)at;
                const uint32_t first = 2u * (b->first + (uint32_t)at);
                if (t->bytes == 4) {
                    /* Blocks can lie in slow memory: read whole words. */
                    const uint32_t *p = (const uint32_t *)(const void *)(b + 1) + first / 2;
                    for (uint32_t i = 0; i < k; i++) {
                        const uint32_t w = p[i];
                        s[2 * i] = (int16_t)w;
                        s[2 * i + 1] = (int16_t)(w >> 16);
                    }
                } else {
                    in8 = (const int8_t *)(b + 1) + first;
                }
                in = s;
            }
            play += k;
        }
        if (t->bytes == 2) espiq_tx_interp8(&t->interp, in8, k, out);
        else espiq_tx_interp(&t->interp, in, k, out);
        out += ESPIQ_TX_UP * k;
        n -= k;
    }
    t->play = play;
    t->current = b;
}

/* ---------- samples out, for an engine that filters by itself ---------- */

/* The same rules as in tx_pull(), without its copy: the samples stay in their block. */
static const void *tx_span(void *ctx, uint32_t most, uint32_t *n)
{
    espiq_tx_run_t *t = &((espiq_core_t *)ctx)->tx;
    espiq_block_t *b = t->current;
    const uint64_t play = t->play;
    const void *p = NULL;
    uint32_t k = most;
    if (t->count && play >= t->count) {
        t->tail += k;
        *n = k;
        return NULL;
    }
    if (t->count && k > t->count - play) k = (uint32_t)(t->count - play);
    int32_t at = (int32_t)((uint32_t)play - b->index);
    while (at >= b->n && b->next) {
        b = b->next;
        at = (int32_t)((uint32_t)play - b->index);
    }
    if (at < 0) {                                          /* a gap, already counted as lost */
        if (k > (uint32_t)-at) k = (uint32_t)-at;
    } else if (at >= b->n) {
        t->underrun += k;
    } else {
        if (k > b->n - (uint32_t)at) k = b->n - (uint32_t)at;
        p = (const uint8_t *)(b + 1) + t->bytes * (b->first + (uint32_t)at);
    }
    t->play = play + k;
    t->current = b;
    *n = k;
    return p;
}

/* ---------- start, stop, supervision ---------- */

static int32_t gain_of(const espiq_core_t *c, uint8_t sid)
{
    return espiq_tx_gain(c->chip->tx->raw_full, c->set[sid].dig_gain_cdb);
}

/* The loop's samples from their blocks into the engine's free buffer, at the gain of now. */
static espiq_err_t play_loop(espiq_core_t *c, uint8_t sid)
{
    const espiq_tx_engine_t *tx = c->chip->tx;
    const uint32_t n = (uint32_t)c->tx.count;
    const int32_t gain = gain_of(c, sid);
    uint32_t *words = tx->loop_buffer(), at = 0;
    for (const espiq_block_t *b = c->tx.oldest; b; b = b->next) {
        while (at < b->index) words[at++] = 0;             /* a gap */
        espiq_tx_raw((const uint8_t *)(b + 1) + b->first * c->tx.bytes, c->set[sid].format, b->n, gain, tx->raw_limit,
                     words + at);
        at += b->n;
    }
    return tx->loop_play(espiq_find_profile(caps_of(c, sid), c->set[sid].profile), n, c->tx.repeat);
}

void espiq_tx_set_gain(espiq_core_t *c, uint8_t sid)
{
    if (c->tx.loop) { if (c->state[sid] == ESPIQ_STATE_RUNNING) play_loop(c, sid); }
    else c->tx.interp.gain = gain_of(c, sid);
}

uint16_t espiq_tx_start(espiq_core_t *c, uint8_t sid, uint64_t count, uint32_t prebuf, uint32_t repeat)
{
    const espiq_stream_caps_t *s = caps_of(c, sid);
    const espiq_tx_engine_t *tx = c->chip->tx;
    espiq_stream_settings_t *st = &c->set[sid];
    const espiq_profile_t *p = espiq_find_profile(s, st->profile);
    espiq_tx_run_t *t = &c->tx;
    t->bytes = 0;                     /* a restart: the transport's interrupt must not take samples meanwhile */
    __asm__ volatile("" ::: "memory");
    release_all(c);                   /* the engine is off */
    if (c->hooks.tx_prepare) c->hooks.tx_prepare();
    espiq_err_t e = tx->on(p, st->freq_hz, c->freq_corr_ppb, &st->freq_hz);
    if (e != ESPIQ_OK) {
        espiq_tx_stop(c);
        return espiq_status_of(e);
    }
    memset(t, 0, sizeof *t);
    c->tx_sid = sid;
    t->count = count;
    t->repeat = repeat;
    t->loop = p->flags & ESPIQ_PF_LOOP;
    const uint32_t most = s->tx_ring - s->tx_reserve;
    t->prebuf = !prebuf || prebuf > most ? most : prebuf < tx->prebuf_min ? tx->prebuf_min : prebuf;
    if (count && t->prebuf > count) t->prebuf = (uint32_t)count;
    t->crc_before = c->hooks.data_crc_errors ? *c->hooks.data_crc_errors : 0u;
    /* 10.2: an eighth of the play time of the credit window */
    const uint64_t period = (uint64_t)most * p->rate_den * 1000u / 8u / p->rate_num;
    t->period_ms = t->loop ? LOOP_STAT_MS : period < 2 ? 2 : period > LOOP_STAT_MS ? LOOP_STAT_MS : (uint32_t)period;
    t->heard = true;                  /* the dead-man time begins with the first poll after this command */
    espiq_tx_interp_init(&t->interp, gain_of(c, sid), tx->raw_limit);
    __asm__ volatile("" ::: "memory");     /* from here on the transport's interrupt accepts samples; same core */
    t->bytes = espiq_format_bytes(st->format);
    c->state[sid] = ESPIQ_STATE_PREBUF;
    return ESPIQ_ST_OK;
}

void espiq_tx_stop(espiq_core_t *c)
{
    c->chip->tx->off();
    release_all(c);
    /* the radio belongs to the receiver again */
    for (uint8_t sid = 0; sid < c->caps->n_streams; sid++) {
        espiq_stream_settings_t *st = &c->set[sid];
        if (caps_of(c, sid)->dir != 0) continue;
        if (c->chip->tune) c->chip->tune(sid, st->freq_hz, c->freq_corr_ppb, &st->freq_hz);
        if (c->chip->set_gain) c->chip->set_gain(sid, st->gain_cdb, st->gain_mode != 0, &st->gain_cdb);
    }
}

static void finish(espiq_core_t *c, uint8_t sid, uint8_t state, uint16_t reason)
{
    espiq_tx_stop(c);
    c->state[sid] = state;
    espiq_stream_announce(c, sid, reason);
    c->state[sid] = ESPIQ_STATE_IDLE;
}

/* One round of supervision. */
static void supervise(espiq_core_t *c, uint8_t sid)
{
    espiq_tx_run_t *t = &c->tx;
    const espiq_tx_engine_t *tx = c->chip->tx;
    espiq_err_t e = ESPIQ_OK;
    tx->feed();
    reclaim(c);
    if (t->heard) {
        t->heard = false;
        t->heard_ms = c->now_ms;
    } else if (c->now_ms - t->heard_ms > DEADMAN_MS) {
        finish(c, sid, ESPIQ_STATE_ABORTED, 4);
        return;
    }
    if (c->state[sid] == ESPIQ_STATE_PREBUF) {
        if (t->contig >= (t->loop ? t->count : t->prebuf)) {
            const espiq_profile_t *p = espiq_find_profile(caps_of(c, sid), c->set[sid].profile);
            const espiq_tx_source_t source = {.ctx = c, .pull = tx_pull, .relay = c->hooks.tx_relay, .span = tx_span,
                                              .gain = &t->interp.gain, .format = c->set[sid].format};
            c->state[sid] = ESPIQ_STATE_RUNNING;
            e = t->loop ? play_loop(c, sid) : tx->stream_start(p, &source, &t->latency);
            t->stat_due = true;
        }
    } else if (t->loop ? tx->loop_done() : read_counter(&t->tail) >= t->latency + ESPIQ_TX_DELAY) {
        finish(c, sid, ESPIQ_STATE_ENDED, 1);
        return;
    }
    if (e != ESPIQ_OK) {
        finish(c, sid, ESPIQ_STATE_ABORTED, 2);
        return;
    }
    if (t->stat_due || c->now_ms - t->stat_ms >= t->period_ms) espiq_tx_report(c, sid);
}

void espiq_tx_run(espiq_core_t *c, uint8_t sid)
{
    c->hooks.tx_enter();
    c->run.in_loop = true;
    while (espiq_stream_active(c, sid) && !c->reboot_due) {
        c->hooks.tx_receive();                              /* may run any command, STREAM_STOP and SET included */
        c->hooks.service();
        c->now_ms = c->hooks.now_ms();
        if (espiq_stream_active(c, sid)) supervise(c, sid);
    }
    c->run.in_loop = false;
    if (c->reboot_due && espiq_stream_active(c, sid)) finish(c, sid, ESPIQ_STATE_IDLE, 0);
    c->hooks.tx_leave();
    c->ran = ESPIQ_RAN_TX;
    if (c->reboot_due) {
        c->reboot_due = false;
        c->hooks.reboot(0);
    }
}
