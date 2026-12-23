/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The chip interface (PLAN.md 3.1). A chip provides one const espiq_chip_t and static const capability records;
 * generic code sees nothing else of the chip. Header only, no ESP-IDF types, so espiq_core builds on the host
 * against a fake chip.
 *
 * Context: all functions are called from the control task (normal interrupts), never from a masked loop, unless
 * stated otherwise. During a continuous stream, espiq_rx_sink_t.control() also calls tune()
 * (interrupts on, capture running) and set_gain() (interrupts masked).
 */
#ifndef ESPIQ_HAL_H
#define ESPIQ_HAL_H

#include <stdbool.h>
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
    bool mirrored;   /* raw words carry RF above the LO at negative frequency; generic code corrects it */
    /* PF_SNAPSHOT: captures n raw words (1..max_samples of profile p) at the profile's native rate with the current
     * tuning. Blocks for the capture. *words stays valid and unchanged until the next capture or stream. */
    espiq_err_t (*snapshot)(const espiq_profile_t *p, uint32_t n, const uint32_t **words);
    /* PF_CONTINUOUS. prepare: everything that needs interrupts on (vendor code may print); called before every run.
     * run: captures without gaps until the sink stops it, with interrupts masked by the caller. */
    espiq_err_t (*stream_prepare)(const espiq_profile_t *p);
    espiq_err_t (*stream_run)(const espiq_profile_t *p, const espiq_rx_sink_t *sink);
    const espiq_rx_stats_t *stats;
} espiq_rx_engine_t;

/* Where a transmit engine gets the samples of a continuous stream. */
typedef struct {
    void *ctx;
    /* Filters the next n samples and writes ESPIQ_TX_UP * n points (espiq_tx_interp()). Never fails: what has not
     * arrived is zero. Called from the engine's interrupt. */
    void (*pull)(void *ctx, uint32_t n, int32_t *out);
    void (*relay)(void);                /* call it at least every 40 us of a longer interrupt; NULL: not needed */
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
    espiq_err_t (*stream_start)(const espiq_profile_t *p, const espiq_tx_source_t *source, uint32_t *latency);
    const espiq_tx_stats_t *stats;
} espiq_tx_engine_t;

/* An address range REG_READ/REG_WRITE may touch. The list ends with an entry of size 0. */
typedef struct { uint32_t base, size; } espiq_reg_window_t;

typedef struct espiq_chip {
    const char *name;
    const espiq_caps_t *(*caps)(uint8_t transport);
    espiq_err_t (*init)(void);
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

#ifdef __cplusplus
}
#endif

#endif
