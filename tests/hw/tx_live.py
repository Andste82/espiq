#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Settings changed while a transmit stream runs, as an SDR program does it through SoapySDR. A HackRF listens.
THIS TRANSMITS at a low level for 12 seconds. Run from the repository:
    python3 tests/hw/tx_live.py -p PORT [--mhz 2440] [--level DB] [--rate HZ] [--vga DB]
--rate: the highest one to use, where the line cannot carry the fastest profile (a CH340C: 150 kB/s at 2 Mbaud)."""
import argparse, os, subprocess, sys

import hwlib as hw

RATE, N, SECONDS = 2300000, 2048, 18

ap = argparse.ArgumentParser()
hw.options(ap)
ap.add_argument("--mhz", type=float, default=2440)
ap.add_argument("--level", type=float, default=0)
ap.add_argument("--rate", type=float, default=1e9)
ap.add_argument("--vga", type=int, default=20)
args = ap.parse_args()
hw.use(args)
path, center = os.path.join(hw.TMP, "live.cs8"), args.mhz * 1e6 - 350e3
for attempt in range(4):                                 # the HackRF sometimes stops early
    hw.hackrf_reset()
    ears = subprocess.Popen(["hackrf_transfer", "-r", path, "-f", "%.0f" % center, "-s", str(RATE), "-l", "8",
                             "-g", str(args.vga), "-a", "0", "-n", str(SECONDS * RATE)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        build = os.path.dirname(hw.ESPIQ)
        p = subprocess.run([os.path.join(build, "soapy_tx_live"), args.port or "", "%.0f" % (args.mhz * 1e6),
                            str(args.level), str(args.rate)], capture_output=True, text=True, timeout=SECONDS + 10,
                           env=dict(os.environ, SOAPY_SDR_PLUGIN_PATH=os.path.join(build, "soapy")))
    finally:
        ears.wait(SECONDS + 10)
    if os.path.getsize(path) >= 2 * SECONDS * RATE - 65536:
        break
else:
    sys.exit("the HackRF delivers nothing")
steps = [(float(t), name, float(f)) for t, name, f in (x.split() for x in p.stdout.splitlines() if x[:1].isdigit())]
if p.stderr.strip():
    print("      " + p.stderr.strip().replace("\n", "\n      "))
hw.check(len(steps) == 7 and steps[-1][1] == "end", "all steps done: " + " ".join(s[1] for s in steps))

raw = memoryview(open(path, "rb").read()).cast("b")
every = RATE // 100                                      # one spectrum per 10 ms
spectra, peaks = [], []
for k in range(0, len(raw) // 2 - N, every):
    x = [complex(raw[2 * i], raw[2 * i + 1]) for i in range(k, k + N)]
    peaks.append(max(max(abs(c.real), abs(c.imag)) for c in x))
    m = sum(x) / N
    spectra.append(hw.spectrum([c - m for c in x]))


def tone(s, hz, width):
    """dB and offset of the strongest line within width bins around hz; foreign packets elsewhere do not matter."""
    k = round((hz - center) / RATE * N)
    best = max(range(k - width, k + width + 1), key=lambda i: s[i % N])
    return s[best % N], best - k


wide = round(25e-6 * args.mhz * 1e6 / RATE * N) + 2      # nobody has corrected the crystal
heard = [tone(s, steps[0][2], wide) for s in spectra]
limit = sorted(v for v, _ in heard)[-len(heard) // 20] - 15
first = next(k for k in range(len(heard) - 20) if sum(v > limit for v, _ in heard[k:k + 20]) >= 18)
peak = sorted(peaks[first:first + 1000])[500]
hw.check(10 < peak < 110, "receiver at a fitting level (typical peak %d of 127)" % peak)
crystal = sorted(b for _, b in heard[first + 20:first + 100])[40] * RATE / N      # the same for every step
print("      crystal %+.1f ppm" % (crystal / args.mhz))
levels, before = {}, None
for (t, name, hz), after in zip(steps, steps[1:]):
    k, end = (first + round((q - steps[0][0]) * 100) for q in (t, after[0]))
    # The tone begins up to 0.4 s (at 921600 baud) after the first step, when the buffer of the device is full, and that
    # buffer is played to its end or thrown away at a change: only the middle of a step belongs to it with certainty.
    around = range(max(k - 50, 0), end - 50)
    line = {n: tone(spectra[n], hz + crystal, 3)[0] for n in around}
    late = [line[n] for n in around if n >= k + 80]
    levels[name] = level = sorted(late)[len(late) // 2]
    good = sum(v > level - 6 for v in late)
    silent = longest = 0
    for n in around if before else ():
        heard_now = line[n] > level - 6 or tone(spectra[n], before[0], 3)[0] > before[1] - 6
        silent = 0 if heard_now else silent + 1
        longest = max(longest, silent)
    before = hz + crystal, level
    hw.check(good >= 0.98 * len(late) and level > limit - 10 and longest < 40,
             "%s: silent for %d ms, tone at %+.1f kHz, %.1f dB, in %d of %d spectra"
             % (name, longest * 10, (hz - args.mhz * 1e6) / 1e3, level, good, len(late)))
down = levels.get("rate", 0) - levels.get("level", 0)
hw.check(8 < down < 12, "level 10 dB lower: %.1f dB" % down)
hw.finish()
