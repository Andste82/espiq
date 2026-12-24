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

/* Platform actions the core cannot do itself. */
typedef struct {
    void (*reboot)(uint8_t mode);   /* called after the RSP was queued; NULL: REBOOT not supported */
    /* LINK_BAUD (PROTOCOL.md 2.4): change to this rate when the RSP has left, then call espiq_core_link(). The caps
     * have a record for the rate, and no stream runs. NULL: the rate is fixed. */
    void (*link_baud)(uint32_t baud);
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
    /* The memory for received samples, before the transmitter goes on: the host may send as soon as it has the first
     * TXSTAT, which is before tx_enter(). On a restart, what is left of the old samples is dropped. NULL: tx_enter()
     * is early enough. */
    void (*tx_prepare)(void);
    /* Transmit streams. enter() switches the transport to polling with interrupts on and prepares the blocks; leave()
     * undoes both. service() and tx_receive() work in between; a received DATA frame arrives through
     * espiq_core_on_blocks(). block_alloc(): an empty block with room for *cap bytes, or NULL. */
    void (*tx_enter)(void);
    void (*tx_leave)(void);
    void (*tx_relay)(void);    /* from the engine's interrupt, often: moves samples that wait in the port; NULL: none */
    void (*tx_receive)(void);
    espiq_block_t *(*block_alloc)(uint32_t *cap);
    void (*block_release)(espiq_block_t *b);
    /* Sends a block of received samples (espiq_rx_frames_t) as a DATA frame of bytes payload bytes, in order with the
     * reports. Always takes the block; false: it was not sent. NULL: no such engines. */
    bool (*block_send)(espiq_block_t *b, uint8_t sid, uint32_t aux, uint16_t bytes, bool pcrc);
    uint32_t (*now_ms)(void);
    const uint32_t *data_crc_errors;   /* the frame receiver's count of DATA frames with a wrong CRC, may be NULL */
} espiq_hooks_t;

/* Effective settings of one stream (PROTOCOL.md 5.5). */
typedef struct {
    uint64_t freq_hz;        /* what the hardware reached */
    uint64_t wanted_hz;      /* what to tune to: corrections one after another must not add up their rounding */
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

/* A receive stream of an engine with espiq_rx_frames_t: the numbers of its hold(). */
typedef struct {
    uint16_t sent;           /* that of the samples sent so far; run.freq_hz and gain_cdb belong to it */
    uint16_t newest;         /* the last one asked for */
} espiq_rx_frames_run_t;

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
    union {
        espiq_rx_chain_t chain;          /* the core filters */
        espiq_rx_frames_run_t frames;    /* the chip does */
    };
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
    uint32_t now_ms;               /* time of the last espiq_core_poll() */
    int32_t freq_corr_ppb;
    uint16_t link_max_payload;     /* min(device, host) after GET_INFO; ESPIQ_MIN_PAYLOAD before */
    uint16_t announce_reason;
    uint8_t announce_sid;
    bool announce;                 /* SINFO and EVT STREAM_STATE are due after the current RSP */
    bool reboot_due;               /* REBOOT arrived in the masked loop; done after leaving it */
    uint8_t ran;                   /* a continuous stream ended (ESPIQ_RAN_*): for statistics; the reader clears it */
    uint8_t tx_sid;
    uint8_t logs;                  /* EVT LOG sent since log_ms */
    uint32_t log_ms;

    /* the last executed command and its response (PROTOCOL.md 4.2) */
    bool have_last;
    uint16_t last_seq, last_op, last_len;
    uint32_t last_pcrc;
    uint8_t last_rsp[ESPIQ_MIN_PAYLOAD];

    uint32_t commands, repeats, dropped_out;   /* statistics */
} espiq_core_t;

enum { ESPIQ_RAN_NONE, ESPIQ_RAN_RX, ESPIQ_RAN_TX };

/* Sets defaults from the caps and applies them to the chip (tune, gain). info is copied. */
espiq_err_t espiq_core_init(espiq_core_t *c, const espiq_chip_t *chip, const espiq_device_info_t *info,
                            const espiq_out_t *out, const espiq_hooks_t *hooks);

/* The link has another rate now, or another host: the caps for it, all settings back to their defaults (PROTOCOL.md
 * 2.4). Only while espiq_core_idle(). */
espiq_err_t espiq_core_link(espiq_core_t *c, uint32_t baud);
/* No stream runs or waits for its start. */
bool espiq_core_idle(const espiq_core_t *c);

/* Sends EVT BOOT (PROTOCOL.md 8). */
void espiq_core_send_boot(espiq_core_t *c);

/* Sends EVT LOG with at most ESPIQ_LOG_MAX characters of text; level: 0 error ... 3 debug. Drops it if there were
 * too many in the last second (PROTOCOL.md 8). */
#define ESPIQ_LOG_MAX 85u
void espiq_core_log(espiq_core_t *c, uint8_t level, const char *text);

/* Handles one received frame (CMD or TX DATA). Matches espiq_frame_fn. */
void espiq_core_on_frame(void *core, const espiq_frame_t *f);

/* A TX DATA frame whose payload lies in a list of blocks, each with first = 0 and n = the number of its samples. The
 * core takes the blocks. f->payload is not used. */
void espiq_core_on_blocks(espiq_core_t *c, const espiq_frame_t *f, espiq_block_t *list);
/* The payload of a received DATA frame, copied into a list of blocks from hooks.block_alloc(); what finds no block is
 * left out at the end. NULL: none, or the stream takes no samples. May run in the transport's interrupt. */
espiq_block_t *espiq_core_to_blocks(const espiq_core_t *c, const espiq_frame_t *f);
/* Bytes per sample of a DATA frame for stream sid, or 0 if the stream does not take samples now. May run in the
 * transport's interrupt. */
uint32_t espiq_core_tx_bytes(const espiq_core_t *c, uint8_t sid);

/* Stream work. A transmit stream: starts and ends the output and reports. A snapshot: sends at most one DATA frame and
 * the reports that are due. A continuous stream: runs until it ends; commands are served inside through
 * hooks.receive(). Call it from the control loop, not from a hook. now_ms is any monotonic millisecond clock (it may
 * wrap). Returns how long the caller may wait for host bytes before the next call: 0 while samples are ready, else a
 * few milliseconds. */
uint32_t espiq_core_poll(espiq_core_t *c, uint32_t now_ms);

/* For the transport's DATA length check (PROTOCOL.md 3.3 step 2). Matches espiq_len_check_fn. May run in the
 * transport's interrupt. */
bool espiq_core_len_check(void *core, uint8_t kind, uint8_t sid, uint16_t len);

#ifdef __cplusplus
}
#endif

#endif
