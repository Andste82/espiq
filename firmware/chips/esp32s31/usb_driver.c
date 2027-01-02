/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * USB High-Speed, vendor class, two bulk endpoints (PROTOCOL.md 2.1; S31 §7).
 *
 * To the host: frames wait in PSRAM in the buffers they were written into. The control task copies them one behind the
 * other into packets of a small ring in internal RAM, from where the DMA sends them (reading PSRAM costs more, §7).
 * From the host: the DMA writes straight into the buffers of a second pool in PSRAM, the slots. A long DATA frame stays
 * there until its samples have been played. Everything else goes through the ordinary receiver, short ones into blocks
 * of their size: they would waste most of a slot. That way is too slow for all samples of a fast stream.
 *
 * Contexts, all on core 1: the control task, and the USB interrupt, which only passes finished transfers on and starts
 * the next ones. Interrupts are off for a moment where both use the same variable.
 */
#include <stdio.h>
#include <string.h>

#include "bloc/bloc.h"
#include "chip_regs.h"
#include "device/usbd_pvt.h"
#include "esp_heap_caps.h"
#include "espiq/platform.h"
#include "espiq/transport.h"
#include "frame_out.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "preload.h"
#include "rx.h"
#include "s31.h"
#include "soc/cache_reg.h"
#include "usb_links.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"

#define EP_IN        0x81u
#define EP_OUT       0x01u
#define PACKET       512u
#define IDLE_MS      10u        /* the longest wait: a report may be due */
#define DRAIN_MS     500u       /* for what waits when the memory is cut anew */
#define SHORT_BYTES  1024u      /* blocks for frames that are not of full length */
#define TASK_PRIO    10         /* above the control task: it answers the requests of the host */

/* The host pauses for up to 25 ms now and then (§3.7): each direction holds 150 ms at 40 MB/s and more. From
 * the host with ci16 a slot has half as many samples, but the credit is the same (caps.c). */
#define WAITING_BYTES S31_FRAME_BYTES
#define SLOTS_BYTES   (9u * 1024u * 1024u)
#define FAST_BYTES    (16u * BLOC_BLOCK_STRIDE(16u + ESPIQ_BULK_BYTES + ESPIQ_PCRC_LEN))

/* ---------- state ---------- */

static espiq_core_t *core;
static TaskHandle_t control_task;
static uint8_t port;                      /* of TinyUSB */
static volatile bool open;                /* the host has configured the device */
static volatile bool changed;             /* it came or went: the control task starts afresh */
static bool in_use;                       /* the other link is not */
uint8_t *s31_frame_memory;
static bloc_handle_t pending[2];          /* between begin() and commit(): [0] control, [1] DATA */
static struct { uint32_t queue_max, refused, copied, direct, errors; } stats;

/* To the host: counters of transfers; head moves in the control task, tail in the interrupt. */
#define IN_SLOTS     4u
#define IN_BYTES     8192u
static DMA_ATTR uint8_t in_mem[IN_SLOTS][IN_BYTES] __attribute__((aligned(4)));
static uint16_t in_len[IN_SLOTS];
static volatile uint32_t in_head, in_tail;
static uint32_t in_fill;                  /* bytes in slot in_head */
static bool in_full_packet;               /* the host waits for more until a shorter packet comes */
static bloc_handle_t sending;             /* the frame that is partly copied */
static const uint8_t *send_pos;
static uint32_t send_left;
static bool send_answer;                  /* it is an RSP */

/* From the host. A slot begins with a cache line for BLOC's handle and the head of the block. The transfer starts at the
 * second line with the header of the frame, whose place the end of the block's head takes afterwards. The longest frame
 * fills it exactly, and a shorter one ends with a packet that is not full: so the next one starts a new slot either
 * way. */
#define OUT_BYTES    16384u
#define OUT_PAYLOAD  S31_USB_PAYLOAD
_Static_assert(OUT_PAYLOAD == OUT_BYTES - ESPIQ_HDR_LEN, "the longest frame fills a slot");
#define OUT_STRIDE   (S31_CACHE_LINE + OUT_BYTES)
#define OUT_LONG     SHORT_BYTES          /* from here on a frame may keep its slot: copying takes long */
#define OUT_SPARE    32u                  /* slots only frames of full length may take: the credit counts on them */
#define OUT_READY    16u                  /* slots the interrupt can use by itself: 6 ms at 40 MB/s */
_Static_assert(OUT_STRIDE % S31_CACHE_LINE == 0 && OUT_BYTES % PACKET == 0, "whole lines and packets");
_Static_assert(BLOC_HEADER_SIZE + sizeof(espiq_block_t) <= S31_CACHE_LINE + ESPIQ_HDR_LEN, "the head must fit");
_Static_assert(BLOC_BLOCK_STRIDE(OUT_STRIDE - BLOC_HEADER_SIZE) == OUT_STRIDE, "every slot begins with a line");
static bloc_pool_t out_pool;
static bloc_handle_t out_ring[OUT_READY];      /* given to the interrupt from give on, filled from done on */
static uint32_t out_len[OUT_READY];
static volatile uint32_t out_given, out_done;
static uint32_t out_taken;
static uint32_t overheard;                /* bytes of slot out_taken */
static volatile bool out_armed;
static ESPIQ_COLD uint8_t rx_buf[ESPIQ_HDR_LEN + OUT_PAYLOAD + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
static espiq_rx_t rx;

/* ---------- interrupt, or interrupts masked ---------- */

static void ESPIQ_HOT start_in(void)
{
    const uint32_t k = in_tail % IN_SLOTS;
    if (open && in_tail != in_head && !usbd_edpt_xfer(port, EP_IN, in_mem[k], in_len[k], true)) stats.errors++;
}

/* bloc_data() of a slot; the interrupt does not read PSRAM for it. */
static inline uint8_t *slot_data(bloc_handle_t slot) { return (uint8_t *)slot + S31_CACHE_LINE; }

static void ESPIQ_HOT start_out(void)
{
    out_armed = open && out_done != out_given &&
                usbd_edpt_xfer(port, EP_OUT, slot_data(out_ring[out_done % OUT_READY]), OUT_BYTES, true);
}

static bool ESPIQ_HOT transferred(uint8_t rhport, uint8_t ep, xfer_result_t result, uint32_t n)
{
    (void)rhport;
    if (result != XFER_RESULT_SUCCESS) stats.errors++;
    if (ep == EP_IN) {
        in_tail++;
        start_in();
    } else {
        out_len[out_done % OUT_READY] = result == XFER_RESULT_SUCCESS ? n : 0;
        out_done++;
        start_out();
    }
    BaseType_t woken = pdFALSE;
    if (control_task) vTaskNotifyGiveFromISR(control_task, &woken);
    portYIELD_FROM_ISR(woken);
    return true;
}

/* ---------- the class driver, in the task of TinyUSB ---------- */

static void class_init(void) {}
static bool class_deinit(void) { return true; }

static void class_reset(uint8_t rhport)
{
    (void)rhport;
    open = false;
    changed = true;
    if (control_task) xTaskNotifyGive(control_task);
}

static uint16_t class_open(uint8_t rhport, const tusb_desc_interface_t *itf, uint16_t max)
{
    const uint16_t len = sizeof(tusb_desc_interface_t) + 2 * sizeof(tusb_desc_endpoint_t);
    if (itf->bInterfaceClass != TUSB_CLASS_VENDOR_SPECIFIC || max < len) return 0;
    const uint8_t *in = tu_desc_next(itf), *out = tu_desc_next(in);
    if (!usbd_edpt_open(rhport, (const tusb_desc_endpoint_t *)in) ||
        !usbd_edpt_open(rhport, (const tusb_desc_endpoint_t *)out)) return 0;
    port = rhport;
    changed = true;
    open = true;
    if (control_task) xTaskNotifyGive(control_task);
    return len;
}

static bool class_control(uint8_t rhport, uint8_t stage, const tusb_control_request_t *request)
{
    (void)rhport; (void)stage; (void)request;
    return false;
}

static bool class_transferred(uint8_t rhport, uint8_t ep, xfer_result_t result, uint32_t n)
{
    (void)rhport; (void)ep; (void)result; (void)n;     /* transferred() has handled it */
    return true;
}

const usbd_class_driver_t *usbd_app_driver_get_cb(uint8_t *count)
{
    static const usbd_class_driver_t driver = {
        .name = "ESPIQ", .init = class_init, .deinit = class_deinit, .reset = class_reset, .open = class_open,
        .control_xfer_cb = class_control, .xfer_cb = class_transferred, .xfer_isr = transferred};
    *count = 1;
    return &driver;
}

/* ---------- descriptors (PROTOCOL.md 2.2) ---------- */

static const tusb_desc_device_t device_desc = {
    .bLength = sizeof device_desc, .bDescriptorType = TUSB_DESC_DEVICE, .bcdUSB = 0x0200, .bMaxPacketSize0 = 64,
    .idVendor = 0x303a, .idProduct = 0x4000, .bcdDevice = 0x0100,
    .iManufacturer = 1, .iProduct = 2, .iSerialNumber = 3, .bNumConfigurations = 1};
static const tusb_desc_device_qualifier_t qualifier_desc = {
    .bLength = sizeof qualifier_desc, .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER, .bcdUSB = 0x0200,
    .bMaxPacketSize0 = 64, .bNumConfigurations = 1};
#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + 9 + 7 + 7)
#define CONFIG_DESC(size)                                                                                              \
    {TUD_CONFIG_DESCRIPTOR(1, 1, 0, CONFIG_LEN, 0, 500),                                                               \
     9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, ESPIQ_USB_SUBCLASS, ESPIQ_USB_PROTOCOL, 0,          \
     7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(size), 0,                                             \
     7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(size), 0}
static const uint8_t high_speed_desc[] = CONFIG_DESC(PACKET), full_speed_desc[] = CONFIG_DESC(64);
static const char *strings[] = {(const char[]){0x09, 0x04}, "ESPIQ", "ESPIQ ESP32-S31", NULL};

/* ---------- to the host ---------- */

static void submit_in(void)
{
    in_len[in_head % IN_SLOTS] = (uint16_t)in_fill;
    in_full_packet = in_fill && in_fill % PACKET == 0;
    in_fill = 0;
    const uint32_t state = espiq_irq_mask();
    const bool idle = in_head == in_tail;
    in_head++;
    if (idle) start_in();
    espiq_irq_restore(state);
}

static bool take_frame(void)
{
    if (!sending && (sending = espiq_fo_next())) {
        send_pos = bloc_data(sending);
        send_left = bloc_len(sending);
        send_answer = send_pos[1] >> 4 == ESPIQ_KIND_RSP;
    }
    return sending;
}

/* Loads the next bytes to be copied into the cache, while the CPU does something else. Without it copying from PSRAM
 * takes three times as long, and a waiting queue would never get shorter at 40 MB/s with the filter running. */
static void preload(void)
{
    if (!s31_rx_cfg.ring) return;                    /* core 0 needs the unit */
    if (take_frame()) s31_preload(send_pos, send_left < IN_BYTES ? send_left : IN_BYTES);
}

/* Moves waiting frames into the next slot of the ring. A slot that is not full goes out only when no other one is on its
 * way. One slot per call: behind a pause of the host a whole queue waits, and meanwhile the filter of the receiver, in
 * the same task, has to go on. */
static void service(void)
{
    if (!open || changed || in_head - in_tail >= IN_SLOTS) return;
    /* While the next bytes are on their way into the cache, there is better work than to wait for them. */
    if (s31_rx_cfg.ring && in_head - in_tail >= IN_SLOTS / 2u && !s31_preload_done()) return;
    bool answered = false;
    while (in_fill < IN_BYTES && !answered && take_frame()) {
        const uint32_t room = IN_BYTES - in_fill, n = send_left < room ? send_left : room;
        memcpy(in_mem[in_head % IN_SLOTS] + in_fill, send_pos, n);
        in_fill += n;
        send_pos += n;
        send_left -= n;
        if (!send_left) {
            bloc_release(sending);
            sending = NULL;
            answered = send_answer;
        }
    }
    if (in_fill < IN_BYTES && !answered && (in_head != in_tail || (!in_fill && !in_full_packet))) return;
    submit_in();                                     /* with nothing to send: an empty packet */
    preload();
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
    if (!open || !espiq_fo_complete(b, kind, sid, aux, len, pcrc)) {
        bloc_release(b);
        return false;
    }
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

const espiq_out_t s31_usb_out = {out_begin, out_commit, NULL};

/* ---------- from the host ---------- */

/* The functions of ROM and IDF for this crash while the RF-SRAM is in use (§3.7). */
static void invalidate(const void *p, uint32_t bytes)
{
    reg_write(CACHE_SYNC_MAP_REG, S31_CACHE_MAP_DATA);
    reg_write(CACHE_SYNC_ADDR_REG, (uint32_t)(uintptr_t)p);
    reg_write(CACHE_SYNC_SIZE_REG, bytes);
    reg_write(CACHE_SYNC_CTRL_REG, CACHE_INVALIDATE_ENA);
    while (!(reg_read(CACHE_SYNC_CTRL_REG) & CACHE_SYNC_DONE)) { }
}

static void block_release(espiq_block_t *b)
{
    bloc_release(b->owner);
}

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

/* Gives empty slots to the interrupt. No changed cache line may be written back over what the DMA writes. */
static void give_slots(void)
{
    while (out_given - out_taken < OUT_READY) {
        bloc_handle_t slot = bloc_alloc(&out_pool, S31_CACHE_LINE - BLOC_HEADER_SIZE);
        if (!slot) return;
        invalidate(slot_data(slot), OUT_BYTES);
        out_ring[out_given % OUT_READY] = slot;
        const uint32_t state = espiq_irq_mask();
        out_given++;
        if (!out_armed) start_out();
        espiq_irq_restore(state);
    }
}

/* The slot holds one long DATA frame for the running stream and nothing else, apart from the byte that ends a transfer
 * (PROTOCOL.md 2.1). */
static bool long_frame(const uint8_t *p, uint32_t n, espiq_frame_t *f)
{
    if (n < ESPIQ_HDR_LEN || p[0] != ESPIQ_SYNC || espiq_crc8(p, 7) != p[7]) return false;
    f->kind = p[1] >> 4;
    f->sid = (p[1] >> 1) & 7u;
    f->pcrc = p[1] & 1u;
    f->len = (uint16_t)(p[2] | p[3] << 8);
    f->aux = p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16;
    f->payload = NULL;
    const uint32_t bytes = f->kind == ESPIQ_KIND_DATA ? espiq_core_tx_bytes(core, f->sid) : 0;
    const uint32_t behind = n - ESPIQ_HDR_LEN - f->len;
    if (!bytes || f->pcrc || f->len % bytes || behind > 1u) return false;
    return f->len + bytes > OUT_PAYLOAD || (f->len >= OUT_LONG && bloc_pool_free_count(&out_pool) > OUT_SPARE);
}

/* The finished transfers, a few at a time: the filter of the transmitter, in the same task, has to go on. */
static void receive(void)
{
    for (uint32_t k = 0; k < OUT_READY / 4u && out_taken != out_done; k++) {
        bloc_handle_t slot = out_ring[out_taken % OUT_READY];
        uint8_t *data = slot_data(slot);
        const uint32_t n = out_len[out_taken % OUT_READY];
        out_taken++;
        invalidate(data, (n + S31_CACHE_LINE - 1) / S31_CACHE_LINE * S31_CACHE_LINE);
        espiq_frame_t f;
        if (long_frame(data, n, &f)) {
            espiq_block_t *b = (espiq_block_t *)(void *)(data + ESPIQ_HDR_LEN) - 1;
            *b = (espiq_block_t){.owner = slot, .n = (uint16_t)espiq_format_samples(core->tx.format, f.len)};
            rx.frames++;
            stats.direct++;
            espiq_core_on_blocks(core, &f, b);
        } else {
            if (n) espiq_rx_feed(&rx, data, n, espiq_core_on_frame, core);
            /* A frame ends with its transfer (2.1). What is still open was cut off, by a program that was killed. */
            if (rx.used) espiq_rx_cut(&rx, espiq_core_on_frame, core);
            stats.copied++;
            bloc_release(slot);
        }
        give_slots();
    }
    give_slots();
}

static void init_receiver(void)
{
    espiq_rx_init(&rx, rx_buf, sizeof rx_buf, OUT_PAYLOAD);
    rx.len_check = espiq_core_len_check;
    rx.len_ctx = core;
}

/* The host came or went: what was on its way is lost, and nothing old may reach a new host. */
static void start_afresh(void)
{
    const uint32_t state = espiq_irq_mask();
    changed = false;
    in_head = in_tail = 0;
    const uint32_t from = out_taken, held = out_given - out_taken;
    out_given = out_taken = out_done;
    out_armed = false;
    espiq_irq_restore(state);
    for (uint32_t k = 0; k < held; k++) bloc_release(out_ring[(from + k) % OUT_READY]);
    in_fill = overheard = 0;
    in_full_packet = false;
    if (!in_use) return;                             /* the queue belongs to the other link */
    if (sending) bloc_release(sending);
    sending = NULL;
    espiq_fo_flush();
    init_receiver();
}

static void poll(void)
{
    if (changed) start_afresh();
    receive();
    service();
}

/* ---------- the transport ---------- */

static espiq_err_t install(void);
static void drop_slot(void)
{
    bloc_release(out_ring[out_taken % OUT_READY]);
    out_taken++;
    overheard = 0;
}

static espiq_err_t usb_start(espiq_core_t *c)
{
    core = c;
    in_use = true;
    s31_on_jtag = false;
    if (!s31_frame_memory) {
        uint8_t *slots = heap_caps_aligned_alloc(S31_CACHE_LINE, SLOTS_BYTES, MALLOC_CAP_SPIRAM);
        s31_frame_memory = heap_caps_aligned_alloc(8, WAITING_BYTES, MALLOC_CAP_SPIRAM);
        if (!s31_frame_memory || !slots) return ESPIQ_ERR_NO_RESOURCE;
        if (bloc_pool_init(&out_pool, slots, SLOTS_BYTES, SLOTS_BYTES / OUT_STRIDE, OUT_STRIDE - BLOC_HEADER_SIZE)
            != BLOC_OK) return ESPIQ_ERR_ARG;
    }
    if (!espiq_fo_init(s31_frame_memory, FAST_BYTES, s31_frame_memory + FAST_BYTES, WAITING_BYTES - FAST_BYTES,
                       ESPIQ_BULK_BYTES)) return ESPIQ_ERR_ARG;
    if (!control_task) return install();
    if (overheard) drop_slot();                      /* the command that led here; the host repeats it */
    init_receiver();
    return ESPIQ_OK;
}

static espiq_err_t install(void)
{
    control_task = xTaskGetCurrentTaskHandle();
    start_afresh();
    strings[3] = core->info.serial;
    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG();
    cfg.descriptor.device = &device_desc;
    cfg.descriptor.qualifier = &qualifier_desc;
    cfg.descriptor.string = strings;
    cfg.descriptor.string_count = sizeof strings / sizeof strings[0];
    cfg.descriptor.full_speed_config = full_speed_desc;
    cfg.descriptor.high_speed_config = high_speed_desc;
    cfg.task.xCoreID = 1;
    cfg.task.priority = TASK_PRIO;
    tud_configure_dwc2_t dwc2 = CFG_TUD_CONFIGURE_DWC2_DEFAULT;
    dwc2.bm_double_buffered = 1u << (EP_IN & 0xfu);              /* §7: a FIFO of two packets */
    return tud_configure(0, TUD_CFGID_DWC2, &dwc2) && tinyusb_driver_install(&cfg) == ESP_OK ? ESPIQ_OK
                                                                                               : ESPIQ_ERR_HW;
}

/* Receive streams need no mode of their own: the port works by interrupts, and its memory is cut for their frames. What
 * is still queued at the end goes out in usb_wait(). */
static void enter(uint32_t data_payload) { (void)data_payload; }
static void interrupts(bool on) { (void)on; }
static void nothing(void) {}

/* What still waits for the host gets some time. */
static void release_waiting(void)
{
    const uint32_t t0 = espiq_cycles();
    while (open && !changed && (sending || espiq_fo_waiting()) && espiq_cycles() - t0 < DRAIN_MS * ESPIQ_CYCLES_PER_MS)
        service();
    if (sending) bloc_release(sending);
    sending = NULL;
    if (pending[1]) bloc_release(pending[1]);
    pending[1] = NULL;
}

/* While transmitting the same memory takes the short frames. */
static void cut_for(uint32_t payload)
{
    release_waiting();
    espiq_fo_carve(payload);
}
static void enter_tx(void) { cut_for(SHORT_BYTES); }
static void leave_tx(void) { cut_for(ESPIQ_BULK_BYTES); }

/* The port stays open and takes frames; only what waits for the host is given back. */
static void usb_stop(void)
{
    release_waiting();
    if (pending[0]) bloc_release(pending[0]);
    pending[0] = NULL;
    espiq_fo_flush();
    in_fill = 0;
    in_use = false;
}

static size_t usb_overhear(uint8_t *buf, size_t cap)
{
    if (changed) start_afresh();
    give_slots();
    for (; out_taken != out_done; drop_slot(), give_slots()) {
        const uint8_t *data = slot_data(out_ring[out_taken % OUT_READY]);
        const uint32_t n = out_len[out_taken % OUT_READY], left = n - overheard, k = left < cap ? left : (uint32_t)cap;
        if (!overheard) invalidate(data, (n + S31_CACHE_LINE - 1) / S31_CACHE_LINE * S31_CACHE_LINE);
        if (!k) continue;
        memcpy(buf, data + overheard, k);
        overheard += k;
        return k;
    }
    return 0;
}

static void usb_hooks(espiq_hooks_t *h)
{
    h->stream_enter = enter;
    h->stream_leave = nothing;
    h->stream_interrupts = interrupts;
    h->service = service;
    h->receive = poll;
    h->tx_enter = enter_tx;
    h->tx_leave = leave_tx;
    h->tx_receive = poll;
    h->block_alloc = block_alloc;
    h->block_release = block_release;
    h->block_send = block_send;
}

static void usb_wait(uint32_t ms)
{
    poll();
    if (ms) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms < IDLE_MS ? ms : IDLE_MS));
    poll();
}

static void usb_report(char *line, size_t cap)
{
    snprintf(line, cap, "usb queue max %lu refused %lu direct %lu copied %lu errors %lu",
             (unsigned long)stats.queue_max, (unsigned long)stats.refused, (unsigned long)stats.direct,
             (unsigned long)stats.copied, (unsigned long)stats.errors);
}

const espiq_link_t s31_usb_link = {
    .transport = {
        .max_payload = S31_USB_PAYLOAD,
        .rx_payload = ESPIQ_BULK_BYTES,
        .start = usb_start,
        .out = &s31_usb_out,
        .hooks = usb_hooks,
        .wait = usb_wait,
        .report = usb_report,
    },
    .stop = usb_stop,
    .overhear = usb_overhear,
};
