/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#ifndef FAKE_CHIP_H
#define FAKE_CHIP_H

#include "espiq/hal.h"

typedef struct {
    int tune, gain;
    uint64_t last_tune_hz;
    int32_t last_gain;
    int fail_tune;
    int snapshots, fail_snapshot;
    uint32_t last_count;
} fake_calls_t;

extern fake_calls_t fake_calls;
extern const espiq_chip_t fake_chip;
extern const unsigned fake_n_profiles;

#endif
