/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Written by gen_filters.py tx: do not edit. First halves of symmetrical filters. */
#include <stdint.h>

#include "tx.h"

/* 4 points per sample: usable 0.92 of the rate */
static const int16_t first_4[40] = {
    -15, -31, 25, 23, -27, -36, 40, 49, -54, -65, 71, 85, -93, -109, 118, 139, -150, -174, 188, 216, -233, -268, 289,
    331, -358, -410, 446, 512, -560, -648, 717, 841, -948, -1144, 1336, 1707, -2132, -3143, 4850, 14999,
};

static const int16_t second_4[8] = {
    -63, -84, 384, 511, -1372, -2015, 4701, 14322,
};

/* 8 points per sample: usable 0.95 of the rate */
static const int16_t first_8[64] = {
    -11, -24, 16, 10, -12, -16, 16, 19, -20, -24, 24, 29, -29, -35, 35, 41, -42, -48, 50, 57, -58, -66, 68, 77, -79,
    -89, 91, 102, -105, -117, 120, 134, -138, -153, 158, 174, -180, -199, 206, 227, -236, -259, 271, 297, -312, -343,
    362, 398, -423, -468, 500, 557, -603, -678, 746, 853, -962, -1131, 1332, 1654, -2108, -3000, 4900, 14828,
};

static const int16_t second_8[16] = {
    -26, -112, -96, -52, 176, 612, 588, 317, -650, -2082, -2276, -1273, 2138, 7522, 12228, 15754,
};

/* 16 points per sample: usable 0.95 of the rate */
static const int16_t first_16[64] = {
    -11, -24, 15, 10, -12, -16, 16, 19, -20, -24, 24, 29, -29, -34, 35, 41, -41, -48, 49, 56, -57, -66, 67, 76, -78,
    -88, 90, 101, -104, -116, 119, 132, -136, -151, 156, 173, -178, -197, 204, 225, -233, -257, 268, 295, -309, -340,
    358, 394, -419, -463, 496, 552, -598, -671, 740, 844, -955, -1119, 1322, 1635, -2096, -2961, 4910, 14784,
};

static const int16_t second_16[32] = {
    23, -79, -105, -108, -101, -83, -57, -51, -37, 395, 565, 627, 616, 524, 366, 265, -76, -1230, -1865, -2230, -2332,
    -2107, -1553, -905, 695, 3655, 6257, 8773, 11139, 13198, 14887, 16470,
};

static const e32_tx_filter_t tx_filters[] = {
    /* 41.667 kSa/s: ripple 0.027 dB, images -57 dB, at 8 MHz -52 dB */
    {.rate_num = 125000, .rate_den = 3, .first = first_16, .second = second_16, .taps = 64, .up = 16, .steps = 12},
    /* 35.714 kSa/s: ripple 0.027 dB, images -57 dB, at 8 MHz -53 dB */
    {.rate_num = 250000, .rate_den = 7, .first = first_16, .second = second_16, .taps = 64, .up = 16, .steps = 14},
    /* 20.833 kSa/s: ripple 0.027 dB, images -57 dB, at 8 MHz -58 dB */
    {.rate_num = 62500, .rate_den = 3, .first = first_16, .second = second_16, .taps = 64, .up = 16, .steps = 24},
    /* 125.000 kSa/s: ripple 0.026 dB, images -48 dB, at 8 MHz -43 dB */
    {.rate_num = 125000, .rate_den = 1, .first = first_8, .second = second_8, .taps = 64, .up = 8, .steps = 8},
    /* 62.500 kSa/s: ripple 0.026 dB, images -57 dB, at 8 MHz -49 dB */
    {.rate_num = 62500, .rate_den = 1, .first = first_16, .second = second_16, .taps = 64, .up = 16, .steps = 8},
    /* 83.333 kSa/s: ripple 0.026 dB, images -48 dB, at 8 MHz -46 dB */
    {.rate_num = 250000, .rate_den = 3, .first = first_8, .second = second_8, .taps = 64, .up = 8, .steps = 12},
    /* 142.857 kSa/s: ripple 0.026 dB, images -48 dB, at 8 MHz -41 dB */
    {.rate_num = 1000000, .rate_den = 7, .first = first_8, .second = second_8, .taps = 64, .up = 8, .steps = 7},
    /* 71.429 kSa/s: ripple 0.026 dB, images -57 dB, at 8 MHz -47 dB */
    {.rate_num = 500000, .rate_den = 7, .first = first_16, .second = second_16, .taps = 64, .up = 16, .steps = 7},
    /* 250.000 kSa/s: ripple 0.027 dB, images -35 dB, at 8 MHz -37 dB */
    {.rate_num = 250000, .rate_den = 1, .first = first_4, .second = second_4, .taps = 40, .up = 4, .steps = 8},
    /* 333.333 kSa/s: ripple 0.027 dB, images -35 dB, at 8 MHz -34 dB */
    {.rate_num = 1000000, .rate_den = 3, .first = first_4, .second = second_4, .taps = 40, .up = 4, .steps = 6},
};
