/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Shared between the files of espiq_core; not a public interface. */
#ifndef ESPIQ_CORE_INTERNAL_H
#define ESPIQ_CORE_INTERNAL_H

#include "espiq/core.h"
#include "espiq/items.h"

uint16_t espiq_status_of(espiq_err_t e);
uint8_t espiq_format_bytes(uint8_t format);
const espiq_profile_t *espiq_find_profile(const espiq_stream_caps_t *s, uint16_t id);
const espiq_gain_cap_t *espiq_gain_cap(const espiq_stream_caps_t *s, uint8_t band);

/* caps.c */
uint16_t espiq_cmd_get_info(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w);
uint16_t espiq_cmd_get_caps(espiq_core_t *c, const uint8_t *a, size_t n, espiq_iw_t *w);

#endif
