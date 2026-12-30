/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * UART0 through UHCI and GDMA, for the chips where the IDF's HAL covers all differences (ESP32-C5, ESP32-C6). Queues
 * and rules are in uart_link.c. 8N1, no flow control. The pins are those of the console, set by the IDF.
 *
 * The DMA's interrupt moves the bytes. In a receive stream, where interrupts are off, the program polls instead: the
 * state is in the descriptors, not in the events, so both do the same. The interrupt has the lowest level, because the
 * one that writes the transmit samples has to get through. Nothing here has to be in IRAM: a turn comes once per piece.
 */
#include <stdio.h>
#include <string.h>

#include "bloc/bloc.h"
#include "esp_log.h"
#include "esp_clk_tree.h"
#include "esp_private/gdma.h"
#include "esp_private/periph_ctrl.h"
#include "esp_rom_sys.h"
#include "espiq/uart_link.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/dma_types.h"
#include "hal/uart_ll.h"
#include "hal/uhci_ll.h"
#include "links.h"
#include "masked.h"

#define PORT        0
#define IDLE_MS     10u       /* a pause this long lets the receiver accept a pending P = 0 frame (3.3 step 4) */
#define IDLE_BITS   32u       /* silence that ends a received piece early */

/* Received bytes go round a ring of small pieces. Bytes to send are copied into a ring as well: the frames may be in
 * PSRAM. One is on its way while the next one is prepared. */
#define IN_BYTES    128u
#define IN_PIECES   16u
#define OUT_BYTES   1040u     /* the longest frame */
#define OUT_PIECES  2u

typedef struct {
    uint8_t in[IN_PIECES][IN_BYTES], out[OUT_PIECES][OUT_BYTES];
} rings_t;
static rings_t *rings;                        /* at the start of the fast memory */
static dma_descriptor_t in_desc[IN_PIECES], out_desc[OUT_PIECES];
static gdma_channel_handle_t in_chan, out_chan;
static uint32_t in_at, out_at;
static bool running, sent_before;
static uint32_t clock_hz;

static uart_dev_t *const uart = UART_LL_GET_HW(PORT);
static uhci_dev_t *const uhci = UHCI_LL_GET_HW(0);
static espiq_core_t *core;
static TaskHandle_t task;
static BaseType_t woken;                      /* interrupt: it made the task ready */
static bool polled;
static uint32_t irq_state;
static volatile uint32_t last_rx_cycles;
static uint32_t overflows;

static inline void fence(void) { __asm__ volatile("fence rw,rw" ::: "memory"); }

/* ---------- interrupt, or masked ---------- */

static void take_received(void)
{
    uint32_t pieces = 0;
    for (volatile dma_descriptor_t *d; !(d = &in_desc[in_at])->dw0.owner; in_at = (in_at + 1u) % IN_PIECES) {
        fence();
        const uint8_t *from = rings->in[in_at];
        for (uint32_t left = d->dw0.length; left;) {
            uint8_t *dst;
            uint32_t n = (uint32_t)espiq_ul_room(&dst);
            if (n > left) n = left;
            memcpy(dst, from, n);
            espiq_ul_got(n);
            from += n;
            left -= n;
        }
        d->dw0.length = 0;
        fence();
        d->dw0.owner = 1;
        if (++pieces == IN_PIECES) overflows++;             /* the DMA has gone round */
    }
    if (pieces) last_rx_cycles = espiq_cycles();
}

static void send_waiting(void)
{
    if (!running) return;
    for (dma_descriptor_t *d; !((volatile dma_descriptor_t *)(d = &out_desc[out_at]))->dw0.owner;) {
        uint32_t fill = 0, n;
        for (const uint8_t *p; fill < OUT_BYTES && (p = espiq_ul_next(&n)); fill += n) {
            if (n > OUT_BYTES - fill) n = OUT_BYTES - fill;
            memcpy(rings->out[out_at] + fill, p, n);
            espiq_ul_sent(n);
        }
        if (!fill) return;
        d->buffer = rings->out[out_at];
        d->next = NULL;
        d->dw0.size = OUT_BYTES;
        d->dw0.length = fill;
        d->dw0.suc_eof = 1;
        d->dw0.owner = 1;
        fence();
        if (sent_before) {
            out_desc[(out_at + OUT_PIECES - 1u) % OUT_PIECES].next = d;
            fence();
            gdma_append(out_chan);
        } else {
            gdma_start(out_chan, (intptr_t)d);
            sent_before = true;
        }
        out_at = (out_at + 1u) % OUT_PIECES;
    }
}

static bool on_dma(gdma_channel_handle_t chan, gdma_event_data_t *event, void *ctx)
{
    (void)chan; (void)event; (void)ctx;
    if (!running) return false;
    woken = pdFALSE;
    take_received();
    send_waiting();
    return woken;
}

void espiq_ul_port_wake(void)
{
    if (xPortInIsrContext()) vTaskNotifyGiveFromISR(task, &woken);
}

void espiq_ul_port_send(void) { send_waiting(); }

/* Receive streams: moves what is there, if the interrupt cannot. */
static void service(void)
{
    if (!polled) return;
    take_received();
    send_waiting();
}

void espiq_ul_port_pause(void)
{
    service();
    esp_rom_delay_us(100);
}

/* ---------- the port ---------- */

/* What has been handed to the DMA leaves at the old rate: at most 24 ms at 921 600 baud. */
static void wait_sent(void)
{
    const uint32_t t0 = espiq_cycles();
    for (uint32_t k = 0; k < OUT_PIECES; k++)
        while (running && ((volatile dma_descriptor_t *)&out_desc[k])->dw0.owner &&
               espiq_cycles() - t0 < 30u * ESPIQ_CYCLES_PER_MS) {}
    while (!uart_ll_is_tx_idle(uart) && espiq_cycles() - t0 < 32u * ESPIQ_CYCLES_PER_MS) {}
}

static void dma_stop(void)
{
    if (!running) return;
    running = false;
    gdma_stop(in_chan);
    gdma_stop(out_chan);
    gdma_reset(in_chan);
    gdma_reset(out_chan);
    PERIPH_RCC_ATOMIC() { uhci_ll_enable_bus_clock(0, false); }      /* the FIFO belongs to the program again */
}

static void dma_start(void)
{
    PERIPH_RCC_ATOMIC() {
        uhci_ll_enable_bus_clock(0, true);
        uhci_ll_reset_register(0);
    }
    uhci_ll_init(uhci);
    uhci_seper_chr_t bytes_as_they_are = {.sub_chr_en = 0};
    uhci_ll_set_seper_chr(uhci, &bytes_as_they_are);
    uhci_ll_rx_set_eof_mode(uhci, UHCI_RX_IDLE_EOF);
    uhci_ll_attach_uart_port(uhci, PORT);
    uart_ll_set_rx_idle_thr(uart, IDLE_BITS);
    memset(in_desc, 0, sizeof in_desc);
    memset(out_desc, 0, sizeof out_desc);
    for (uint32_t k = 0; k < IN_PIECES; k++) {
        in_desc[k].buffer = rings->in[k];
        in_desc[k].next = &in_desc[(k + 1u) % IN_PIECES];
        in_desc[k].dw0.size = IN_BYTES;
        in_desc[k].dw0.owner = 1;
    }
    in_at = out_at = 0;
    sent_before = false;
    fence();
    running = true;
    gdma_start(in_chan, (intptr_t)in_desc);
}

/* The port at this rate and empty, without the DMA. */
static void open_port(uint32_t baud)
{
    wait_sent();
    dma_stop();
    PERIPH_RCC_ATOMIC() { uart_ll_set_baudrate(uart, baud, clock_hz); }
    uart_ll_rxfifo_rst(uart);
}

void espiq_ul_port_baud(uint32_t baud)
{
    open_port(baud);
    dma_start();
    last_rx_cycles = espiq_cycles();
}

static espiq_err_t open_channels(void)
{
    const gdma_channel_alloc_config_t alloc = {.intr_priority = 1};
    const gdma_strategy_config_t strategy = {.auto_update_desc = true};
    const gdma_transfer_config_t transfer = {0};
    gdma_channel_handle_t *const chans[] = {&in_chan, &out_chan};
    if (gdma_new_ahb_channel(&alloc, &out_chan, &in_chan) != ESP_OK) return ESPIQ_ERR_NO_RESOURCE;
    for (int k = 0; k < 2; k++)
        if (gdma_connect(*chans[k], GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_UHCI, 0)) != ESP_OK ||
            gdma_apply_strategy(*chans[k], &strategy) != ESP_OK ||
            gdma_config_transfer(*chans[k], &transfer) != ESP_OK)
            return ESPIQ_ERR_NO_RESOURCE;
    gdma_tx_event_callbacks_t out_events = {.on_trans_eof = on_dma};
    gdma_rx_event_callbacks_t in_events = {.on_recv_done = on_dma};
    return gdma_register_tx_event_callbacks(out_chan, &out_events, NULL) == ESP_OK &&
           gdma_register_rx_event_callbacks(in_chan, &in_events, NULL) == ESP_OK ? ESPIQ_OK : ESPIQ_ERR_NO_RESOURCE;
}

static espiq_err_t open_link(void)
{
    task = xTaskGetCurrentTaskHandle();
    wait_sent();                                             /* the last text of the console */
    uart_ll_disable_intr_mask(uart, UART_LL_INTR_MASK);
    PERIPH_RCC_ATOMIC() { uart_ll_set_sclk(uart, (soc_module_clk_t)UART_SCLK_PLL_F80M); }
    if (esp_clk_tree_src_get_freq_hz((soc_module_clk_t)UART_SCLK_PLL_F80M, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
                                     &clock_hz) != ESP_OK) return ESPIQ_ERR_HW;
    uart_ll_set_mode_normal(uart);
    uart_ll_set_data_bit_num(uart, UART_DATA_8_BITS);
    uart_ll_set_parity(uart, UART_PARITY_DISABLE);
    uart_ll_set_stop_bits(uart, UART_STOP_BITS_1);
    uart_ll_set_hw_flow_ctrl(uart, UART_HW_FLOWCTRL_DISABLE, 0);
    open_port(ESPIQ_UL_BAUD);
    const espiq_err_t e = open_channels();
    if (e == ESPIQ_OK) esp_log_level_set("*", ESP_LOG_NONE);      /* the console was at this UART */
    return e;
}

/* ---------- the transport ---------- */

static espiq_err_t uart_start(espiq_core_t *c)
{
    core = c;
    const espiq_link_memory_t m = espiq_usj_memory();
    rings = (rings_t *)(void *)m.fast;
    const size_t taken = (sizeof *rings + 7u) & ~(size_t)7u;
    return espiq_ul_init(core, m.fast + taken, m.fast_bytes - taken, m.spill, m.spill_bytes) ? ESPIQ_OK : ESPIQ_ERR_ARG;
}

static void uart_stop(void)
{
    espiq_ul_end();
    const uint32_t state = espiq_irq_mask();
    open_port(ESPIQ_UL_BAUD);
    espiq_irq_restore(state);
}

static size_t uart_overhear(uint8_t *buf, size_t cap)
{
    uint32_t n = uart_ll_get_rxfifo_len(uart);
    if (n > cap) n = (uint32_t)cap;
    uart_ll_read_rxfifo(uart, buf, n);
    return n;
}

static void receive(void)
{
    service();
    const uint32_t last = last_rx_cycles, now = espiq_cycles();      /* in this order: the interrupt moves last on */
    if (now - last > IDLE_MS * ESPIQ_CYCLES_PER_MS) {
        last_rx_cycles = now;
        espiq_ul_silence();
    }
    espiq_ul_dispatch();
}

static espiq_hooks_t link_hooks;              /* those of uart_link.c */

static void stream_enter(uint32_t data_payload)
{
    link_hooks.stream_enter(data_payload);
    irq_state = espiq_stream_mask();
    polled = true;
}

static void stream_leave(void)
{
    polled = false;
    espiq_stream_unmask(irq_state);           /* the DMA's interrupt is pending if there is work */
    link_hooks.stream_leave();
}

static void stream_interrupts(bool on)
{
    polled = !on;
    if (on) espiq_stream_unmask(irq_state);
    else irq_state = espiq_stream_mask();
}

static void uart_hooks(espiq_hooks_t *h)
{
    espiq_ul_hooks(&link_hooks);
    espiq_ul_hooks(h);
    h->stream_enter = stream_enter;
    h->stream_leave = stream_leave;
    h->stream_interrupts = stream_interrupts;
    h->service = service;
    h->receive = receive;
    h->tx_receive = receive;
}

static void uart_wait(uint32_t ms)
{
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms));
    receive();
    espiq_ul_rest();
}

static void uart_report(char *line, size_t cap)
{
    const espiq_ul_stats_t s = espiq_ul_stats;
    espiq_ul_stats = (espiq_ul_stats_t){0};
    snprintf(line, cap, "uart queue %lu nobuf %lu lost %lu ovf %lu cut %lu", (unsigned long)s.queue_max,
             (unsigned long)s.no_buffer, (unsigned long)s.frames_lost, (unsigned long)overflows,
             (unsigned long)s.cut_failed);
    overflows = 0;
}

static const espiq_link_t uart_link = {
    .transport = {
        .baud = ESPIQ_UL_BAUD,
        .max_payload = ESPIQ_MIN_PAYLOAD,
        .start = uart_start,
        .out = &espiq_ul_frames,
        .hooks = uart_hooks,
        .wait = uart_wait,
        .report = uart_report,
    },
    .open = open_link,
    .stop = uart_stop,
    .overhear = uart_overhear,
};

ESPIQ_TWO_LINKS(espiq_usj_link, uart_link, ESPIQ_USJ_PAYLOAD, 0, espiq_usj_out);
