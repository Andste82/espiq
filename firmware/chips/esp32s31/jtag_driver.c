/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The USB-Serial/JTAG of the ESP32-S31 as second link. An interrupt moves the packets between the port and two rings in
 * PSRAM; internal RAM is too scarce for the driver of the IDF, which also loses bytes when its buffer is full.
 * usj_driver.c polls instead, for chips whose only core computes with interrupts masked. Frames to the host wait in
 * PSRAM, control task only.
 */
#include <stdio.h>
#include <string.h>

#include "bloc/bloc.h"
#include "esp_intr_alloc.h"
#include "espiq/platform.h"
#include "frame_out.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/usb_serial_jtag_ll.h"
#include "soc/interrupts.h"
#include "soc/usb_serial_jtag_reg.h"
#include "usb_links.h"

#define IDLE_MS      10u        /* a pause this long ends a cut frame (PROTOCOL.md 3.3) */
#define STUCK_MS     100u       /* the host takes nothing: no reason to hurry any more */
#define PACKET       64u
#define RING         8192u      /* 11 ms at the highest rate */
#define PIECE        512u
#define PIECES       8u         /* at a time: the filter of the transmitter, in the same task, has to go on */
#define FAST_BYTES   (16u * BLOC_BLOCK_STRIDE(ESPIQ_FO_HEADROOM + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN))
#define SPILL_BYTES  (1024u * 1024u)       /* 1.5 s at the highest rate */
_Static_assert(FAST_BYTES + SPILL_BYTES <= S31_FRAME_BYTES, "the memory of both links");

bool s31_on_jtag;
static espiq_core_t *core;
static bloc_handle_t pending[2];          /* between begin() and commit(): [0] control, [1] DATA */
static bloc_handle_t sending;             /* the frame that is partly with the driver */
static const uint8_t *send_pos;
static uint32_t send_left;
static uint32_t sent_cycles, heard_cycles;
static struct { uint32_t queue_max, refused; } stats;
static ESPIQ_COLD uint8_t rx_buf[ESPIQ_HDR_LEN + ESPIQ_USJ_PAYLOAD + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
static espiq_rx_t rx;

/* ---------- the port ---------- */

/* in and out count bytes; each is written on one side only. Interrupt and control task share a core. */
typedef struct {
    volatile uint32_t in, out;
    uint8_t data[RING];
} ring_t;
static ESPIQ_COLD ring_t from_host, to_host;
static bool full_packet;                  /* the last one: the PC may hold it back until a shorter one comes */
static TaskHandle_t control_task;

/* The port holds the PC back while its packet is not read. The interrupt then stays off until there is room. */
static void read_packets(void)
{
    uint32_t in = from_host.in;
    usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
    while (usb_serial_jtag_ll_rxfifo_data_available()) {
        if (RING - (in - from_host.out) < PACKET) {
            usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
            break;
        }
        /* Asking before every byte whether there is another one takes half of the time, and the PC waits meanwhile. */
        for (uint32_t n = REG_GET_FIELD(USB_SERIAL_JTAG_OUT_EP1_ST_REG, USB_SERIAL_JTAG_OUT_EP1_WR_ADDR) - 2u; n; n--)
            from_host.data[in++ % RING] = (uint8_t)USB_SERIAL_JTAG.ep1.val;
    }
    from_host.in = in;
}

/* The status stays set while there is nothing to send, so that enabling the interrupt starts the next packet. */
static void write_packet(void)
{
    const uint32_t waiting = to_host.in - to_host.out, n = waiting < PACKET ? waiting : PACKET;
    if (!n && !full_packet) {
        usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
        return;
    }
    usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
    if (!usb_serial_jtag_ll_txfifo_writable()) return;
    for (uint32_t k = 0; k < n; k++) USB_SERIAL_JTAG.ep1.val = to_host.data[(to_host.out + k) % RING];
    usb_serial_jtag_ll_txfifo_flush();               /* with nothing written: an empty packet */
    to_host.out += n;
    full_packet = n == PACKET;
}

static void on_interrupt(void *arg)
{
    (void)arg;
    const uint32_t status = usb_serial_jtag_ll_get_intsts_mask();
    if (status & USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY) write_packet();
    if (!(status & USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT)) return;
    read_packets();
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(control_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void enable(uint32_t interrupt)
{
    const uint32_t state = espiq_irq_mask();         /* the interrupt changes the same register */
    usb_serial_jtag_ll_ena_intr_mask(interrupt);
    espiq_irq_restore(state);
}

/* What the port has received, up to the end of the ring; give_back() frees it. */
static uint32_t received(const uint8_t **data)
{
    const uint32_t at = from_host.out % RING, waiting = from_host.in - from_host.out;
    *data = &from_host.data[at];
    return waiting < RING - at ? waiting : RING - at;
}

static void give_back(uint32_t n)
{
    __asm__ volatile("" ::: "memory");               /* same core: only the compiler has to keep the order */
    from_host.out += n;
    if (usb_serial_jtag_ll_get_intr_ena_status() & USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT) return;
    const uint32_t state = espiq_irq_mask();
    usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
    read_packets();                                  /* what is still in the port raises no interrupt */
    espiq_irq_restore(state);
}

/* ---------- to the host ---------- */

/* Moves waiting frames into the ring as far as there is room. */
static void service(void)
{
    for (uint32_t k = 0; k < PIECES; k++) {
        if (!sending) {
            sending = espiq_fo_next();
            if (!sending) return;
            send_pos = bloc_data(sending);
            send_left = bloc_len(sending);
        }
        const uint32_t at = to_host.in % RING, room = RING - (to_host.in - to_host.out);
        uint32_t n = room < RING - at ? room : RING - at;
        if (n > send_left) n = send_left;
        if (!n) return;
        memcpy(&to_host.data[at], send_pos, n);
        __asm__ volatile("" ::: "memory");
        to_host.in += n;
        enable(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
        sent_cycles = espiq_cycles();
        send_pos += n;
        send_left -= n;
        if (send_left) continue;
        bloc_release(sending);
        sending = NULL;
    }
}

static uint8_t *out_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx;
    bloc_handle_t *b = &pending[kind == ESPIQ_KIND_DATA];
    if (*b) bloc_release(*b);                        /* begin without commit: drop the old one */
    *b = espiq_fo_alloc(kind, cap);
    if (!*b) { stats.refused++; return NULL; }
    return bloc_data(*b);
}

/* Completes and queues the frame around a payload of len bytes. Takes the buffer. */
static bool send(bloc_handle_t b, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    if (!espiq_fo_complete(b, kind, sid, aux, len, pcrc)) {
        bloc_release(b);
        return false;
    }
    if (!sending && !espiq_fo_waiting()) sent_cycles = espiq_cycles();
    espiq_fo_put(kind, b);
    if (espiq_fo_waiting() > stats.queue_max) stats.queue_max = espiq_fo_waiting();
    service();
    return true;
}

static bool out_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx;
    bloc_handle_t b = pending[kind == ESPIQ_KIND_DATA];
    pending[kind == ESPIQ_KIND_DATA] = NULL;
    return b && send(b, kind, sid, aux, len, pcrc);
}

/* The header overwrites the end of the block's head. */
static bool block_send(espiq_block_t *b, uint8_t sid, uint32_t aux, uint16_t bytes, bool pcrc)
{
    return send(b->owner, ESPIQ_KIND_DATA, sid, aux, bytes, pcrc);
}

static const espiq_out_t jtag_out = {out_begin, out_commit, NULL};

/* ---------- blocks of samples, both directions ---------- */

static espiq_block_t *block_alloc(uint32_t *cap)
{
    size_t room;
    bloc_handle_t h = espiq_fo_alloc(ESPIQ_KIND_DATA, &room);
    if (!h) return NULL;
    espiq_block_t *b = (espiq_block_t *)(void *)bloc_data(h) - 1;
    *b = (espiq_block_t){.owner = h};
    *cap = (uint32_t)room & ~7u;
    return b;
}

static void block_release(espiq_block_t *b) { bloc_release(b->owner); }

/* ---------- from the host ---------- */

static bool take(uint32_t wait_ms)
{
    const uint8_t *data;
    uint32_t n = received(&data);
    if (!n && wait_ms) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
        n = received(&data);
    }
    if (n > PIECE) n = PIECE;
    if (n) {
        heard_cycles = espiq_cycles();
        espiq_rx_feed(&rx, data, n, espiq_core_on_frame, core);
        give_back(n);
    } else if (espiq_cycles() - heard_cycles > IDLE_MS * ESPIQ_CYCLES_PER_MS) {
        heard_cycles = espiq_cycles();
        espiq_rx_idle(&rx, espiq_core_on_frame, core);
    }
    return n > 0;
}

static void receive(void)
{
    for (uint32_t k = 0; k < PIECES && take(0); k++) { }
}

/* ---------- the link ---------- */

static espiq_err_t jtag_open(void)
{
    control_task = xTaskGetCurrentTaskHandle();
    usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
    usb_serial_jtag_ll_txfifo_flush();               /* the status says "empty" once the PC has fetched this */
    if (esp_intr_alloc(ETS_USB_SERIAL_JTAG_INTR_SOURCE, 0, on_interrupt, NULL, NULL) != ESP_OK)
        return ESPIQ_ERR_NO_RESOURCE;
    enable(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
    return ESPIQ_OK;
}

static espiq_err_t jtag_start(espiq_core_t *c)
{
    core = c;
    s31_on_jtag = true;
    if (!espiq_fo_init(s31_frame_memory, FAST_BYTES, s31_frame_memory + FAST_BYTES, SPILL_BYTES, ESPIQ_MIN_PAYLOAD))
        return ESPIQ_ERR_ARG;
    espiq_rx_init(&rx, rx_buf, sizeof rx_buf, ESPIQ_USJ_PAYLOAD);
    rx.len_check = espiq_core_len_check;
    rx.len_ctx = core;
    return ESPIQ_OK;
}

static void jtag_stop(void)
{
    for (int k = 0; k < 2; k++) {
        if (pending[k]) bloc_release(pending[k]);
        pending[k] = NULL;
    }
    if (sending) bloc_release(sending);
    sending = NULL;
    espiq_fo_flush();
}

static size_t jtag_overhear(uint8_t *buf, size_t cap)
{
    const uint8_t *data;
    uint32_t n = received(&data);
    if (n > cap) n = (uint32_t)cap;
    if (!n) return 0;
    memcpy(buf, data, n);
    give_back(n);
    return n;
}

static void enter(uint32_t data_payload) { (void)data_payload; }
static void interrupts(bool on) { (void)on; }
static void nothing(void) {}

static void jtag_hooks(espiq_hooks_t *h)
{
    h->stream_enter = enter;
    h->stream_leave = nothing;
    h->stream_interrupts = interrupts;
    h->service = service;
    h->receive = receive;
    h->tx_enter = nothing;
    h->tx_leave = nothing;
    h->tx_receive = receive;
    h->block_alloc = block_alloc;
    h->block_release = block_release;
    h->block_send = block_send;
}

static void jtag_wait(uint32_t ms)
{
    service();
    const bool hurry = (sending || espiq_fo_waiting()) && espiq_cycles() - sent_cycles < STUCK_MS * ESPIQ_CYCLES_PER_MS;
    take(hurry ? 0 : ms < IDLE_MS ? ms : IDLE_MS);
    service();
}

static void jtag_report(char *line, size_t cap)
{
    snprintf(line, cap, "usb-jtag queue max %lu refused %lu", (unsigned long)stats.queue_max,
             (unsigned long)stats.refused);
}

static const espiq_link_t jtag_link = {
    .transport = {
        .max_payload = ESPIQ_USJ_PAYLOAD,
        .start = jtag_start,
        .out = &jtag_out,
        .hooks = jtag_hooks,
        .wait = jtag_wait,
        .report = jtag_report,
    },
    .open = jtag_open,
    .stop = jtag_stop,
    .overhear = jtag_overhear,
};

ESPIQ_TWO_LINKS(s31_usb_link, jtag_link, S31_USB_PAYLOAD, ESPIQ_BULK_BYTES, s31_usb_out);
