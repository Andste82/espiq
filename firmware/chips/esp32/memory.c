/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 §2.1: the dump engine writes the two banks, so the heap must never use them. */
#include "chip_regs.h"
#include "heap_memory_layout.h"

SOC_RESERVE_MEMORY_REGION(E32_BANKS_START, E32_BANKS_END, espiq_esp32_banks);
