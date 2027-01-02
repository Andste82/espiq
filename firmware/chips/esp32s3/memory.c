/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * S3 §2.1: the engine writes and plays banks 0 and 1, so the heap must never use them. Bank 2 stays with the heap. */
#include "chip_regs.h"
#include "heap_memory_layout.h"

SOC_RESERVE_MEMORY_REGION(S3_BANKS_START, S3_BANKS_END, espiq_s3_banks);
