#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Snapshot acceptance on hardware (PLAN.md 9: T2 orientation and level, T3 tuning, T5 folding).

A HackRF sends one unmodulated carrier at minimum level (RF amplifier off, TX VGA 0) for the length of the run. The
carrier stays fixed and the device is retuned, so the source level is constant and one start of the HackRF is enough.

usage: snapshot.py [-p PORT] [--mhz 2440] [--espiq PATH] [--amp 20] [--gain DB] [--folds] [--dry]
Needs hackrf_transfer; standard library only. --dry does not transmit (shows what lines the receiver has itself).
"""
import argparse, statistics

import hwlib
from hwlib import capture, carrier, check, finish, level, strongest

ap = argparse.ArgumentParser()
ap.add_argument("--mhz", type=float, default=2440)
hwlib.options(ap)
ap.add_argument("--amp", type=int, default=20, help="HackRF carrier amplitude, 0..127")
ap.add_argument("--gain", type=float, help="default: 76 dB, or the default of a device whose range ends below")
ap.add_argument("--folds", action="store_true", help="only the reference level and the folds")
ap.add_argument("--dry", action="store_true")
a = ap.parse_args()
hwlib.use(a)
RX = hwlib.caps().rx
if a.gain is None:
    a.gain = 76 if RX.gain[1] >= 76 else RX.gain[3]

CARRIER = a.mhz * 1e6
N = 16380
LOW, HIGH = hwlib.snapshots()          # the slowest one folds, the fastest one shows what is really there
RATE = {p: RX.profiles[p].rate for p in RX.profiles if RX.profiles[p].kind == "snapshot"}
BAND = hwlib.band(CARRIER)


def snap(profile, lo, fmt="ci16"):
    return capture(profile, lo, N, a.gain, fmt)


def refine(x, rate, f, width):
    """Frequency of the line near f, by narrowing in on the maximum."""
    while width > 5:
        f = max((f - width, f - width / 2, f, f + width / 2, f + width), key=lambda g: level(x, rate, g))
        width /= 2
    return f


def quiet_level(profile, lo, f, fmt="ci16"):
    """Level in the snapshot with the least total power of five: the carrier is constant, Wi-Fi bursts only add."""
    x = min((snap(profile, lo, fmt) for _ in range(5)), key=lambda y: sum(c.real * c.real + c.imag * c.imag for c in y))
    return max(level(x, RATE[profile], f + d * 1000) for d in range(-4, 5))   # the crystals drift by a few kHz


def offsets(*mhz):
    """(offset in MHz, LO) for both signs, as far as the LO stays inside the band."""
    both = sorted(sign * m for m in mhz for sign in (1, -1))
    return [(m, CARRIER - m * 1e6) for m in both if BAND[0] <= CARRIER - m * 1e6 <= BAND[1]]


def tuning_and_filter(err, ref):
    # T3: the line moves against the LO, 1 kHz steps included
    # One snapshot lasts 0.8 ms, so phase noise moves a single reading by a few 100 Hz: median of seven. The crystals
    # drift, so every step is compared with step 0 measured before and after it.
    def line(step):
        def once():
            x = snap(LOW, CARRIER - 2e6 + step)
            want = CARRIER - hwlib.tuned + err
            return refine(x, RATE[LOW], want, 1200) - want
        return statistics.median(once() for _ in range(7))

    dev, before = [], line(0)
    for step in (1e3, -1e3, 3e3, 10e3, 499e3, 500e3, 501e3, -1000e3):
        d, after = line(step), line(0)
        dev.append((step, d - (before + after) / 2))
        before = after
    # The PLL of the ESP32 has a grid of its own, the reported frequency is up to 0.5 kHz off.
    check(max(abs(d[1]) for d in dev) < (600 if hwlib.caps().chip == "ESP32" else 300), "tuning: deviation per step "
          + ", ".join("%+g kHz %+.0f Hz" % (d[0] / 1e3, d[1]) for d in dev))

    # the analog filter, seen without folding at 80 MSa/s
    curve = [(off, quiet_level(HIGH, lo, off * 1e6 + err) - ref[HIGH])
             for off, lo in offsets(1, 4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 28, 32)]
    print("      analog filter: " + ", ".join("%+d MHz %.1f" % c for c in curve) + " dB")


def main():
    # T2: a carrier above the LO must appear at positive frequency
    x = snap(LOW, CARRIER - 2e6)
    f, over = strongest(x, RATE[LOW])
    check(abs(f - 2e6) < 100e3 and over > 25,
          "orientation: carrier at LO + 2 MHz found at %+.4f MHz, %.0f dB over the median" % (f / 1e6, over))
    err = refine(x, RATE[LOW], f, 1200) - 2e6
    print("      reference offset %+.1f kHz (%.1f ppm)" % (err / 1e3, err / CARRIER * 1e6))
    ref = {p: quiet_level(p, CARRIER - 2e6, 2e6 + err) for p in RATE}
    ci8 = quiet_level(LOW, CARRIER - 2e6, 2e6 + err, "ci8") if "ci8" in RX.profiles[LOW].formats else None
    image = quiet_level(LOW, CARRIER - 2e6, -2e6 - err)
    check(all(abs(ref[LOW] - l) < 1.5 for l in ref.values()) and (ci8 is None or abs(ref[LOW] - ci8) < 1.5),
          "level: " + ", ".join("%g MSa/s %.1f" % (RATE[p] / 1e6, l) for p, l in ref.items())
          + (", ci8 %.1f" % ci8 if ci8 is not None else "") + " dBFS; image %.1f dBc" % (image - ref[LOW]))

    if not a.folds:
        tuning_and_filter(err, ref)

    # T5: at the lowest rate the carrier folds. "direct" marks a line that the highest one shows at the same place: then
    # it is a real signal there (a spur of the source), not a fold.
    text, folds = [], []
    for off, lo in offsets(10, 11, 12, 13, 14, 16, 18, 19, 21, 22, 24, 26, 28, 33, 39, 41):
        if abs(off) * 1e6 < RATE[LOW] / 2 + 1e6:
            continue
        f = off * 1e6 + err
        f -= RATE[LOW] * round(f / RATE[LOW])
        l = quiet_level(LOW, lo, f) - ref[LOW]
        direct = quiet_level(HIGH, lo, f) - ref[HIGH]
        text.append("%+d MHz %.1f%s" % (off, l, " direct" if direct > l - 3 else ""))
        if direct <= l - 3 and 50e3 < abs(f) < RX.profiles[LOW].usable / 2:       # at 0 Hz is the slow noise of the DC
            folds.append(l)
    print("      folded at %g MSa/s: " % (RATE[LOW] / 1e6) + ", ".join(text) + " dB")
    if folds:
        alias = RX.profiles[LOW].alias
        check(max(folds) < 1 - alias, "strongest fold into the usable band %.1f dB (profile: -%.1f dB)"
              % (max(folds), alias))

    text = []
    for off, lo in offsets(72, 74, 77, 79, 81, 83, 86, 88):
        f = off * 1e6 + err
        text.append("%+d MHz %.1f" % (off, quiet_level(HIGH, lo, f - 80e6 * round(f / 80e6)) - ref[HIGH]))
    print("      folded at 80 MSa/s: " + (", ".join(text) or "no offset fits into the band") + " dB")


with carrier(CARRIER, a.amp, 300, not a.dry):
    main()
finish()
