#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Writes the filters of the ESP32-S3: python3 gen_filters.py, to filters_rx.h and filters_tx.h. Needs numpy; the build
uses the checked-in results.

Receive: 16 MSa/s -> FIR, 32 taps, every 8th -> 2 MSa/s -> FIR, 20 taps per step of the output -> output rate. The
second one also takes out the droop of the first. Its coefficients add up to 2^log2, as large as 16 bits allow.

Transmit: input rate -> FIR to UP points per sample, 16 taps each -> straight lines, LINE words per point -> 40 MSa/s.

USABLE: part of the slow rate; what folds into it is suppressed."""
import contextlib
import numpy as np

IN, MID, OUT, USABLE = 16e6, 2e6, 40e6, 0.8
RX = [96, 48, 32, 24, 16, 12, 8, 6, 5]                      # input steps per output
TX = [(80, 24, 4), (48, 20, 8), (32, 20, 12), (24, 20, 16), (16, 20, 25), (12, 20, 33), (8, 20, 50), (6, 20, 66)]
# UP, LINE, samples per turn of the two banks


def response(h, f, fs):
    return np.abs(np.exp(-2j * np.pi * np.outer(np.atleast_1d(f) / fs, np.arange(len(h)))) @ h)


def quantized(h, total=32768):
    q = np.round(h / h.sum() * total).astype(int)
    half = len(q) // 2
    q[half - 1] += (total - q.sum()) // 2
    q[half] = q[half - 1]
    assert q.sum() == total and (q == q[::-1]).all() and abs(q).max() < 32768
    return q


def lowpass(taps, cut, beta, want=lambda f: np.ones(len(f))):
    """A windowed ideal lowpass: cut relative to the rate, want(f) inside of it."""
    n = np.arange(taps) - (taps - 1) / 2
    f = (np.arange(4000) + 0.5) / 4000 * cut
    return (np.cos(2 * np.pi * np.outer(n, f)) @ want(f)) * np.kaiser(taps, beta)


def rows(name, values, kind="int16_t"):
    print("static const %s %s[] = {" % (kind, name))
    for k in range(0, len(values), 16):
        print("    " + ", ".join(str(v) for v in values[k:k + 16]) + ",")
    print("};")


def worst(h1, h2, d, rate):
    edge = np.linspace(-USABLE / 2, USABLE / 2, 41) * rate
    at = np.concatenate([edge + k * rate for k in range(1, int(IN / 2 / rate) + 1)])
    return 20 * np.log10((response(h1, at, IN) * response(h2, at, MID)).max())


def receive():
    first = quantized(lowpass(32, 0.35e6 / IN, 7.75))
    rows("rx_first", first)
    table = []
    for d in RX:
        rate, taps = MID / d, (20 * d + 7) // 8 * 8
        log2 = 14 + d.bit_length() - 1
        h = quantized(lowpass(taps, 0.5 / d, 6.2, lambda f: 1 / response(first / 32768, f * MID, IN)), 1 << log2)
        f = np.linspace(0, USABLE / 2 * rate, 200)
        g = 20 * np.log10(response(first / 32768, f, IN) * response(h / 2**log2, f, MID))
        print("/* %.3f kSa/s: %.2f to %.2f dB within %.1f kHz, folds %.0f dB */"
              % (rate / 1e3, g.min(), g.max(), USABLE / 2 * rate / 1e3, worst(first / 32768, h / 2**log2, d, rate)))
        rows("rx_last_%d" % d, h[:taps // 2])
        table.append("    {rx_last_%d, %d, %d, %d}," % (d, taps, d, log2))
    print("static const s3_rx_fir_t rx_filters[] = {\n" + "\n".join(table) + "\n};")


def transmit():
    table = []
    for up, line, n in TX:
        assert n * up * line <= 8128 and line % 4 == 0
        h = lowpass(16 * up, 0.5 / up, 5)
        h = h / h.sum() * up
        f = np.linspace(0, USABLE / 2, 200)
        beside = np.linspace(1 - USABLE / 2, up / 2, 4000)
        g = 20 * np.log10(response(h, f, up) / up)
        print("/* %.3f kSa/s: %.2f to %.2f dB within 0.4 of it, images of the filter %.0f dB */"
              % (OUT / up / line / 1e3, g.min(), g.max(), 20 * np.log10(response(h, beside, up).max() / up)))
        by_phase = h.reshape(16, up)[::-1].T                    # row: one point; the oldest sample first
        by_phase = by_phase / by_phase.sum(1, keepdims=True)
        rows("_Alignas(16) tx_points_%d" % up, np.minimum(np.round(by_phase * 32768), 32767).astype(int).ravel())
        table.append("    {tx_points_%d, %d, %d, %d}," % (up, up, line, n))
    print("static const s3_tx_filter_t tx_filters[] = {\n" + "\n".join(table) + "\n};")


TITLE = ("/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)\n"
         " * Written by gen_filters.py. */")
for name, write in (("filters_rx.h", receive), ("filters_tx.h", transmit)):
    with open(name, "w") as out, contextlib.redirect_stdout(out):
        print(TITLE)
        write()
