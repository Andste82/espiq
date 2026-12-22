/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * C5 §2.2: the dump engine owns banks 1 and 2 while it runs, so the heap must never use them. Bank 2 is reserved
 * only up to 0x4085f4f8: the area above holds ROM heap state; a reservation up to 0x40860000 aborts the boot, and
 * any write there corrupts the ROM heap (the crash shows up later, at the next malloc).
 */
#include "chip_regs.h"
#include "heap_memory_layout.h"

SOC_RESERVE_MEMORY_REGION(C5_BANK1_START, C5_BANK1_END, espiq_c5_bank1);
SOC_RESERVE_MEMORY_REGION(C5_BANK2_START, C5_ROM_RESERVED_START, espiq_c5_bank2);
