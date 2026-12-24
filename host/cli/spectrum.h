/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The calculations of espiq sweep, without a device: where to tune, and levels from samples.
 */
#ifndef ESPIQ_SPECTRUM_H
#define ESPIQ_SPECTRUM_H

#include <stddef.h>
#include <stdint.h>

/* One tuning step sees lo - half .. lo + half, except for the hole around lo: DC offset and LO leakage lie there.
 * All values in Hz; hole is half the width of the hole. */
typedef struct {
    double half, hole;
    double lo_min, lo_max;       /* where the device can tune */
    double lo_step;              /* and its grid */
} sweep_reach_t;

/* The frequencies to tune to, so that every one from start to stop is seen outside the hole of some step. They come in
 * pairs half a width apart, each of which looks into the hole of the other. Returns their number, or -1 if a part
 * cannot be reached or max is too small. */
int sweep_plan(const sweep_reach_t *r, double start, double stop, double *lo, int max);

/* The step that sees hz best: closest to its centre, outside the hole. -1: none. */
int sweep_step_for(const sweep_reach_t *r, const double *lo, int n, double hz);

/* Power spectrum of blocks * n samples (I and Q alternating), averaged over the blocks. n is a power of two. out[k] is
 * the power at (k - n / 2) * rate / n; a carrier of amplitude full gives 1. Hann window. Returns 0, or -1 without
 * memory. */
int spectrum(const int16_t *iq, size_t n, size_t blocks, double full, double *out);

#endif
