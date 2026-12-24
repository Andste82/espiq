/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * See spectrum.h. */
#include "spectrum.h"

#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const double TWO_PI = 6.28318530717958647692;

static double on_grid(double hz, const sweep_reach_t *r)
{
    const double g = round(hz / r->lo_step) * r->lo_step;
    return g < r->lo_min ? r->lo_min : g > r->lo_max ? r->lo_max : g;
}

int sweep_plan(const sweep_reach_t *r, double start, double stop, double *lo, int max)
{
    /* the grid moves a step by half a grid unit at most: plan with that much less */
    const double half = r->half - r->lo_step, hole = r->hole + r->lo_step, apart = half - hole;
    int n = 0;
    if (apart <= 2 * hole) return -1;
    for (double seen = start; seen < stop;) {
        const double a = on_grid(seen + half, r);
        if (a - r->half > seen || a + half <= seen || n + 2 > max) return -1;
        lo[n++] = a;
        double end = a + half;
        if (stop > a - hole) {                      /* somebody has to look into the hole of a */
            double b = a + apart;
            if (b > r->lo_max) b = r->lo_max - a >= 2 * hole ? r->lo_max : a - apart;
            if (b < r->lo_min) return -1;
            b = on_grid(b, r);
            lo[n++] = b;
            if (b > a) end = b + half;
        }
        seen = end;
    }
    return n;
}

int sweep_step_for(const sweep_reach_t *r, const double *lo, int n, double hz)
{
    int best = -1;
    double least = r->half;
    for (int i = 0; i < n; i++) {
        const double off = fabs(hz - lo[i]);
        if (off >= r->hole && off <= least) { least = off; best = i; }
    }
    return best;
}

static void fft(double complex *x, const double complex *turn, size_t n)
{
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j |= bit;
        if (i < j) { const double complex t = x[i]; x[i] = x[j]; x[j] = t; }
    }
    for (size_t len = 2; len <= n; len <<= 1)
        for (size_t i = 0; i < n; i += len)
            for (size_t k = 0; k < len / 2; k++) {
                const double complex a = x[i + k], b = x[i + k + len / 2] * turn[k * (n / len)];
                x[i + k] = a + b;
                x[i + k + len / 2] = a - b;
            }
}

int spectrum(const int16_t *iq, size_t n, size_t blocks, double full, double *out)
{
    double complex *x = malloc(n * sizeof *x), *turn = malloc(n * sizeof *turn);
    if (!x || !turn) { free(x); free(turn); return -1; }
    double mean_i = 0, mean_q = 0;
    for (size_t k = 0; k < n * blocks; k++) { mean_i += iq[2 * k]; mean_q += iq[2 * k + 1]; }
    const double complex mean = (mean_i + I * mean_q) / (double)(n * blocks);
    for (size_t k = 0; k < n; k++) turn[k] = cexp(-I * TWO_PI * (double)k / (double)n);
    memset(out, 0, n * sizeof *out);
    for (size_t b = 0; b < blocks; b++) {
        const int16_t *s = iq + 2 * n * b;
        for (size_t k = 0; k < n; k++)
            x[k] = (s[2 * k] + I * s[2 * k + 1] - mean) * (1 - creal(turn[k])) / 2;      /* the window */
        fft(x, turn, n);
        for (size_t k = 0; k < n; k++) {
            const double complex v = x[(k + n / 2) % n] / (full * (double)n / 2);        /* n / 2: sum of the window */
            out[k] += (creal(v) * creal(v) + cimag(v) * cimag(v)) / (double)blocks;
        }
    }
    free(x);
    free(turn);
    return 0;
}
