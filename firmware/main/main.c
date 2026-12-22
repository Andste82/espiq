/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESPIQ firmware entry (PLAN.md 6.1): platform info -> chip init -> transport -> core -> control loop.
 * The control loop reads the protocol port, feeds the frame receiver, and lets the core answer.
 */
#include "esp_log.h"
#include "espiq/core.h"
#include "espiq/frame.h"
#include "espiq/platform.h"
#include "espiq/transport.h"

#define MAX_PAYLOAD 2048u   /* the device's INFO_MAX_PAYLOAD on USB Full-Speed (PROTOCOL.md 3.4) */
#define IDLE_MS     10u     /* a pause this long lets the receiver accept a pending P = 0 frame (3.3 step 4) */

static espiq_core_t core;
static uint8_t rx_buf[ESPIQ_HDR_LEN + MAX_PAYLOAD + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
static espiq_rx_t rx;

static void reboot_hook(uint8_t mode) { espiq_platform_reboot(mode); }

void app_main(void)
{
    static const char *TAG = "espiq";
    espiq_device_info_t info = {0};
    espiq_platform_info(&info);
    info.max_payload = MAX_PAYLOAD;
    info.transport = ESPIQ_TP_USB_CDC;

    const espiq_chip_t *chip = espiq_chip_get();
    espiq_err_t chip_err = chip->init();
    if (chip_err != ESPIQ_OK) ESP_LOGE(TAG, "%s init failed: %d", chip->name, chip_err);   /* log on UART0 */

    if (espiq_usj_init() != ESPIQ_OK) {
        ESP_LOGE(TAG, "USB-Serial/JTAG init failed");
        return;
    }
    const espiq_hooks_t hooks = {reboot_hook};
    espiq_err_t core_err = espiq_core_init(&core, chip, &info, espiq_usj_out(), &hooks);
    if (core_err != ESPIQ_OK) ESP_LOGE(TAG, "core init: %d", core_err);
    espiq_core_send_boot(&core);   /* EVT FAULT instead once faults are reported (phase 1) */
    ESP_LOGI(TAG, "%s ready, boot id %08lx", chip->name, (unsigned long)info.boot_id);

    espiq_rx_init(&rx, rx_buf, sizeof rx_buf, MAX_PAYLOAD);
    rx.len_check = espiq_core_len_check;
    rx.len_ctx = &core;
    uint8_t chunk[256];
    for (;;) {
        size_t n = espiq_usj_read(chunk, sizeof chunk, IDLE_MS);
        if (n) espiq_rx_feed(&rx, chunk, n, espiq_core_on_frame, &core);
        else espiq_rx_idle(&rx, espiq_core_on_frame, &core);
    }
}
