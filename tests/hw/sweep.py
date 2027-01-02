#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""espiq sweep against a HackRF: a carrier has to appear at its frequency and with the same level wherever the steps
lie, also where a step has its LO. Run from the repository: python3 tests/hw/sweep.py [-p PORT] [--amp 40] [--ppm 0]"""
import argparse, os, statistics, subprocess, sys, time

import hwlib as hw


def sweep(start, stop, n, *more):
    path = os.path.join(hw.TMP, "sweep.csv")
    t = time.monotonic()
    r = subprocess.run(hw.cli("sweep", "-f", "%.6f:%.6f" % (start / 1e6, stop / 1e6), "-N", n, "-o", path, *more),
                       capture_output=True, text=True, timeout=60)
    if r.returncode:
        sys.exit("espiq sweep failed: " + r.stderr)
    rows = [line.split(", ") for line in open(path)]
    hw.check(len(rows) == n and all(len(x) == len(rows[0]) for x in rows), "%d complete lines, %.1f s"
             % (len(rows), time.monotonic() - t))
    level = [statistics.median(float(v) for v in column) for column in list(zip(*rows))[6:]]
    return float(rows[0][2]), float(rows[0][4]), level, r.stderr.strip().splitlines()


ap = argparse.ArgumentParser()
hw.options(ap)
ap.add_argument("--amp", type=int, default=40)
ap.add_argument("--gain", type=int, default=50)
ap.add_argument("--ppm", type=float, default=0, help="error of the device's crystal, positive if it is fast")
args = ap.parse_args()
hw.use(args)
lowest, highest = hw.caps().rx.bands[0][:2]
span = (max(lowest, 2405e6), min(highest, 2470e6))
low, width, quiet, notes = sweep(*span, 7, "-g", args.gain, "-c", args.ppm)
print("\n".join("      " + x for x in notes))
hw.check(all(-200 < v < 0 for v in quiet), 
         "noise %.1f dBFS, strongest %.1f dBFS" % (statistics.median(quiet), max(quiet)))
levels = []
for hz in (span[0] + 3.3e6, 2432.7e6, 2441.35e6, span[1] - 4.1e6):
    with hw.carrier(hz, args.amp, 14):
        for shift in (0, 1.1e6, 2.9e6):             # moves the steps under the carrier
            low, width, on, _ = sweep(span[0] + shift, span[1], 25, "-g", args.gain, "-c", args.ppm)
            top = max(range(len(on)), key=lambda k: on[k])
            at = low + (top + 0.5) * width
            levels.append(on[top])
            hw.check(abs(at - hz) <= 1.5 * width, "carrier at %.3f MHz: found at %.3f MHz, %.1f dBFS"
                     % (hz / 1e6, at / 1e6, on[top]))
        spread = max(levels[-3:]) - min(levels[-3:])
        hw.check(spread < 4, "level the same within %.1f dB" % spread)
with hw.carrier(hz, args.amp, 6):
    levels = [max(sweep(hz - 3e6, hz + 3e6, 5, "-g", g, "-c", args.ppm)[2]) for g in (args.gain, args.gain - 10)]
hw.check(6 < levels[0] - levels[1] < 14, "10 dB less gain: %.1f dB less" % (levels[0] - levels[1]))
hw.finish()
