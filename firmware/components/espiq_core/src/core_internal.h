/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Shared between the files of espiq_core; not a public interface. */
#ifndef ESPIQ_CORE_INTERNAL_H
#define ESPIQ_CORE_INTERNAL_H

#include "espiq/core.h"
#include "espiq/items.h"

uint16_t espiq_status_of(espiq_err_t e);
uint8_t espiq_format_bytes(uint8_t format);
const espiq_profile_t *espiq_find_profile(const espiq_stream_caps_t *s, uint16_t id);
const espiq_gain_cap_t *espiq_gain_cap(const espiq_stream_caps_t *s, uint8_t band);

static inline bool espiq_stream_active(const espiq_core_t *c, uint8_t sid)
{
    return c->state[sid] == ESPIQ_STATE_RUNNING || c->state[sid] == ESPIQ_STATE_PREBUF;
}

/* Replaces partial results by ERR_DETAIL (5.3); returns status. */
uint16_t espiq_fail(espiq_iw_t *w, uint16_t status, uint16_t key, uint8_t scope, uint16_t reason);

/* stream.c. start and stop only set c->announce; the dispatcher calls espiq_stream_announce() after the RSP. */
uint16_t espiq_cmd_stream_start(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w);
uint16_t espiq_cmd_stream_stop(espiq_core_t *c, const uint8_t *a, size_t n);
void espiq_stream_announce(espiq_core_t *c, uint8_t sid, uint16_t reason);
/* Settings of the running stream sid changed (PROTOCOL.md 5.2, 9.3): live, or as a restart with a new epoch. */
void espiq_stream_changed(espiq_core_t *c, uint8_t sid, bool retuned);
void espiq_stream_restart(espiq_core_t *c, uint8_t sid);

/* rx_frames.c. One run of an engine with espiq_rx_frames_t and the settings of now, until the stream ends. */
espiq_err_t espiq_rx_frames_run(espiq_core_t *c, uint8_t sid);
void espiq_send_sinfo(espiq_core_t *c, uint8_t sid);

/* tx.c. start switches the transmitter on and enters PREBUF; the settings and the epoch are the caller's. */
uint16_t espiq_tx_start(espiq_core_t *c, uint8_t sid, uint64_t count, uint32_t prebuf, uint32_t repeat);
void espiq_tx_stop(espiq_core_t *c);      /* transmitter off, samples released, receive streams tuned again */
void espiq_tx_data(espiq_core_t *c, const espiq_frame_t *f);
void espiq_tx_run(espiq_core_t *c, uint8_t sid);  /* until the stream ends */
void espiq_tx_report(espiq_core_t *c, uint8_t sid);   /* TXSTAT */
void espiq_tx_set_gain(espiq_core_t *c, uint8_t sid);   /* DIG_GAIN changed during the stream */

/* caps.c */
uint16_t espiq_cmd_get_info(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w);
uint16_t espiq_cmd_get_caps(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w);

#endif
