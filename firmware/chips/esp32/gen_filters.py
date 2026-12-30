#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Writes the filters of the ESP32: python3 gen_filters.py > filters.h, python3 gen_filters.py tx > filters_tx.h. Needs
scipy; the build uses the checked-in results.

Receive: 16 MSa/s -> pairs and CIC2 (rx_model.h) -> 1 MSa/s -> one or two FIRs -> output rate. usable: a part of the
output rate; what folds into this band is suppressed. The first of two filters only has to suppress what folds into
the band at its own output rate; the last one also takes out the droop of everything in front of it.

Transmit: the same the other way round. Input rate -> steep FIR to twice the rate, which also takes out the droop of
what follows -> short FIR to up points per sample -> straight lines, so many steps per point -> the converter,
8 MSa/s."""
import math
import sys
import numpy as np
from scipy import signal

IN, R, SUM = 16e6, 16, 1 << 16
ANALOG = 19             # dB, the receiver's own filter at 8 MHz, where the pairs alone suppress (ESP32 §7.2)
#        rate as a fraction   first: taps, D  last: taps, D  usable  k: the DC removal's mean runs over 2^k samples
ROWS = [((125000, 3),         80, 12,         76, 2,         0.91,  10),
        ((250000, 7),         96, 14,         64, 2,         0.89,  10),
        ((62500, 3),         160, 24,         56, 2,         0.87,   9),
        ((125000, 1),         28,  4,        116, 2,         0.93,  11),
        ((62500, 1),          56,  8,        116, 2,         0.94,  11),
        ((250000, 3),         40,  6,        116, 2,         0.93,  11),
        ((1000000, 7),         0,  1,        208, 7,         0.89,  11),
        ((500000, 7),         48,  7,        136, 2,         0.95,  11),
        ((250000, 1),          0,  1,         96, 4,         0.88,  11),
        ((1000000, 3),         0,  1,         72, 3,         0.88,  11)]


def cic(f):
    x = np.pi * np.atleast_1d(f) / IN
    with np.errstate(all="ignore"):
        box = np.where(abs(np.sin(2 * x)) < 1e-12, 1, np.sin(R * x) / (R / 2 * np.sin(2 * x)))
    return abs(np.cos(x)) * box ** 2


def fir(h, f, fs):
    return abs(np.exp(-2j * np.pi * np.outer(np.atleast_1d(f) / fs, np.arange(len(h)))) @ h)


def quantized(h, total=SUM):
    half = len(h) // 2
    q = np.round(h / h.sum() * total).astype(int)
    q[half - 1] += (total - q.sum()) // 2         # the sum is even: the filter is symmetrical
    q[half] = q[half - 1]
    assert q.sum() == total and (q == q[::-1]).all() and abs(q).max() < 32768
    return q


def short_filter(taps, d, edge, fs):
    bands, want = [0, edge], [1]
    for k in range(1, d // 2 + 1):
        bands += [k * fs / d - edge, min(k * fs / d + edge, fs / 2)]
        want.append(0)
    return signal.remez(taps, bands, want, weight=[1] + [2] * (len(want) - 1), fs=fs, maxiter=200, grid_density=64)


def steep_filter(taps, edge, rate, fs, front, total=SUM):
    """Least squares, with the weights moved to where the error is large until it is about the same everywhere. front:
    response of everything else; its droop is taken out."""
    near = np.linspace(0, edge, 4 * taps)
    f = np.concatenate([near, np.linspace(rate - edge, fs / 2, 12 * taps)])
    a = 2 * np.cos(2 * np.pi * np.outer(f / fs, np.arange(taps // 2) + 0.5))
    a[:len(near)] *= front(near)[:, None]
    want = np.where(f <= edge, 1.0, 0.0)
    w = np.ones(len(f))
    for _ in range(40):
        c = np.linalg.lstsq(a * w[:, None], want * w, rcond=None)[0]
        e = abs(a @ c - want)
        e = np.max([np.roll(e, k) for k in range(-6, 7)], axis=0)
        w *= (e / e.mean()) ** 0.4
    return quantized(np.concatenate([c[::-1], c]), total)


def design(rate, taps1, d1, taps, d, usable, k):
    edge, fs = usable * rate / 2, IN / R / d1
    assert math.isclose(rate, fs / d) and taps1 % 4 == 0 and taps % 4 == 0 and 504 % d1 == 0
    first = quantized(short_filter(taps1, d1, edge, IN / R)) if taps1 else np.array([SUM])

    def front(f):
        return cic(f) * fir(first / SUM, f, IN / R)
    last = steep_filter(taps, edge, rate, fs, front)
    # Whatever comes in, the first filter's output (input raw * 32, at most 2^14) fits into 16 bits and the sum of
    # DC removal, 2^k times the output (raw * 512), into 32.
    spread = np.zeros(taps * d1)
    spread[::d1] = last / SUM
    assert abs(first).sum() < 2 * SUM
    assert abs(np.convolve(first / SUM, spread)).sum() * 2 ** (18 + k) < 2 ** 31

    def gain(f):
        return 20 * np.log10(front(f) * fir(last / SUM, f, fs) + 1e-12)
    band = gain(np.linspace(0, edge, 400))
    images = np.arange(1, int(8e6 / rate) + 1) * rate
    analog = np.where(images > 7.5e6, ANALOG, 0)
    fold = np.concatenate([gain(images + o) - analog for o in np.linspace(-edge, edge, 301)])
    return first, last, band.max() - band.min(), fold.max()


def write_half(name, q):
    half = len(q) // 2
    print("static const int16_t %s[%d] = {" % (name, half))
    line = "   "
    for c in q[:half]:
        if len(line) + len(" %d," % c) > 118:
            print(line)
            line = "   "
        line += " %d," % c
    print(line + "\n};\n")


def receive():
    print("""/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Written by gen_filters.py: do not edit. First halves of symmetrical filters. */
#include <stdint.h>

#include "rx.h"
""")
    table = []
    for (num, den), taps1, d1, taps, d, usable, k in ROWS:
        rate = num / den
        first, last, ripple, fold = design(rate, taps1, d1, taps, d, usable, k)
        print("/* %.3f kSa/s: usable %.1f kHz, ripple %.3f dB, folding %.0f dB */"
              % (rate / 1e3, usable * rate / 1e3, ripple, fold))
        entry = ""
        if taps1:
            write_half("first_%d" % round(rate), first)
            entry = ".first = {first_%d, %d, %d}, " % (round(rate), taps1, d1)
        write_half("last_%d" % round(rate), last)
        table.append("    {.rate_num = %d, .rate_den = %d, %s.last = {last_%d, %d, %d}, .dc_log2 = %d},"
                     % (num, den, entry, round(rate), taps, d, k))
    print("static const e32_rx_filter_t filters[] = {\n" + "\n".join(table) + "\n};")


CLOCK, CYCLES, TAPS_2, ONE = 240e6, 30, 8, 1 << 14
TX_FIRST = {16: (64, 0.95), 8: (64, 0.95), 4: (40, 0.92)}      # up: taps of each value, usable part of the rate
#           rate as a fraction  up  steps
TX_ROWS = [((125000, 3),        16, 12),
           ((250000, 7),        16, 14),
           ((62500, 3),         16, 24),
           ((125000, 1),         8,  8),
           ((62500, 1),         16,  8),
           ((250000, 3),         8, 12),
           ((1000000, 7),        8,  7),
           ((500000, 7),        16,  7),
           ((250000, 1),         4,  8),
           ((1000000, 3),        4,  6)]


def lines(f, up, steps):
    """Straight lines in steps, each one held. Frequencies here and below in units of the input rate."""
    x = np.pi * np.atleast_1d(f) / up
    with np.errstate(all="ignore"):
        box = np.where(abs(np.sin(x / steps)) < 1e-12, 1, np.sin(x) / (steps * np.sin(x / steps)))
    return box ** 2 * abs(np.sinc(np.atleast_1d(f) / up / steps))


def design_tx(up):
    """Coefficients of both filters. Those of each value add up to exactly one, 2^14, so that a constant input stays
    constant."""
    taps, usable = TX_FIRST[up]
    edge, m = usable / 2, up // 2
    h = short_filter(TAPS_2 * m, m, edge, up)
    second = np.round(h / h.sum() * m * ONE).astype(int)
    for p in range(m):
        second[p + m * (TAPS_2 // 2 - (2 * p >= m))] += ONE - second[p::m].sum()
    steps = min(row[2] for row in TX_ROWS if row[1] == up)
    first = steep_filter(2 * taps, edge, 1, 2, lambda f: fir(second / ONE / m, f, up) * lines(f, up, steps),
                         2 * ONE)
    assert (second == second[::-1]).all() and all(second[p::m].sum() == ONE for p in range(m))
    assert first[::2].sum() == first[1::2].sum() == ONE
    # every sum over 16 bit samples fits into 32
    assert max([abs(second[p::m]).sum() for p in range(m)] + [abs(first[::2]).sum()]) < 1 << 16
    return first, second


def quality_tx(first, second, up, steps):
    """Ripple, and the strongest image below and at the converter's rate, in dB."""
    def gain(f):
        filters = fir(first / ONE / 2, f, 2) * fir(second / ONE / up * 2, f, up)
        return 20 * np.log10(filters * lines(f, up, steps) + 1e-12)
    edge = TX_FIRST[up][1] / 2
    band = gain(np.linspace(0, edge, 400))
    around = np.linspace(-edge, edge, 202)
    near = max(gain(k + around).max() for k in range(1, up * steps - 1))
    return band.max() - band.min(), near, gain(up * steps + around).max()


def transmit():
    print("""/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Written by gen_filters.py tx: do not edit. First halves of symmetrical filters. */
#include <stdint.h>

#include "tx.h"
""")
    filters = {up: design_tx(up) for up in sorted({row[1] for row in TX_ROWS})}
    for up, (first, second) in filters.items():
        print("/* %d points per sample: usable %.2f of the rate */" % (up, TX_FIRST[up][1]))
        write_half("first_%d" % up, first)
        write_half("second_%d" % up, second)
    print("static const e32_tx_filter_t tx_filters[] = {")
    for (num, den), up, steps in TX_ROWS:
        assert num * steps * up * CYCLES == CLOCK * den
        print("    /* %.3f kSa/s: ripple %.3f dB, images %.0f dB, at 8 MHz %.0f dB */"
              % ((num / den / 1e3,) + quality_tx(*filters[up], up, steps)))
        print("    {.rate_num = %d, .rate_den = %d, .first = first_%d, .second = second_%d, .taps = %d, .up = %d,"
              " .steps = %d}," % (num, den, up, up, TX_FIRST[up][0], up, steps))
    print("};")


if sys.argv[1:] == ["tx"]:
    transmit()
else:
    receive()
