/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * S31 §2.2: the RF-SRAM (0x2f040000..0x2f07f16f) belongs to the dump/playback engine; static data must end below it.
 * The heap is kept out by memory.c. */
ASSERT(_iram_end <= 0x2f040000, "esp32s31: IRAM reaches into the RF-SRAM (0x2f040000)")
ASSERT(_data_end <= 0x2f040000, "esp32s31: .data reaches into the RF-SRAM (0x2f040000)")
ASSERT(_bss_end <= 0x2f040000, "esp32s31: static data reaches into the RF-SRAM (0x2f040000)")
