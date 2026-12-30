/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Halfbands with the vector unit (halfband.S): only on core 1, in a task. All pointers are aligned
 * to 16 bytes, samples are interleaved I, Q; fours: samples / 4, eights: samples / 8.
 *
 * Only s31_ci8() and the loud ones saturate. The filters amplify the worst input up to 2 times, so it has to stay
 * below half of full scale.
 */
#ifndef ESPIQ_S31_HALFBAND_H
#define ESPIQ_S31_HALFBAND_H

#include <stdint.h>

#define S31_HB_SHARP_PAST 12u          /* samples of history in front of each half of the input */
#define S31_HB_WIDE_PAST  4u

/* ---------- receive: rate / 2; fours of the output ---------- */

/* 8 * fours samples: the odd ones to side, the even ones to centre. */
void s31_hb_split(const int16_t *in, int16_t *side, int16_t *centre, uint32_t fours);
/* Both halves with their history in front. shift 14: gain 1. */
void s31_hb_sharp(const int16_t *side, const int16_t *centre, int16_t *out, uint32_t fours, uint32_t shift);
void s31_hb_wide(const int16_t *side, const int16_t *centre, int16_t *out, uint32_t fours, uint32_t shift);
/* The upper byte of twice each value, rounded. */
void s31_ci8(const int16_t *in, int8_t *out, uint32_t eights);

/* ---------- transmit: rate * 2; fours of the input ---------- */

/* The history lies in front of the input, S31_HB_*_PAST samples. */
void s31_up_sharp(const int16_t *in, int16_t *out, uint32_t fours);
void s31_up_wide(const int16_t *in, int16_t *out, uint32_t fours);
void s31_up_sharp_loud(const int16_t *in, int16_t *out, uint32_t fours);  /* the results times 4 */
void s31_up_wide_loud(const int16_t *in, int16_t *out, uint32_t fours);
void s31_gain(const int16_t *in, int16_t *out, uint32_t fours, const int16_t *gain, uint32_t shift);  /* in * gain >> */
void s31_widen(const int8_t *in, int16_t *out, uint32_t eights);          /* times 256 */

#endif
