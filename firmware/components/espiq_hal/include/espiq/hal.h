/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The chip interface (PLAN.md 3.1). A chip provides one const espiq_chip_t and static const capability records;
 * generic code sees nothing else of the chip. Header only, no ESP-IDF types, so espiq_core builds on the host
 * against a fake chip.
 *
 * Context: all functions are called from the control task (normal interrupts), never from a masked loop, unless
 * stated otherwise. During a continuous stream tune() and set_gain() are called as well: from espiq_rx_sink_t.control()
 * (tune: interrupts on, capture running; gain: interrupts masked), or while the other core captures
 * (espiq_rx_frames_t).
 */
#ifndef ESPIQ_HAL_H
#define ESPIQ_HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espiq/proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ESPIQ_OK = 0,
    ESPIQ_ERR_ARG,           /* invalid argument (programming error of the caller) */
    ESPIQ_ERR_RANGE,         /* value outside what the hardware can do */
    ESPIQ_ERR_NOT_SUPPORTED,
    ESPIQ_ERR_STATE,
    ESPIQ_ERR_BUSY,          /* radio held by another stream */
    ESPIQ_ERR_HW,            /* hardware did not respond as expected */
    ESPIQ_ERR_NO_RESOURCE,
} espiq_err_t;

/* ---------- capability records (PROTOCOL.md 6.3, 6.4) ----------
 * Static const data in the chip's caps.c, one record per transport. Array lengths are given next to the arrays;
 * an absent feature is a NULL pointer with length 0. */

typedef struct {
    uint64_t min_hz, max_hz, default_hz;
    uint32_t step_hz;
    uint8_t verified;          /* 1 = the range was tested on hardware */
} espiq_band_t;

typedef struct {
    uint8_t band;              /* ESPIQ_BAND_ALL or a band number */
    int32_t min_cdb, max_cdb, step_cdb, default_cdb;
    uint8_t kind;              /* enum espiq_gain_kind */
} espiq_gain_cap_t;

typedef struct {
    uint8_t band;
    uint8_t format;
    int32_t full_scale;
} espiq_level_cap_t;

typedef struct {
    uint32_t min_hz, max_hz, step_hz;
} espiq_bw_range_t;

typedef struct {
    uint16_t id;
    uint32_t rate_num, rate_den;
    uint32_t usable_bw_hz;
    uint16_t alias_cdb;
    uint16_t flags;            /* ESPIQ_PF_* */
    uint8_t formats;           /* bit n = format n */
    uint8_t default_format;
    uint16_t frame_default, frame_multiple;
    uint32_t max_samples, length_multiple;
    uint32_t native_num, native_den;
    uint16_t load_permille;
    uint8_t r1, r2_log2, halfbands;   /* RX, PF_CONTINUOUS: receive chain (espiq/dsp.h) */
    uint16_t bands;            /* bit n = valid in band n */
    const char *name;
} espiq_profile_t;

typedef struct {
    uint8_t dir;               /* 0 RX, 1 TX */
    const char *name;
    const espiq_band_t *bands; uint8_t n_bands;
    const espiq_profile_t *profiles; uint8_t n_profiles;
    const espiq_gain_cap_t *gains; uint8_t n_gains;
    const espiq_bw_range_t *bw_ranges; uint8_t n_bw_ranges;
    const uint32_t *bw_values; uint8_t n_bw_values;
    const uint16_t *live_keys; uint8_t n_live_keys;
    uint8_t agc_flags;         /* CAP_AGC: bit 0 available, bit 1 samples stay on the manual scale */
    uint32_t tune_us, band_change_us;
    const char *const *antennas; uint8_t n_antennas;
    uint32_t tx_ring, tx_reserve;   /* TX only */
    const espiq_level_cap_t *levels; uint8_t n_levels;
    uint8_t dc_modes, iq_modes, calibrate;
} espiq_stream_caps_t;

typedef struct {
    const espiq_stream_caps_t *streams; uint8_t n_streams;   /* index = sid */
    uint8_t full_duplex;
    uint32_t switch_us;
    const uint16_t *sensors; uint8_t n_sensors;
    uint32_t throughput_up, throughput_down;   /* bytes/s on this transport */
    uint32_t device_flags;                     /* ESPIQ_DF_* of the chip layer */
} espiq_caps_t;

/* Device information that does not come from the caps (PROTOCOL.md 6.2). Filled once at boot. */
typedef struct {
    uint16_t chip_id, chip_rev;
    const char *fw_version, *build_id, *serial;
    uint32_t ref_clock_hz;
    uint16_t max_payload;
    uint8_t transport;          /* enum espiq_transport_id */
    uint32_t uart_baud;
    uint32_t flags;             /* ESPIQ_DF_* */
    uint32_t boot_id;           /* random, never 0 */
    uint32_t reset_reason;      /* chip-specific, for EVT BOOT */
} espiq_device_info_t;

/* ---------- engines ---------- */

/* A piece of a stream: this head, then the samples in wire format. It lies in the headroom of one of the transport's
 * buffers, so the header of the frame later takes its place and the samples stay where they are.
 * Transmit: the transport receives a DATA frame into one or more blocks. Receive: espiq_rx_frames_t. */
typedef struct espiq_block {
    struct espiq_block *volatile next;
    void *owner;               /* the transport's handle */
    uint32_t index;            /* low 32 bits of the first valid sample's index */
    uint16_t first, n;         /* transmit: n valid samples from number first on; receive: see there */
} espiq_block_t;

/* What the engine does after a control call. */
typedef enum {
    ESPIQ_CTL_CONTINUE,
    ESPIQ_CTL_DISCARD,   /* the radio was retuned: drop everything captured so far and report it with gap() */
    ESPIQ_CTL_STOP,
} espiq_ctl_t;

/* The consumer of a continuous stream (espiq_core). All calls come from the engine's loop, interrupts masked. */
typedef struct {
    void *ctx;
    /* n <= 2048 consecutive raw words, valid during the call; pairs: n / 2 words that hold two each, only after an
     * even number of raw words (espiq/dsp.h). false: stop */
    bool (*block)(void *ctx, const uint32_t *words, uint32_t n, bool pairs);
    /* words raw words are missing before the next block; overrun: the CPU was too slow */
    void (*gap)(void *ctx, uint32_t words, bool overrun);
    void (*service)(void *ctx);         /* short transport work; call it whenever the engine waits */
    espiq_ctl_t (*control)(void *ctx);  /* host commands; between two harvests, all banks owned by the engine */
} espiq_rx_sink_t;

/* Cycle counts of the last continuous stream, for load figures. A harvest is one bank hand-off. */
typedef struct {
    uint32_t harvests, overruns, words_max;
    uint32_t cycles_max;                /* longest harvest including control */
    uint64_t cycles_busy, cycles_total;
} espiq_rx_stats_t;

typedef struct {
    uint8_t format;            /* enum espiq_format */
    uint16_t frame_samples;    /* per block */
} espiq_rx_frames_cfg_t;

/* A receiver that filters by itself, on another core: it writes finished samples straight into the payload of blocks,
 * and only pointers to blocks pass between the cores. All functions are called from the control task and never wait,
 * apart from stop().
 *
 * The engine sets in every block: index = low 32 bits of the first sample's index since start(), n = samples (0 is
 * allowed, frame_samples at most), first = the number of hold() that was valid for all of them. It leaves next and
 * owner alone. The index is time: it runs on while samples are lost for lack of a block, by an overrun or a hold. */
typedef struct {
    /* Starts the capture; the number of hold() begins at 0. Blocks can be given afterwards. */
    espiq_err_t (*start)(const espiq_profile_t *p, const espiq_rx_frames_cfg_t *cfg);
    bool (*give)(espiq_block_t *b);    /* an empty block with room for frame_samples; false: enough, not taken */
    espiq_block_t *(*take)(void);      /* the next full one, or NULL */
    /* Around tune(). Every call adds 1 to a number (odd: held) and returns it. Samples from hold(true) until the
     * receiver has settled after hold(false) are dropped. */
    uint16_t (*hold)(bool on);
    /* Deadlines missed since start(). ESPIQ_ERR_HW: the engine has stopped by itself. */
    espiq_err_t (*status)(uint32_t *overruns);
    void (*stop)(void);                /* also without start(). Afterwards the engine touches no block any more */
    espiq_block_t *(*reclaim)(void);   /* after stop(): every block still held, full or empty, then NULL */
} espiq_rx_frames_t;

typedef struct {
    bool mirrored;   /* raw words carry RF above the LO at negative frequency; generic code corrects it */
    /* PF_SNAPSHOT: captures n raw words (1..max_samples of profile p) at the profile's native rate with the current
     * tuning. Blocks for the capture. *words stays valid and unchanged until the next capture or stream. */
    espiq_err_t (*snapshot)(const espiq_profile_t *p, uint32_t n, const uint32_t **words);
    /* PF_CONTINUOUS. prepare: everything that needs interrupts on (vendor code may print); called before every run.
     * run: captures without gaps until the sink stops it, with interrupts masked by the caller. */
    espiq_err_t (*stream_prepare)(const espiq_profile_t *p);
    espiq_err_t (*stream_run)(const espiq_profile_t *p, const espiq_rx_sink_t *sink);
    const espiq_rx_stats_t *stats;
    const espiq_rx_frames_t *frames;    /* PF_CONTINUOUS: used instead of prepare and run; NULL: the chip has none */
} espiq_rx_engine_t;

/* Where a transmit engine gets the samples of a continuous stream, either with pull() or with span(). */
typedef struct {
    void *ctx;
    /* Filters the next n samples and writes ESPIQ_TX_UP * n points (espiq_tx_interp()). Never fails: what has not
     * arrived is zero. Called from the engine's interrupt. */
    void (*pull)(void *ctx, uint32_t n, int32_t *out);
    void (*relay)(void);                /* call it at least every 40 us of a longer interrupt; NULL: not needed */
    /* For an engine with a filter of its own: the next samples in wire format where they were received, *n = 1..most
     * of them; NULL: *n samples of silence. They count as played with that. Called from feed() and stream_start(); the
     * samples stay valid until these return. */
    const void *(*span)(void *ctx, uint32_t most, uint32_t *n);
    const volatile int32_t *gain;       /* for span(): espiq_tx_gain() of now, may change between two calls */
    uint8_t format;                     /* for span(): enum espiq_format */
} espiq_tx_source_t;

/* Counts of the last continuous transmit stream. A segment is one bank hand-off. */
typedef struct {
    uint32_t segments;
    uint32_t late;                      /* hand-offs that came too late: old samples went out for a moment */
    int32_t margin_min;                 /* words left at the worst one */
    uint64_t cycles_busy, cycles_total;
} espiq_tx_stats_t;

/* Transmitting. on() ... off() brackets everything that radiates. All functions are called from the control task; the
 * engine plays by itself (interrupt or hardware). */
typedef struct {
    int32_t raw_full, raw_limit;        /* raw amplitude at the linear limit (CAP_LEVEL), and the one never exceeded */
    uint32_t prebuf_min;                /* samples: what the engine takes at once when it starts, and a reserve */
    /* The transmitter on, at hz, silent. Slow (C5: 100 ms). Arms a hardware watchdog that resets the chip unless feed()
     * is called at least once a second. */
    espiq_err_t (*on)(const espiq_profile_t *p, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
    void (*off)(void);                  /* stops everything, also without on() */
    void (*feed)(void);
    /* PF_LOOP: the caller writes n raw words to loop_buffer(), then loop_play() plays them until off(), or repeats
     * times (0: endless). Called again during playback, both exchange the content without a break (repeats is ignored
     * then). */
    uint32_t *(*loop_buffer)(void);
    espiq_err_t (*loop_play)(const espiq_profile_t *p, uint32_t n, uint32_t repeats);
    bool (*loop_done)(void);            /* the repeats are over */
    /* PF_CONTINUOUS: plays from the source until off(). *latency: samples between a pull and the antenna, at most. */
    /* source is the caller's variable: copy it. */
    espiq_err_t (*stream_start)(const espiq_profile_t *p, const espiq_tx_source_t *source, uint32_t *latency);
    const espiq_tx_stats_t *stats;
} espiq_tx_engine_t;

/* An address range REG_READ/REG_WRITE may touch. The list ends with an entry of size 0. */
typedef struct { uint32_t base, size; } espiq_reg_window_t;

typedef struct espiq_chip {
    const char *name;
    const espiq_caps_t *(*caps)(uint8_t transport, uint32_t baud);   /* baud: 0 if it has none; NULL: unusable */
    espiq_err_t (*init)(void);
    /* The control loop runs: called in every round of it, idle and receiving, for a watchdog that is not only armed
     * while transmitting. Transmitting has feed(). A report can hold up the loop for 1 s. NULL: not needed. */
    void (*alive)(void);
    /* Tune stream sid to hz (corrected by corr_ppb); *actual_hz is what the hardware reaches. */
    espiq_err_t (*tune)(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
    espiq_err_t (*set_gain)(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
    espiq_err_t (*set_bandwidth)(uint8_t sid, uint32_t hz, uint32_t *actual_hz);         /* NULL: no control */
    espiq_err_t (*set_corrections)(uint8_t sid, uint8_t dc_mode, uint8_t iq_mode);       /* NULL: modes fixed */
    espiq_err_t (*set_antenna)(uint8_t sid, uint8_t index);                              /* NULL: one antenna */
    espiq_err_t (*calibrate)(uint8_t sid, uint8_t what);                                 /* NULL: not supported */
    espiq_err_t (*acquire_radio)(uint8_t sid);                                           /* half-duplex switch */
    const espiq_rx_engine_t *rx;
    const espiq_tx_engine_t *tx;
    espiq_err_t (*temperature)(int16_t *centi_deg);                                      /* NULL: no sensor */
    const espiq_reg_window_t *reg_windows;
} espiq_chip_t;

/* Provided by the chip component the build selects (chips/<IDF_TARGET>). */
const espiq_chip_t *espiq_chip_get(void);

/* Only in builds with ESPIQ_SELFTEST, for chips that have one: runs test number (0, 1, ...) and writes its result, or
 * returns false behind the last one. */
bool espiq_chip_selftest(uint32_t number, char *line, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
