/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The one way to restart the ESP32: the RTC watchdog with a reset of the RTC domain. After esp_phy_rftest_init() the
 * IDF's own ways (esp_restart(), its exception handler) hang with the transmitter still on, and any smaller reset
 * leaves a carrier and a chip that does not start (docs/HARDWARE-ACCESS-ESP32.md §2.2, §10.6). The linker leads all of
 * them here (--wrap, CMakeLists.txt). In RAM and without calls into the flash: it also runs when the cache is off.
 */
#include "e32.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "hal/cpu_utility_ll.h"
#include "hal/rwdt_ll.h"
#include "xtensa/xtruntime.h"

#define RESET_TICKS 1500u        /* of the slow clock, about 150 kHz: 10 ms */

void IRAM_ATTR e32_reset(void)
{
    XTOS_SET_INTLEVEL(15);
    cpu_utility_ll_stall_cpu(esp_cpu_get_core_id() ? 0 : 1);      /* it could feed the watchdog */
    rtc_cntl_dev_t *const w = RWDT_DEV_GET();
    rwdt_ll_write_protect_disable(w);
    rwdt_ll_disable(w);
    rwdt_ll_feed(w);
    rwdt_ll_disable_stage(w, WDT_STAGE1);
    rwdt_ll_disable_stage(w, WDT_STAGE2);
    rwdt_ll_disable_stage(w, WDT_STAGE3);
    rwdt_ll_set_procpu_reset_en(w, true);
    rwdt_ll_set_appcpu_reset_en(w, true);
    rwdt_ll_set_cpu_reset_length(w, WDT_RESET_SIG_LENGTH_3_2us);
    rwdt_ll_set_sys_reset_length(w, WDT_RESET_SIG_LENGTH_3_2us);
    rwdt_ll_config_stage(w, WDT_STAGE0, RESET_TICKS, WDT_STAGE_ACTION_RESET_RTC);
    rwdt_ll_enable(w);
    rwdt_ll_feed(w);
    rwdt_ll_write_protect_enable(w);
    for (;;) {}
}

#ifdef ESPIQ_PANIC_TRACE
#include "esp_private/panic_internal.h"
#include "hal/uart_ll.h"
#include "xtensa_context.h"

/* A line of text between the frames; receivers skip it (PROTOCOL.md 3.3). */
static void IRAM_ATTR trace(char what, uint32_t a, uint32_t b, uint32_t c, const char *text)
{
    uart_dev_t *const u = (uart_dev_t *)e32_line;
    const uint32_t v[3] = {a, b, c};
    XTOS_SET_INTLEVEL(15);
    while (uart_ll_get_txfifo_len(u) < 100) {}
    uint8_t line[32], n = 0;
    line[n++] = '\n'; line[n++] = '!'; line[n++] = (uint8_t)what;
    for (int k = 0; k < 3; k++) {
        line[n++] = ' ';
        for (int s = 28; s >= 0; s -= 4) {
            const uint32_t d = v[k] >> s & 15u;
            line[n++] = (uint8_t)(d < 10 ? '0' + d : 'a' + d - 10);
        }
    }
    line[n++] = ' ';
    uart_ll_write_txfifo(u, line, n);
    for (; text && *text; text++) {
        while (uart_ll_get_txfifo_len(u) < 100) {}
        uart_ll_write_txfifo(u, (const uint8_t *)text, 1);
    }
    uart_ll_write_txfifo(u, (const uint8_t *)"\n", 1);
    while (!uart_ll_is_tx_idle(u)) {}
}
#define TRACE(what, frame) do {                                                                                        \
        const XtExcFrame *f_ = (frame);                                                                                \
        trace(what, (uint32_t)f_->exccause, (uint32_t)f_->pc, (uint32_t)f_->excvaddr, 0);                              \
    } while (0)
#define TRACE_CALLER(what, text) trace(what, 0, (uint32_t)__builtin_return_address(0), 0, text)
#else
#define TRACE(what, frame) ((void)(frame))
#define TRACE_CALLER(what, text) ((void)(text))
#endif

void __wrap_esp_restart(void);
void __wrap_panicHandler(void *frame);
void __wrap_xt_unhandled_exception(void *frame);
void __wrap_esp_system_abort(const char *details);

void IRAM_ATTR __wrap_esp_restart(void) { TRACE_CALLER('r', NULL); e32_reset(); }
void IRAM_ATTR __wrap_panicHandler(void *frame) { TRACE('p', frame); e32_reset(); }
void IRAM_ATTR __wrap_xt_unhandled_exception(void *frame) { TRACE('x', frame); e32_reset(); }
void IRAM_ATTR __wrap_esp_system_abort(const char *details) { TRACE_CALLER('a', details); e32_reset(); }
