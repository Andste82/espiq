/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The calculations of espiq sweep: every frequency is seen by some step, and levels and places are right. */
#include <math.h>

#include "../../host/cli/spectrum.h"
#include "../host/test.h"

static void covers(const sweep_reach_t *r, double start, double stop, int most)
{
    double lo[512];
    const int n = sweep_plan(r, start, stop, lo, 512);
    CHECK(n > 0 && n <= most);
    for (int i = 0; i < n; i++) CHECK(lo[i] >= r->lo_min && lo[i] <= r->lo_max);
    int blind = 0;
    for (double f = start; f <= stop; f += (stop - start) / 20011) {
        const int s = sweep_step_for(r, lo, n, f);
        if (s < 0) { blind++; continue; }
        const double off = fabs(f - lo[s]);
        CHECK(off >= r->hole && off <= r->half);
    }
    CHECK_EQ(blind, 0);
}

static void test_plan(void)
{
    const sweep_reach_t c5 = {8e6, 234e3, 2400e6, 2500e6, 1000}, esp32 = {16e6, 234e3, 2412e6, 2472e6, 1000};
    covers(&c5, 2392.01e6, 2507.99e6, 12);          /* all that can be seen */
    covers(&c5, 2400e6, 2483.5e6, 9);
    covers(&c5, 2440e6, 2441e6, 1);                 /* beside the LO of one step */
    covers(&c5, 2499e6, 2507.9e6, 2);
    covers(&c5, 2392.01e6, 2401e6, 2);
    covers(&esp32, 2396.01e6, 2487.99e6, 6);
    covers(&esp32, 2400e6, 2483.5e6, 6);
    for (int k = 0; k < 400; k++) {                  /* any span, also at the ends of the band */
        const double a = 2392.01e6 + (rand() % 11000) * 1e4, w = (1 + rand() % 3000) * 1e4;
        covers(&c5, a, fmin(a + w, 2507.99e6), 512);
    }
}

static void test_plan_refuses(void)
{
    const sweep_reach_t r = {8e6, 234e3, 2400e6, 2500e6, 1000}, wide_hole = {8e6, 3e6, 2400e6, 2500e6, 1000};
    double lo[512];
    CHECK_EQ(sweep_plan(&r, 2380e6, 2420e6, lo, 512), -1);
    CHECK_EQ(sweep_plan(&r, 2480e6, 2520e6, lo, 512), -1);
    CHECK_EQ(sweep_plan(&r, 5180e6, 5200e6, lo, 512), -1);
    CHECK_EQ(sweep_plan(&r, 2400e6, 2500e6, lo, 4), -1);
    CHECK_EQ(sweep_plan(&wide_hole, 2400e6, 2500e6, lo, 512), -1);
}

/* A carrier of half the full scale at bin 40 of 256 above the centre, one 40 dB weaker at bin -70, and a DC offset. */
static void test_levels(void)
{
    enum { N = 256, BLOCKS = 3 };
    static int16_t iq[2 * N * BLOCKS];
    double p[N];
    for (int k = 0; k < N * BLOCKS; k++) {
        const double a = 2 * M_PI * 40 * k / N, b = -2 * M_PI * 70 * k / N;
        iq[2 * k] = (int16_t)lround(8192 * cos(a) + 81.92 * cos(b) + 900);
        iq[2 * k + 1] = (int16_t)lround(8192 * sin(a) + 81.92 * sin(b) - 400);
    }
    CHECK_EQ(spectrum(iq, N, BLOCKS, 16384, p), 0);
    CHECK(fabs(10 * log10(p[N / 2 + 40]) + 6.02) < 0.05);
    CHECK(fabs(10 * log10(p[N / 2 - 70]) + 46.02) < 0.3);
    CHECK(10 * log10(p[N / 2]) < -80);
    for (int k = 0; k < N; k++)
        if (abs(k - (N / 2 + 40)) > 1 && abs(k - (N / 2 - 70)) > 1) CHECK(p[k] < 1e-7);
}

int main(void)
{
    RUN(test_plan);
    RUN(test_plan_refuses);
    RUN(test_levels);
    return test_summary();
}
