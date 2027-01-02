/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * S3 §2.1: banks 0 and 1 (0x3fcb0000..0x3fccffff, 0x403a0000..0x403bffff on the instruction bus) belong to the dump
 * engine; static data and code must end below them. The heap is kept out by memory.c. */
ASSERT(_iram_end <= 0x403a0000, "esp32s3: IRAM reaches into bank 0 (0x403a0000)")
ASSERT(_bss_end <= 0x3fcb0000, "esp32s3: static data reaches into bank 0 (0x3fcb0000)")
