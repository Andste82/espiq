/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * ESP32: the RAM for code consists of blocks of 32 KB, and only one core at a time can fetch from a block. The loops of
 * core 1 (E32_CORE1 in e32.h) have one for themselves. In one block with them the transmit filter of core 0 takes 105
 * cycles per point instead of 72.
 * INSERT works only in a script before the IDF's, so chip_post.cmake adds this one, not the component; for the same
 * reason no memory region can be named here. The ASSERT below checks where the linker puts it. */
SECTIONS
{
    .iram0.core1 : ALIGN(0x8000)
    {
        *(.core1.literal .core1.text)
    }
}
INSERT AFTER .iram0.text;
ASSERT(ADDR(.iram0.core1) > 0x40080000 && ADDR(.iram0.core1) < 0x400a0000, "esp32: E32_CORE1 is not in RAM")
ASSERT(SIZEOF(.iram0.core1) <= 0x8000, "esp32: the loops of core 1 do not fit into one block of RAM")
