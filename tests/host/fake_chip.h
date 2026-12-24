/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#ifndef FAKE_CHIP_H
#define FAKE_CHIP_H

#include "espiq/hal.h"

typedef struct {
    int tune, gain;
    uint64_t last_tune_hz;
    int32_t last_gain, last_corr;
    int fail_tune;
    int snapshots, fail_snapshot;
    uint32_t last_count;
    int streams, stream_blocks;
    /* script of the fake engine: at harvest gap_at report gap_words missing (0: never) */
    int gap_at; uint32_t gap_words;
    int fail_stream;
} fake_calls_t;

extern fake_calls_t fake_calls;
extern const espiq_chip_t fake_chip;
extern const unsigned fake_n_profiles;

#endif
