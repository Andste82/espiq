/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#ifndef ESPIQ_SWEEP_H
#define ESPIQ_SWEEP_H

#include "espiq/espiq.h"
#include "espiq/items.h"

/* espiq sweep: spectrum of a span wider than one profile, from snapshots taken one after another. Exit code. */
int cmd_sweep(espiq_dev_t *d, int argc, char **argv);
/* espiq_cli.c: option -c */
void put_correction(espiq_iw_t *w, double ppm);

#endif
