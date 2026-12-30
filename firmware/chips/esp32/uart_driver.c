/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The UARTs of the ESP32: DMA, interrupt and registers; everything else is in uart_link.c. 8N1, no flow control. No IDF
 * driver: ESP32 §2.2, §9.
 *
 * The host may be at UART0 (the bridge of the board) or at UART2 (an extra one at GPIO17 = TX and GPIO16 = RX). One of
 * them is the line. While no stream runs, the program listens at the other one too, and a valid command there makes it
 * the line (PROTOCOL.md 2.4). GPIO17 is an output only while UART2 is the line.
 *
 * The interrupts have level 3 and run on core 0, in every state of the program. The ring of the DMA holds what arrives
 * in 1.7 ms at 12 Mbaud: nothing on this core may mask interrupts for that long.
 */
#include <stdio.h>
#include <string.h>

#include "e32.h"
#include "espiq/frame.h"
#include "espiq/platform.h"
#include "espiq/transport.h"
#include "espiq/uart_link.h"

#include "esp_intr_alloc.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "hal/uart_ll.h"
#include "soc/dport_reg.h"
#include "soc/efuse_reg.h"
#include "soc/gpio_sig_map.h"
#include "soc/gpio_struct.h"
#include "soc/interrupts.h"
#include "soc/io_mux_reg.h"
#include "soc/rtc_io_reg.h"
#include "soc/uart_reg.h"
#include "soc/uhci_struct.h"

#define RX_TIMEOUT  16u       /* bit times of silence until fewer bytes than the threshold are fetched */
#define RX_FULL     64u       /* threshold while listening: 64 bytes are left, 0.69 ms at 921 600 baud */
#define RX_PIECE    16u       /* most reads in a row with all interrupts masked: about 2 us */
#define RX_EVENTS   (UART_INTR_RXFIFO_FULL | UART_INTR_RXFIFO_TOUT | UART_INTR_RXFIFO_OVF)
#define IDLE_MS     10u       /* a pause this long lets the receiver accept a pending P = 0 frame (3.3 step 4) */

/* 148 blocks of 512 bytes for a transmit stream: 15360 samples of ci16 take 120, the others hold what is on its way
 * and make up for short frames. Or 76 frames of 1024 bytes for a receive stream. */
static uint8_t pool[148u * ESPIQ_UL_BLOCK] __attribute__((aligned(8)));

typedef struct {
    uart_dev_t *hw;
    uint32_t clock_bits, reset_bits;
    uint8_t source, rx_signal;
} port_t;
/* In RAM: the interrupt reads them. */
static port_t ports[] = {
    {&UART0, DPORT_UART_CLK_EN, DPORT_UART_RST, ETS_UART0_INTR_SOURCE, U0RXD_IN_IDX},
    {&UART2, DPORT_UART2_CLK_EN, DPORT_UART2_RST, ETS_UART2_INTR_SOURCE, U2RXD_IN_IDX},
};
static port_t *line = &ports[0], *other;      /* other: NULL if this chip has only one */
volatile void *e32_line = &UART0;

static espiq_core_t *core;
#define LISTEN_MAX  64u       /* longest command taken there; a host begins with a short PING */
static struct {                               /* at the other port */
    volatile bool on, heard;                  /* its interrupt is enabled; a valid command came */
    espiq_rx_t rx;
    uint8_t buf[ESPIQ_HDR_LEN + LISTEN_MAX + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
} listen;
static TaskHandle_t task;
static BaseType_t woken;                      /* interrupt: it made the task ready */
static volatile uint32_t last_rx_cycles;
static struct {
    uint32_t overflows, cycles_max;
    uint64_t cycles;
    int64_t since_us;                         /* the counts above began then */
} stats;

void espiq_ul_port_wake(void) { vTaskNotifyGiveFromISR(task, &woken); }
void espiq_ul_port_pause(void) { esp_rom_delay_us(100); }      /* polling a timer would slow down core 1 (§2.3) */

/* An interrupt during a FIFO read can block the bus of both cores (erratum CPU-3.21), and two reads need seven cycles
 * between them, or they return the same byte (CPU-3.16). */
static inline __attribute__((always_inline)) void read_piece(uart_dev_t *hw, uint8_t *dst, uint32_t n)
{
    const uint32_t state = XTOS_SET_INTLEVEL(5);
    for (uint32_t k = 0; k < n; k++) {
        dst[k] = (uint8_t)*(volatile uint32_t *)hw;       /* the FIFO is the first register */
        __asm__ volatile("nop; nop; nop; nop; nop; nop; nop");
    }
    XTOS_RESTORE_INTLEVEL(state);
}

/* A command came at the other port. It gets no answer: the host repeats it, and then this port is the line. */
static void heard_frame(void *ctx, const espiq_frame_t *f)
{
    (void)ctx;
    if (f->kind != ESPIQ_KIND_CMD) return;
    listen.heard = true;
    espiq_ul_port_wake();
}

/* In flash: it only has work while no stream runs. During one it switches itself off. */
static void __attribute__((noinline)) overhear(uart_dev_t *hw)
{
    uint8_t piece[RX_PIECE];
    uart_ll_clr_intsts_mask(hw, RX_EVENTS);
    if (!espiq_core_idle(core)) {
        uart_ll_disable_intr_mask(hw, UART_LL_INTR_MASK);
        listen.on = false;
        return;
    }
    for (uint32_t have; (have = uart_ll_get_rxfifo_len(hw));) {
        if (have > RX_PIECE) have = RX_PIECE;
        read_piece(hw, piece, have);
        espiq_rx_feed(&listen.rx, piece, have, heard_frame, NULL);
    }
}

static void interrupt(void *arg)
{
    port_t *const port = arg;
    woken = pdFALSE;
    if (port != line) overhear(port->hw);
    if (woken) portYIELD_FROM_ISR();
}

/* ---------- DMA, at the line ---------- */

/* UHCI0 moves the bytes between the FIFOs and RAM. Received ones go round a ring of small pieces: a piece ends when it
 * is full or the line pauses. Frames to send go out one by one, straight from their buffers; while the interrupt
 * starts the next one, the FIFO keeps the line busy. */
#define DMA_PIECE   128u      /* 0.11 ms at 12 Mbaud */
#define DMA_PIECES  16u
#define DMA_IDLE    32u       /* bit times of silence that end a piece */

typedef struct dma_piece {
    volatile uint32_t info;                   /* size, length << 12, end of the data << 30, owned by the DMA << 31 */
    const uint8_t *data;
    struct dma_piece *next;
} dma_piece_t;
#define DMA_OWNS    0x80000000u
#define DMA_END     0x40000000u
#define DMA_LEN(i)  ((i) >> 12 & 0xfffu)

/* UHCI0.conf0 and its interrupts */
#define UHCI_ALL_RESETS  0xfu
#define UHCI_OUT_EOF_POP (1u << 8)            /* a frame has ended when all of it is in the FIFO */
#define UHCI_UART0       (1u << 9)
#define UHCI_UART2       (1u << 11)
#define UHCI_IDLE_EOF    (1u << 19)
#define UHCI_IN_DONE     (1u << 4)
#define UHCI_IN_EOF      (1u << 5)
#define UHCI_OUT_EOF     (1u << 8)
#define UHCI_EVENTS      (UHCI_IN_DONE | UHCI_IN_EOF | UHCI_OUT_EOF)

static dma_piece_t dma_in[DMA_PIECES], dma_out;
static uint8_t dma_ring[DMA_PIECES][DMA_PIECE] __attribute__((aligned(4)));
static struct { bool sending; uint32_t at, n; } dma;

static inline __attribute__((always_inline)) void dma_receive(void)
{
    uint32_t pieces = 0;
    for (uint32_t info; !((info = dma_in[dma.at].info) & DMA_OWNS); dma.at = (dma.at + 1u) % DMA_PIECES) {
        const uint8_t *from = dma_ring[dma.at];
        for (uint32_t left = DMA_LEN(info); left;) {
            uint8_t *dst;
            uint32_t n = (uint32_t)espiq_ul_room(&dst);
            if (n > left) n = left;
            memcpy(dst, from, n);
            espiq_ul_got(n);
            from += n;
            left -= n;
        }
        dma_in[dma.at].info = DMA_OWNS | DMA_PIECE;
        if (++pieces == DMA_PIECES) stats.overflows++;      /* the DMA has gone round */
    }
    if (pieces) last_rx_cycles = espiq_cycles();
}

/* Interrupt masked, or in it. */
static void ESPIQ_HOT dma_send(void)
{
    if (dma.sending) return;
    uint32_t n;
    const uint8_t *p = espiq_ul_next(&n);
    if (!p) return;
    if (n > 4092u) n = 4092u;
    dma.n = n;
    dma.sending = true;
    dma_out = (dma_piece_t){DMA_OWNS | DMA_END | n << 12 | n, p, NULL};
    __asm__ volatile("memw");
    UHCI0.dma_out_link.val = ((uint32_t)&dma_out & 0xfffffu) | 1u << 29;
}

static void ESPIQ_HOT dma_interrupt(void *arg)
{
    (void)arg;
    const uint32_t t0 = espiq_cycles(), events = UHCI0.int_st.val;
    woken = pdFALSE;
    UHCI0.int_clr.val = events;
    dma_receive();
    if (dma.sending && (events & UHCI_OUT_EOF)) {
        dma.sending = false;
        espiq_ul_sent(dma.n);
        dma_send();
    }
    const uint32_t dt = espiq_cycles() - t0;
    stats.cycles += dt;
    if (dt > stats.cycles_max) stats.cycles_max = dt;
    if (woken) portYIELD_FROM_ISR();
}

static void dma_stop(void)
{
    UHCI0.int_ena.val = 0;
    UHCI0.dma_in_link.stop = 1;
    UHCI0.dma_out_link.stop = 1;
    UHCI0.conf0.val = 0;
    UHCI0.int_clr.val = 0xffffffffu;
    dma.sending = false;
}

static void dma_start(uart_dev_t *hw)
{
    dma.at = 0;
    for (uint32_t k = 0; k < DMA_PIECES; k++)
        dma_in[k] = (dma_piece_t){DMA_OWNS | DMA_PIECE, dma_ring[k], &dma_in[(k + 1u) % DMA_PIECES]};
    UHCI0.conf0.val = UHCI_ALL_RESETS;
    UHCI0.conf0.val = 0;
    UHCI0.conf1.val = 0;                      /* bytes as they are: no packets, no escapes */
    UHCI0.escape_conf.val = 0;
    UHCI0.hung_conf.val = 0;
    hw->idle_conf.rx_idle_thrhd = DMA_IDLE;
    UHCI0.conf0.val = (hw == &UART2 ? UHCI_UART2 : UHCI_UART0) | UHCI_IDLE_EOF | UHCI_OUT_EOF_POP;
    UHCI0.int_clr.val = 0xffffffffu;
    UHCI0.int_ena.val = UHCI_EVENTS;
    UHCI0.dma_in_link.val = ((uint32_t)&dma_in[0] & 0xfffffu) | 1u << 29;
}

/* ---------- ports and rates ---------- */

/* What is in the FIFO still leaves at the old rate: 1.4 ms at 921 600 baud. */
static void wait_idle(uart_dev_t *hw)
{
    const uint32_t t0 = espiq_cycles();
    while (!uart_ll_is_tx_idle(hw) && espiq_cycles() - t0 < 3u * ESPIQ_CYCLES_PER_MS) {}
}

/* The port at this rate and empty, without interrupts. */
static void open_port(uart_dev_t *hw, uint32_t baud)
{
    wait_idle(hw);
    uart_ll_disable_intr_mask(hw, UART_LL_INTR_MASK);
    uart_ll_set_baudrate(hw, baud, APB_CLK_FREQ);
    const uint32_t state = XTOS_SET_INTLEVEL(5);     /* it reads the FIFO: see read_piece() */
    uart_ll_rxfifo_rst(hw);               /* never the one for sending: it is shared by UART1 and UART2 */
    XTOS_RESTORE_INTLEVEL(state);
    uart_ll_clr_intsts_mask(hw, UART_LL_INTR_MASK);
}

void espiq_ul_port_send(void) { dma_send(); }

void espiq_ul_port_baud(uint32_t baud)
{
    dma_stop();
    open_port(line->hw, baud);
    dma_start(line->hw);
    last_rx_cycles = espiq_cycles();
}

static void drive_gpio17(bool on)
{
    PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO17_U, on ? FUNC_GPIO17_U2TXD : FUNC_GPIO17_GPIO17);
}

/* The other port becomes the line. Interrupt masked. */
static void swap_ports(void)
{
    port_t *const old = line;
    wait_idle(old->hw);
    uart_ll_disable_intr_mask(old->hw, UART_LL_INTR_MASK);
    line = other;
    other = old;
    e32_line = line->hw;
    drive_gpio17(line->hw == &UART2);
    listen.on = false;
}

/* Listens at the other port while no stream runs, and moves there if a host does. */
static void watch_other(void)
{
    if (!other || !espiq_core_idle(core)) {
        listen.heard = false;
        return;
    }
    if (listen.heard) {
        listen.heard = false;
        espiq_ul_restart(swap_ports);
    }
    if (!listen.on) {
        const uint32_t state = espiq_irq_mask();
        espiq_rx_init(&listen.rx, listen.buf, sizeof listen.buf, LISTEN_MAX);
        listen.on = true;
        open_port(other->hw, ESPIQ_UL_BAUD);
        uart_ll_set_rxfifo_full_thr(other->hw, RX_FULL);
        uart_ll_ena_intr_mask(other->hw, RX_EVENTS);
        espiq_irq_restore(state);
    }
}

/* ---------- start ---------- */

/* The flash inside some packages, and the PSRAM inside another, use GPIO16 and GPIO17. */
static bool has_uart2(void)
{
    const uint32_t v = REG_READ(EFUSE_BLK0_RDATA3_REG);
    return !(v & EFUSE_RD_CHIP_PACKAGE_4BIT_M) &&
           REG_GET_FIELD(EFUSE_BLK0_RDATA3_REG, EFUSE_RD_CHIP_PACKAGE) <= EFUSE_RD_CHIP_VER_PKG_ESP32D0WDQ5;
}

/* The core has two of level 3 for three sources, so the UARTs share one: the status says whose it is. */
static espiq_err_t alloc_interrupt(int source, bool shared, uint32_t status, uint32_t mask, intr_handler_t handler,
                                   void *arg)
{
    const int flags = ESP_INTR_FLAG_LEVEL3 | (shared ? ESP_INTR_FLAG_SHARED : 0);
    const esp_err_t e = esp_intr_alloc_intrstatus(source, flags, status, mask, handler, arg, NULL);
    return e == ESP_OK ? ESPIQ_OK : ESPIQ_ERR_NO_RESOURCE;
}

/* Before the PHY starts: after it, esp_intr_alloc() is untried and the IDF's UART functions hang (ESP32 §2.2). Without
 * a console the IDF has switched off the clocks of all UARTs. */
static espiq_err_t prepare_port(port_t *p)
{
    uart_dev_t *const hw = p->hw;
    DPORT_SET_PERI_REG_MASK(DPORT_PERIP_CLK_EN_REG, p->clock_bits);
    DPORT_SET_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, p->reset_bits);
    DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, p->reset_bits);
    uart_ll_disable_intr_mask(hw, UART_LL_INTR_MASK);
    uart_ll_set_sclk(hw, UART_SCLK_APB);
    uart_ll_set_mode_normal(hw);
    uart_ll_set_data_bit_num(hw, UART_DATA_8_BITS);
    uart_ll_set_parity(hw, UART_PARITY_DISABLE);
    uart_ll_set_stop_bits(hw, UART_STOP_BITS_1);
    uart_ll_set_hw_flow_ctrl(hw, UART_HW_FLOWCTRL_DISABLE, 0);
    uart_ll_set_rx_tout(hw, RX_TIMEOUT);
    /* The input straight from the pin: whoever used the UART before may have led it to a constant (the IDF does). */
    GPIO.func_in_sel_cfg[p->rx_signal].sig_in_sel = 0;
    /* Not in IRAM as a whole: while the flash is busy the interrupt waits. That only happens before the start. */
    return alloc_interrupt(p->source, true, (uint32_t)&hw->int_st, UART_LL_INTR_MASK, interrupt, p);
}

/* GPIO4 = CTS of UART2: a bridge whose memory is full raises its RTS# there, and the chip waits. Without a wire the
 * pin's resistor holds it low: the chip sends. */
static void listen_to_rts(void)
{
    PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO4_U, FUNC_GPIO4_GPIO4);
    PIN_INPUT_ENABLE(PERIPHS_IO_MUX_GPIO4_U);
    REG_CLR_BIT(RTC_IO_TOUCH_PAD0_REG, RTC_IO_TOUCH_PAD0_RUE);
    REG_SET_BIT(RTC_IO_TOUCH_PAD0_REG, RTC_IO_TOUCH_PAD0_RDE);
    GPIO.func_in_sel_cfg[U2CTS_IN_IDX].val = 1u << 7 | 4u;       /* through the matrix, from GPIO4 */
    uart_ll_set_hw_flow_ctrl(&UART2, UART_HW_FLOWCTRL_CTS, 0);
}

static espiq_err_t prepare_dma(void)
{
    DPORT_SET_PERI_REG_MASK(DPORT_PERIP_CLK_EN_REG, DPORT_UHCI0_CLK_EN);
    DPORT_SET_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_UHCI0_RST);
    DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_UHCI0_RST);
    dma_stop();
    return alloc_interrupt(ETS_UHCI0_INTR_SOURCE, false, 0, 0, dma_interrupt, NULL);
}

static espiq_err_t uart_prepare(void)
{
    const espiq_err_t d = prepare_dma();
    if (d != ESPIQ_OK) return d;
    task = xTaskGetCurrentTaskHandle();
    DPORT_SET_PERI_REG_MASK(DPORT_PERIP_CLK_EN_REG, DPORT_UART_MEM_CLK_EN);
    DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_UART_MEM_RST);
    PIN_FUNC_SELECT(PERIPHS_IO_MUX_U0TXD_U, FUNC_U0TXD_U0TXD);
    PIN_FUNC_SELECT(PERIPHS_IO_MUX_U0RXD_U, FUNC_U0RXD_U0RXD);
    PIN_INPUT_ENABLE(PERIPHS_IO_MUX_U0RXD_U);
    REG_SET_BIT(PERIPHS_IO_MUX_U0RXD_U, FUN_PU);
    if (has_uart2()) {
        PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO16_U, FUNC_GPIO16_U2RXD);
        PIN_INPUT_ENABLE(PERIPHS_IO_MUX_GPIO16_U);
        REG_SET_BIT(PERIPHS_IO_MUX_GPIO16_U, FUN_PU);
        const espiq_err_t e = prepare_port(&ports[1]);
        if (e != ESPIQ_OK) return e;
        listen_to_rts();
        other = &ports[1];
    }
    return prepare_port(&ports[0]);
}

static espiq_err_t uart_start(espiq_core_t *c)
{
    core = c;
    stats.since_us = esp_timer_get_time();
    return espiq_ul_init(core, pool, sizeof pool) ? ESPIQ_OK : ESPIQ_ERR_ARG;
}

/* ---------- in the control task ---------- */

static void receive(void)
{
    const uint32_t last = last_rx_cycles, now = espiq_cycles();      /* in this order: the interrupt moves last on */
    if (now - last > IDLE_MS * ESPIQ_CYCLES_PER_MS) {
        last_rx_cycles = now;
        espiq_ul_silence();
    }
    espiq_ul_dispatch();
}

static void uart_hooks(espiq_hooks_t *h)
{
    espiq_ul_hooks(h);
    h->service = espiq_ul_port_pause;
    h->receive = receive;
    h->tx_receive = receive;
}

static void uart_wait(uint32_t ms)
{
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms));
    receive();
    watch_other();
    espiq_ul_rest();
}

static void uart_report(char *line, size_t cap)
{
    const uint32_t state = espiq_irq_mask();
    const uint32_t overflows = stats.overflows, longest = stats.cycles_max;
    const uint64_t cycles = stats.cycles;
    const int64_t now = esp_timer_get_time(), us = now - stats.since_us;
    stats.overflows = stats.cycles_max = 0;
    stats.cycles = 0;
    stats.since_us = now;
    espiq_irq_restore(state);
    const espiq_ul_stats_t s = espiq_ul_stats;
    espiq_ul_stats = (espiq_ul_stats_t){0};
    const uint64_t all = (uint64_t)us * ESPIQ_CYCLES_PER_MS / 1000u + 1u;
    snprintf(line, cap, "uart load %lu max %lu queue %lu nobuf %lu lost %lu ovf %lu cut %lu",
             (unsigned long)(cycles * 1000u / all), (unsigned long)longest,
             (unsigned long)s.queue_max, (unsigned long)s.no_buffer, (unsigned long)s.frames_lost,
             (unsigned long)overflows, (unsigned long)s.cut_failed);
}

const espiq_transport_t espiq_transport = {
    .baud = ESPIQ_UL_BAUD,
    .max_payload = ESPIQ_MIN_PAYLOAD,
    .log_events = true,
    .prepare = uart_prepare,
    .start = uart_start,
    .out = &espiq_ul_frames,
    .hooks = uart_hooks,
    .wait = uart_wait,
    .report = uart_report,
};
