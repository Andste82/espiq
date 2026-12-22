/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq_core: command dispatcher, settings, capability encoder, stream control (PROTOCOL.md 4-6).
 * Chip-independent; it sees the chip only through espiq_chip_t and builds on the host against a fake chip.
 *
 * Ownership and context: one espiq_core_t, statically allocated by the caller, used from the control task only.
 * Output frames go through espiq_out_t, which the transport implements (zero copy: the core writes the payload in
 * place, the transport adds header and CRC).
 */
#ifndef ESPIQ_CORE_H
#define ESPIQ_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espiq/frame.h"
#include "espiq/hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Frame output. begin() returns room for a payload of up to *cap bytes (a control frame never needs more than
 * ESPIQ_MIN_PAYLOAD), or NULL if no buffer is free; commit() completes and queues the frame, with a CRC-32 if pcrc
 * is set (always for control frames). Control frames are never dropped by the transport as long as a host reads
 * (PROTOCOL.md 3.5). commit() of a DATA frame never waits: it returns false if there is no room, and the core
 * offers the same samples again later. */
typedef struct {
    uint8_t *(*begin)(void *ctx, uint8_t kind, size_t *cap);
    bool (*commit)(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc);
    void *ctx;
} espiq_out_t;

/* Platform actions the core cannot do itself. */
typedef struct {
    void (*reboot)(uint8_t mode);   /* called after the RSP was queued; NULL: REBOOT not supported */
} espiq_hooks_t;

/* Effective settings of one stream (PROTOCOL.md 5.5). */
typedef struct {
    uint64_t freq_hz;
    uint8_t band;
    uint16_t profile;
    uint8_t format;
    uint32_t bandwidth_hz;
    uint8_t gain_mode;
    int32_t gain_cdb;
    int32_t dig_gain_cdb;
    int32_t lo_offset_hz;
    uint8_t dc_corr, iq_corr;
    uint8_t antenna;
    uint16_t frame_samples;
    uint8_t data_crc;
    uint16_t sinfo_period_ms;
} espiq_stream_settings_t;

/* A running snapshot: captured at once, then sent as fast as the transport takes it. */
typedef struct {
    const uint32_t *words;   /* owned by the chip's RX engine */
    uint32_t count, next;    /* samples captured; index of the next one to send */
    uint64_t freq_hz;        /* tuning at the capture: a live change afterwards does not alter these samples */
    int32_t gain_cdb;
    uint32_t sinfo_ms;       /* time of the last SINFO */
} espiq_snapshot_t;

typedef struct {
    const espiq_chip_t *chip;
    const espiq_caps_t *caps;
    espiq_device_info_t info;
    espiq_out_t out;
    espiq_hooks_t hooks;

    espiq_stream_settings_t set[ESPIQ_MAX_SID + 1];
    uint8_t state[ESPIQ_MAX_SID + 1];
    uint32_t epoch[ESPIQ_MAX_SID + 1];
    espiq_snapshot_t snap;         /* half duplex: at most one stream runs */
    uint32_t now_ms;               /* time of the last espiq_core_poll() */
    bool announce;                 /* SINFO and EVT STREAM_STATE are due after the current RSP */
    uint8_t announce_sid;
    int32_t freq_corr_ppb;
    uint16_t link_max_payload;     /* min(device, host) after GET_INFO; ESPIQ_MIN_PAYLOAD before */

    /* the last executed command and its response (PROTOCOL.md 4.2) */
    bool have_last;
    uint16_t last_seq, last_op;
    uint32_t last_pcrc;
    uint16_t last_len;
    uint8_t last_rsp[ESPIQ_MIN_PAYLOAD];

    uint32_t commands, repeats, dropped_out;   /* statistics */
} espiq_core_t;

/* Sets defaults from the caps and applies them to the chip (tune, gain). info is copied. */
espiq_err_t espiq_core_init(espiq_core_t *c, const espiq_chip_t *chip, const espiq_device_info_t *info,
                            const espiq_out_t *out, const espiq_hooks_t *hooks);

/* Sends EVT BOOT (PROTOCOL.md 8). */
void espiq_core_send_boot(espiq_core_t *c);

/* Handles one received frame (a CMD now; TX DATA in later phases). Matches espiq_frame_fn. */
void espiq_core_on_frame(void *core, const espiq_frame_t *f);

/* Stream work: sends at most one DATA frame and the reports that are due. Call it from the control loop. now_ms is
 * any monotonic millisecond clock (it may wrap). Returns how long the caller may wait for host bytes before the next
 * call: 0 while samples are ready, else a few milliseconds. */
uint32_t espiq_core_poll(espiq_core_t *c, uint32_t now_ms);

/* For the transport's DATA length check (PROTOCOL.md 3.3 step 2). Matches espiq_len_check_fn. */
bool espiq_core_len_check(void *core, uint8_t kind, uint8_t sid, uint16_t len);

#ifdef __cplusplus
}
#endif

#endif
