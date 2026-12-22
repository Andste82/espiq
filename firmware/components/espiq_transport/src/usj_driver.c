/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * USB-Serial/JTAG. Driver mode buffer sizes from C5 §2.5: RX 8 KiB, TX 4 KiB (larger buffers hung the boot in
 * usb_serial_jtag_driver_install on the C5). The control pool is static; nothing is allocated after init.
 * Polled mode for continuous streams: C5 §9.3.
 */
#include <string.h>

#include "bloc/bloc.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "espiq/platform.h"
#include "espiq/transport.h"
#include "freertos/FreeRTOS.h"
#include "esp_private/systimer.h"
#include "hal/systimer_ll.h"
#include "hal/usb_serial_jtag_ll.h"
#include "soc/usb_serial_jtag_struct.h"

#define CTRL_FRAMES 4u
#define CTRL_BLOCK  (ESPIQ_HDR_LEN + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN)
/* A control frame waits at most this long for room in the driver's TX buffer. It only runs out when no host reads
 * the port at all; then the frame is given up and counted instead of blocking the control task forever. */
#define WRITE_TIMEOUT_MS 50u

/* One DATA frame is enough here: the driver copies it into its ring buffer. */
#define DATA_FRAMES 1u
#define DATA_BLOCK  (ESPIQ_HDR_LEN + ESPIQ_USJ_MAX_PAYLOAD + ESPIQ_PCRC_LEN)

static BLOC_POOL_STORAGE(ctrl_storage, CTRL_FRAMES, CTRL_BLOCK);
static BLOC_POOL_STORAGE(data_storage, DATA_FRAMES, DATA_BLOCK);
static bloc_pool_t ctrl_pool, data_pool;
static bloc_handle_t pending[2];     /* between begin() and commit(): [0] control, [1] DATA (control task only) */
static espiq_usj_stats_t stats;

/* ---------- polled mode ----------
 *
 * Two queues of whole frames, each stored as a 16-bit length and the bytes. RSP frames overtake at a frame boundary;
 * everything about the stream (DATA, SINFO, EVT) stays in order, because the indices in it refer to each other
 * (PROTOCOL.md 3.5). 16 KiB cover host pauses of ≈ 50 ms at 312 kB/s. In a longer pause new stream frames go to the
 * spill queue in PSRAM, until that is empty again: so everything in stream_q is older. PSRAM is slow, but then it only
 * costs time after a pause (C5 §8.6).
 */
#define PACKET         64u
#define STREAM_QUEUE   16384u
#define SPILL_QUEUE    262144u
#define RSP_QUEUE      2560u
#define DATA_RESERVE   1024u          /* room DATA leaves for SINFO and EVT */
#define SINFO_RESERVE  512u           /* room SINFO leaves for EVT */
#define DRAIN_CYCLES   120000000u     /* 0.5 s at 240 MHz */

typedef struct {
    uint8_t *buf;
    uint32_t size, head, tail, used;
} queue_t;

static uint8_t stream_buf[STREAM_QUEUE] __attribute__((aligned(4))), rsp_buf[RSP_QUEUE] __attribute__((aligned(4)));
static queue_t stream_q = {.buf = stream_buf, .size = STREAM_QUEUE}, rsp_q = {.buf = rsp_buf, .size = RSP_QUEUE};
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
static EXT_RAM_BSS_ATTR uint8_t spill_buf[SPILL_QUEUE];
static queue_t spill_q = {.buf = spill_buf, .size = SPILL_QUEUE};
#else
static queue_t spill_q;               /* size 0: takes nothing */
#endif
static queue_t *sending;              /* the queue whose frame is partly sent */
static uint32_t frame_left;
static bool polled, driver_empty;
static uint32_t irq_state;

static void queue_copy_in(queue_t *q, const void *src, uint32_t n)
{
    uint32_t a = q->size - q->head;
    if (a > n) a = n;
    memcpy(q->buf + q->head, src, a);
    memcpy(q->buf, (const uint8_t *)src + a, n - a);
    q->head = q->head + n >= q->size ? q->head + n - q->size : q->head + n;
    q->used += n;
}

static bool queue_put(queue_t *q, const uint8_t *frame, uint32_t n, uint32_t reserve)
{
    if (q->used + n + 2 + reserve > q->size) return false;
    const uint8_t len[2] = {(uint8_t)n, (uint8_t)(n >> 8)};
    queue_copy_in(q, len, 2);
    queue_copy_in(q, frame, n);
    if (q->used > stats.queue_max) stats.queue_max = q->used;
    return true;
}

static inline void queue_advance(queue_t *q, uint32_t n)
{
    q->tail = q->tail + n >= q->size ? q->tail + n - q->size : q->tail + n;
    q->used -= n;
}

void ESPIQ_HOT espiq_usj_service(void)
{
    if (!frame_left && !rsp_q.used && !stream_q.used && !spill_q.used) return;
    if (!usb_serial_jtag_ll_txfifo_writable()) return;
    for (uint32_t room = PACKET; room;) {
        if (!frame_left) {
            sending = rsp_q.used ? &rsp_q : stream_q.used ? &stream_q : &spill_q;
            if (!sending->used) break;
            const uint32_t t = sending->tail, t1 = t + 1 == sending->size ? 0 : t + 1;
            frame_left = sending->buf[t] | (uint32_t)sending->buf[t1] << 8;
            queue_advance(sending, 2);
        }
        uint32_t n = sending->size - sending->tail;
        if (n > frame_left) n = frame_left;
        if (n > room) n = room;
        /* No check per byte (usb_serial_jtag_ll_write_txfifo does one, which doubles the cost): every write ends with
         * a flush, and after a flush the FIFO reports room only when the host has fetched all of it. */
        const uint8_t *p = sending->buf + sending->tail;
        for (uint32_t k = 0; k < n; k++) USB_SERIAL_JTAG.ep1.val = p[k];
        queue_advance(sending, n);
        frame_left -= n;
        room -= n;
    }
    usb_serial_jtag_ll_txfifo_flush();
}

/* FreeRTOS catches up on every missed tick in one interrupt, ≈ 0.5 µs each: after minutes with interrupts masked the
 * next retune would lose > 100 ms of samples. So its counter stands still meanwhile. esp_timer has its own counter. */
static void mask_interrupts(void)
{
    irq_state = espiq_irq_mask();
    systimer_ll_enable_counter(&SYSTIMER, SYSTIMER_COUNTER_OS_TICK, false);
}
static void restore_interrupts(void)
{
    systimer_ll_enable_counter(&SYSTIMER, SYSTIMER_COUNTER_OS_TICK, true);
    espiq_irq_restore(irq_state);
}

void espiq_usj_enter_polled(void)
{
    /* If nobody reads, the wait runs out and the driver keeps its bytes until leave(); a frame may then be cut, which
     * the receiver's resynchronisation covers. */
    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
    mask_interrupts();
    polled = true;
    driver_empty = false;
}

void espiq_usj_leave_polled(void)
{
    const uint32_t t0 = espiq_cycles();
    while ((frame_left || rsp_q.used || stream_q.used || spill_q.used) && espiq_cycles() - t0 < DRAIN_CYCLES)
        espiq_usj_service();
    stream_q.head = stream_q.tail = stream_q.used = 0;
    spill_q.head = spill_q.tail = spill_q.used = 0;
    rsp_q.head = rsp_q.tail = rsp_q.used = 0;
    frame_left = 0;
    polled = false;
    restore_interrupts();
}

void espiq_usj_polled_interrupts(bool on)
{
    if (on) {
        restore_interrupts();
    } else {
        mask_interrupts();
        driver_empty = false;     /* its ISR may have taken bytes from the FIFO */
    }
}

static bool polled_send(uint8_t kind, const uint8_t *frame, uint32_t n)
{
    bool ok;
    if (kind == ESPIQ_KIND_RSP) {
        ok = queue_put(&rsp_q, frame, n, 0);
    } else {
        const uint32_t reserve = kind == ESPIQ_KIND_DATA ? DATA_RESERVE : kind == ESPIQ_KIND_SINFO ? SINFO_RESERVE : 0;
        ok = (!spill_q.used && queue_put(&stream_q, frame, n, reserve)) || queue_put(&spill_q, frame, n, reserve);
    }
    if (!ok) stats.queue_full++;
    return ok;
}

/* ---------- frame output ---------- */

static uint8_t *out_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx;
    const bool data = kind == ESPIQ_KIND_DATA;
    bloc_handle_t *b = &pending[data];
    if (*b) { bloc_release(*b); *b = NULL; }   /* begin without commit: drop the old one */
    uint32_t t0 = espiq_cycles();
    *b = bloc_alloc(data ? &data_pool : &ctrl_pool, ESPIQ_HDR_LEN);
    if (!*b) { stats.pool_empty++; return NULL; }
    uint32_t dt = espiq_cycles() - t0;
    if (dt > stats.alloc_cycles_max) stats.alloc_cycles_max = dt;
    *cap = bloc_tailroom(*b) - ESPIQ_PCRC_LEN;   /* the payload is written into the tailroom, then claimed */
    return bloc_data(*b);
}

static bool out_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx;
    bloc_handle_t b = pending[kind == ESPIQ_KIND_DATA];
    pending[kind == ESPIQ_KIND_DATA] = NULL;
    if (!b) return false;
    if (bloc_set_len(b, (bloc_size_t)(len + ESPIQ_PCRC_LEN)) != BLOC_OK || bloc_add_header(b, ESPIQ_HDR_LEN) != BLOC_OK) {
        bloc_release(b);
        return false;
    }
    size_t n = espiq_frame_finish(bloc_data(b), kind, sid, aux, len, pcrc);
    /* The driver takes a frame whole or not at all. DATA never waits: the core offers it again. */
    const TickType_t wait = kind == ESPIQ_KIND_DATA ? 0 : pdMS_TO_TICKS(WRITE_TIMEOUT_MS);
    const bool sent = polled ? polled_send(kind, bloc_data(b), n)
                             : usb_serial_jtag_write_bytes(bloc_data(b), n, wait) == (int)n;
    if (sent) {
        stats.frames_out++;
        stats.bytes_out += (uint32_t)n;
    } else if (kind != ESPIQ_KIND_DATA && !polled) {
        stats.write_timeouts++;
    }
    bloc_release(b);   /* the bytes were copied into the driver's buffer or the queue */
    return sent;
}

static const espiq_out_t usj_out = {out_begin, out_commit, NULL};

espiq_err_t espiq_usj_init(void)
{
    if (bloc_pool_init(&ctrl_pool, ctrl_storage, sizeof ctrl_storage, CTRL_FRAMES, CTRL_BLOCK) != BLOC_OK ||
        bloc_pool_init(&data_pool, data_storage, sizeof data_storage, DATA_FRAMES, DATA_BLOCK) != BLOC_OK)
        return ESPIQ_ERR_ARG;
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 8192;
    cfg.tx_buffer_size = 4096;
    return usb_serial_jtag_driver_install(&cfg) == ESP_OK ? ESPIQ_OK : ESPIQ_ERR_NO_RESOURCE;
}

size_t espiq_usj_read(uint8_t *buf, size_t n, uint32_t timeout_ms)
{
    if (polled) {
        if (driver_empty)
            return usb_serial_jtag_ll_rxfifo_data_available() ? usb_serial_jtag_ll_read_rxfifo(buf, n) : 0u;
        timeout_ms = 0;       /* first what the driver had received before the switch */
    }
    int r = usb_serial_jtag_read_bytes(buf, n, pdMS_TO_TICKS(timeout_ms));
    if (polled && r <= 0) driver_empty = true;
    return r > 0 ? (size_t)r : 0u;
}

const espiq_out_t *espiq_usj_out(void) { return &usj_out; }

const espiq_usj_stats_t *espiq_usj_stats(void) { return &stats; }
