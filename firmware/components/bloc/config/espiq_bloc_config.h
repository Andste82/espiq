/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * BLOC configuration for ESPIQ (PLAN.md 6.3). Passed to every user of bloc through BLOC_CONFIG_HEADER, so the
 * library and its users agree on the layout of the handle and pool structures. */
#ifndef ESPIQ_BLOC_CONFIG_H
#define ESPIQ_BLOC_CONFIG_H

/* Frames start 8-byte aligned (PROTOCOL.md 3.1): with 8 bytes of headroom for the header, the payload is too. */
#define BLOC_BLOCK_ALIGNMENT 8
#define BLOC_PAYLOAD_ALIGNMENT 8
#define BLOC_SIZE_T uint16_t      /* blocks up to 64 KiB */
#define BLOC_COUNT_T uint16_t     /* the spill memory holds more than 255 short frames */
#define BLOC_REFCOUNT_T uint8_t
/* Each pool is owned by one context (PLAN.md 6.3); cross-core traffic goes through SPSC rings, not shared pools. */
#define BLOC_THREAD_SAFE 0
#define BLOC_CHECKS 1
#define BLOC_STATS 1

#endif
