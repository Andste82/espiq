/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * ESP32 §2.1: the dump banks are 0x3ffe8000..0x3fff7fff, the same memory as 0x400a0000..0x400bffff on the instruction
 * bus. Code and static data must end before them; the heap is kept out by memory.c. */
ASSERT(_iram_end <= 0x400a0000, "esp32: code reaches into SRAM1 (0x400a0000), where the dump banks are")
ASSERT(_bss_end <= 0x3ffe0000, "esp32: static data reaches into SRAM1 (0x3ffe0000)")
