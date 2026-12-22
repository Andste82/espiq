/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * USB-Serial/JTAG, driver mode. Buffer sizes from C5 §2.5: RX 8 KiB, TX 4 KiB (larger buffers hung the boot in
 * usb_serial_jtag_driver_install on the C5). The control pool is static; nothing is allocated after init.
 */
#include <string.h>

#include "bloc/bloc.h"
#include "driver/usb_serial_jtag.h"
#include "espiq/platform.h"
#include "espiq/transport.h"
#include "freertos/FreeRTOS.h"

#define CTRL_FRAMES 4u
#define CTRL_BLOCK  (ESPIQ_HDR_LEN + ESPIQ_MIN_PAYLOAD + ESPIQ_PCRC_LEN)
/* A control frame waits at most this long for room in the driver's TX buffer. It only runs out when no host reads
 * the port at all; then the frame is given up and counted instead of blocking the control task forever. */
#define WRITE_TIMEOUT_MS 50u

/* One DATA frame is enough here: the driver copies it into its ring buffer. */
#define DATA_FRAMES 1u
#define DATA_BLOCK  (ESPIQ_HDR_LEN + ESPIQ_USJ_MAX_PAYLOAD + ESPIQ_PCRC_LEN)

static BLOC_POOL_STORAGE(ctrl_storage, CTRL_FRAMES, CTRL_BLOCK);
static BLOC_POOL_STORAGE(data_storage, DATA_FRAMES, DATA_BLOCK);
static bloc_pool_t ctrl_pool, data_pool;
static bloc_handle_t pending;        /* between begin() and commit(); one at a time (control task only) */
static espiq_usj_stats_t stats;

static uint8_t *out_begin(void *ctx, uint8_t kind, size_t *cap)
{
    (void)ctx;
    if (pending) { bloc_release(pending); pending = NULL; }   /* begin without commit: drop the old one */
    uint32_t t0 = espiq_cycles();
    pending = bloc_alloc(kind == ESPIQ_KIND_DATA ? &data_pool : &ctrl_pool, ESPIQ_HDR_LEN);
    if (!pending) { stats.pool_empty++; return NULL; }
    uint32_t dt = espiq_cycles() - t0;
    if (dt > stats.alloc_cycles_max) stats.alloc_cycles_max = dt;
    *cap = bloc_tailroom(pending) - ESPIQ_PCRC_LEN;   /* the payload is written into the tailroom, then claimed */
    return bloc_data(pending);
}

static bool out_commit(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc)
{
    (void)ctx;
    bloc_handle_t b = pending;
    pending = NULL;
    if (!b) return false;
    if (bloc_set_len(b, (bloc_size_t)(len + ESPIQ_PCRC_LEN)) != BLOC_OK || bloc_add_header(b, ESPIQ_HDR_LEN) != BLOC_OK) {
        bloc_release(b);
        return false;
    }
    size_t n = espiq_frame_finish(bloc_data(b), kind, sid, aux, len, pcrc);
    /* The driver takes a frame whole or not at all. DATA never waits: the core offers it again. */
    const TickType_t wait = kind == ESPIQ_KIND_DATA ? 0 : pdMS_TO_TICKS(WRITE_TIMEOUT_MS);
    const bool sent = usb_serial_jtag_write_bytes(bloc_data(b), n, wait) == (int)n;
    if (sent) {
        stats.frames_out++;
        stats.bytes_out += (uint32_t)n;
    } else if (kind != ESPIQ_KIND_DATA) {
        stats.write_timeouts++;
    }
    bloc_release(b);   /* the driver copied the bytes into its ring buffer */
    return sent;
}

static const espiq_out_t usj_out = {out_begin, out_commit, NULL};

espiq_err_t espiq_usj_init(void)
{
    if (bloc_pool_init(&ctrl_pool, ctrl_storage, sizeof ctrl_storage, CTRL_FRAMES, CTRL_BLOCK) != BLOC_OK ||
        bloc_pool_init(&data_pool, data_storage, sizeof data_storage, DATA_FRAMES, DATA_BLOCK) != BLOC_OK)
        return ESPIQ_ERR_ARG;
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 8192;
    cfg.tx_buffer_size = 4096;
    return usb_serial_jtag_driver_install(&cfg) == ESP_OK ? ESPIQ_OK : ESPIQ_ERR_NO_RESOURCE;
}

size_t espiq_usj_read(uint8_t *buf, size_t n, uint32_t timeout_ms)
{
    int r = usb_serial_jtag_read_bytes(buf, n, pdMS_TO_TICKS(timeout_ms));
    return r > 0 ? (size_t)r : 0u;
}

const espiq_out_t *espiq_usj_out(void) { return &usj_out; }

const espiq_usj_stats_t *espiq_usj_stats(void) { return &stats; }
