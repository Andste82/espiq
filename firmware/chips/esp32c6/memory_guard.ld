/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * C6 §2.1: blocks 1 and 2 (0x40820000..0x4085ffff) belong to the dump engine and the sampler; static data must end
 * below them. The heap is kept out by memory.c. */
ASSERT(_iram_end <= 0x40820000, "esp32c6: IRAM reaches into block 1 (0x40820000)")
ASSERT(_data_end <= 0x40820000, "esp32c6: .data reaches into block 1 (0x40820000)")
ASSERT(_bss_end <= 0x40820000, "esp32c6: static data reaches into block 1 (0x40820000)")
