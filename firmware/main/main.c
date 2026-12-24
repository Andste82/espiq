/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESPIQ firmware entry (PLAN.md 6.1): platform info -> chip init -> core -> transport -> control loop. The control loop
 * lets the core answer and send samples, and waits in the transport for the host.
 */
#include <stdarg.h>
#include <stdio.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espiq/core.h"
#include "espiq/platform.h"
#include "espiq/transport.h"

enum { LEVEL_ERROR = 0, LEVEL_INFO = 2 };      /* EVT LOG (PROTOCOL.md 8) */

static espiq_core_t core;
static const espiq_chip_t *chip;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/* One line of diagnostics: to the log port, or to the host if the device has only the protocol port. */
static void __attribute__((format(printf, 2, 3))) say(uint8_t level, const char *format, ...)
{
    char text[160];
    va_list a;
    va_start(a, format);
    vsnprintf(text, sizeof text, format, a);
    va_end(a);
    if (espiq_transport.log_events) espiq_core_log(&core, level, text);
    else if (level == LEVEL_ERROR) ESP_LOGE("espiq", "%s", text);
    else ESP_LOGI("espiq", "%s", text);
}

/* Figures of the last continuous stream; hardware tests read them. An event has room for ESPIQ_LOG_MAX characters. */
static void report_stream(uint8_t ran)
{
    const espiq_rx_stats_t *r = chip->rx ? chip->rx->stats : NULL;
    const espiq_tx_stats_t *t = chip->tx ? chip->tx->stats : NULL;
    if (ran == ESPIQ_RAN_RX && r && r->harvests && r->cycles_total)
        say(LEVEL_INFO, "rx turns %lu load %lu max %lu words %lu over %lu", (unsigned long)r->harvests,
            (unsigned long)(r->cycles_busy * 1000 / r->cycles_total), (unsigned long)r->cycles_max,
            (unsigned long)r->words_max, (unsigned long)r->overruns);
    if (ran == ESPIQ_RAN_TX && t && t->segments && t->cycles_total)
        say(LEVEL_INFO, "tx segments %lu load %lu late %lu margin %ld", (unsigned long)t->segments,
            (unsigned long)(t->cycles_busy * 1000 / t->cycles_total), (unsigned long)t->late, (long)t->margin_min);
    char line[ESPIQ_LOG_MAX + 1];
    espiq_transport.report(line, sizeof line);
    say(LEVEL_INFO, "%s", line);
}

void app_main(void)
{
    espiq_device_info_t info = {0};
    espiq_platform_info(&info);
    info.max_payload = espiq_transport.max_payload;
    info.transport = espiq_transport.id;
    info.uart_baud = espiq_transport.baud;

    const espiq_err_t prepare_err = espiq_transport.prepare ? espiq_transport.prepare() : ESPIQ_OK;
    chip = espiq_chip_get();
    const espiq_err_t chip_err = chip->init();

    espiq_hooks_t hooks = {.reboot = espiq_platform_reboot, .now_ms = now_ms};
    espiq_transport.hooks(&hooks);
    const espiq_err_t core_err = espiq_core_init(&core, chip, &info, espiq_transport.out, &hooks);
    const espiq_err_t start_err = espiq_transport.start(&core);
    if (prepare_err != ESPIQ_OK || start_err != ESPIQ_OK || !core.caps) {
        ESP_LOGE("espiq", "transport: %d, %d; core: %d", prepare_err, start_err, core_err);
        return;
    }
    espiq_core_send_boot(&core);   /* EVT FAULT instead once faults are reported (phase 1) */
    if (chip_err != ESPIQ_OK) say(LEVEL_ERROR, "%s init failed: %d", chip->name, chip_err);
    if (core_err != ESPIQ_OK) say(LEVEL_ERROR, "core init: %d", core_err);
    say(LEVEL_INFO, "%s ready, boot id %08lx, RAM free %u, largest %u", chip->name, (unsigned long)info.boot_id,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#ifdef ESPIQ_SELFTEST
    char result[ESPIQ_LOG_MAX + 1];
    for (uint32_t k = 0; espiq_chip_selftest(k, result, sizeof result); k++) {
        if (chip->alive) chip->alive();
        say(LEVEL_INFO, "%s", result);
    }
#endif

    for (;;) {
        if (chip->alive) chip->alive();
        const uint32_t wait = espiq_core_poll(&core, now_ms());
        if (core.ran) {
            report_stream(core.ran);
            core.ran = ESPIQ_RAN_NONE;
        }
        espiq_transport.wait(wait);
    }
}
