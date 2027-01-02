/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * USB-Serial/JTAG. Driver mode buffer sizes from C5 §2.5: RX 8 KiB, TX 4 KiB (larger buffers hung the boot in
 * usb_serial_jtag_driver_install on the C5). The frame memory is static; nothing is allocated after init.
 * Two modes: driver mode (interrupts on, IDF ring buffers) while no continuous stream runs, and polled mode (interrupts
 * masked, FIFOs accessed directly) inside one (PLAN.md 6.2, C5 §9.3).
 */
#include <stdio.h>
#include <string.h>

#include "bloc/bloc.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "espiq/platform.h"
#include "frame_in.h"
#include "frame_out.h"
#include "links.h"
#include "masked.h"
#include "freertos/FreeRTOS.h"
#include "hal/usb_serial_jtag_ll.h"
#include "soc/usb_serial_jtag_reg.h"
#include "soc/usb_serial_jtag_struct.h"

#define IDLE_MS     10u     /* a pause this long lets the receiver accept a pending P = 0 frame (3.3 step 4) */

/* A control frame waits at most this long for room in the driver's TX buffer. It only runs out when no host reads
 * the port at all; then the frame is given up and counted instead of blocking the control task forever. */
#define WRITE_TIMEOUT_MS 50u

static bloc_handle_t pending[2];     /* between begin() and commit(): [0] control, [1] DATA (control task only) */
static struct {
    uint32_t frames_out;
    uint32_t bytes_out;
    uint32_t write_timeouts;   /* nobody read for too long; the frame was given up */
    uint32_t pool_empty;       /* no buffer was free: DATA in a stream is dropped then */
    uint32_t queue_max;        /* polled mode: most bytes waiting */
    uint32_t alloc_cycles_max; /* BLOC alloc + release */
} stats;

static ESPIQ_COLD uint8_t rx_buf[ESPIQ_HDR_LEN + ESPIQ_USJ_PAYLOAD + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
static espiq_rx_t rx;
static espiq_fi_t in;                 /* in.core is the program's core from usj_start() on */
static uint32_t last_rx_cycles;

/* ---------- polled mode ----------
 *
 * Complete frames wait in the queue of frame_out.c as the buffers they were written into. 16 of the default size in
 * internal RAM cover host pauses of ≈ 26 ms at 625 kB/s; in a longer pause the filter writes into buffers in PSRAM.
 * PSRAM is slow, but then it only costs time after a pause (C5 §8.6).
 */
#define PACKET         64u
#define FAST_BYTES     (16u * BLOC_BLOCK_STRIDE(16u + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN))
#define SPILL_BYTES    262144u
#define DRAIN_CYCLES   120000000u     /* 0.5 s at 240 MHz */

static uint8_t fast_mem[FAST_BYTES] __attribute__((aligned(8)));
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
static EXT_RAM_BSS_ATTR uint8_t spill_mem[SPILL_BYTES] __attribute__((aligned(8)));
#else
/* Internal RAM the static data cannot reach on every chip; the heap can. Taken at the start. */
#undef SPILL_BYTES
#define SPILL_BYTES    86016u
static uint8_t *spill_mem;
#endif

espiq_link_memory_t espiq_usj_memory(void)
{
    return (espiq_link_memory_t){fast_mem, spill_mem, sizeof fast_mem, SPILL_BYTES};
}

static bloc_handle_t sending;         /* the frame that is partly sent */
static const uint8_t *send_pos;
static uint32_t send_left;
static bool polled, driver_empty;
static bool full_packet;              /* the last one: the host's driver may hold it back until a shorter one comes */
static uint32_t irq_state;

/* Polled mode: moves up to one 64-byte packet to the FIFO (≈ 25 cycles per byte). */
static void ESPIQ_HOT service(void)
{
    if (!sending && !espiq_fo_waiting() && !full_packet) return;
    if (!usb_serial_jtag_ll_txfifo_writable()) return;
    uint32_t room = PACKET;
    while (room) {
        if (!sending) {
            sending = espiq_fo_next();
            if (!sending) break;
            send_pos = bloc_data(sending);
            send_left = bloc_len(sending);
        }
        const uint32_t n = send_left < room ? send_left : room;
        /* No check per byte (usb_serial_jtag_ll_write_txfifo does one, which doubles the cost): every write ends with
         * a flush, and after a flush the FIFO reports room only when the host has fetched all of it. */
        const uint8_t *p = send_pos;
        for (uint32_t k = 0; k < n; k++) USB_SERIAL_JTAG.ep1.val = p[k];
        send_pos += n;
        send_left -= n;
        room -= n;
        if (!send_left) {
            bloc_release(sending);
            sending = NULL;
        }
    }
    usb_serial_jtag_ll_txfifo_flush();               /* with nothing written: an empty packet */
    full_packet = !room;
}

/* Until the host has everything the driver was given, or nobody reads for 100 ms. usb_serial_jtag_wait_tx_done() alone
 * can return too early: usb_serial_jtag_write_bytes() takes the "idle" semaphore before it queues the bytes, and an
 * interrupt in between, for the bytes before, gives it back. The start report would then follow after the whole
 * stream. The driver switches this interrupt off only when its buffer is empty. */
static void wait_driver_sent(void)
{
    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
    for (uint32_t ms = 0; ms < 100u; ms++) {
        if (!(usb_serial_jtag_ll_get_intr_ena_status() & USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY)) return;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

/* A DATA frame the core has left open, and what could not be sent, end here. */
static void set_frame_size(uint32_t payload)
{
    bloc_release(pending[1]);
    pending[1] = NULL;
    bloc_release(sending);
    sending = NULL;
    espiq_fo_carve(payload);
}

/* Output frames wait in the buffers they were written into, cut for DATA payloads of data_payload bytes. */
static void enter_polled(uint32_t data_payload)
{
    /* If nobody reads, the wait runs out and the driver keeps its bytes until leave(); a frame may then be cut, which
     * the receiver's resynchronisation covers. */
    wait_driver_sent();
    set_frame_size(data_payload);
    irq_state = espiq_stream_mask();
    polled = true;
    driver_empty = false;
}

static void send_rest(void)
{
    const uint32_t t0 = espiq_cycles();
    while ((sending || espiq_fo_waiting() || full_packet) && espiq_cycles() - t0 < DRAIN_CYCLES) service();
    full_packet = false;
    polled = false;
}

static void leave_polled(void)
{
    send_rest();
    espiq_stream_unmask(irq_state);
    set_frame_size(ESPIQ_USJ_PAYLOAD);
}

/* A window with interrupts on; the driver may receive bytes in it. */
static void polled_interrupts(bool on)
{
    if (on) {
        espiq_stream_unmask(irq_state);
    } else {
        irq_state = espiq_stream_mask();
        driver_empty = false;     /* its ISR may have taken bytes from the FIFO */
    }
}

/* ---------- transmit streams: polled as well, but only this port's interrupts are off ---------- */

static uint32_t in_used;              /* bytes of the current packet already read */
static uint32_t driver_interrupts;
static volatile bool in_busy = true;  /* the task is in the middle of a frame's bookkeeping, or no TX stream runs */

/* Packets the short way does not take (heads and ends of frames) wait here for the task: a port that waits for the task
 * instead loses up to the length of the output's interrupt with every frame. */
#define KEPT 8u
static struct {
    uint8_t data[KEPT][PACKET];
    uint8_t len[KEPT];
    volatile uint32_t in, out;        /* packets so far: in moves with interrupts masked, out in the task */
} kept;

static void enter_tx(void)
{
    wait_driver_sent();
    set_frame_size(ESPIQ_FI_BLOCK);
    driver_interrupts = usb_serial_jtag_ll_get_intr_ena_status();
    usb_serial_jtag_ll_disable_intr_mask(driver_interrupts);
    espiq_fi_init(&in, &rx, in.core, espiq_core_on_frame, espiq_core_on_blocks);
    in_used = 0;
    kept.in = kept.out = 0;
    polled = true;
    driver_empty = false;
}

static void leave_tx(void)
{
    send_rest();
    in_busy = true;
    espiq_fi_reset(&in);
    set_frame_size(ESPIQ_USJ_PAYLOAD);
    usb_serial_jtag_ll_ena_intr_mask(driver_interrupts);
}

/* The FIFO holds one packet. The driver asks before every byte whether there is another one, which is half of its cost;
 * the length of the packet is also in a register. */
static inline __attribute__((always_inline)) uint32_t packet_left(void)
{
    if (!usb_serial_jtag_ll_rxfifo_data_available()) { in_used = 0; return 0; }
    const uint32_t state = REG_READ(USB_SERIAL_JTAG_OUT_EP1_ST_REG);
    const uint32_t written = (state >> USB_SERIAL_JTAG_OUT_EP1_WR_ADDR_S) & USB_SERIAL_JTAG_OUT_EP1_WR_ADDR_V;
    return written - 2u - in_used;
}

static inline __attribute__((always_inline)) void read_fifo(uint8_t *dst, uint32_t n, uint32_t left)
{
    for (uint32_t k = 0; k < n; k++) dst[k] = (uint8_t)USB_SERIAL_JTAG.ep1.val;
    in_used = left > n ? in_used + n : 0;              /* read empty: whatever comes next is a new packet */
}

/* Samples from the FIFO straight into their block. At most one packet: 1600 cycles. */
static bool ESPIQ_HOT take_payload(void)
{
    uint8_t *dst;
    const uint32_t room = espiq_fi_payload(&in, &dst), left = room ? packet_left() : 0, n = left < room ? left : room;
    if (!n) return false;
    read_fifo(dst, n, left);
    espiq_fi_took(&in, n);
    return true;
}

static bool ESPIQ_HOT keep_packet(void)
{
    if (kept.in - kept.out == KEPT) return false;
    const uint32_t n = packet_left(), slot = kept.in % KEPT;
    if (!n) return false;
    read_fifo(kept.data[slot], n, n);
    kept.len[slot] = (uint8_t)n;
    __asm__ volatile("" ::: "memory");
    kept.in++;
    return true;
}

/* The next packet, the short way if possible. Interrupts are masked. */
static bool ESPIQ_HOT next_packet(void)
{
    return (!in_busy && kept.in == kept.out && take_payload()) || keep_packet();
}

/* From the output's interrupt: USB must not wait for a long one. */
static void ESPIQ_HOT tx_relay(void)
{
    if (usb_serial_jtag_ll_rxfifo_data_available() && driver_empty) next_packet();
}

/* Reads packets from the FIFO, the samples of a DATA frame straight into the blocks the core keeps. */
static void ESPIQ_HOT read_packet(void)
{
    uint8_t *dst;
    if (!driver_empty) {                               /* first what the driver had received before the switch */
        const size_t n = espiq_fi_room(&in, &dst);
        const int got = usb_serial_jtag_read_bytes(dst, n, 0);
        if (got > 0) espiq_fi_got(&in, (size_t)got);
        else driver_empty = true;
        in_busy = !driver_empty;
        return;
    }
    if (!in.spare) {
        in_busy = true;
        espiq_fi_prepare(&in);
        in_busy = false;
    }
    for (bool more = true; more && kept.in == kept.out;) {
        const uint32_t state = espiq_irq_mask();
        more = next_packet();
        espiq_irq_restore(state);
    }
    if (kept.in == kept.out) return;
    in_busy = true;
    __asm__ volatile("" ::: "memory");               /* same core: only the compiler has to keep the order */
    const uint8_t *from = kept.data[kept.out % KEPT];
    for (uint32_t left = kept.len[kept.out % KEPT]; left;) {
        const size_t room = espiq_fi_room(&in, &dst);
        const uint32_t n = left < room ? left : (uint32_t)room;
        memcpy(dst, from, n);
        from += n;
        left -= n;
        espiq_fi_got(&in, n);
    }
    __asm__ volatile("" ::: "memory");
    kept.out++;
    in_busy = false;
}

static void tx_receive(void)
{
    const uint32_t before = rx.frames;
    read_packet();
    if (rx.frames != before) last_rx_cycles = espiq_cycles();
    else if (rx.used && espiq_cycles() - last_rx_cycles > IDLE_MS * ESPIQ_CYCLES_PER_MS) {
        last_rx_cycles = espiq_cycles();
        espiq_rx_idle(&rx, espiq_core_on_frame, in.core);
    }
}

/* ---------- frame output ---------- */

static uint8_t *out_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx;
    const bool data = kind == ESPIQ_KIND_DATA;
    bloc_handle_t *b = &pending[data];
    if (*b) { bloc_release(*b); *b = NULL; }   /* begin without commit: drop the old one */
    uint32_t t0 = espiq_cycles();
    *b = espiq_fo_alloc(kind, cap);
    if (!*b) { stats.pool_empty++; return NULL; }
    uint32_t dt = espiq_cycles() - t0;
    if (dt > stats.alloc_cycles_max) stats.alloc_cycles_max = dt;
    return bloc_data(*b);     /* the payload is written into the tailroom, then claimed */
}

/* Completes and sends the frame around a payload of len bytes. Takes the buffer. */
static bool send(bloc_handle_t b, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    if (!espiq_fo_complete(b, kind, sid, aux, len, pcrc)) {
        bloc_release(b);
        return false;
    }
    const size_t n = bloc_len(b);
    if (polled) {
        espiq_fo_put(kind, b);
        if (espiq_fo_waiting() > stats.queue_max) stats.queue_max = espiq_fo_waiting();
    } else {
        /* The driver takes a frame whole or not at all. DATA never waits: the core offers it again. */
        const TickType_t wait = kind == ESPIQ_KIND_DATA ? 0 : pdMS_TO_TICKS(WRITE_TIMEOUT_MS);
        const bool sent = usb_serial_jtag_write_bytes(bloc_data(b), n, wait) == (int)n;
        bloc_release(b);      /* the bytes are in the driver's buffer now */
        if (!sent) {
            if (kind != ESPIQ_KIND_DATA) stats.write_timeouts++;
            return false;
        }
    }
    stats.frames_out++;
    stats.bytes_out += (uint32_t)n;
    return true;
}

static bool out_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx;
    bloc_handle_t b = pending[kind == ESPIQ_KIND_DATA];
    pending[kind == ESPIQ_KIND_DATA] = NULL;
    return b && send(b, kind, sid, aux, len, pcrc);
}

/* The header overwrites the block's head. */
static bool block_send(espiq_block_t *b, uint8_t sid, uint32_t aux, uint16_t bytes, bool pcrc)
{
    return send(b->owner, ESPIQ_KIND_DATA, sid, aux, bytes, pcrc);
}

const espiq_out_t espiq_usj_out = {out_begin, out_commit, NULL};

/* ---------- input ---------- */

/* Reads up to n bytes; waits at most timeout_ms, in polled mode never. Returns the count. */
static size_t read_port(uint8_t *buf, size_t n, uint32_t timeout_ms)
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

/* Receive streams, inside the masked loop. */
static void receive(void)
{
    uint8_t chunk[64];      /* one USB packet per call: ≈ 5500 cycles (C5 §9.3) */
    const size_t n = read_port(chunk, sizeof chunk, 0);
    if (n) {
        last_rx_cycles = espiq_cycles();
        espiq_rx_feed(&rx, chunk, n, espiq_core_on_frame, in.core);
    } else if (espiq_cycles() - last_rx_cycles > IDLE_MS * ESPIQ_CYCLES_PER_MS) {
        last_rx_cycles = espiq_cycles();
        espiq_rx_idle(&rx, espiq_core_on_frame, in.core);
    }
}

/* ---------- the transport ---------- */

static espiq_err_t install_driver(void)
{
    static bool installed;
    if (installed) return ESPIQ_OK;
#if !CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
    spill_mem = heap_caps_aligned_alloc(8, SPILL_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 8192;
    cfg.tx_buffer_size = 4096;
    installed = usb_serial_jtag_driver_install(&cfg) == ESP_OK;
    return installed ? ESPIQ_OK : ESPIQ_ERR_NO_RESOURCE;
}

static espiq_err_t usj_start(espiq_core_t *core)
{
    const espiq_err_t e = install_driver();
    if (e != ESPIQ_OK) return e;
    if (!espiq_fo_init(fast_mem, sizeof fast_mem, spill_mem, SPILL_BYTES, ESPIQ_USJ_PAYLOAD)) return ESPIQ_ERR_ARG;
    espiq_rx_init(&rx, rx_buf, sizeof rx_buf, ESPIQ_USJ_PAYLOAD);
    rx.len_check = espiq_core_len_check;
    rx.len_ctx = core;
    espiq_fi_init(&in, &rx, core, espiq_core_on_frame, espiq_core_on_blocks);
    return ESPIQ_OK;
}

/* Outside a stream nothing is queued: the driver has the bytes. */
static void usj_stop(void)
{
    for (int k = 0; k < 2; k++) {
        bloc_release(pending[k]);
        pending[k] = NULL;
    }
    espiq_fi_reset(&in);
}

static size_t usj_overhear(uint8_t *buf, size_t cap)
{
    const int n = usb_serial_jtag_read_bytes(buf, cap, 0);
    return n > 0 ? (size_t)n : 0u;
}

static void usj_hooks(espiq_hooks_t *h)
{
    h->stream_enter = enter_polled;
    h->stream_leave = leave_polled;
    h->stream_interrupts = polled_interrupts;
    h->service = service;
    h->receive = receive;
    h->tx_enter = enter_tx;
    h->tx_leave = leave_tx;
    h->tx_receive = tx_receive;
    h->tx_relay = tx_relay;
    h->block_alloc = espiq_fi_alloc;
    h->block_release = espiq_fi_release;
    h->block_send = block_send;
}

static void usj_wait(uint32_t ms)
{
    uint8_t chunk[256];
    if (ms > IDLE_MS) ms = IDLE_MS;
    const size_t n = read_port(chunk, sizeof chunk, ms);
    if (n) espiq_rx_feed(&rx, chunk, n, espiq_core_on_frame, in.core);
    else if (ms == IDLE_MS) espiq_rx_idle(&rx, espiq_core_on_frame, in.core);
}

static void usj_report(char *line, size_t cap)
{
    snprintf(line, cap, "usb queue max %lu refused %lu", (unsigned long)stats.queue_max,
             (unsigned long)stats.pool_empty);
}

const espiq_link_t espiq_usj_link = {
    .transport = {
        .max_payload = ESPIQ_USJ_PAYLOAD,
        .start = usj_start,
        .out = &espiq_usj_out,
        .hooks = usj_hooks,
        .wait = usj_wait,
        .report = usj_report,
    },
    .stop = usj_stop,
    .overhear = usj_overhear,
};
