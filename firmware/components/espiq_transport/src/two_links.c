/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * USB and UART of one chip as one transport. USB is the link after a reset. While no stream runs, the program listens at
 * the other one too, and a valid command there makes that one the link (PROTOCOL.md 2.4).
 */
#include "esp_log.h"
#include "espiq/frame.h"
#include "espiq/platform.h"
#include "links.h"

#define LISTEN_MAX 64u        /* longest command taken there; a host begins with a short PING */
#define TURN_MS    10u        /* how often: the FIFO of the UART holds such a command until then */

static const espiq_link_t *used = &espiq_usj_link, *other = &espiq_uart_link;
static espiq_core_t *core;
static ESPIQ_COLD struct {
    bool on, heard;           /* off: a stream ran, what came meanwhile is old */
    espiq_rx_t rx;
    uint8_t buf[ESPIQ_HDR_LEN + LISTEN_MAX + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
} listen;

static void heard_frame(void *ctx, const espiq_frame_t *f)
{
    (void)ctx;
    if (f->kind == ESPIQ_KIND_CMD) listen.heard = true;
}

/* The command that led here gets no answer: the host repeats it. */
static void swap_links(void)
{
    const espiq_link_t *const old = used;
    old->stop();
    used = other;
    other = old;
    const espiq_transport_t *const t = &used->transport;
    core->info.max_payload = t->max_payload;
    core->info.rx_payload = t->rx_payload ? t->rx_payload : ESPIQ_RX_BYTES;
    core->out = *t->out;
    core->hooks = (espiq_hooks_t){.reboot = core->hooks.reboot, .now_ms = core->hooks.now_ms};
    t->hooks(&core->hooks);
    t->start(core);
    espiq_core_link(core, t->baud);
}

static void watch_other(void)
{
    uint8_t piece[32];
    if (!espiq_core_idle(core)) {
        listen.on = false;
        return;
    }
    if (!listen.on) {
        while (other->overhear(piece, sizeof piece)) {}
        espiq_rx_init(&listen.rx, listen.buf, sizeof listen.buf, LISTEN_MAX);
        listen.on = true;
        listen.heard = false;
    }
    for (size_t n; !listen.heard && (n = other->overhear(piece, sizeof piece));)
        espiq_rx_feed(&listen.rx, piece, n, heard_frame, NULL);
    if (!listen.heard) return;
    listen.on = false;
    swap_links();
}

static espiq_err_t start(espiq_core_t *c)
{
    core = c;
    espiq_err_t e = used->transport.start(c);
    if (e == ESPIQ_OK) e = espiq_uart_open();
    if (e == ESPIQ_OK) esp_log_level_set("*", ESP_LOG_NONE);      /* the console was at this UART */
    return e;
}

static void hooks(espiq_hooks_t *h) { used->transport.hooks(h); }

static void wait(uint32_t ms)
{
    used->transport.wait(ms < TURN_MS ? ms : TURN_MS);
    watch_other();
}

static void report(char *line, size_t cap) { used->transport.report(line, cap); }

const espiq_transport_t espiq_transport = {
    .max_payload = ESPIQ_USJ_PAYLOAD,
    .start = start,
    .out = &espiq_usj_out,
    .hooks = hooks,
    .wait = wait,
    .report = report,
};
