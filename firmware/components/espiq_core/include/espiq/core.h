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

#include "espiq/dsp.h"
#include "espiq/frame.h"
#include "espiq/hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Frame output. begin() returns room for a payload of up to *cap bytes (a control frame never needs more than
 * ESPIQ_MIN_PAYLOAD), or NULL if no buffer is free; commit() completes and queues the frame, with a CRC-32 if pcrc
 * is set (always for control frames). Control frames are never dropped by the transport as long as a host reads
 * (PROTOCOL.md 3.5). commit() of a DATA frame never waits: it returns false if there is no room. The core then offers
 * the samples of a snapshot again later and drops those of a continuous stream. One DATA frame may stay open between
 * begin() and commit() while control frames are sent. */
typedef struct {
    uint8_t *(*begin)(void *ctx, uint8_t kind, size_t *cap);
    bool (*commit)(void *ctx, uint8_t kind, uint8_t sid, uint32_t aux, uint16_t len, bool pcrc);
    void *ctx;
} espiq_out_t;

/* A piece of a transmit stream: this head, then the samples. It comes from the transport, which receives a DATA frame
 * into one or more blocks. */
typedef struct espiq_block {
    struct espiq_block *volatile next;
    void *owner;               /* the transport's handle */
    uint32_t index;            /* low 32 bits of the first valid sample's index */
    uint16_t first, n;         /* the valid samples: n from number first on */
} espiq_block_t;

/* Platform actions the core cannot do itself. */
typedef struct {
    void (*reboot)(uint8_t mode);   /* called after the RSP was queued; NULL: REBOOT not supported */
    /* Continuous streams; without them only snapshots run. enter() masks interrupts and switches the transport to
     * polling; no DATA payload is longer than data_payload bytes until leave(). leave() sends what is queued and undoes
     * both. In between service() moves one packet towards the host and receive() feeds received bytes to
     * espiq_core_on_frame(). */
    void (*stream_enter)(uint32_t data_payload);
    void (*stream_leave)(void);
    /* Inside the loop: interrupts on (true) for a slow radio call, then off again. The transport stays polled. */
    void (*stream_interrupts)(bool on);
    void (*service)(void);
    void (*receive)(void);
    /* Transmit streams. enter() switches the transport to polling with interrupts on and prepares the blocks; leave()
     * undoes both. service() and tx_receive() work in between; a received DATA frame arrives through
     * espiq_core_on_blocks(). block_alloc(): an empty block with room for *cap bytes, or NULL. */
    void (*tx_enter)(void);
    void (*tx_leave)(void);
    void (*tx_relay)(void);    /* from the engine's interrupt, often: moves samples that wait in the port; NULL: none */
    void (*tx_receive)(void);
    espiq_block_t *(*block_alloc)(uint32_t *cap);
    void (*block_release)(espiq_block_t *b);
    uint32_t (*now_ms)(void);
    const uint32_t *data_crc_errors;   /* the frame receiver's count of DATA frames with a wrong CRC, may be NULL */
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

/* The running stream. */
typedef struct {
    uint64_t count, next;    /* START_COUNT (0: endless); index of the next sample to send */
    uint64_t freq_hz;        /* tuning of the samples; a snapshot keeps that of its capture */
    int32_t gain_cdb;
    uint64_t dropped, missed, retunes;   /* SINFO counters */
    /* snapshot: captured at once, then sent as fast as the transport takes it */
    const uint32_t *words;   /* owned by the chip's RX engine */
    uint32_t sinfo_ms;       /* time of the last SINFO */
    /* continuous */
    bool continuous;
    bool in_loop;            /* inside the engine's masked loop */
    bool retuned;            /* a live FREQ change: the engine must discard */
    bool report;             /* a live change: SINFO is due */
    bool restart;            /* a setting needs the loop to start anew (5.2) */
    uint64_t sinfo_next;     /* index at which the next SINFO is due */
    uint8_t *frame;          /* payload of the open DATA frame, fill samples so far; next is its first index */
    uint32_t fill;
    espiq_rx_chain_t chain;
} espiq_run_t;

/* The running transmit stream (PROTOCOL.md 10). Samples stay in the blocks they were received into, in a list ordered
 * by index. The engine's interrupt owns current, play and the two counters behind it; the control task appends behind
 * last and releases the blocks before current. The last block is never released during the stream, so both ends of the
 * list always exist and no lock is needed. */
typedef struct {
    espiq_block_t *oldest, *last;
    espiq_block_t *volatile current;
    uint32_t bytes;                   /* per sample */
    volatile uint64_t play, underrun, tail;   /* tail: zeros pulled after the last sample */
    uint64_t count;                   /* START_COUNT */
    uint64_t contig, lost, discarded;
    uint32_t prebuf, repeat, latency;
    uint32_t crc_before;              /* hooks.data_crc_errors at the start of the epoch */
    uint32_t heard_ms, stat_ms, period_ms;   /* last frame of the host, last TXSTAT, its period */
    bool loop, heard, stat_due;
    espiq_tx_interp_t interp;
} espiq_tx_run_t;

typedef struct {
    const espiq_chip_t *chip;
    const espiq_caps_t *caps;
    espiq_device_info_t info;
    espiq_out_t out;
    espiq_hooks_t hooks;

    espiq_stream_settings_t set[ESPIQ_MAX_SID + 1];
    uint8_t state[ESPIQ_MAX_SID + 1];
    uint32_t epoch[ESPIQ_MAX_SID + 1];
    espiq_run_t run;               /* half duplex: at most one stream runs */
    espiq_tx_run_t tx;
    uint8_t tx_sid;
    uint32_t now_ms;               /* time of the last espiq_core_poll() */
    bool announce;                 /* SINFO and EVT STREAM_STATE are due after the current RSP */
    uint8_t announce_sid;
    uint16_t announce_reason;
    bool reboot_due;               /* REBOOT arrived in the masked loop; done after leaving it */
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

/* Handles one received frame (CMD or TX DATA). Matches espiq_frame_fn. */
void espiq_core_on_frame(void *core, const espiq_frame_t *f);

/* A TX DATA frame whose payload lies in a list of blocks, each with first = 0 and n = the number of its samples. The
 * core takes the blocks. f->payload is not used. */
void espiq_core_on_blocks(espiq_core_t *c, const espiq_frame_t *f, espiq_block_t *list);
/* Bytes per sample of a DATA frame for stream sid, or 0 if the stream does not take samples now. */
uint32_t espiq_core_tx_bytes(const espiq_core_t *c, uint8_t sid);

/* Stream work. A transmit stream: starts and ends the output and reports. A snapshot: sends at most one DATA frame and
 * the reports that are due. A continuous stream: runs until it ends; commands are served inside through
 * hooks.receive(). Call it from the control loop, not from a hook. now_ms is any monotonic millisecond clock (it may
 * wrap). Returns how long the caller may wait for host bytes before the next call: 0 while samples are ready, else a
 * few milliseconds. */
uint32_t espiq_core_poll(espiq_core_t *c, uint32_t now_ms);

/* For the transport's DATA length check (PROTOCOL.md 3.3 step 2). Matches espiq_len_check_fn. */
bool espiq_core_len_check(void *core, uint8_t kind, uint8_t sid, uint16_t len);

#ifdef __cplusplus
}
#endif

#endif
