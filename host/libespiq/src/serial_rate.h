/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#pragma once

#include <stdint.h>

/* Sets the rate and reads back the one the driver took. Returns 0 or -errno; -EINVAL also where the system has no
 * way to do it. */
int serial_any_rate(int fd, uint32_t rate, uint32_t *real);
