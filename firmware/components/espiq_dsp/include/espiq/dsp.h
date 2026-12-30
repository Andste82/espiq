/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * espiq_dsp: filters and format conversion (PLAN.md 6.4, 6.5). Host-buildable, no heap, no globals. Receive chain:
 *
 *   raw words -> pairs added -> CIC2 R = 12, 15 or 20 -> CIC2 R = 1..8 -> 0..2 halfbands (each decimates by 2)
 *   -> ci16 / ci8
 *
 * Raw word: I in bits 9..0, Q in bits 19..10, both 10-bit two's complement; the bits above are ignored. Where a chip
 * has them the other way round (receive dump of the ESP32), mirrored = true puts the spectrum right; the samples are
 * then turned by a constant 90 degrees, which no receiver can tell from the phase of its LO.
 *
 * Context: every function may run in a masked hot loop. All state belongs to the caller and must be in internal SRAM.
 */
#ifndef ESPIQ_DSP_H
#define ESPIQ_DSP_H

#include <stdbool.h>
#include <stdint.h>

#include "espiq/proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- first decimator ---------- */

typedef struct {
    uint32_t i0, i1, q0, q1;       /* integrators */
    uint32_t ci0, ci1, cq0, cq1;   /* combs */
    uint32_t r;                    /* pairs per output: 12, 15 or 20 */
    uint32_t phase;                /* pairs since the last output */
    uint32_t first;                /* raw word waiting for the second of its pair, if half */
    bool half;
} espiq_cic2_t;

/* State as after an endless input of zero samples. r: 12, 15 or 20. */
void espiq_cic2_init(espiq_cic2_t *s, uint32_t r);

/* Adds the words in pairs and filters the sums with a second-order CIC, R = r. Any n; state carries over. Writes
 * interleaved I, Q with gain 2 r^2 to out, which needs room for n / (2 r) + 1 outputs. Returns their number. Bit-exact
 * with the plain filter. */
uint32_t espiq_cic2_run(espiq_cic2_t *s, const uint32_t *words, uint32_t n, int32_t *out);

/* The same for n pairs the hardware has added, exactly the same result: I sum in bits 0..10, Q sum in bits 16..26, both
 * 11-bit two's complement, the rest 0. Raw words and pairs may follow each other in any order, but only after an even
 * number of raw words. */
uint32_t espiq_cic2_run_pairs(espiq_cic2_t *s, const uint32_t *pairs, uint32_t n, int32_t *out);

/* ---------- receive chain ---------- */

/* Most raw words per espiq_rx_push(). Short enough to serve the transport between two blocks. */
#define ESPIQ_RX_BLOCK 2048u
#define ESPIQ_RX_BLOCK_OUT (ESPIQ_RX_BLOCK / 24u + 1u)      /* most samples out of the first decimator */

#define ESPIQ_HB_WIDE_TAPS 7u      /* first of two halfbands: wide transition band, 47 dB stop band */
#define ESPIQ_HB_SHARP_TAPS 23u    /* last halfband: sets the output pass band, 45 dB stop band */

typedef struct {
    uint8_t r1;            /* first decimator: 12, 15 or 20 pairs, i.e. 24, 30 or 40 raw words */
    uint8_t r2_log2;       /* second CIC2: R = 1 << r2_log2, 0..3 */
    uint8_t halfbands;     /* 0 none, 1 sharp, 2 wide then sharp */
    bool mirrored;         /* the hardware delivers RF above the LO at negative frequency: negate Q */
    uint8_t format;        /* enum espiq_format */
    void (*idle)(void);    /* called about every 360 raw words and between the stages, may be NULL: a transport whose
                              FIFO is small has to be served more often than once per block */
} espiq_rx_chain_cfg_t;

typedef struct {
    espiq_rx_chain_cfg_t cfg;
    espiq_cic2_t cic;
    struct { uint32_t i0, i1, q0, q1, ci0, ci1, cq0, cq1, phase; } cic_low;   /* wraps modulo 2^32 on purpose */
    uint32_t wide_start, sharp_start;   /* 0 or 1: first new input at which the halfband produces an output */
    /* Halfband input, interleaved I, Q: taps - 1 pairs of history, then the new block. */
    int32_t wide[2 * (ESPIQ_HB_WIDE_TAPS - 1 + ESPIQ_RX_BLOCK_OUT)];
    int32_t sharp[2 * (ESPIQ_HB_SHARP_TAPS - 1 + ESPIQ_RX_BLOCK_OUT)];
    int32_t out[2 * ESPIQ_RX_BLOCK_OUT];   /* result of the last espiq_rx_push(), interleaved I, Q at raw * 32 */
} espiq_rx_chain_t;

/* Clears the filters. Returns false if cfg is not valid. */
bool espiq_rx_chain_init(espiq_rx_chain_t *c, const espiq_rx_chain_cfg_t *cfg);

/* Raw words per output sample. */
static inline uint32_t espiq_rx_decimation(const espiq_rx_chain_cfg_t *cfg)
{
    return 2u * cfg->r1 << (cfg->r2_log2 + cfg->halfbands);
}

/* Filters n <= ESPIQ_RX_BLOCK raw words. pairs: words holds n / 2 pairs instead, see espiq_cic2_run_pairs(). The
 * samples are in c->out until the next call; returns their number. */
uint32_t espiq_rx_push(espiq_rx_chain_t *c, const uint32_t *words, uint32_t n, bool pairs);

/* Converts n samples of c->out, beginning with sample first, to the wire format at dst: orientation fix, round,
 * saturate. Separate from espiq_rx_push() so the caller can split a block at a frame boundary.
 * Full scale (raw +-512): ci16 +-16384, ci8 +-128. */
void espiq_rx_convert(const espiq_rx_chain_t *c, uint32_t first, uint32_t n, void *dst);

/* Converts n raw words to the wire format without filtering (snapshots), at the same scale as espiq_rx_convert(). */
void espiq_raw_convert(const uint32_t *words, uint32_t n, bool mirrored, uint8_t format, void *dst);

/* ---------- transmit ----------
 *
 *   ci16 -> halfband x 2 (sharp) -> halfband x 2 (wide) -> gain, limit -> ramps between the samples -> raw words
 *
 * The filters keep images 38 dB below a signal within +-0.4 of the input rate; with the ramps an edge of the band is
 * 0.4 dB lower than its centre. All functions may run in an interrupt. */

#define ESPIQ_TX_UP    4u     /* samples out of the filters per input sample */
#define ESPIQ_TX_BLOCK 16u    /* most input samples per espiq_tx_interp() */
#define ESPIQ_TX_DELAY 8u     /* input samples until a sample has passed the filters completely, rounded up */

typedef struct {
    int32_t gain;             /* espiq_tx_gain() */
    int32_t limit;            /* raw amplitude of each rail that is never exceeded */
    /* Filter inputs, interleaved I, Q: the history (2 * side - 1 samples), then the new block. */
    int32_t sharp[2 * (11 + ESPIQ_TX_BLOCK)], wide[2 * (3 + 2 * ESPIQ_TX_BLOCK)];
} espiq_tx_interp_t;

/* The factor for espiq_tx_interp_t.gain: a sample of ESPIQ_TX_FULL_SCALE becomes the raw amplitude raw (<= 180),
 * lowered by cdb <= 0 (1/100 dB). Uses floating point: not for interrupts. */
#define ESPIQ_TX_FULL_SCALE 16384
int32_t espiq_tx_gain(int32_t raw, int32_t cdb);

void espiq_tx_interp_init(espiq_tx_interp_t *c, int32_t gain, int32_t limit);

/* Filters n <= ESPIQ_TX_BLOCK samples (interleaved I, Q; NULL: zeros) and writes ESPIQ_TX_UP * n points. A point holds
 * both rails, I + Q * 2^16, each raw * 64. */
void espiq_tx_interp(espiq_tx_interp_t *c, const int16_t *in, uint32_t n, int32_t *points);

/* The same for 8-bit samples (full scale 128) at half the cost; images 3 dB higher. One state must not see both. */
void espiq_tx_interp8(espiq_tx_interp_t *c, const int8_t *in, uint32_t n, int32_t *points);

/* Draws n ramps of 1 << steps_log2 steps; two steps in a row last for hold2 words: 12, 15, 20, 24 or a multiple of
 * 10. Ramp k goes from s[k] to s[k + 1], so s holds n + 1 points. The held steps leave images around multiples of the
 * step rate, at 1 / (step rate / signal frequency) of the signal. */
void espiq_tx_ramps(const int32_t *s, uint32_t n, uint32_t steps_log2, uint32_t hold2, uint32_t *words);

/* Converts n samples in the wire format directly to raw words (buffers that are played in a loop). */
void espiq_tx_raw(const void *src, uint8_t format, uint32_t n, int32_t gain, int32_t limit, uint32_t *words);

/* Doubles the rate of a buffer that is played in a loop: n >= 12 raw words become 2 * n, in place. The filter (sharp)
 * goes round, so the loop's end joins its beginning. */
void espiq_tx_double(uint32_t *words, uint32_t n, int32_t limit);

#ifdef __cplusplus
}
#endif

#endif
