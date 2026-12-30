/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * C6 §2.1: the dump engine owns whole blocks while it runs, so the heap must never use them.
 */
#include "chip_regs.h"
#include "heap_memory_layout.h"

SOC_RESERVE_MEMORY_REGION(C6_BLOCK1_START, C6_BLOCK3_START, espiq_c6_blocks);
