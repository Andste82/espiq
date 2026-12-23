/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * USB-Serial/JTAG. Driver mode buffer sizes from C5 §2.5: RX 8 KiB, TX 4 KiB (larger buffers hung the boot in
 * usb_serial_jtag_driver_install on the C5). The frame memory is static; nothing is allocated after init.
 * Polled mode for continuous streams: C5 §9.3.
 */
#include "bloc/bloc.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "espiq/platform.h"
#include "espiq/transport.h"
#include "frame_in.h"
#include "frame_out.h"
#include "freertos/FreeRTOS.h"
#include "esp_private/systimer.h"
#include "hal/systimer_ll.h"
#include "hal/usb_serial_jtag_ll.h"
#include "soc/usb_serial_jtag_reg.h"
#include "soc/usb_serial_jtag_struct.h"

/* A control frame waits at most this long for room in the driver's TX buffer. It only runs out when no host reads
 * the port at all; then the frame is given up and counted instead of blocking the control task forever. */
#define WRITE_TIMEOUT_MS 50u

static bloc_handle_t pending[2];     /* between begin() and commit(): [0] control, [1] DATA (control task only) */
static espiq_usj_stats_t stats;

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
#define SPILL spill_mem, sizeof spill_mem
#else
#define SPILL NULL, 0
#endif
static bloc_handle_t sending;         /* the frame that is partly sent */
static const uint8_t *send_pos;
static uint32_t send_left;
static bool polled, driver_empty;
static uint32_t irq_state;

void ESPIQ_HOT espiq_usj_service(void)
{
    if (!sending && !espiq_fo_waiting()) return;
    if (!usb_serial_jtag_ll_txfifo_writable()) return;
    for (uint32_t room = PACKET; room;) {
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

/* A DATA frame the core has left open, and what could not be sent, end here. */
static void set_frame_size(uint32_t payload)
{
    bloc_release(pending[1]);
    pending[1] = NULL;
    bloc_release(sending);
    sending = NULL;
    espiq_fo_carve(payload);
}

void espiq_usj_enter_polled(uint32_t data_payload)
{
    /* If nobody reads, the wait runs out and the driver keeps its bytes until leave(); a frame may then be cut, which
     * the receiver's resynchronisation covers. */
    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
    set_frame_size(data_payload);
    mask_interrupts();
    polled = true;
    driver_empty = false;
}

void espiq_usj_leave_polled(void)
{
    const uint32_t t0 = espiq_cycles();
    while ((sending || espiq_fo_waiting()) && espiq_cycles() - t0 < DRAIN_CYCLES) espiq_usj_service();
    polled = false;
    restore_interrupts();
    set_frame_size(ESPIQ_USJ_MAX_PAYLOAD);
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

/* ---------- transmit streams ---------- */

static espiq_fi_t in;
static uint32_t in_used;              /* bytes of the current packet already read */
static uint32_t driver_interrupts;
static volatile bool in_busy = true;  /* the task is in the middle of a frame's bookkeeping, or no TX stream runs */

void espiq_usj_enter_tx(espiq_rx_t *rx, espiq_core_t *core)
{
    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
    set_frame_size(ESPIQ_FI_BLOCK);
    driver_interrupts = usb_serial_jtag_ll_get_intr_ena_status();
    usb_serial_jtag_ll_disable_intr_mask(driver_interrupts);
    espiq_fi_init(&in, rx, core);
    in_used = 0;
    polled = true;
    driver_empty = false;
}

void espiq_usj_leave_tx(void)
{
    const uint32_t t0 = espiq_cycles();
    while ((sending || espiq_fo_waiting()) && espiq_cycles() - t0 < DRAIN_CYCLES) espiq_usj_service();
    polled = false;
    in_busy = true;
    espiq_fi_reset(&in);
    set_frame_size(ESPIQ_USJ_MAX_PAYLOAD);
    usb_serial_jtag_ll_ena_intr_mask(driver_interrupts);
}

/* The FIFO holds one packet. The driver asks before every byte whether there is another one, which is half of its cost;
 * the length of the packet is also in a register. */
static uint32_t ESPIQ_HOT packet_left(void)
{
    if (!usb_serial_jtag_ll_rxfifo_data_available()) { in_used = 0; return 0; }
    const uint32_t state = REG_READ(USB_SERIAL_JTAG_OUT_EP1_ST_REG);
    const uint32_t written = (state >> USB_SERIAL_JTAG_OUT_EP1_WR_ADDR_S) & USB_SERIAL_JTAG_OUT_EP1_WR_ADDR_V;
    return written - 2u - in_used;
}

static inline void ESPIQ_HOT read_fifo(uint8_t *dst, uint32_t n, uint32_t left)
{
    for (uint32_t k = 0; k < n; k++) dst[k] = (uint8_t)USB_SERIAL_JTAG.ep1.val;
    in_used = left > n ? in_used + n : 0;              /* read empty: whatever comes next is a new packet */
}

/* Samples from the FIFO straight into their block. At most one packet: 1600 cycles. */
static inline bool ESPIQ_HOT take_payload(void)
{
    uint8_t *dst;
    const uint32_t room = espiq_fi_payload(&in, &dst), left = room ? packet_left() : 0, n = left < room ? left : room;
    if (!n) return false;
    read_fifo(dst, n, left);
    espiq_fi_took(&in, n);
    return true;
}

void ESPIQ_HOT espiq_usj_tx_relay(void)
{
    if (!in_busy) take_payload();
}

void ESPIQ_HOT espiq_usj_tx_receive(void)
{
    uint8_t *dst;
    if (driver_empty) {
        if (!in.spare) espiq_fi_prepare(&in);
        for (bool more = true; more;) {
            const uint32_t state = espiq_irq_mask();
            more = take_payload();
            espiq_irq_restore(state);
        }
        if (!usb_serial_jtag_ll_rxfifo_data_available()) return;
    }
    in_busy = true;
    __asm__ volatile("" ::: "memory");               /* same core: only the compiler has to keep the order */
    if (!driver_empty) {                               /* first what the driver had received before the switch */
        const size_t n = espiq_fi_room(&in, &dst);
        const int got = usb_serial_jtag_read_bytes(dst, n, 0);
        if (got > 0) espiq_fi_got(&in, (size_t)got);
        else driver_empty = true;
        in_busy = !driver_empty;
        return;
    }
    for (uint32_t left = packet_left(); left;) {
        const size_t room = espiq_fi_room(&in, &dst);
        const uint32_t n = left < room ? left : (uint32_t)room;
        read_fifo(dst, n, left);
        left -= n;
        espiq_fi_got(&in, n);
    }
    __asm__ volatile("" ::: "memory");
    in_busy = false;
}

espiq_block_t *espiq_usj_block_alloc(uint32_t *cap) { return espiq_fi_alloc(cap); }
void espiq_usj_block_release(espiq_block_t *b) { espiq_fi_release(b); }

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

static bool out_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx;
    bloc_handle_t b = pending[kind == ESPIQ_KIND_DATA];
    pending[kind == ESPIQ_KIND_DATA] = NULL;
    if (!b) return false;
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

static const espiq_out_t usj_out = {out_begin, out_commit, NULL};

espiq_err_t espiq_usj_init(void)
{
    if (!espiq_fo_init(fast_mem, sizeof fast_mem, SPILL, ESPIQ_USJ_MAX_PAYLOAD)) return ESPIQ_ERR_ARG;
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
