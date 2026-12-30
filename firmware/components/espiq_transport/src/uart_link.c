/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "espiq/uart_link.h"

#include <string.h>

#include "espiq/frame.h"
#include "espiq/platform.h"
#include "frame_in.h"
#include "frame_out.h"

#define PAYLOAD      ESPIQ_MIN_PAYLOAD      /* largest one sent and accepted; the usual cut of the pool */
#define SMALLEST     64u                    /* a cut into tinier blocks would mask interrupts for too long */
#define QUEUE        16u                    /* received DATA frames, a power of two */
#define MAIL         2u                     /* commands: one outstanding (PROTOCOL.md 4.2) and its repetition */
#define PAUSE_US     100u
#define TRIAL_MS     500u                   /* for the first valid frame at a new rate (PROTOCOL.md 2.4) */

_Static_assert(ESPIQ_UL_BLOCK == BLOC_BLOCK_STRIDE(ESPIQ_FO_HEADROOM + ESPIQ_FI_BLOCK + ESPIQ_PCRC_LEN), "uart_link.h");

espiq_ul_stats_t espiq_ul_stats;

static struct {
    espiq_core_t *core;
    uint32_t bytes_per_s;
    uint32_t wanted;                        /* the rate to change to as soon as the RSP has left; 0: none */
    bool trial;                             /* nothing valid has arrived at the new rate yet */
    uint32_t trial_ms, trial_frames;        /* its start; frames received before */
    uint32_t cut;                           /* payload bytes per block now */
    bloc_handle_t open[2];                  /* between begin() and commit(): [0] control, [1] DATA; task only */
    /* the frame on its way to the line; interrupt */
    bloc_handle_t sending;
    const uint8_t *pos;
    uint32_t left;
    /* written by the interrupt, emptied by the task */
    volatile uint8_t queue_in, queue_out, mail_in, mail_out;
} ul;
static ESPIQ_COLD struct { espiq_frame_t f; espiq_block_t *list; } queue[QUEUE];
static ESPIQ_COLD struct { espiq_frame_t f; uint8_t data[PAYLOAD]; } mail[MAIL];
static ESPIQ_COLD uint8_t rx_buf[ESPIQ_HDR_LEN + PAYLOAD + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
static espiq_rx_t rx;
static espiq_fi_t in;

static inline void barrier(void) { __asm__ volatile("" ::: "memory"); }     /* same core: only the compiler reorders */

/* ---------- in the interrupt ---------- */

size_t espiq_ul_room(uint8_t **dst) { return espiq_fi_room(&in, dst); }
void espiq_ul_got(size_t n) { espiq_fi_got(&in, n); }

static void release_list(espiq_block_t *b)
{
    while (b) {
        espiq_block_t *next = b->next;
        espiq_fi_release(b);
        b = next;
    }
}

static void deliver_blocks(espiq_core_t *core, const espiq_frame_t *f, espiq_block_t *list)
{
    (void)core;
    const uint8_t at = ul.queue_in;
    if ((uint8_t)(at - ul.queue_out) == QUEUE) {            /* the core will find a gap */
        release_list(list);
        espiq_ul_stats.frames_lost++;
        return;
    }
    queue[at % QUEUE].f = *f;
    queue[at % QUEUE].list = list;
    barrier();
    ul.queue_in = at + 1u;
    espiq_ul_port_wake();
}

static void deliver_frame(void *core, const espiq_frame_t *f)
{
    if (f->kind == ESPIQ_KIND_DATA) {                       /* came through the ordinary receiver */
        if (espiq_core_tx_bytes(core, f->sid)) deliver_blocks(core, f, espiq_core_to_blocks(core, f));
        return;
    }
    if (f->kind != ESPIQ_KIND_CMD) return;
    const uint8_t at = ul.mail_in;
    if ((uint8_t)(at - ul.mail_out) == MAIL) {              /* the host repeats it */
        espiq_ul_stats.frames_lost++;
        return;
    }
    mail[at % MAIL].f = *f;
    memcpy(mail[at % MAIL].data, f->payload, f->len);
    mail[at % MAIL].f.payload = mail[at % MAIL].data;
    barrier();
    ul.mail_in = at + 1u;
    espiq_ul_port_wake();
}

const uint8_t *espiq_ul_next(uint32_t *n)
{
    if (!ul.sending) {
        ul.sending = espiq_fo_next();
        if (!ul.sending) return NULL;
        ul.pos = bloc_data(ul.sending);
        ul.left = bloc_len(ul.sending);
    }
    *n = ul.left;
    return ul.pos;
}

void espiq_ul_sent(uint32_t n)
{
    ul.pos += n;
    ul.left -= n;
    if (ul.left) return;
    bloc_release(ul.sending);
    ul.sending = NULL;
}

/* ---------- received frames, in the task ---------- */

bool espiq_ul_dispatch(void)
{
    bool any = false;
    while (ul.queue_out != ul.queue_in) {
        barrier();
        const espiq_frame_t f = queue[ul.queue_out % QUEUE].f;
        espiq_block_t *list = queue[ul.queue_out % QUEUE].list;
        barrier();
        ul.queue_out = ul.queue_out + 1u;
        espiq_core_on_blocks(ul.core, &f, list);
        any = true;
    }
    while (ul.mail_out != ul.mail_in) {
        barrier();
        espiq_core_on_frame(ul.core, &mail[ul.mail_out % MAIL].f);
        barrier();
        ul.mail_out = ul.mail_out + 1u;
        any = true;
    }
    return any;
}

void espiq_ul_silence(void)
{
    const uint32_t state = espiq_irq_mask();
    if (!in.active && rx.used) espiq_rx_idle(&rx, deliver_frame, ul.core);
    espiq_irq_restore(state);
}

/* Interrupt masked. The queue and the half received frame. */
static void drop_input(void)
{
    espiq_fi_reset(&in);
    while (ul.queue_out != ul.queue_in) {
        release_list(queue[ul.queue_out % QUEUE].list);
        ul.queue_out = ul.queue_out + 1u;
    }
}

/* ---------- the pool ---------- */

static bool busy(void)
{
    const uint32_t state = espiq_irq_mask();
    const bool b = ul.sending || espiq_fo_waiting();
    espiq_irq_restore(state);
    return b;
}

/* Pauses until everything queued now has left, and 0.1 s of reserve. Reports must not be dropped (PROTOCOL.md 3.5), and
 * without flow control the line always drains: so whoever waits for it, waits this long. */
static uint32_t pauses_to_drain(void)
{
    return (uint32_t)((uint64_t)espiq_fo_waiting() * 1000000u / ul.bytes_per_s / PAUSE_US) + 1000u;
}

static void wait_sent(void)
{
    uint32_t pauses = pauses_to_drain();
    while (busy() && pauses--) espiq_ul_port_pause();
}

/* Everything taken from the pool has to be back: the caller stopped the engine and released its blocks. */
static void cut(uint32_t payload)
{
    payload = (payload + 7u) & ~7u;
    if (payload < SMALLEST) payload = SMALLEST;
    wait_sent();
    const uint32_t state = espiq_irq_mask();
    bloc_release(ul.open[1]);
    ul.open[1] = NULL;
    bloc_release(ul.sending);               /* only if the wait ran out */
    ul.sending = NULL;
    drop_input();
    if (espiq_fo_carve(payload)) ul.cut = payload;
    else espiq_ul_stats.cut_failed++;       /* the pool keeps the old cut */
    espiq_irq_restore(state);
}

/* Nothing is queued or being received any more. */
static void line_start(uint32_t baud)
{
    const uint32_t state = espiq_irq_mask();
    const uint32_t errors = rx.data_crc_errors, frames = rx.frames;
    drop_input();
    ul.mail_out = ul.mail_in;
    espiq_rx_init(&rx, rx_buf, sizeof rx_buf, PAYLOAD);
    rx.len_check = espiq_core_len_check;
    rx.len_ctx = ul.core;
    rx.data_crc_errors = errors;
    rx.frames = frames;
    espiq_ul_port_baud(baud);
    espiq_irq_restore(state);
    ul.bytes_per_s = baud / 10u;            /* 8N1 */
    ul.wanted = 0;
    ul.trial = false;
}

static uint32_t now_ms(void) { return ul.core->hooks.now_ms ? ul.core->hooks.now_ms() : 0u; }

static void rate_work(void)
{
    if (ul.wanted && !espiq_core_idle(ul.core)) {          /* a host that did not wait for the RSP */
        ul.wanted = 0;
    } else if (ul.wanted) {
        const uint32_t baud = ul.wanted;
        wait_sent();
        line_start(baud);
        espiq_core_link(ul.core, baud);
        ul.trial = baud != ESPIQ_UL_BAUD;
        ul.trial_ms = now_ms();
        ul.trial_frames = rx.frames;
    } else if (ul.trial && rx.frames != ul.trial_frames) {
        ul.trial = false;
    } else if (ul.trial && now_ms() - ul.trial_ms > TRIAL_MS) {
        line_start(ESPIQ_UL_BAUD);
        espiq_core_link(ul.core, ESPIQ_UL_BAUD);
    }
}

static void link_baud(uint32_t baud) { ul.wanted = baud; }

/* Interrupt masked. What waits for the line. */
static void drop_output(void)
{
    espiq_fo_flush();
    bloc_release(ul.sending);
    ul.sending = NULL;
}

void espiq_ul_end(void)
{
    wait_sent();
    const uint32_t state = espiq_irq_mask();
    drop_output();
    drop_input();
    for (int k = 0; k < 2; k++) {
        bloc_release(ul.open[k]);
        ul.open[k] = NULL;
    }
    espiq_irq_restore(state);
}

void espiq_ul_restart(void (*between)(void))
{
    wait_sent();
    const uint32_t state = espiq_irq_mask();
    drop_output();
    between();
    espiq_irq_restore(state);
    line_start(ESPIQ_UL_BAUD);
    espiq_core_link(ul.core, ESPIQ_UL_BAUD);
}

void espiq_ul_rest(void)
{
    rate_work();
    /* A transmit stream that failed to start, or was stopped before its loop began, leaves the pool in its blocks. */
    if (ul.cut != PAYLOAD && !espiq_core_tx_bytes(ul.core, ESPIQ_SID_TX) && !busy()) cut(PAYLOAD);
}

static void stream_leave(void) { cut(PAYLOAD); }

static void tx_prepare(void)
{
    const uint32_t state = espiq_irq_mask();
    drop_input();
    espiq_irq_restore(state);
    if (ul.cut != ESPIQ_FI_BLOCK) cut(ESPIQ_FI_BLOCK);
}

static void tx_enter(void) {}                                /* the interrupt works all the time */

static espiq_block_t *block_alloc(uint32_t *cap)
{
    const uint32_t state = espiq_irq_mask();
    espiq_block_t *b = espiq_fi_alloc(cap);
    espiq_irq_restore(state);
    return b;
}

static void block_release(espiq_block_t *b)
{
    const uint32_t state = espiq_irq_mask();
    espiq_fi_release(b);
    espiq_irq_restore(state);
}

/* ---------- frames to the host ---------- */

/* Queues the frame around a payload of len bytes. Takes the buffer. */
static bool send(bloc_handle_t b, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    const bool ok = espiq_fo_complete(b, kind, sid, aux, len, pcrc);     /* a CRC takes long: not masked */
    const uint32_t state = espiq_irq_mask();
    if (ok) {
        espiq_fo_put(kind, b);
        if (espiq_fo_waiting() > espiq_ul_stats.queue_max) espiq_ul_stats.queue_max = espiq_fo_waiting();
        espiq_ul_port_send();
    } else {
        bloc_release(b);
    }
    espiq_irq_restore(state);
    return ok;
}

static bool block_send(espiq_block_t *b, uint8_t sid, uint32_t aux, uint16_t bytes, bool pcrc)
{
    return send(b->owner, ESPIQ_KIND_DATA, sid, aux, bytes, pcrc);       /* the header overwrites the head */
}

static uint8_t *out_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx;
    const bool data = kind == ESPIQ_KIND_DATA;
    bloc_handle_t *b = &ul.open[data];
    for (uint32_t pauses = data ? 0u : pauses_to_drain();; pauses--) {
        const uint32_t state = espiq_irq_mask();
        bloc_release(*b);                   /* begin without commit: drop the old one */
        *b = espiq_fo_alloc(kind, cap);
        espiq_irq_restore(state);
        if (*b) return bloc_data(*b);       /* the payload is written into the tailroom, then claimed */
        if (!pauses) break;
        espiq_ul_port_pause();
    }
    espiq_ul_stats.no_buffer++;
    return NULL;
}

static bool out_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx;
    const bool data = kind == ESPIQ_KIND_DATA;
    bloc_handle_t b = ul.open[data];
    ul.open[data] = NULL;
    return b && send(b, kind, sid, aux, len, pcrc);
}

const espiq_out_t espiq_ul_frames = {out_begin, out_commit, NULL};

void espiq_ul_hooks(espiq_hooks_t *h)
{
    h->stream_enter = cut;
    h->stream_leave = stream_leave;
    h->tx_prepare = tx_prepare;
    h->tx_enter = tx_enter;
    h->tx_leave = stream_leave;
    h->block_alloc = block_alloc;
    h->block_release = block_release;
    h->block_send = block_send;
    h->link_baud = link_baud;
}

bool espiq_ul_init(espiq_core_t *core, void *mem, size_t size, void *spill, size_t spill_size)
{
    memset(&ul, 0, sizeof ul);
    memset(&espiq_ul_stats, 0, sizeof espiq_ul_stats);
    ul.core = core;
    ul.cut = PAYLOAD;
    memset(&rx, 0, sizeof rx);
    espiq_fi_init(&in, &rx, core, deliver_frame, deliver_blocks);
    if (!espiq_fo_init(mem, size, spill, spill_size, PAYLOAD)) return false;
    line_start(ESPIQ_UL_BAUD);
    return true;
}
