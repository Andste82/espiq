/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The streams a UART carries at each class of baud rate, the same on every chip. For the caps.c of the chips. */
#ifndef ESPIQ_LINES_H
#define ESPIQ_LINES_H

#include "espiq/hal.h"

#define CI16 (1u << ESPIQ_FMT_CI16)
#define CI8  (1u << ESPIQ_FMT_CI8)
#define BOTH (CI16 | CI8)

/* The profiles of a class as a list of initialisers. S: RX or TX; the chip defines S_21(formats), S_42(formats) ...
 * A stream takes 2.07 bytes of the line per sample in ci8 and 4.15 in ci16. Every class fills at most 87 % of its line,
 * so that it catches up after a pause of the host; only the slowest class goes up to 94 %. The first one is the
 * default. */
#define AT_921K(S) S##_42(CI8), S##_21(BOTH)
#define AT_2M(S)   S##_42(BOTH), S##_21(BOTH), S##_63(CI8), S##_83(CI8)
#define AT_3M(S)   S##_42(BOTH), S##_21(BOTH), S##_63(BOTH), S##_83(CI8), S##_125(CI8)
#define AT_4M(S)   S##_42(BOTH), S##_21(BOTH), S##_63(BOTH), S##_83(BOTH), S##_125(CI8), S##_167(CI8)
#define TO_125(S)  S##_42(BOTH), S##_21(BOTH), S##_63(BOTH), S##_83(BOTH), S##_125(BOTH)
#define AT_6M(S)   TO_125(S), S##_167(CI8), S##_250(CI8)
#define AT_8M(S)   TO_125(S), S##_167(BOTH), S##_250(CI8), S##_333(CI8)
#define AT_12M(S)  TO_125(S), S##_167(BOTH), S##_250(BOTH), S##_333(CI8)

/* The class of a rate, 0 to ESPIQ_LINES - 1 in the order above; -1: none. The slowest rate of a class is the nominal
 * one or, for bridges that only come close to it, up to 1 % less. */
#define ESPIQ_LINES 7
static inline int espiq_line_of(uint32_t baud)
{
    static const uint32_t from[ESPIQ_LINES] = {921600, 1980000, 2970000, 3960000, 5940000, 7920000, 11880000};
    int line = -1;
    if (baud > 12000000) return -1;
    while (line + 1 < ESPIQ_LINES && baud >= from[line + 1]) line++;
    return line;
}

#endif
