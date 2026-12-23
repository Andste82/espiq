/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESPIQ firmware entry (PLAN.md 6.1): platform info -> chip init -> transport -> core -> control loop.
 * The control loop reads the protocol port, feeds the frame receiver, and lets the core answer and send samples.
 */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espiq/core.h"
#include "espiq/frame.h"
#include "espiq/platform.h"
#include "espiq/transport.h"

#define MAX_PAYLOAD ESPIQ_USJ_MAX_PAYLOAD
#define IDLE_MS     10u     /* a pause this long lets the receiver accept a pending P = 0 frame (3.3 step 4) */

static espiq_core_t core;
static ESPIQ_COLD uint8_t rx_buf[ESPIQ_HDR_LEN + MAX_PAYLOAD + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
static espiq_rx_t rx;

static const espiq_chip_t *chip;
static uint32_t last_rx_cycles;

/* ---------- hooks for continuous streams; service and receive run with interrupts masked ---------- */

static void receive_hook(void)
{
    uint8_t chunk[64];      /* one USB packet per call: ≈ 5500 cycles (C5 §9.3) */
    const size_t n = espiq_usj_read(chunk, sizeof chunk, 0);
    if (n) {
        last_rx_cycles = espiq_cycles();
        espiq_rx_feed(&rx, chunk, n, espiq_core_on_frame, &core);
    } else if (espiq_cycles() - last_rx_cycles > IDLE_MS * 240000u) {
        last_rx_cycles = espiq_cycles();
        espiq_rx_idle(&rx, espiq_core_on_frame, &core);
    }
}

static void leave_hook(void)
{
    espiq_usj_leave_polled();
    const espiq_rx_stats_t *s = chip->rx->stats;
    const espiq_usj_stats_t *u = espiq_usj_stats();
    if (s && s->harvests && s->cycles_total)
        ESP_LOGI("espiq", "stream: %lu harvests, load %lu permille, longest %lu cycles, most words %lu, overruns %lu, "
                 "queue max %lu, refused %lu", (unsigned long)s->harvests,
                 (unsigned long)(s->cycles_busy * 1000 / s->cycles_total), (unsigned long)s->cycles_max,
                 (unsigned long)s->words_max, (unsigned long)s->overruns, (unsigned long)u->queue_max,
                 (unsigned long)u->pool_empty);
}

static void tx_enter_hook(void) { espiq_usj_enter_tx(&rx, &core); }

static void tx_receive_hook(void)
{
    const uint32_t before = rx.frames;
    espiq_usj_tx_receive();
    if (rx.frames != before) last_rx_cycles = espiq_cycles();
    else if (rx.used && espiq_cycles() - last_rx_cycles > IDLE_MS * 240000u) {
        last_rx_cycles = espiq_cycles();
        espiq_rx_idle(&rx, espiq_core_on_frame, &core);
    }
}

static void tx_leave_hook(void)
{
    espiq_usj_leave_tx();
    const espiq_tx_stats_t *s = chip->tx ? chip->tx->stats : NULL;
    if (s && s->segments)
        ESP_LOGI("espiq", "transmit: %lu segments, load of the output %lu permille, late %lu, worst margin %ld words",
                 (unsigned long)s->segments, (unsigned long)(s->cycles_busy * 1000 / s->cycles_total),
                 (unsigned long)s->late, (long)s->margin_min);
}

static uint32_t now_ms_hook(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void reboot_hook(uint8_t mode) { espiq_platform_reboot(mode); }

void app_main(void)
{
    static const char *TAG = "espiq";
    espiq_device_info_t info = {0};
    espiq_platform_info(&info);
    info.max_payload = MAX_PAYLOAD;
    info.transport = ESPIQ_TP_USB_CDC;

    chip = espiq_chip_get();
    espiq_err_t chip_err = chip->init();
    if (chip_err != ESPIQ_OK) ESP_LOGE(TAG, "%s init failed: %d", chip->name, chip_err);   /* log on UART0 */

    if (espiq_usj_init() != ESPIQ_OK) {
        ESP_LOGE(TAG, "USB-Serial/JTAG init failed");
        return;
    }
    const espiq_hooks_t hooks = {
        .reboot = reboot_hook,
        .stream_enter = espiq_usj_enter_polled,
        .stream_leave = leave_hook,
        .stream_interrupts = espiq_usj_polled_interrupts,
        .service = espiq_usj_service,
        .receive = receive_hook,
        .tx_enter = tx_enter_hook,
        .tx_leave = tx_leave_hook,
        .tx_receive = tx_receive_hook,
        .tx_relay = espiq_usj_tx_relay,
        .block_alloc = espiq_usj_block_alloc,
        .block_release = espiq_usj_block_release,
        .now_ms = now_ms_hook,
        .data_crc_errors = &rx.data_crc_errors,
    };
    espiq_err_t core_err = espiq_core_init(&core, chip, &info, espiq_usj_out(), &hooks);
    if (core_err != ESPIQ_OK) ESP_LOGE(TAG, "core init: %d", core_err);
    espiq_core_send_boot(&core);   /* EVT FAULT instead once faults are reported (phase 1) */
    ESP_LOGI(TAG, "%s ready, boot id %08lx, internal RAM free %u, largest block %u", chip->name,
             (unsigned long)info.boot_id, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    espiq_rx_init(&rx, rx_buf, sizeof rx_buf, MAX_PAYLOAD);
    rx.len_check = espiq_core_len_check;
    rx.len_ctx = &core;
    uint8_t chunk[256];
    for (;;) {
        uint32_t wait = espiq_core_poll(&core, (uint32_t)(esp_timer_get_time() / 1000));
        if (wait > IDLE_MS) wait = IDLE_MS;
        size_t n = espiq_usj_read(chunk, sizeof chunk, wait);
        if (n) espiq_rx_feed(&rx, chunk, n, espiq_core_on_frame, &core);
        else if (wait == IDLE_MS) espiq_rx_idle(&rx, espiq_core_on_frame, &core);
    }
}
