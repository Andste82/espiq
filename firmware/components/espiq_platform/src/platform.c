/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "espiq/platform.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/task.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"

static char serial[18];
static char build[48];

void espiq_platform_info(espiq_device_info_t *info)
{
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    info->chip_id = (uint16_t)ci.model;
    info->chip_rev = ci.revision;   /* major * 100 + minor, as PROTOCOL.md 6.2 asks */

    const esp_app_desc_t *app = esp_app_get_description();
    info->fw_version = app->version;
    snprintf(build, sizeof build, "idf %s", app->idf_ver);
    info->build_id = build;

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BASE);   /* esp_efuse_mac_get_default() writes 8 bytes on 802.15.4 chips */
    snprintf(serial, sizeof serial, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    info->serial = serial;

    info->ref_clock_hz = (uint32_t)rtc_clk_xtal_freq_get() * 1000000u;
    do info->boot_id = esp_random(); while (!info->boot_id);
    info->reset_reason = (uint32_t)esp_reset_reason();
}

void espiq_platform_reboot(uint8_t mode)
{
    (void)mode;
    vTaskDelay(pdMS_TO_TICKS(20));   /* let the transport send the RSP */
    esp_restart();
}

void espiq_watchdog_start(uint32_t ms, espiq_reset_t domain)
{
    wdt_hal_context_t c = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_init(&c, WDT_RWDT, 0, false);
    const uint32_t ticks = (uint32_t)((uint64_t)ms * rtc_clk_slow_freq_get_hz() / 1000u);
    wdt_hal_write_protect_disable(&c);
    wdt_hal_config_stage(&c, WDT_STAGE0, ticks,
                         domain == ESPIQ_RESET_RTC ? WDT_STAGE_ACTION_RESET_RTC : WDT_STAGE_ACTION_RESET_SYSTEM);
    wdt_hal_enable(&c);
    wdt_hal_feed(&c);                /* it may have been running already */
    wdt_hal_write_protect_enable(&c);
}

void espiq_watchdog_feed(void)
{
    wdt_hal_context_t c = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&c);
    wdt_hal_feed(&c);
    wdt_hal_write_protect_enable(&c);
}

void espiq_watchdog_stop(void)
{
    wdt_hal_context_t c = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&c);
    wdt_hal_disable(&c);
    wdt_hal_write_protect_enable(&c);
}
