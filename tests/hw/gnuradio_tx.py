#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""GNU Radio transmits through its Soapy sink; a HackRF listens. THIS TRANSMITS at a low level for a few seconds per
sample rate. Needs GNU Radio 3.10 with gr-soapy, and numpy. Run from the repository:
    SOAPY_SDR_PLUGIN_PATH=$PWD/build/hostside/soapy python3 tests/hw/gnuradio_tx.py -p PORT [--mhz 2440] [--level DB]
Per rate: a tone at a seventh of it, then 300 kHz higher while it runs, then 10 dB lower."""
import argparse, os, subprocess, sys, time

import numpy as np
from gnuradio import analog, gr, soapy

import hwlib as hw

RATE, N = 2300000, 4600                                  # 2 ms, 500 Hz

ap = argparse.ArgumentParser()
hw.options(ap)
ap.add_argument("--mhz", type=float, default=2440)
ap.add_argument("--level", type=float)
ap.add_argument("--vga", type=int, default=14)
args = ap.parse_args()
hw.use(args)
if args.level is None:
    args.level = hw.quiet()
base, center, path = args.mhz * 1e6, args.mhz * 1e6 - 350e3, os.path.join(hw.TMP, "gr.cs8")


def transmit(rate):
    """Returns when each step began, in seconds since the start of the flowgraph."""
    top = gr.top_block()
    sink = soapy.sink("driver=espiq" + (",port=" + args.port if args.port else ""), "fc32", 1, "", "", [""], [""])
    exact = [r.minimum() for r in sink.get_sample_rate_range(0)]      # GNU Radio takes no rounded value
    rate = min(exact, key=lambda r: abs(r - rate))
    sink.set_sample_rate(0, rate)
    sink.set_frequency(0, base)
    sink.set_gain(0, args.level)
    if abs(sink.get_gain(0) - args.level) > 0.02:
        sys.exit("the level was not accepted")            # do not transmit at a level nobody asked for
    top.connect(analog.sig_source_c(rate, analog.GR_COS_WAVE, rate / 7, 1), sink)
    top.start()
    t0 = time.monotonic()
    time.sleep(1.5)
    sink.set_frequency(0, base + 300e3)
    t1 = time.monotonic() - t0
    time.sleep(1.5)
    sink.set_gain(0, args.level - 10)
    t2 = time.monotonic() - t0
    time.sleep(1)
    top.stop()
    top.wait()
    return t1, t2, time.monotonic() - t0


def line(s, hz):
    k = round((hz - center) / RATE * N)
    w = 30                                                # the crystal: 6 ppm are 15 kHz
    return s[:, k - w:k + w + 1].max(axis=1)


for rate in sorted({p.rate for p in hw.caps().tx.profiles.values() if p.kind == "continuous"}):
    ears = subprocess.Popen(["hackrf_transfer", "-r", path, "-f", "%.0f" % center, "-s", str(RATE), "-l", "8", "-g",
                             str(args.vga), "-a", "0", "-n", str(8 * RATE)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1)
    t1, t2, end = transmit(rate)
    ears.wait(20)
    raw = np.fromfile(path, np.int8).astype(np.float32)
    x = raw[::2] + 1j * raw[1::2]
    x = x[:len(x) // N * N].reshape(-1, N)
    s = 20 * np.log10(np.abs(np.fft.fft(x * np.hanning(N), axis=1)) / N + 1e-6)
    low, high = line(s, base + rate / 7), line(s, base + 300e3 + rate / 7)
    limit = np.percentile(low, 95) - 6
    begin = next((k for k in range(len(low) - 50) if np.mean(low[k:k + 50] > limit) > 0.95), None)
    name = "%.6g kSa/s" % (rate / 1e3)
    if begin is None:
        hw.check(False, name + ": no tone")
        continue
    part = lambda v, a, b: v[begin + int(a * 500):begin + int(b * 500)]
    one, two, three = part(low, 0.1, t1 - 0.3), part(high, t1 + 0.4, t2 - 0.3), part(high, t2 + 0.3, end - 0.4)
    levels = [float(np.median(v)) for v in (one, two, three)]
    floor = float(np.median(line(s[-250:], base + rate / 7)))
    gaps = [int(np.sum(v < m - 6)) for v, m in zip((one, two, three), levels)]
    hw.check(levels[0] - floor > 20 and max(gaps) <= 1, "%s: tone %.0f dB over the noise, %s of %d spectra without it"
             % (name, levels[0] - floor, gaps, len(one) + len(two) + len(three)))
    hw.check(abs(levels[1] - levels[0]) < 3 and 8 < levels[1] - levels[2] < 12,
             "%s: 300 kHz higher %+.1f dB, then %.1f dB lower" % (name, levels[1] - levels[0], levels[1] - levels[2]))
hw.finish()
