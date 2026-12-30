/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Shared between the files of espiq_core; not a public interface. */
#ifndef ESPIQ_CORE_INTERNAL_H
#define ESPIQ_CORE_INTERNAL_H

#include "espiq/core.h"
#include "espiq/items.h"

uint16_t espiq_status_of(espiq_err_t e);
uint8_t espiq_format_bytes(uint8_t format);
const espiq_profile_t *espiq_find_profile(const espiq_stream_caps_t *s, uint16_t id);

static inline bool espiq_stream_active(const espiq_core_t *c, uint8_t sid)
{
    return c->state[sid] == ESPIQ_STATE_RUNNING || c->state[sid] == ESPIQ_STATE_PREBUF;
}

/* P of the DATA frames (3.3): a UART damages bytes, USB does not. */
static inline bool espiq_data_crc(const espiq_core_t *c) { return c->info.baud != 0; }
/* Samples per RX DATA frame */
static inline uint32_t espiq_rx_samples(const espiq_core_t *c)
{
    return c->info.rx_payload / espiq_format_bytes(c->set[ESPIQ_SID_RX].format);
}

/* stream.c. start and stop only set c->announce; the dispatcher calls espiq_stream_announce() after the RSP. */
uint16_t espiq_cmd_start(espiq_core_t *c, const uint8_t *a, size_t n);
uint16_t espiq_cmd_stop(espiq_core_t *c);
void espiq_stream_announce(espiq_core_t *c, uint8_t sid);
/* A setting of the running receive stream changed (6.3). */
void espiq_rx_changed(espiq_core_t *c, bool retuned);

/* rx_frames.c. One run of an engine with espiq_rx_frames_t, until the stream ends. */
espiq_err_t espiq_rx_frames_run(espiq_core_t *c);
void espiq_send_sinfo(espiq_core_t *c);

/* tx.c. start switches the transmitter on and enters PREBUF; the settings are the caller's. */
uint16_t espiq_tx_start(espiq_core_t *c, uint64_t count, uint32_t prebuf, uint32_t repeat);
void espiq_tx_stop(espiq_core_t *c);      /* transmitter off, samples released, receiver tuned again */
void espiq_tx_data(espiq_core_t *c, const espiq_frame_t *f);
void espiq_tx_run(espiq_core_t *c);       /* until the stream ends */
void espiq_tx_report(espiq_core_t *c);    /* TXSTAT */
void espiq_tx_set_gain(espiq_core_t *c);  /* GAIN changed during the stream */

/* caps.c */
void espiq_put_info(const espiq_core_t *c, espiq_iw_t *w);

#endif
