/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * C5 §2.1, §2.2: banks 1 and 2 (0x40820000..0x4085f4f7) belong to the dump/playback engine; static data must end
 * below them. The heap is kept out by memory.c. */
ASSERT(_bss_end <= 0x40820000, "esp32c5: static data reaches into dump bank 1 (0x40820000)")
ASSERT(_data_end <= 0x40820000, "esp32c5: .data reaches into dump bank 1 (0x40820000)")
